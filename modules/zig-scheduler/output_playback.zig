//! Opt-in lifecycle glue. The session owner remains the existing host.
const std = @import("std");
const asio = @import("asio_control.zig");
pub const Stream = asio.Stream;
pub fn SessionFor(comptime WorkerType: type) type {
    return struct {
        const Self = @This();
        pub const default_retire_timeout_ms: u64 = 5000;
        allocator: std.mem.Allocator,
        stream: *Stream,
        worker: ?*WorkerType,
        retired: bool = false,
        retire_timed_out: bool = false,
        wait_ms: u64,
        retire_timeout_ms: u64 = default_retire_timeout_ms,
        detail: [256:0]u8 = std.mem.zeroes([256:0]u8),
        pub fn create(allocator: std.mem.Allocator, value: asio.Backend.Config) !*Self {
            const self = try allocator.create(Self);
            errdefer allocator.destroy(self);
            const stream = try Stream.create(allocator);
            var worker_exited = true;
            errdefer if (worker_exited) stream.destroy();
            try stream.configure(value.processing);
            stream.tail_timeout_ms = value.drain_timeout_ms;
            const worker = try WorkerType.create(allocator, .{});
            // Once spawned, storage must survive until worker confirms exit.
            self.* = .{
                .allocator = allocator,
                .stream = stream,
                .worker = worker,
                .wait_ms = @as(u64, value.drain_timeout_ms) + 5000,
            };
            var config = value;
            config.stream = stream;
            _ = worker.submit(1, .open, config, null) catch unreachable;
            self.waitCommand() catch |err| {
                self.retire();
                worker_exited = self.worker == null;
                return err;
            };
            _ = worker.submit(1, .start, null, null) catch unreachable;
            self.waitCommand() catch |err| {
                self.retire();
                worker_exited = self.worker == null;
                return err;
            };
            return self;
        }
        fn waitCommand(self: *Self) !void {
            // Host setup runs in its own process; coordination API is separate.
            // Do not free an in-flight native operation merely because it is slow.
            const worker = self.worker orelse return error.OutputCommandFailed;
            while (true) {
                if (worker.poll()) |result| {
                    if (result.outcome != .ok) return result.failure orelse error.OutputCommandFailed;
                    return;
                }
                std.time.sleep(std.time.ns_per_ms);
            }
        }
        fn captureWorkerFault(self: *Self, snap: anytype) void {
            if (self.detail[0] == 0 and snap.detail[0] != 0) self.detail = snap.detail;
            if (snap.failure) |err| self.stream.fail(err);
        }
        /// Must follow pipeline.finish, which joins all sink callbacks.
        pub fn finish(self: *Self) void {
            if (self.retired) return;
            self.stream.finish();
            var timer = std.time.Timer.start() catch unreachable;
            while (true) {
                const status = self.stream.snapshot();
                if (status.state == .done or status.failure != null) break;
                if (timer.read() / std.time.ns_per_ms > self.wait_ms) {
                    self.stream.fail(error.OutputFinishTimeout);
                    break;
                }
                std.time.sleep(std.time.ns_per_ms);
            }
            if (self.worker) |worker| self.captureWorkerFault(worker.snapshot());
            self.retire();
        }
        pub fn retire(self: *Self) void {
            if (self.retired) return;
            const worker = self.worker orelse {
                self.retired = true;
                return;
            };
            worker.requestExit();
            // Bound teardown wait if a native driver call hangs; never force-terminate
            // the owner thread or free resources still borrowed by a blocked worker.
            var timer = std.time.Timer.start() catch unreachable;
            while (true) {
                const snap = worker.snapshot();
                if (snap.phase == .exited) {
                    self.captureWorkerFault(snap);
                    if (worker.tryDestroy()) {
                        self.worker = null;
                        self.retired = true;
                        return;
                    }
                }
                if (timer.read() >= self.retire_timeout_ms * std.time.ns_per_ms) {
                    self.captureWorkerFault(snap);
                    if (self.detail[0] == 0) {
                        const msg = "ASIO worker retirement timed out";
                        @memcpy(self.detail[0..msg.len], msg);
                        self.detail[msg.len] = 0;
                    }
                    self.stream.fail(snap.failure orelse error.OutputRetireTimeout);
                    self.retire_timed_out = true;
                    self.retired = true;
                    return;
                }
                std.time.sleep(std.time.ns_per_ms * 10);
            }
        }
        pub fn destroy(self: *Self) void {
            std.debug.assert(self.retired);
            const allocator = self.allocator;
            if (self.worker == null) self.stream.destroy();
            allocator.destroy(self);
        }
    };
}
pub const Session = SessionFor(asio.Worker);

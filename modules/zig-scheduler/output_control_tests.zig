const std = @import("std");
const ctl = @import("output_control.zig");
const asio = @import("asio_control.zig");
const playback = @import("output_playback.zig");
const expect = std.testing.expect;
const Context = struct {
    entered: std.Thread.ResetEvent = .{},
    release: std.Thread.ResetEvent = .{},
    owner: ?std.Thread.Id = null,
    opens: usize = 0,
    closes: usize = 0,
    fail_stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    fail_close: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    block_stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    fail_start: bool = false,
    fn check(self: *Context) !void {
        const id = std.Thread.getCurrentId();
        if (self.owner) |owner| {
            if (owner != id) return error.WrongThread;
        } else self.owner = id;
    }
};
const Fake = struct {
    pub const Config = struct { block: bool = false, value: u32 = 123 };
    context: *Context,
    pub fn open(self: *Fake, config: Config) !void {
        try self.context.check();
        if (config.value != 123) return error.BorrowedConfig;
        if (config.block) {
            self.context.entered.set();
            self.context.release.wait();
        }
        self.context.opens += 1;
    }
    pub fn start(self: *Fake) !void {
        try self.context.check();
        if (self.context.fail_start) return error.DriverStart;
    }
    pub fn stop(self: *Fake) !void {
        try self.context.check();
        if (self.context.block_stop.load(.acquire)) {
            self.context.entered.set();
            self.context.release.wait();
        }
        if (self.context.fail_stop.load(.acquire)) return error.DriverStop;
    }
    pub fn close(self: *Fake) !void {
        try self.context.check();
        if (self.context.fail_close.load(.acquire)) return error.DriverClose;
        self.context.closes += 1;
    }
    pub fn errorDetail(_: *Fake, failure: anyerror) []const u8 {
        return switch (failure) {
            error.DriverStop => "ASIO stop failed (-999).",
            error.DriverClose => "ASIO close failed (-998).",
            else => @errorName(failure),
        };
    }
};
const Worker = ctl.Worker(Fake);
fn result(worker: *Worker) !ctl.Result {
    var timer = try std.time.Timer.start();
    while (timer.read() < 3 * std.time.ns_per_s) {
        if (worker.poll()) |r| return r;
        std.time.sleep(std.time.ns_per_ms);
    }
    return error.ResultTimeout;
}
fn finish(worker: *Worker) !void {
    worker.requestExit();
    var timer = try std.time.Timer.start();
    while (timer.read() < 3 * std.time.ns_per_s) {
        if (worker.tryDestroy()) return;
        std.time.sleep(std.time.ns_per_ms);
    }
    return error.ExitTimeout;
}
test "blocking open keeps coordinator responsive; config copied and lifecycle same thread" {
    var context = Context{};
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    var config = Fake.Config{ .block = true };
    const id = try worker.submit(1, .open, config, null);
    config.value = 999;
    try context.entered.timedWait(std.time.ns_per_s);
    try expect(worker.snapshot().phase == .executing);
    const start_id = try worker.submit(1, .start, null, null);
    try expect(!worker.tryDestroy());
    context.release.set();
    const opened = try result(worker);
    try expect(opened.id == id and opened.outcome == .ok);
    try expect((try result(worker)).id == start_id);
    _ = try worker.submit(1, .close, null, null);
    try std.testing.expectEqual(@as(?anyerror, error.StopBeforeClose), (try result(worker)).failure);
    _ = try worker.submit(1, .stop, null, null);
    try expect((try result(worker)).outcome == .ok);
    _ = try worker.submit(1, .close, null, null);
    try expect((try result(worker)).outcome == .ok);
    try finish(worker);
    try expect(context.opens == 1 and context.closes == 1 and context.owner.? != std.Thread.getCurrentId());
}
test "generation change cleans stale open and rejects queued old commands" {
    var context = Context{};
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    _ = try worker.submit(1, .open, .{ .block = true }, null);
    try context.entered.timedWait(std.time.ns_per_s);
    _ = try worker.submit(1, .start, null, null);
    try worker.setGeneration(2);
    try std.testing.expectError(error.StaleGeneration, worker.submit(1, .open, .{}, null));
    _ = try worker.submit(2, .open, .{}, null);
    context.release.set();
    try expect((try result(worker)).outcome == .stale);
    try expect((try result(worker)).outcome == .stale);
    try expect((try result(worker)).outcome == .ok);
    try finish(worker);
    try expect(context.opens == 2 and context.closes == 2);
}
test "bounded reservations include unread results; expired commands never execute" {
    var context = Context{};
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    _ = try worker.submit(1, .open, .{ .block = true }, null);
    try context.entered.timedWait(std.time.ns_per_s);
    for (0..7) |_| _ = try worker.submit(1, .start, null, 0);
    try std.testing.expectError(error.QueueFull, worker.submit(1, .start, null, null));
    context.release.set();
    try expect((try result(worker)).outcome == .ok);
    for (0..7) |_| try expect((try result(worker)).outcome == .expired);
    try finish(worker);
}
test "exit cancels queued work; failed cleanup retains worker until explicit retry" {
    var context = Context{};
    context.fail_close.store(true, .release);
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    _ = try worker.submit(1, .open, .{ .block = true }, null);
    try context.entered.timedWait(std.time.ns_per_s);
    _ = try worker.submit(1, .start, null, null);
    worker.requestExit();
    try std.testing.expectError(error.Closing, worker.submit(1, .open, .{}, null));
    context.release.set();
    try expect((try result(worker)).outcome == .cancelled);
    try expect((try result(worker)).outcome == .cancelled);
    var timer = try std.time.Timer.start();
    while (worker.snapshot().phase != .cleanup_failed and timer.read() < std.time.ns_per_s) std.time.sleep(std.time.ns_per_ms);
    try std.testing.expectEqual(@as(?anyerror, error.DriverClose), worker.snapshot().failure);
    try expect(!worker.tryDestroy() and context.closes == 0);
    context.fail_close.store(false, .release);
    try finish(worker);
    try expect(context.closes == 1);
}
test "session retire bounds failed close within timeout and retains worker" {
    const TestSession = playback.SessionFor(Worker);
    var context = Context{};
    context.fail_stop.store(true, .release);
    context.fail_close.store(true, .release);
    const stream = try playback.Stream.create(std.testing.allocator);
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    const session = try std.testing.allocator.create(TestSession);
    session.* = .{ .allocator = std.testing.allocator, .stream = stream, .worker = worker, .wait_ms = 50, .retire_timeout_ms = 60 };
    _ = try worker.submit(1, .open, .{}, null);
    try expect((try result(worker)).outcome == .ok);
    var timer = try std.time.Timer.start();
    session.retire();
    const elapsed_ms = timer.read() / std.time.ns_per_ms;
    try expect(elapsed_ms >= 50 and elapsed_ms < 500);
    try expect(session.retired and session.retire_timed_out);
    try expect(session.worker != null and context.closes == 0);
    try std.testing.expectEqual(@as(?anyerror, error.DriverStop), session.stream.snapshot().failure);
    try std.testing.expectEqualStrings("ASIO stop failed (-999).", std.mem.sliceTo(&session.detail, 0));
    // Repeated retire must remain idempotent and keep protecting the live worker reference.
    session.retire();
    try expect(session.worker != null);
    // Once close recovers, explicit retry frees the worker cleanly with zero leaks.
    context.fail_close.store(false, .release);
    try finish(worker);
    try expect(context.closes == 1);
    session.worker = null;
    session.destroy();
}
test "faulted stop closes backend, records error detail, and reaches exited" {
    var context = Context{};
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    _ = try worker.submit(1, .open, .{}, null);
    try expect((try result(worker)).outcome == .ok);
    _ = try worker.submit(1, .start, null, null);
    try expect((try result(worker)).outcome == .ok);
    context.fail_stop.store(true, .release);
    worker.requestExit();
    var timer = try std.time.Timer.start();
    while (worker.snapshot().phase != .exited and timer.read() < 3 * std.time.ns_per_s) std.time.sleep(std.time.ns_per_ms);
    const snap = worker.snapshot();
    try std.testing.expectEqual(ctl.Phase.exited, snap.phase);
    try std.testing.expectEqual(@as(?anyerror, error.DriverStop), snap.failure);
    try std.testing.expectEqualStrings("ASIO stop failed (-999).", std.mem.sliceTo(&snap.detail, 0));
    try expect(context.closes == 1);
    try expect(worker.tryDestroy());
}
test "session retire captures faulted stop detail and closes backend" {
    const TestSession = playback.SessionFor(Worker);
    var context = Context{};
    const stream = try playback.Stream.create(std.testing.allocator);
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    const session = try std.testing.allocator.create(TestSession);
    session.* = .{ .allocator = std.testing.allocator, .stream = stream, .worker = worker, .wait_ms = 50, .retire_timeout_ms = 500 };
    _ = try worker.submit(1, .open, .{}, null);
    try expect((try result(worker)).outcome == .ok);
    _ = try worker.submit(1, .start, null, null);
    try expect((try result(worker)).outcome == .ok);
    context.fail_stop.store(true, .release);
    session.retire();
    try expect(session.retired and !session.retire_timed_out);
    try expect(session.worker == null and context.closes == 1);
    try std.testing.expectEqual(@as(?anyerror, error.DriverStop), session.stream.snapshot().failure);
    try std.testing.expectEqualStrings("ASIO stop failed (-999).", std.mem.sliceTo(&session.detail, 0));
    session.destroy();
}
test "stalled worker retirement exits within configured timeout" {
    const TestSession = playback.SessionFor(Worker);
    var context = Context{};
    const stream = try playback.Stream.create(std.testing.allocator);
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    const session = try std.testing.allocator.create(TestSession);
    session.* = .{ .allocator = std.testing.allocator, .stream = stream, .worker = worker, .wait_ms = 50, .retire_timeout_ms = 60 };
    _ = try worker.submit(1, .open, .{}, null);
    try expect((try result(worker)).outcome == .ok);
    _ = try worker.submit(1, .start, null, null);
    try expect((try result(worker)).outcome == .ok);
    context.block_stop.store(true, .release);
    var timer = try std.time.Timer.start();
    session.retire();
    const elapsed_ms = timer.read() / std.time.ns_per_ms;
    try expect(elapsed_ms >= 50 and elapsed_ms < 1000);
    try expect(session.retired and session.retire_timed_out);
    try expect(session.worker != null);
    try std.testing.expectEqual(@as(?anyerror, error.OutputRetireTimeout), session.stream.snapshot().failure);
    try expect(std.mem.sliceTo(&session.detail, 0).len > 0);
    // Unblock fake driver after timeout assertion so test allocator verifies zero leaks.
    context.release.set();
    var cleanup_timer = try std.time.Timer.start();
    while (!worker.tryDestroy()) {
        if (cleanup_timer.read() > 3 * std.time.ns_per_s) return error.ExitTimeout;
        std.time.sleep(std.time.ns_per_ms);
    }
    session.worker = null;
    session.destroy();
}
test "in-flight deadline returns expired and cleans acquired resources" {
    var context = Context{};
    const worker = try Worker.create(std.testing.allocator, .{ .context = &context });
    _ = try worker.submit(1, .open, .{ .block = true }, 100);
    try context.entered.timedWait(std.time.ns_per_s);
    std.time.sleep(120 * std.time.ns_per_ms);
    try expect(!worker.tryDestroy());
    context.release.set();
    try expect((try result(worker)).outcome == .expired);
    try finish(worker);
    try expect(context.opens == 1 and context.closes == 1);
}
test "ASIO production adapter compiles with worker-owned config" {
    std.testing.refAllDeclsRecursive(asio);
    var config = try asio.Backend.Config.init("C:/isolated/NSP.AsioOutput.dll", "asio:test");
    try expect(config.source_channels == 12 and config.sources[11] == 11);
    try config.setOutputOrder("dvs-speakers");
    try expect(config.sources[7] == 3 and config.sources[8] == 10);
    try config.setOutputOrder("olr");
    try expect(config.sources[7] == 7 and config.sources[8] == 8);
}
test "actual ASIO ABI lifecycle stays on owner worker (fake DLL only)" {
    const path = std.process.getEnvVarOwned(std.testing.allocator, "NSP_ASIO_CONTROL_TEST_DLL") catch return error.SkipZigTest;
    defer std.testing.allocator.free(path);
    const worker = try asio.Worker.create(std.testing.allocator, .{});
    var config = try asio.Backend.Config.init(path, "asio:test");
    // Keep API flags compatible with the fixture; no PCM is submitted in N05.
    config.clock_sync = false;
    const ops = [_]ctl.Operation{ .open, .start, .stop, .close };
    for (ops) |op| {
        const id = try worker.submit(1, op, if (op == .open) config else null, null);
        var timer = try std.time.Timer.start();
        const r = while (true) {
            if (worker.poll()) |r| break r;
            if (timer.read() > 3 * std.time.ns_per_s) return error.AsioCommandTimeout;
            std.time.sleep(std.time.ns_per_ms);
        };
        try expect(r.id == id and r.outcome == .ok);
    }
    config.source_channels = 0;
    _ = try worker.submit(1, .open, config, null);
    var error_timer = try std.time.Timer.start();
    const failed = while (true) {
        if (worker.poll()) |r| break r;
        if (error_timer.read() > 3 * std.time.ns_per_s) return error.AsioCommandTimeout;
        std.time.sleep(std.time.ns_per_ms);
    };
    try expect(failed.outcome == .failed);
    try std.testing.expectEqual(@as(?anyerror, error.InvalidAsioInput), failed.failure);
    try expect(std.mem.sliceTo(&failed.detail, 0).len > 0);
    worker.requestExit();
    var timer = try std.time.Timer.start();
    while (!worker.tryDestroy()) {
        if (timer.read() > 3 * std.time.ns_per_s) return error.AsioExitTimeout;
        std.time.sleep(std.time.ns_per_ms);
    }
    // Verify Session.retire completes within 500 ms and allows a clean subsequent open.
    var session_config = try asio.Backend.Config.init(path, "asio:test");
    session_config.clock_sync = false;
    const first = try playback.Session.create(std.testing.allocator, session_config);
    var retire_timer = try std.time.Timer.start();
    first.retire();
    const retire_ns = retire_timer.read();
    try expect(first.worker == null);
    try expect(retire_ns < 500 * std.time.ns_per_ms);
    first.destroy();
    const second = try playback.Session.create(std.testing.allocator, session_config);
    second.retire();
    try expect(second.worker == null);
    second.destroy();
}

const AsioHandle = @TypeOf(@as(asio.Backend, .{}).handle);
const AsioStatsPtr = @typeInfo(@typeInfo(@TypeOf(@as(asio.Backend, .{}).stats_fn)).Pointer.child).Fn.params[1].type.?;

const FakeAsio = struct {
    starvation_frames: u64 = 0,
    buffered_source_frames: u64 = 0,
    minimum_prime_frames: u32 = 256,
    callbacks: u64 = 0,
    held: bool = false,
    hold_calls: usize = 0,
    stats_calls: usize = 0,
    starve_on_hold: u64 = 0,
    starve_on_held_service: u64 = 0,
    starve_on_second_stats: u64 = 0,
    buffered_after_second_stats: ?u64 = null,

    fn fromHandle(handle: AsioHandle) *FakeAsio {
        return @ptrCast(@alignCast(handle.?));
    }

    fn service(handle: AsioHandle) callconv(.C) i32 {
        const self = fromHandle(handle);
        if (self.held and self.starve_on_held_service > 0) {
            self.starvation_frames += self.starve_on_held_service;
            self.starve_on_held_service = 0;
        }
        return 0;
    }

    fn stats(handle: AsioHandle, out: AsioStatsPtr) callconv(.C) i32 {
        const self = fromHandle(handle);
        self.stats_calls += 1;
        if (self.stats_calls == 2 and self.starve_on_second_stats > 0) {
            self.starvation_frames += self.starve_on_second_stats;
            self.starve_on_second_stats = 0;
            if (self.buffered_after_second_stats) |buffered| {
                self.buffered_source_frames = buffered;
            }
        }
        out.*.callbacks = self.callbacks;
        out.*.starvation_frames = self.starvation_frames;
        out.*.buffered_source_frames = self.buffered_source_frames;
        out.*.minimum_prime_frames = self.minimum_prime_frames;
        out.*.device_sample_rate = 48000;
        out.*.device_buffer_frames = 256;
        return 0;
    }

    fn hold(handle: AsioHandle, enabled: u32) callconv(.C) i32 {
        const self = fromHandle(handle);
        self.hold_calls += 1;
        self.held = enabled != 0;
        if (self.held and self.starve_on_hold > 0) {
            self.starvation_frames += self.starve_on_hold;
            self.starve_on_hold = 0;
        }
        return 0;
    }

    fn submit(_: AsioHandle, _: u64, _: [*c]const f32, _: u32) callconv(.C) i32 {
        return 0;
    }

    fn prime(_: AsioHandle) callconv(.C) i32 {
        return 0;
    }

    fn finishInput(_: AsioHandle) callconv(.C) i32 {
        return 0;
    }

    fn lastError(_: [*c]u8, _: u32) callconv(.C) u32 {
        return 0;
    }

    fn initBackend(self: *FakeAsio, stream: *asio.Stream) !asio.Backend {
        return .{
            .handle = @ptrCast(self),
            .error_fn = lastError,
            .submit_fn = submit,
            .prime_fn = prime,
            .service_fn = service,
            .finish_fn = finishInput,
            .stats_fn = stats,
            .hold_fn = hold,
            .stream = stream,
            .timer = try std.time.Timer.start(),
            .state = .playing,
        };
    }
};

test "same-pass rebuffer recovery refreshes last_starved before unhold" {
    const stream = try asio.Stream.create(std.testing.allocator);
    defer stream.destroy();
    var fake = FakeAsio{
        .starvation_frames = 128,
        .buffered_source_frames = 1000,
        .starve_on_hold = 64,
        .starve_on_held_service = 32,
    };
    var backend = try fake.initBackend(stream);

    // Pass 1: enters .rebuffering, in-flight callbacks increment starvation_frames
    // after hold_fn(1) and during held service_fn, then recovers in the same pass.
    try backend.pump();
    try std.testing.expectEqual(@import("output_stream.zig").State.playing, backend.state);
    try std.testing.expectEqual(@as(u32, 1), backend.rebuffers);
    try std.testing.expectEqual(@as(u64, 224), backend.last_starved);
    try std.testing.expect(!fake.held);
    try std.testing.expectEqual(@as(usize, 2), fake.hold_calls);

    // Pass 2: no new starvation; must stay .playing without a second rebuffer.
    try backend.pump();
    try std.testing.expectEqual(@import("output_stream.zig").State.playing, backend.state);
    try std.testing.expectEqual(@as(u32, 1), backend.rebuffers);
    try std.testing.expectEqual(@as(usize, 2), fake.hold_calls);
    try std.testing.expectEqual(@import("output_stream.zig").State.playing, stream.snapshot().state);
    try std.testing.expectEqual(@as(u32, 1), stream.snapshot().rebuffers);

    // Pass 3: genuine post-recovery starvation must still trigger a new rebuffer.
    fake.starvation_frames += 64;
    fake.buffered_source_frames = 0;
    try backend.pump();
    try std.testing.expectEqual(@import("output_stream.zig").State.rebuffering, backend.state);
    try std.testing.expectEqual(@as(u32, 2), backend.rebuffers);
    try std.testing.expect(fake.held);
}

test "playing starvation between first and second stats_fn triggers rebuffer on next pass" {
    const stream = try asio.Stream.create(std.testing.allocator);
    defer stream.destroy();
    var fake = FakeAsio{
        .starvation_frames = 0,
        .buffered_source_frames = 1000,
        .starve_on_second_stats = 128,
        .buffered_after_second_stats = 0,
    };
    var backend = try fake.initBackend(stream);

    // Pass 1: starvation occurs between the first and second stats_fn calls while .playing.
    // last_starved must remain 0 so the next pass detects it.
    try backend.pump();
    try std.testing.expectEqual(@import("output_stream.zig").State.playing, backend.state);
    try std.testing.expectEqual(@as(u32, 0), backend.rebuffers);
    try std.testing.expectEqual(@as(u64, 0), backend.last_starved);
    try std.testing.expect(!fake.held);

    // Pass 2: detects the underrun and enters .rebuffering.
    try backend.pump();
    try std.testing.expectEqual(@import("output_stream.zig").State.rebuffering, backend.state);
    try std.testing.expectEqual(@as(u32, 1), backend.rebuffers);
    try std.testing.expect(fake.held);
    try std.testing.expectEqual(@import("output_stream.zig").State.rebuffering, stream.snapshot().state);
    try std.testing.expectEqual(@as(u32, 1), stream.snapshot().rebuffers);
}

//! FSA-owned audio host. Only control messages cross process boundaries.
//! Renderer pools and Inferno live in this process across Hook sessions.
const std = @import("std");
const u = @import("common.zig");
const a = u.a;
const c = u.c;
const Request = struct { id: []const u8, argv: [][]const u8 };
const Ready = struct {
    pid: u32,
    created: u64,
    owner: u32,
    ownerCreated: u64,
    configFingerprint: []const u8 = "",
};
const StatusV1 = *const fn (?*anyopaque, *[8]u64) callconv(.C) c_int;
const StatusV2 = *const fn (?*anyopaque, [*]u64, usize, ?*usize) callconv(.C) c_int;
const StatusSnapshot = struct {
    fault: u64 = 0,
    sentPackets: u64 = 0,
    acceptedBlocks: u64 = 0,
    recycledBlocks: u64 = 0,
    silencePackets: u64 = 0,
    sourceUnderflows: u64 = 0,
    clockDiscontinuities: u64 = 0,
    pcmAttached: bool = false,
    overflows: u64 = 0,
    mmcssRegistered: bool = false,
    mmcssReverted: bool = false,
    clockMatching: []const u8 = "none",
};
fn decodeStatus(values: []const u64) ?StatusSnapshot {
    if (values.len < 8) return null;
    return .{
        .fault = values[0],
        .sentPackets = values[1],
        .acceptedBlocks = values[2],
        .recycledBlocks = values[3],
        .silencePackets = values[4],
        .sourceUnderflows = values[5],
        .clockDiscontinuities = values[6],
        .pcmAttached = values[7] != 0,
        .overflows = if (values.len > 8) values[8] else 0,
        .mmcssRegistered = if (values.len > 9) values[9] != 0 else false,
        .mmcssReverted = if (values.len > 10) values[10] != 0 else false,
        .clockMatching = if (values.len > 11 and values[11] == 1) "asrc-pi" else "none",
    };
}
fn readStatus(status_v2: ?StatusV2, status_v1: ?StatusV1, service: ?*anyopaque) ?StatusSnapshot {
    if (status_v2) |f| {
        var v = [_]u64{0} ** 12;
        var written: usize = 0;
        if (f(service, &v, v.len, &written) != 0) return null;
        return decodeStatus(v[0..@min(written, v.len)]);
    }
    if (status_v1) |f| {
        var v = [_]u64{0} ** 8;
        if (f(service, &v) != 0) return null;
        return decodeStatus(&v);
    }
    return null;
}
const Health = struct {
    stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    service: ?*anyopaque,
    status_v2: ?StatusV2 = null,
    status_v1: ?StatusV1 = null,
    path: []const u8,
    fn run(self: *Health) void {
        while (!self.stop.load(.acquire)) {
            if (readStatus(self.status_v2, self.status_v1, self.service)) |s| {
                u.writeJson(self.path, .{
                    .pid = c.GetCurrentProcessId(),
                    .fault = s.fault,
                    .sentPackets = s.sentPackets,
                    .acceptedBlocks = s.acceptedBlocks,
                    .recycledBlocks = s.recycledBlocks,
                    .silencePackets = s.silencePackets,
                    .sourceUnderflows = s.sourceUnderflows,
                    .clockDiscontinuities = s.clockDiscontinuities,
                    .pcmAttached = s.pcmAttached,
                    .overflows = s.overflows,
                    .mmcssRegistered = s.mmcssRegistered,
                    .mmcssReverted = s.mmcssReverted,
                    .clockMatching = s.clockMatching,
                }) catch {};
            }
            c.Sleep(500);
        }
    }
};
fn directory(home: []const u8) ![]u8 {
    return u.join(&.{ home, "aoip-resident" });
}
fn configFingerprint(profile: @import("desktop_playback.zig").Config) ![]u8 {
    const aoip = profile.aoip orelse return error.AoipConfigRequired;
    const net = try @import("aoip_config.zig").native(aoip);
    const canonical = try u.fmt(
        "layout={s}|channels={d}|iface={d}.{d}.{d}.{d}|master={d}.{d}.{d}.{d}|mac={s}|name={s}|prebuffer={d}|txLatencyUs={d}|fpp={d}",
        .{
            profile.outputLayout,
            profile.channelCount(),
            net.interface_ip[0],
            net.interface_ip[1],
            net.interface_ip[2],
            net.interface_ip[3],
            net.master_ip[0],
            net.master_ip[1],
            net.master_ip[2],
            net.master_ip[3],
            net.mac[0..],
            std.mem.sliceTo(&net.name, 0),
            net.prebuffer_frames,
            net.tx_latency_us,
            net.frames_per_packet,
        },
    );
    defer a.free(canonical);
    var digest: [32]u8 = undefined;
    std.crypto.hash.sha2.Sha256.hash(canonical, &digest, .{});
    return u.fmt("{s}", .{std.fmt.fmtSliceHexLower(&digest)});
}
fn readReady(home: []const u8) ?std.json.Parsed(Ready) {
    const path = u.join(&.{ home, "aoip-resident", "ready.json" }) catch return null;
    defer a.free(path);
    const bytes = u.read(path) catch return null;
    defer a.free(bytes);
    return std.json.parseFromSlice(Ready, a, bytes, .{
        .allocate = .alloc_always,
        .ignore_unknown_fields = true,
    }) catch null;
}
fn aliveWithFingerprint(home: []const u8, owner: u32, expected: ?[]const u8) bool {
    const parsed = readReady(home) orelse return false;
    defer parsed.deinit();
    const r = parsed.value;
    if (r.owner != owner) return false;
    if ((u.processIdentity(owner) catch return false) != r.ownerCreated) return false;
    if ((u.processIdentity(r.pid) catch return false) != r.created) return false;
    if (expected) |fp| {
        if (!std.mem.eql(u8, r.configFingerprint, fp)) return false;
    }
    return true;
}
fn stopResident(home: []const u8, r: Ready) !void {
    const dir = try directory(home);
    defer a.free(dir);
    const ready = try u.join(&.{ dir, "ready.json" });
    defer a.free(ready);
    if ((u.processIdentity(r.pid) catch null) != r.created) {
        u.remove(ready);
        return;
    }
    const stopPath = try u.fmt("{s}/stop-{d}-{d}", .{ dir, r.pid, r.created });
    defer a.free(stopPath);
    defer u.remove(stopPath);
    try u.write(stopPath, "stop");
    const deadline = c.GetTickCount64() + 3000;
    while (c.GetTickCount64() < deadline) {
        if ((u.processIdentity(r.pid) catch null) != r.created) {
            u.remove(ready);
            return;
        }
        c.Sleep(50);
    }
    if (c.OpenProcess(c.PROCESS_TERMINATE | c.SYNCHRONIZE, 0, r.pid)) |h| {
        defer _ = c.CloseHandle(h);
        _ = c.TerminateProcess(h, 0);
        _ = c.WaitForSingleObject(h, 2000);
    }
    u.remove(ready);
}
pub fn start(args: []const []const u8, root: []const u8, home: []const u8) !void {
    const path = u.option(args, "--playback-config") orelse return;
    const bytes = try u.read(path);
    defer a.free(bytes);
    var profile = try @import("desktop_playback.zig").parseConfined(a, bytes, root);
    defer profile.deinit();
    if (!std.mem.eql(u8, profile.value.outputBackend, "aoip")) return;
    const ownerText = u.option(args, "--owner-pid") orelse return error.OwnerRequired;
    const owner = try std.fmt.parseInt(u32, ownerText, 10);
    const fingerprint = try configFingerprint(profile.value);
    defer a.free(fingerprint);
    if (aliveWithFingerprint(home, owner, fingerprint)) return;
    if (readReady(home)) |existing| {
        defer existing.deinit();
        if (existing.value.owner == owner and (u.processIdentity(owner) catch null) == existing.value.ownerCreated) {
            try stopResident(home, existing.value);
        }
    }
    const dir = try directory(home);
    defer a.free(dir);
    try std.fs.cwd().makePath(dir);
    const exe = try std.fs.selfExePathAlloc(a);
    defer a.free(exe);
    const log = try u.join(&.{ dir, "resident.log" });
    defer a.free(log);
    var child = try u.spawnLog(&.{ exe, "aoip-resident", "--root", root, "--home", home, "--owner-pid", ownerText, "--playback-config", path }, log);
    defer child.close();
    const deadline = c.GetTickCount64() + 20000;
    while (c.GetTickCount64() < deadline) {
        if (aliveWithFingerprint(home, owner, fingerprint)) return;
        if (try u.done(&child)) |_| return error.AoipResidentStartup;
        c.Sleep(50);
    }
    return error.AoipResidentTimeout;
}
pub fn serve(args: []const []const u8, root: []const u8, home: []const u8) !void {
    const owner = try std.fmt.parseInt(u32, u.option(args, "--owner-pid") orelse return error.OwnerRequired, 10);
    const ownerCreated = (try u.processIdentity(owner)) orelse return error.OwnerExited;
    const mutexName = try u.fmt("Local\\NSP.AoipResident.{d}.{d}", .{ owner, ownerCreated });
    defer a.free(mutexName);
    const mutex = c.CreateMutexW(null, 0, (try u.wide(mutexName)).ptr) orelse return error.ResidentMutex;
    defer _ = c.CloseHandle(mutex);
    if (c.GetLastError() == c.ERROR_ALREADY_EXISTS) return;
    const bytes = try u.read(u.option(args, "--playback-config") orelse return error.PlaybackConfigRequired);
    defer a.free(bytes);
    var profile = try @import("desktop_playback.zig").parseConfined(a, bytes, root);
    defer profile.deinit();
    const fingerprint = try configFingerprint(profile.value);
    defer a.free(fingerprint);
    const network = try @import("aoip_config.zig").native(profile.value.aoip orelse return error.AoipConfigRequired);
    var lib = try u.library(profile.value.bridgeDll);
    defer lib.close();
    const Create = *const fn (*const @import("aoip_config.zig").Native, u32) callconv(.C) ?*anyopaque;
    const Destroy = *const fn (?*anyopaque) callconv(.C) void;
    const create = try u.symbol(Create, &lib, "nsp_aoip_standby_create");
    const destroy = try u.symbol(Destroy, &lib, "nsp_aoip_standby_destroy");
    const service = create(&network, @intCast(profile.value.channelCount())) orelse return error.AoipStandbyCreate;
    defer destroy(service);
    const dir = try directory(home);
    defer a.free(dir);
    try std.fs.cwd().makePath(dir);
    const ready = try u.join(&.{ dir, "ready.json" });
    defer a.free(ready);
    const healthPath = try u.join(&.{ dir, "health.json" });
    defer a.free(healthPath);
    const status_v2 = lib.lookup(StatusV2, "nsp_aoip_standby_status_v2");
    const status_v1: ?StatusV1 = if (status_v2 == null) try u.symbol(StatusV1, &lib, "nsp_aoip_standby_status") else null;
    var health = Health{ .service = service, .status_v2 = status_v2, .status_v1 = status_v1, .path = healthPath };
    const healthThread = try std.Thread.spawn(.{}, Health.run, .{&health});
    defer {
        health.stop.store(true, .release);
        healthThread.join();
    }
    const selfPid = c.GetCurrentProcessId();
    const selfCreated = (try u.processIdentity(selfPid)).?;
    const stopPath = try u.fmt("{s}/stop-{d}-{d}", .{ dir, selfPid, selfCreated });
    defer a.free(stopPath);
    try u.writeJson(ready, Ready{
        .pid = selfPid,
        .created = selfCreated,
        .owner = owner,
        .ownerCreated = ownerCreated,
        .configFingerprint = fingerprint,
    });
    const request = try u.join(&.{ dir, "request.json" });
    defer a.free(request);
    if (u.exists(request)) {
        const previous = try u.fmt("{s}/request-before-{d}-{d}.json", .{ dir, selfPid, selfCreated });
        defer a.free(previous);
        try std.fs.cwd().rename(request, previous);
    }
    var last: []const u8 = "";
    defer if (last.len != 0) a.free(last);
    while ((try u.processIdentity(owner)) == ownerCreated) {
        if (u.exists(stopPath)) {
            u.remove(stopPath);
            u.remove(ready);
            break;
        }
        if (!u.exists(request)) {
            c.Sleep(50);
            continue;
        }
        const raw = try u.read(request);
        defer a.free(raw);
        var parsed = try std.json.parseFromSlice(Request, a, raw, .{ .allocate = .alloc_always });
        defer parsed.deinit();
        const r = parsed.value;
        if (std.mem.eql(u8, last, r.id)) {
            c.Sleep(50);
            continue;
        }
        if (r.id.len != 32) return error.InvalidResidentRequest;
        for (r.id) |b| if (!std.ascii.isHex(b)) return error.InvalidResidentRequest;
        if ((try std.fmt.parseInt(u32, u.option(r.argv, "--owner-pid") orelse return error.OwnerRequired, 10)) != owner) return error.OwnerConflict;
        const out = try std.fs.path.resolve(a, &.{u.option(r.argv, "--out") orelse return error.OutputRequired});
        defer a.free(out);
        const allowed = try u.join(&.{ home, "sessions" });
        defer a.free(allowed);
        if (!std.mem.startsWith(u8, out, allowed) or out.len <= allowed.len or out[allowed.len] != '\\') return error.InvalidResidentRequest;
        if (last.len != 0) a.free(last);
        last = try a.dupe(u8, r.id);
        const result = try u.fmt("{s}/{s}.result.json", .{ dir, r.id });
        defer a.free(result);
        var code: u32 = 0;
        var failure: ?[]const u8 = null;
        @import("host.zig").run(r.argv, root) catch |err| {
            code = 20;
            failure = @errorName(err);
        };
        try u.writeJson(result, .{ .id = r.id, .code = code, .errorName = failure });
    }
}
pub fn session(args: []const []const u8, root: []const u8, home: []const u8) !u8 {
    try start(args, root, home);
    const owner = try std.fmt.parseInt(u32, u.option(args, "--owner-pid") orelse return error.OwnerRequired, 10);
    const path = u.option(args, "--playback-config") orelse return error.PlaybackConfigRequired;
    const bytes = try u.read(path);
    defer a.free(bytes);
    var profile = try @import("desktop_playback.zig").parse(a, bytes);
    defer profile.deinit();
    const fingerprint = try configFingerprint(profile.value);
    defer a.free(fingerprint);
    const dir = try directory(home);
    defer a.free(dir);
    const request = try u.join(&.{ dir, "request.json" });
    defer a.free(request);
    if (u.exists(request)) {
        var prior = try u.load(request);
        defer prior.deinit();
        const id = try u.string(u.field(prior.value, "id"));
        const result = try u.fmt("{s}/{s}.result.json", .{ dir, id });
        defer a.free(result);
        if (!u.exists(result)) return error.AoipResidentBusy;
    }
    var nonce: [16]u8 = undefined;
    std.crypto.random.bytes(&nonce);
    const id = try u.fmt("{s}", .{std.fmt.fmtSliceHexLower(&nonce)});
    defer a.free(id);
    const result = try u.fmt("{s}/{s}.result.json", .{ dir, id });
    defer a.free(result);
    try u.writeJson(request, .{ .id = id, .argv = args });
    while (aliveWithFingerprint(home, owner, fingerprint)) {
        if (u.exists(result)) {
            var parsed = try u.load(result);
            defer parsed.deinit();
            return @intCast(try u.number(u.field(parsed.value, "code")));
        }
        c.Sleep(100);
    }
    return error.AoipResidentExited;
}

test "standby status prefers v2 full 12-field layout" {
    const Mock = struct {
        fn v2(_: ?*anyopaque, out: [*]u64, capacity: usize, written: ?*usize) callconv(.C) c_int {
            const values = [_]u64{ 0, 100, 90, 88, 1, 2, 3, 1, 7, 1, 0, 1 };
            const count = @min(values.len, capacity);
            @memcpy(out[0..count], values[0..count]);
            if (written) |w| w.* = count;
            return 0;
        }
        fn v1(_: ?*anyopaque, _: *[8]u64) callconv(.C) c_int {
            return -1;
        }
    };
    const s = readStatus(&Mock.v2, &Mock.v1, null) orelse return error.TestUnexpectedResult;
    try std.testing.expectEqual(@as(u64, 0), s.fault);
    try std.testing.expectEqual(@as(u64, 100), s.sentPackets);
    try std.testing.expectEqual(@as(u64, 90), s.acceptedBlocks);
    try std.testing.expectEqual(@as(u64, 88), s.recycledBlocks);
    try std.testing.expectEqual(@as(u64, 1), s.silencePackets);
    try std.testing.expectEqual(@as(u64, 2), s.sourceUnderflows);
    try std.testing.expectEqual(@as(u64, 3), s.clockDiscontinuities);
    try std.testing.expect(s.pcmAttached);
    try std.testing.expectEqual(@as(u64, 7), s.overflows);
    try std.testing.expect(s.mmcssRegistered);
    try std.testing.expect(!s.mmcssReverted);
    try std.testing.expectEqualStrings("asrc-pi", s.clockMatching);
}

test "standby status falls back to legacy 8-field v1 DLL with explicit defaults" {
    const Mock = struct {
        fn v1(_: ?*anyopaque, out: *[8]u64) callconv(.C) c_int {
            out.* = .{ 2, 11, 22, 20, 3, 4, 5, 1 };
            return 0;
        }
    };
    const s = readStatus(null, &Mock.v1, null) orelse return error.TestUnexpectedResult;
    try std.testing.expectEqual(@as(u64, 2), s.fault);
    try std.testing.expectEqual(@as(u64, 11), s.sentPackets);
    try std.testing.expectEqual(@as(u64, 22), s.acceptedBlocks);
    try std.testing.expectEqual(@as(u64, 20), s.recycledBlocks);
    try std.testing.expectEqual(@as(u64, 3), s.silencePackets);
    try std.testing.expectEqual(@as(u64, 4), s.sourceUnderflows);
    try std.testing.expectEqual(@as(u64, 5), s.clockDiscontinuities);
    try std.testing.expect(s.pcmAttached);
    try std.testing.expectEqual(@as(u64, 0), s.overflows);
    try std.testing.expect(!s.mmcssRegistered);
    try std.testing.expect(!s.mmcssReverted);
    try std.testing.expectEqualStrings("none", s.clockMatching);
}

test "standby status v2 defaults unwritten extended fields and rejects truncated output" {
    const Mock = struct {
        fn partial(_: ?*anyopaque, out: [*]u64, capacity: usize, written: ?*usize) callconv(.C) c_int {
            if (capacity >= 12) {
                // Fill tail beyond written with non-zero garbage to prove it is ignored.
                out[9] = 99;
                out[10] = 99;
                out[11] = 1;
            }
            const values = [_]u64{ 0, 1, 2, 3, 4, 5, 6, 0, 9 };
            const count = @min(values.len, capacity);
            @memcpy(out[0..count], values[0..count]);
            if (written) |w| w.* = count;
            return 0;
        }
        fn truncated(_: ?*anyopaque, out: [*]u64, capacity: usize, written: ?*usize) callconv(.C) c_int {
            if (capacity > 0) out[0] = 0;
            if (written) |w| w.* = 7;
            return 0;
        }
        fn failed(_: ?*anyopaque, _: [*]u64, _: usize, _: ?*usize) callconv(.C) c_int {
            return -1;
        }
    };
    const partial = readStatus(&Mock.partial, null, null) orelse return error.TestUnexpectedResult;
    try std.testing.expect(!partial.pcmAttached);
    try std.testing.expectEqual(@as(u64, 9), partial.overflows);
    try std.testing.expect(!partial.mmcssRegistered);
    try std.testing.expect(!partial.mmcssReverted);
    try std.testing.expectEqualStrings("none", partial.clockMatching);

    try std.testing.expect(readStatus(&Mock.truncated, null, null) == null);
    try std.testing.expect(readStatus(&Mock.failed, null, null) == null);
}

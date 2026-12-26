const std = @import("std");
const SocketIO = @import("socket_io.zig").SocketIO;
const http_request = @import("http_request.zig");
const u = @import("common.zig");
const n = @import("native.zig");
const a = u.a;
const c = u.c;
pub const Config = struct { version: u32 = 1, spatialFormat: []const u8 = "WindowsSonic", fullTiming: bool = false };
pub fn validFormat(format: []const u8) bool {
    for ([_][]const u8{ "WindowsSonic", "DTSXForHomeTheater", "DolbyAtmosForHomeTheater", "DolbyAtmosForHeadphones", "DolbyAtmosForSpeakers", "DTSHeadphoneX", "DTSXUltra" }) |name| {
        if (std.mem.eql(u8, format, name)) return true;
    }
    return false;
}

test "hot output control writes only route intent and preserves capture session" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    const output = try u.join(&.{ home, "sessions", "route-test" });
    defer a.free(output);
    var controller = Controller{ .root = home, .home = home, .python = "unused", .port = 0, .telemetryPort = 0, .state = "running", .session = .{ .id = "route-test", .outputDirectory = output, .config = .{}, .ownerPid = 123, .endpoint = "fixture", .orchestratorPid = 456, .playback = .{ .bridgeDll = "C:\\fixture\\bridge.dll", .outputBackend = "aoip", .aoip = .{ .interfaceIp = "192.168.50.1", .masterIp = "192.168.50.2", .mac = "f0d7afd04b1d" } } } };
    var testRequest = try u.parse("{\"ownerPid\":123,\"sessionId\":\"route-test\",\"sourcePolicy\":\"fixed\",\"sourceStream\":1}");
    defer testRequest.deinit();
    const response = try controller.command("select-output", testRequest.value);
    defer a.free(response);
    const path = try u.join(&.{ output, "observed", "output-route-request.json" });
    defer a.free(path);
    var route = try u.load(path);
    defer route.deinit();
    try std.testing.expectEqual(@as(u64, 1), try u.number(u.field(route.value, "sourceStream")));
    try std.testing.expectEqualStrings("running", controller.state);
    try std.testing.expectEqual(@as(u32, 456), controller.session.?.orchestratorPid);
    try std.testing.expectEqual(@as(u32, 0), controller.session.?.playback.?.sourceStream);
    try std.testing.expect(controller.process == null);
    try testRequest.value.object.put("ownerPid", .{ .integer = 124 });
    try std.testing.expectError(error.OwnerConflict, controller.command("select-output", testRequest.value));
    try testRequest.value.object.put("ownerPid", .{ .integer = 123 });
    controller.session.?.playback.?.sourcePolicy = "unified";
    try std.testing.expectError(error.OutputRouteUnavailable, controller.command("select-output", testRequest.value));
}

test "reload-dsp separates pending and active revisions across unprocessed, failed, and consecutive saves" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    const output = try u.join(&.{ home, "sessions", "dsp-test" });
    defer a.free(output);
    const initial_rev = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const initial_playback = Playback{ .bridgeDll = "C:\\fixture\\bridge.dll", .asioDll = "C:\\fixture\\asio.dll", .driver = "asio:{00000000-0000-0000-0000-000000000000}", .master = 1.0 };
    var controller = Controller{ .root = home, .home = home, .python = "unused", .port = 0, .telemetryPort = 0, .state = "running", .session = .{ .id = "dsp-test", .outputDirectory = output, .config = .{}, .ownerPid = 123, .endpoint = "fixture", .orchestratorPid = 456, .playback = initial_playback, .activeConfigurationRevision = initial_rev } };
    defer if (controller.playback_owner) |*parsed| parsed.deinit();
    defer if (controller.pending_playback_owner) |*parsed| parsed.deinit();

    const rev1 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    const rev2 = "1111111122222222333333334444444455555555666666667777777788888888";
    const rev3 = "9999999988888888777777776666666655555555444444443333333322222222";
    const req_path = try u.join(&.{ output, "observed", "dsp-reload-request.json" });
    defer a.free(req_path);
    const ack_path = try u.join(&.{ output, "observed", "dsp-reload-status.json" });
    defer a.free(ack_path);

    // 1. Pipeline has not processed request yet: active revision and playback must stay on initial version.
    var live_req1 = try u.parse("{\"revision\":\"fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"asioDll\":\"C:\\\\fixture\\\\asio.dll\",\"driver\":\"asio:{00000000-0000-0000-0000-000000000000}\",\"master\":0.75,\"outputProcessing\":{\"bypass\":false,\"limiter\":{\"enabled\":true,\"ceiling\":0.9,\"releaseMs\":40,\"lookaheadFrames\":120}}}}");
    defer live_req1.deinit();
    const response1 = try controller.command("reload-dsp", live_req1.value);
    defer a.free(response1);
    try std.testing.expectEqualStrings(initial_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expectEqualStrings(rev1, controller.session.?.pendingConfigurationRevision.?);
    try std.testing.expect(controller.session.?.pendingDspRequestRevision != null);
    try std.testing.expect(controller.session.?.dspReloadError == null);
    try std.testing.expectApproxEqAbs(@as(f64, 1.0), controller.session.?.playback.?.master, 1e-9);
    const req1_id = controller.session.?.pendingDspRequestRevision.?;
    {
        var saved_req = try u.load(req_path);
        defer saved_req.deinit();
        try std.testing.expectEqual(req1_id, try u.number(u.field(saved_req.value, "revision")));
        try std.testing.expectEqualStrings(rev1, try u.string(u.field(saved_req.value, "configRevision")));
    }

    // 2. Apply failure (e.g. no DSP pipeline available): must not overwrite active revision or playback.
    try u.writeJson(ack_path, .{
        .revision = req1_id,
        .configRevision = rev1,
        .applied = false,
        .@"error" = "NoDspPipelineAvailable",
        .appliedRevision = @as(?u64, null),
        .appliedConfigRevision = @as(?[]const u8, null),
    });
    const status_after_fail = try controller.status();
    defer a.free(status_after_fail);
    try std.testing.expectEqualStrings(initial_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expect(controller.session.?.pendingConfigurationRevision == null);
    try std.testing.expect(controller.session.?.pendingDspRequestRevision == null);
    try std.testing.expectEqualStrings("NoDspPipelineAvailable", controller.session.?.dspReloadError.?);
    try std.testing.expectApproxEqAbs(@as(f64, 1.0), controller.session.?.playback.?.master, 1e-9);

    // 3. Consecutive saves (V1 then V2 before V1 is confirmed): stale V1 acks must be ignored.
    const resp_v1 = try controller.command("reload-dsp", live_req1.value);
    defer a.free(resp_v1);
    const req_v1_id = controller.session.?.pendingDspRequestRevision.?;
    try std.testing.expect(req_v1_id > req1_id);
    try std.testing.expectEqualStrings(rev1, controller.session.?.pendingConfigurationRevision.?);
    try std.testing.expect(controller.session.?.dspReloadError == null);

    var live_req2 = try u.parse("{\"revision\":\"1111111122222222333333334444444455555555666666667777777788888888\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"asioDll\":\"C:\\\\fixture\\\\asio.dll\",\"driver\":\"asio:{00000000-0000-0000-0000-000000000000}\",\"master\":0.5}}");
    defer live_req2.deinit();
    const resp_v2 = try controller.command("reload-dsp", live_req2.value);
    defer a.free(resp_v2);
    const req_v2_id = controller.session.?.pendingDspRequestRevision.?;
    try std.testing.expect(req_v2_id > req_v1_id);
    try std.testing.expectEqualStrings(initial_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expectEqualStrings(rev2, controller.session.?.pendingConfigurationRevision.?);

    // Stale success ack for V1 must not promote V1 or clear V2 pending state.
    try u.writeJson(ack_path, .{
        .revision = req_v1_id,
        .configRevision = rev1,
        .applied = true,
        .@"error" = @as(?[]const u8, null),
        .appliedRevision = req_v1_id,
        .appliedConfigRevision = rev1,
    });
    const status_stale_ok = try controller.status();
    defer a.free(status_stale_ok);
    try std.testing.expectEqualStrings(initial_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expectEqualStrings(rev2, controller.session.?.pendingConfigurationRevision.?);
    try std.testing.expectEqual(req_v2_id, controller.session.?.pendingDspRequestRevision.?);
    try std.testing.expect(controller.session.?.dspReloadError == null);

    // Stale failure ack for V1 must not clear V2 pending state or set dspReloadError.
    try u.writeJson(ack_path, .{
        .revision = req_v1_id,
        .configRevision = rev1,
        .applied = false,
        .@"error" = "OutputDspUpdateFailed",
        .appliedRevision = @as(?u64, null),
        .appliedConfigRevision = @as(?[]const u8, null),
    });
    const status_stale_err = try controller.status();
    defer a.free(status_stale_err);
    try std.testing.expectEqualStrings(initial_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expectEqualStrings(rev2, controller.session.?.pendingConfigurationRevision.?);
    try std.testing.expect(controller.session.?.dspReloadError == null);

    // Matching success ack for V2 promotes V2 to activeConfigurationRevision and playback.
    try u.writeJson(ack_path, .{
        .revision = req_v2_id,
        .configRevision = rev2,
        .applied = true,
        .@"error" = @as(?[]const u8, null),
        .appliedRevision = req_v2_id,
        .appliedConfigRevision = rev2,
    });
    const status_v2_ok = try controller.status();
    defer a.free(status_v2_ok);
    try std.testing.expectEqualStrings(rev2, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expect(controller.session.?.pendingConfigurationRevision == null);
    try std.testing.expect(controller.session.?.pendingDspRequestRevision == null);
    try std.testing.expect(controller.session.?.dspReloadError == null);
    try std.testing.expectApproxEqAbs(@as(f64, 0.5), controller.session.?.playback.?.master, 1e-9);

    // 4. Subsequent V3 failure preserves V2 as active and does not get satisfied by V2's prior ack.
    var live_req3 = try u.parse("{\"revision\":\"9999999988888888777777776666666655555555444444443333333322222222\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"asioDll\":\"C:\\\\fixture\\\\asio.dll\",\"driver\":\"asio:{00000000-0000-0000-0000-000000000000}\",\"master\":0.25}}");
    defer live_req3.deinit();
    const resp_v3 = try controller.command("reload-dsp", live_req3.value);
    defer a.free(resp_v3);
    const req_v3_id = controller.session.?.pendingDspRequestRevision.?;
    try std.testing.expect(req_v3_id > req_v2_id);
    try std.testing.expectEqualStrings(rev2, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expectEqualStrings(rev3, controller.session.?.pendingConfigurationRevision.?);

    try u.writeJson(ack_path, .{
        .revision = req_v3_id,
        .configRevision = rev3,
        .applied = false,
        .@"error" = "OutputDspUpdateFailed",
        .appliedRevision = req_v2_id,
        .appliedConfigRevision = rev2,
    });
    const status_v3_fail = try controller.status();
    defer a.free(status_v3_fail);
    try std.testing.expectEqualStrings(rev2, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expect(controller.session.?.pendingConfigurationRevision == null);
    try std.testing.expectEqualStrings("OutputDspUpdateFailed", controller.session.?.dspReloadError.?);
    try std.testing.expectApproxEqAbs(@as(f64, 0.5), controller.session.?.playback.?.master, 1e-9);

    // 5. Structural edit is rejected without modifying active state.
    var structural_req = try u.parse("{\"revision\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"asioDll\":\"C:\\\\fixture\\\\asio.dll\",\"driver\":\"asio:{11111111-1111-1111-1111-111111111111}\",\"master\":0.75}}");
    defer structural_req.deinit();
    try std.testing.expectError(error.RestartRequiredForStructuralChange, controller.command("reload-dsp", structural_req.value));
    try std.testing.expectEqualStrings(rev2, controller.session.?.activeConfigurationRevision.?);
}

test "reload-dsp accepts live WASAPI trim and delay updates and rejects structural WASAPI edits" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    const output = try u.join(&.{ home, "sessions", "wasapi-dsp-test" });
    defer a.free(output);
    const initial_rev = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const updated_rev = "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
    const initial_trim = [_]f64{ 1.0, 1.0 };
    const initial_delay = [_]u32{ 0, 0 };
    const initial_playback = Playback{
        .bridgeDll = "C:\\fixture\\bridge.dll",
        .outputBackend = "wasapi",
        .outputLayout = "7.1.4",
        .sampleRate = 48000,
        .wasapi = .{
            .dllPath = "C:\\fixture\\NSP.WasapiOutput.dll",
            .endpointId = "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}",
            .mode = "shared",
            .periodFrames = 480,
        },
        .lsac = .{
            .enabled = true,
            .filterFile = "C:\\fixture\\filters.nbf",
            .trim = &initial_trim,
            .delayFrames = &initial_delay,
        },
    };
    var controller = Controller{
        .root = home,
        .home = home,
        .python = "unused",
        .port = 0,
        .telemetryPort = 0,
        .state = "running",
        .session = .{
            .id = "wasapi-dsp-test",
            .outputDirectory = output,
            .config = .{},
            .ownerPid = 123,
            .endpoint = "fixture",
            .orchestratorPid = 456,
            .playback = initial_playback,
            .activeConfigurationRevision = initial_rev,
        },
    };
    defer if (controller.playback_owner) |*parsed| parsed.deinit();
    defer if (controller.pending_playback_owner) |*parsed| parsed.deinit();

    var live_req = try u.parse("{\"revision\":\"abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"outputBackend\":\"wasapi\",\"outputLayout\":\"7.1.4\",\"sampleRate\":48000,\"wasapi\":{\"dllPath\":\"C:\\\\fixture\\\\NSP.WasapiOutput.dll\",\"endpointId\":\"{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}\",\"mode\":\"shared\",\"periodFrames\":480},\"lsac\":{\"enabled\":true,\"filterFile\":\"C:\\\\fixture\\\\filters.nbf\",\"trim\":[0.95,1.0],\"delayFrames\":[4,2]}}}");
    defer live_req.deinit();
    const response = try controller.command("reload-dsp", live_req.value);
    defer a.free(response);

    const req_path = try u.join(&.{ output, "observed", "dsp-reload-request.json" });
    defer a.free(req_path);
    const req_id = controller.session.?.pendingDspRequestRevision.?;
    {
        var saved_req = try u.load(req_path);
        defer saved_req.deinit();
        const proc = u.field(saved_req.value, "processing");
        try std.testing.expectEqual(@as(u64, 2), try u.number(u.field(proc, "channels")));
        const trim = u.field(proc, "trim").array.items;
        try std.testing.expectEqual(@as(usize, 2), trim.len);
        try std.testing.expectApproxEqAbs(@as(f64, 0.95), trim[0].float, 1e-9);
        try std.testing.expectApproxEqAbs(@as(f64, 1.0), trim[1].float, 1e-9);
        const delay = u.field(proc, "delayFrames").array.items;
        try std.testing.expectEqual(@as(usize, 2), delay.len);
        try std.testing.expectEqual(@as(i64, 4), delay[0].integer);
        try std.testing.expectEqual(@as(i64, 2), delay[1].integer);
    }

    const ack_path = try u.join(&.{ output, "observed", "dsp-reload-status.json" });
    defer a.free(ack_path);
    try u.writeJson(ack_path, .{
        .revision = req_id,
        .configRevision = updated_rev,
        .applied = true,
        .@"error" = @as(?[]const u8, null),
        .appliedRevision = req_id,
        .appliedConfigRevision = updated_rev,
    });
    const status_after = try controller.status();
    defer a.free(status_after);
    try std.testing.expectEqualStrings(updated_rev, controller.session.?.activeConfigurationRevision.?);
    try std.testing.expect(controller.session.?.pendingConfigurationRevision == null);

    // Structural WASAPI edits must still be rejected.
    var structural_endpoint = try u.parse("{\"revision\":\"1111111111111111111111111111111111111111111111111111111111111111\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"outputBackend\":\"wasapi\",\"outputLayout\":\"7.1.4\",\"sampleRate\":48000,\"wasapi\":{\"dllPath\":\"C:\\\\fixture\\\\NSP.WasapiOutput.dll\",\"endpointId\":\"{0.0.0.00000000}.{11111111-1111-1111-1111-111111111111}\",\"mode\":\"shared\",\"periodFrames\":480},\"lsac\":{\"enabled\":true,\"filterFile\":\"C:\\\\fixture\\\\filters.nbf\",\"trim\":[0.95,1.0],\"delayFrames\":[4,2]}}}");
    defer structural_endpoint.deinit();
    try std.testing.expectError(error.RestartRequiredForStructuralChange, controller.command("reload-dsp", structural_endpoint.value));

    var structural_mode = try u.parse("{\"revision\":\"2222222222222222222222222222222222222222222222222222222222222222\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"outputBackend\":\"wasapi\",\"outputLayout\":\"7.1.4\",\"sampleRate\":48000,\"wasapi\":{\"dllPath\":\"C:\\\\fixture\\\\NSP.WasapiOutput.dll\",\"endpointId\":\"{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}\",\"mode\":\"exclusive\",\"periodFrames\":480},\"lsac\":{\"enabled\":true,\"filterFile\":\"C:\\\\fixture\\\\filters.nbf\",\"trim\":[0.95,1.0],\"delayFrames\":[4,2]}}}");
    defer structural_mode.deinit();
    try std.testing.expectError(error.RestartRequiredForStructuralChange, controller.command("reload-dsp", structural_mode.value));

    var structural_filter = try u.parse("{\"revision\":\"3333333333333333333333333333333333333333333333333333333333333333\",\"playback\":{\"bridgeDll\":\"C:\\\\fixture\\\\bridge.dll\",\"outputBackend\":\"wasapi\",\"outputLayout\":\"7.1.4\",\"sampleRate\":48000,\"wasapi\":{\"dllPath\":\"C:\\\\fixture\\\\NSP.WasapiOutput.dll\",\"endpointId\":\"{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}\",\"mode\":\"shared\",\"periodFrames\":480},\"lsac\":{\"enabled\":true,\"filterFile\":\"C:\\\\fixture\\\\other.nbf\",\"trim\":[0.95,1.0],\"delayFrames\":[4,2]}}}");
    defer structural_filter.deinit();
    try std.testing.expectError(error.RestartRequiredForStructuralChange, controller.command("reload-dsp", structural_filter.value));
}

test "test-signal-stop awaits matching host revision across delayed ack, host apply failure, retry, and session absence" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    const output = try u.join(&.{ home, "sessions", "ts-stop-test" });
    defer a.free(output);
    const initial_playback = Playback{ .bridgeDll = "C:\\fixture\\bridge.dll", .asioDll = "C:\\fixture\\asio.dll", .driver = "asio:{00000000-0000-0000-0000-000000000000}", .master = 1.0 };
    var controller = Controller{ .root = home, .home = home, .python = "unused", .port = 0, .telemetryPort = 0, .state = "running", .session = .{ .id = "ts-stop-test", .outputDirectory = output, .config = .{}, .ownerPid = 123, .endpoint = "fixture", .orchestratorPid = 456, .playback = initial_playback } };

    const req_path = try u.join(&.{ output, "observed", "test-signal-request.json" });
    defer a.free(req_path);
    const status_path = try u.join(&.{ output, "observed", "test-signal-status.json" });
    defer a.free(status_path);

    var start_req = try u.parse("{\"waveform\":\"pink\",\"channel\":0,\"frequencyHz\":1000,\"levelDbfs\":-20}");
    defer start_req.deinit();
    var empty_obj = try u.parse("{}");
    defer empty_obj.deinit();

    // 1. Start test signal and confirm host start status.
    const start_reply = try controller.command("test-signal-start", start_req.value);
    defer a.free(start_reply);
    const rev_start_1 = controller.test_signal_revision;
    try std.testing.expect(rev_start_1 > 0);
    try u.writeJson(status_path, .{
        .revision = rev_start_1,
        .active = true,
        .waveform = "pink",
        .channel = @as(u32, 0),
        .frequencyHz = @as(f64, 1000.0),
        .levelDbfs = @as(f64, -20.0),
        .remainingMs = @as(u64, 58000),
        .@"error" = @as(?[]const u8, null),
    });

    // 2. Successful stop request write followed by delayed host acknowledgement:
    //    controller must NOT report inactive while host status still has stale rev_start_1.
    const stop_reply_1 = try controller.command("test-signal-stop", empty_obj.value);
    defer a.free(stop_reply_1);
    const rev_stop_1 = controller.test_signal_revision;
    try std.testing.expect(rev_stop_1 > rev_start_1);
    {
        var req_file = try u.load(req_path);
        defer req_file.deinit();
        try std.testing.expectEqual(rev_stop_1, try u.number(u.field(req_file.value, "revision")));
        try std.testing.expect(!u.yes(u.field(req_file.value, "active")));
    }
    {
        var parsed = try u.parse(stop_reply_1);
        defer parsed.deinit();
        try std.testing.expect(u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(u.yes(u.field(parsed.value, "stopPending")));
        try std.testing.expect(u.field(parsed.value, "error") == .null);
    }
    const status_before_ack = try controller.command("test-signal-status", empty_obj.value);
    defer a.free(status_before_ack);
    {
        var parsed = try u.parse(status_before_ack);
        defer parsed.deinit();
        try std.testing.expect(u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(u.yes(u.field(parsed.value, "stopPending")));
    }
    // Host eventually acknowledges rev_stop_1 as inactive -> confirmed silent.
    try u.writeJson(status_path, .{
        .revision = rev_stop_1,
        .active = false,
        .waveform = "pink",
        .channel = @as(u32, 0),
        .frequencyHz = @as(f64, 1000.0),
        .levelDbfs = @as(f64, -20.0),
        .remainingMs = @as(u64, 0),
        .@"error" = @as(?[]const u8, null),
    });
    const status_after_ack = try controller.command("test-signal-status", empty_obj.value);
    defer a.free(status_after_ack);
    {
        var parsed = try u.parse(status_after_ack);
        defer parsed.deinit();
        try std.testing.expect(!u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(!u.yes(u.field(parsed.value, "stopPending")));
        try std.testing.expect(u.field(parsed.value, "error") == .null);
    }

    // 3. Successful stop request write followed by host apply failure (active=true + error):
    //    status must NOT be masked as inactive, and retry Stop must be able to confirm silence.
    const start_reply_2 = try controller.command("test-signal-start", start_req.value);
    defer a.free(start_reply_2);
    const stop_reply_2 = try controller.command("test-signal-stop", empty_obj.value);
    defer a.free(stop_reply_2);
    const rev_stop_2 = controller.test_signal_revision;
    try u.writeJson(status_path, .{
        .revision = rev_stop_2,
        .active = true,
        .waveform = "pink",
        .channel = @as(u32, 0),
        .frequencyHz = @as(f64, 1000.0),
        .levelDbfs = @as(f64, -20.0),
        .remainingMs = @as(u64, 55000),
        .@"error" = "TestSignalUpdateFailed",
    });
    const status_after_fail = try controller.command("test-signal-status", empty_obj.value);
    defer a.free(status_after_fail);
    {
        var parsed = try u.parse(status_after_fail);
        defer parsed.deinit();
        try std.testing.expect(u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(!u.yes(u.field(parsed.value, "stopPending")));
        try std.testing.expect((try u.number(u.field(parsed.value, "remainingSeconds"))) > 0);
        try std.testing.expectEqualStrings("TestSignalUpdateFailed", try u.string(u.field(parsed.value, "error")));
    }
    // Retry Stop writes a higher revision and confirms silence once host applies it.
    const stop_reply_3 = try controller.command("test-signal-stop", empty_obj.value);
    defer a.free(stop_reply_3);
    const rev_stop_3 = controller.test_signal_revision;
    try std.testing.expect(rev_stop_3 > rev_stop_2);
    try u.writeJson(status_path, .{
        .revision = rev_stop_3,
        .active = false,
        .waveform = "pink",
        .channel = @as(u32, 0),
        .frequencyHz = @as(f64, 1000.0),
        .levelDbfs = @as(f64, -20.0),
        .remainingMs = @as(u64, 0),
        .@"error" = @as(?[]const u8, null),
    });
    const status_after_retry = try controller.command("test-signal-status", empty_obj.value);
    defer a.free(status_after_retry);
    {
        var parsed = try u.parse(status_after_retry);
        defer parsed.deinit();
        try std.testing.expect(!u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(!u.yes(u.field(parsed.value, "stopPending")));
        try std.testing.expect(u.field(parsed.value, "error") == .null);
    }

    // 4. Confirmed session absence clears pending stop immediately.
    const start_reply_3 = try controller.command("test-signal-start", start_req.value);
    defer a.free(start_reply_3);
    const stop_reply_4 = try controller.command("test-signal-stop", empty_obj.value);
    defer a.free(stop_reply_4);
    try std.testing.expect(controller.test_signal_pending_stop_revision != null);
    controller.state = "stopped";
    const status_after_session_stop = try controller.command("test-signal-status", empty_obj.value);
    defer a.free(status_after_session_stop);
    {
        var parsed = try u.parse(status_after_session_stop);
        defer parsed.deinit();
        try std.testing.expect(!u.yes(u.field(parsed.value, "active")));
        try std.testing.expect(!u.yes(u.field(parsed.value, "running")));
        try std.testing.expect(!u.yes(u.field(parsed.value, "stopPending")));
    }
}

const Playback = @import("desktop_playback.zig").Config;

pub fn sha256Hex(bytes: []const u8) [64]u8 {
    var digest: [32]u8 = undefined;
    std.crypto.hash.sha2.Sha256.hash(bytes, &digest, .{});
    return std.fmt.bytesToHex(digest, .lower);
}

fn validRevisionHex(rev: []const u8) bool {
    if (rev.len != 64) return false;
    for (rev) |ch| {
        if (!std.ascii.isHex(ch)) return false;
    }
    return true;
}

fn stripLiveDsp(cfg: Playback) Playback {
    var copy = cfg;
    copy.master = 1;
    if (copy.outputProcessing) |op| {
        copy.outputProcessing = if (op.loudness != null) .{ .loudness = op.loudness } else null;
    }
    if (copy.lsac) |*lsac| {
        lsac.gain = null;
        lsac.limiter = null;
        lsac.trim = null;
        lsac.delayFrames = null;
    }
    return copy;
}

pub fn onlyLiveDspChanged(a_cfg: Playback, b_cfg: Playback) !bool {
    const norm_a = try u.json(stripLiveDsp(a_cfg));
    defer a.free(norm_a);
    const norm_b = try u.json(stripLiveDsp(b_cfg));
    defer a.free(norm_b);
    return std.mem.eql(u8, norm_a, norm_b);
}

const Session = struct { playback: ?Playback = null, activeConfigurationRevision: ?[]const u8 = null, pendingConfigurationRevision: ?[]const u8 = null, pendingDspRequestRevision: ?u64 = null, dspReloadError: ?[]const u8 = null, id: []const u8, outputDirectory: []const u8, config: Config, ownerPid: u32, endpoint: []const u8, orchestratorPid: u32 = 0, state: []const u8 = "starting", @"error": ?[]const u8 = null };
pub const Controller = struct {
    root: []const u8,
    home: []const u8,
    python: []const u8,
    port: u16,
    telemetryPort: u16,
    config: Config = .{},
    playback_owner: ?std.json.Parsed(Playback) = null,
    pending_playback_owner: ?std.json.Parsed(Playback) = null,
    session: ?Session = null,
    process: ?u.Process = null,
    ready_event: c.HANDLE = null,
    state: []const u8 = "idle",
    err: ?[]const u8 = null,
    deadline: u64 = 0,
    exitRequested: bool = false,
    audioPid: *const fn () anyerror!u32 = u.audioPid,
    test_signal_revision: u64 = 0,
    test_signal_pending_stop_revision: ?u64 = null,
    test_signal_active: bool = false,
    test_signal_waveform: []const u8 = "pink",
    test_signal_channel: u32 = 0,
    test_signal_frequency_hz: f64 = 1000.0,
    test_signal_level_dbfs: f64 = -20.0,
    test_signal_expires_at_ms: u64 = 0,
    test_signal_error: ?[]const u8 = null,
    fn statePath(self: *Controller, name: []const u8) ![]u8 {
        return u.join(&.{ self.home, name });
    }
    fn save(self: *Controller) !void {
        if (self.session) |*session| {
            session.state = self.state;
            session.@"error" = self.err;
            const path = try self.statePath("session.json");
            defer a.free(path);
            try u.writeJson(path, session.*);
        }
    }
    pub fn init(root: []const u8, home: []const u8, python: []const u8, port: u16, telemetryPort: u16) !Controller {
        var self = Controller{ .root = root, .home = home, .python = python, .port = port, .telemetryPort = telemetryPort };
        const config = try self.statePath("config.json");
        defer a.free(config);
        if (u.exists(config)) {
            var parsed = try u.load(config);
            defer parsed.deinit();
            if ((try u.number(u.field(parsed.value, "version"))) != 1 or u.field(parsed.value, "fullTiming") != .bool) return error.InvalidConfig;
            const format = try u.string(u.field(parsed.value, "spatialFormat"));
            if (!validFormat(format)) return error.InvalidConfig;
            self.config.spatialFormat = try a.dupe(u8, format);
            self.config.fullTiming = u.yes(u.field(parsed.value, "fullTiming"));
        }
        const sessionPath = try self.statePath("session.json");
        defer a.free(sessionPath);
        if (u.exists(sessionPath)) {
            var parsed = try u.load(sessionPath);
            defer parsed.deinit();
            const v = parsed.value;
            const prior = try u.string(u.field(v, "state"));
            self.session = .{
                .id = try a.dupe(u8, try u.string(u.field(v, "id"))),
                .outputDirectory = try a.dupe(u8, try u.string(u.field(v, "outputDirectory"))),
                .config = self.config,
                .ownerPid = @intCast(u.number(u.field(v, "ownerPid")) catch 0),
                .endpoint = try a.dupe(u8, u.string(u.field(v, "endpoint")) catch ""),
                .activeConfigurationRevision = if (u.string(u.field(v, "activeConfigurationRevision"))) |rev| try a.dupe(u8, rev) else |_| null,
                .pendingConfigurationRevision = if (u.string(u.field(v, "pendingConfigurationRevision"))) |rev| try a.dupe(u8, rev) else |_| null,
                .pendingDspRequestRevision = if (u.number(u.field(v, "pendingDspRequestRevision"))) |req_rev| req_rev else |_| null,
                .dspReloadError = if (u.string(u.field(v, "dspReloadError"))) |err_msg| try a.dupe(u8, err_msg) else |_| null,
            };
            self.session.?.orchestratorPid = std.math.cast(u32, u.number(u.field(v, "orchestratorPid")) catch 0) orelse 0;
            if (!std.mem.eql(u8, prior, "stopped") and !std.mem.eql(u8, prior, "idle")) {
                self.state = "recovery-required";
                self.err = "Previous session requires confirmed stop and endpoint restore";
            }
        }
        try u.writeJson(config, self.config);
        return self;
    }
    fn reportClean(self: *Controller, recovery: bool) bool {
        const session = self.session orelse return false;
        if (recovery) {
            const bytes = u.json(session) catch return false;
            defer a.free(bytes);
            var parsed = u.parse(bytes) catch return false;
            defer parsed.deinit();
            if (@import("orphan_recovery.zig").proveWithAudio(self.root, self.home, parsed.value, self.audioPid) catch false) return true;
        }
        if (session.orchestratorPid != 0 and (u.processIdentity(session.orchestratorPid) catch return false) != null) return false;
        const path = u.join(&.{ session.outputDirectory, "endpoint.json" }) catch return false;
        defer a.free(path);
        var parsed = u.load(path) catch return false;
        defer parsed.deinit();
        const v = parsed.value;
        if (!u.yes(u.field(v, "restored"))) {
            if (!recovery) return false;
            const bytes = u.json(session) catch return false;
            defer a.free(bytes);
            var data = u.parse(bytes) catch return false;
            defer data.deinit();
            return @import("endpoint_retirement.zig").proven(session.outputDirectory, data.value);
        }
        if (!u.yes(u.field(v, "hookCompleted"))) return false;
        if ((u.number(u.field(v, "hookExitCode")) catch 255) == 0) return recovery or u.field(v, "error") == .null;
        if (!recovery) return false;
        const markerPath = u.join(&.{ session.outputDirectory, "observed/hook-session.json" }) catch return false;
        defer a.free(markerPath);
        if (!u.exists(markerPath)) {
            const value = u.json(session) catch return false;
            defer a.free(value);
            var object = u.parse(value) catch return false;
            defer object.deinit();
            return @import("stop_proof.zig").unmarked(self.root, self.home, object.value, session.outputDirectory) catch false;
        }
        var marker = u.load(markerPath) catch return false;
        defer marker.deinit();
        const pid = std.math.cast(u32, u.number(u.field(marker.value, "pid")) catch return false) orelse return false;
        const created = u.number(u.field(marker.value, "created")) catch return false;
        if ((u.inspectProcessIdentity(pid) catch return false) != created) return true;
        u.debugPrivilege() catch return false;
        if ((u.number(u.field(marker.value, "hookGeneration")) catch 0) != 2) return false;
        var hook = n.Hook.init(self.root, self.home, pid, 0, created, false) catch return false;
        defer {
            u.remove(hook.path);
            a.free(hook.path);
        }
        var actual = hook.call("status") catch return false;
        defer actual.deinit();
        if ((u.number(u.field(actual.value, "state")) catch 0) == 2 and u.yes(u.field(actual.value, "hookBytesRestored"))) return true;
        if ((u.number(u.field(actual.value, "state")) catch 0) == 0) {
            var baseline = hook.call("baseline") catch return false;
            defer baseline.deinit();
            return u.yes(u.field(baseline.value, "baselineVerified"));
        }
        return false;
    }
    fn syncDspReloadStatus(self: *Controller) !void {
        if (!std.mem.eql(u8, self.state, "running")) return;
        const session = if (self.session) |*s| s else return;
        const pending_req = session.pendingDspRequestRevision orelse return;
        const ack_path = try u.join(&.{ session.outputDirectory, "observed", "dsp-reload-status.json" });
        defer a.free(ack_path);
        if (!u.exists(ack_path)) return;
        var ack = u.load(ack_path) catch return;
        defer ack.deinit();
        const ack_rev = u.number(u.field(ack.value, "revision")) catch return;
        if (ack_rev != pending_req) return;
        const ack_applied = u.yes(u.field(ack.value, "applied"));
        const ack_err: ?[]const u8 = u.string(u.field(ack.value, "error")) catch null;
        const ack_cfg_rev: ?[]const u8 = u.string(u.field(ack.value, "configRevision")) catch null;
        const pending_cfg = session.pendingConfigurationRevision;
        if (ack_applied and ack_err == null and pending_cfg != null and ack_cfg_rev != null and std.mem.eql(u8, ack_cfg_rev.?, pending_cfg.?)) {
            session.activeConfigurationRevision = pending_cfg;
            if (self.pending_playback_owner) |pending_owner| {
                if (self.playback_owner) |*prior| prior.deinit();
                self.playback_owner = pending_owner;
                self.pending_playback_owner = null;
                session.playback = self.playback_owner.?.value;
            }
            session.pendingConfigurationRevision = null;
            session.pendingDspRequestRevision = null;
            session.dspReloadError = null;
            try self.save();
            return;
        }
        if (self.pending_playback_owner) |*pending_owner| {
            pending_owner.deinit();
            self.pending_playback_owner = null;
        }
        session.pendingConfigurationRevision = null;
        session.pendingDspRequestRevision = null;
        session.dspReloadError = if (ack_err) |msg| try a.dupe(u8, msg) else if (ack_applied) "DspReloadRevisionMismatch" else "DspReloadFailed";
        try self.save();
    }
    pub fn tick(self: *Controller) !void {
        if (self.process) |*process| {
            if (try u.done(process)) |code| {
                const clean = code == 0 and self.reportClean(false);
                process.close();
                self.process = null;
                if (self.ready_event) |event| _ = c.CloseHandle(event);
                self.ready_event = null;
                self.state = if (clean) "stopped" else "faulted";
                self.err = if (clean) null else "Session ended without confirmed clean stop and restore";
                try self.save();
            } else if (std.mem.eql(u8, self.state, "starting")) {
                const event = self.ready_event orelse return error.ReadyEventMissing;
                const wait = c.WaitForSingleObject(event, 0);
                if (wait == c.WAIT_FAILED) return error.ReadyEventWait;
                if (wait == c.WAIT_OBJECT_0) {
                    self.state = "running";
                    try self.save();
                }
            } else if (std.mem.eql(u8, self.state, "stopping") and c.GetTickCount64() > self.deadline) {
                self.state = "faulted";
                self.err = "Stop timed out; resources retained";
                try self.save();
            }
        }
        try self.syncDspReloadStatus();
        self.syncTestSignalStatus();
    }
    fn syncTestSignalStatus(self: *Controller) void {
        const now = c.GetTickCount64();
        if (!std.mem.eql(u8, self.state, "running")) {
            self.test_signal_active = false;
            self.test_signal_pending_stop_revision = null;
            self.test_signal_expires_at_ms = 0;
            self.test_signal_error = null;
            return;
        }
        const session = self.session orelse return;
        const status_path = u.join(&.{ session.outputDirectory, "observed", "test-signal-status.json" }) catch return;
        defer a.free(status_path);
        var synced_from_host = false;
        if (u.exists(status_path)) {
            if (u.load(status_path)) |parsed_val| {
                var parsed = parsed_val;
                defer parsed.deinit();
                if (u.number(u.field(parsed.value, "revision"))) |rev| {
                    if (rev >= self.test_signal_revision) {
                        synced_from_host = true;
                        const host_active = u.yes(u.field(parsed.value, "active"));
                        self.test_signal_active = host_active;
                        if (host_active) {
                            if (u.number(u.field(parsed.value, "remainingMs"))) |host_rem_ms| {
                                self.test_signal_expires_at_ms = if (host_rem_ms > 0) now + host_rem_ms else now;
                            } else |_| {}
                            if (u.string(u.field(parsed.value, "waveform"))) |wf| {
                                if (std.mem.eql(u8, wf, "pink")) {
                                    self.test_signal_waveform = "pink";
                                } else if (std.mem.eql(u8, wf, "white")) {
                                    self.test_signal_waveform = "white";
                                } else if (std.mem.eql(u8, wf, "sine")) {
                                    self.test_signal_waveform = "sine";
                                }
                            } else |_| {}
                            if (u.number(u.field(parsed.value, "channel"))) |ch| {
                                if (std.math.cast(u32, ch)) |ch32| self.test_signal_channel = ch32;
                            } else |_| {}
                        } else {
                            self.test_signal_expires_at_ms = 0;
                        }
                        if (u.string(u.field(parsed.value, "error"))) |err_msg| {
                            self.test_signal_error = if (std.mem.eql(u8, err_msg, "NoDspPipelineAvailable"))
                                "NoDspPipelineAvailable"
                            else
                                "TestSignalUpdateFailed";
                        } else |_| {
                            self.test_signal_error = null;
                        }
                        if (self.test_signal_pending_stop_revision) |pending_rev| {
                            if (rev >= pending_rev) {
                                self.test_signal_pending_stop_revision = null;
                            }
                        }
                    }
                } else |_| {}
            } else |_| {}
        }
        if (!synced_from_host and self.test_signal_pending_stop_revision == null and self.test_signal_active and self.test_signal_expires_at_ms > 0 and now >= self.test_signal_expires_at_ms) {
            self.test_signal_active = false;
            self.test_signal_expires_at_ms = 0;
        }
    }
    fn testSignalStatusJson(self: *Controller) ![]u8 {
        const op = @import("output_processing.zig");
        const running = std.mem.eql(u8, self.state, "running");
        const channel_count: u32 = if (self.session) |session|
            if (session.playback) |profile| profile.processingConfig().channels else 0
        else
            0;
        const now = c.GetTickCount64();
        const remaining_ms: u64 = if (running and self.test_signal_active and self.test_signal_expires_at_ms > now)
            self.test_signal_expires_at_ms - now
        else
            0;
        const remaining_seconds: u64 = if (remaining_ms == 0) 0 else (remaining_ms + 999) / 1000;
        const stop_pending = running and self.test_signal_pending_stop_revision != null;
        const active = running and self.test_signal_active and (remaining_ms > 0 or stop_pending or self.test_signal_error != null);
        return u.json(.{
            .active = active,
            .running = running,
            .stopPending = stop_pending,
            .channelCount = channel_count,
            .waveform = self.test_signal_waveform,
            .channel = self.test_signal_channel,
            .frequencyHz = self.test_signal_frequency_hz,
            .levelDbfs = self.test_signal_level_dbfs,
            .remainingSeconds = remaining_seconds,
            .leaseSeconds = op.test_signal_default_lease_seconds,
            .@"error" = self.test_signal_error,
        });
    }
    fn jsonFloat(v: u.Value) !f64 {
        return switch (v) {
            .float => v.float,
            .integer => @floatFromInt(v.integer),
            else => error.ExpectedNumber,
        };
    }
    pub fn status(self: *Controller) ![]u8 {
        try self.tick();
        return u.json(.{ .backend = "ready", .scheduler = "zig", .root = self.root, .capabilities = .{ .desktopPlayback = true, .guardedStop = true, .hotOutputRouting = true, .liveDspReload = true }, .pid = c.GetCurrentProcessId(), .sessionState = self.state, .dataState = if (std.mem.eql(u8, self.state, "running")) (if (telemetryLive(self.telemetryPort)) "live" else "waiting-or-stale") else "disconnected", .@"error" = self.err, .session = self.session, .config = self.config });
    }
    pub fn command(self: *Controller, action: []const u8, value: u.Value) ![]u8 {
        try self.tick();
        if (std.mem.eql(u8, action, "status")) return self.status();
        if (std.mem.eql(u8, action, "test-signal-status")) return self.testSignalStatusJson();
        if (value != .object) return error.ObjectRequired;
        if (std.mem.eql(u8, action, "start-session")) {
            const owner = std.math.cast(u32, try u.number(u.field(value, "ownerPid"))) orelse return error.InvalidOwnerPid;
            if (owner == 0) return error.OwnerRequired;
            var fields = value.object.iterator();
            while (fields.next()) |entry| {
                if (!std.mem.eql(u8, entry.key_ptr.*, "ownerPid") and !std.mem.eql(u8, entry.key_ptr.*, "endpoint") and !std.mem.eql(u8, entry.key_ptr.*, "spatialFormat") and !std.mem.eql(u8, entry.key_ptr.*, "playback") and !std.mem.eql(u8, entry.key_ptr.*, "playbackRevision")) return error.UnsupportedSessionField;
            }
            var playback: ?Playback = null;
            var playback_owner: ?std.json.Parsed(Playback) = null;
            defer if (playback_owner) |*parsed| parsed.deinit();
            if (u.field(value, "playback") != .null) {
                playback_owner = try std.json.parseFromValue(Playback, a, u.field(value, "playback"), .{ .allocate = .alloc_always });
                playback = playback_owner.?.value;
            }
            var active_revision: ?[]const u8 = null;
            if (u.field(value, "playbackRevision") != .null) {
                const supplied = try u.string(u.field(value, "playbackRevision"));
                if (!validRevisionHex(supplied)) return error.InvalidConfigurationRevision;
                active_revision = try a.dupe(u8, supplied);
            } else if (playback) |profile| {
                const encoded = try u.json(profile);
                defer a.free(encoded);
                const digest = sha256Hex(encoded);
                active_revision = try a.dupe(u8, &digest);
            }
            errdefer if (active_revision) |rev| a.free(rev);
            const endpoint = try u.string(u.field(value, "endpoint"));
            if (endpoint.len == 0) return error.EndpointRequired;
            if (playback) |*profile| {
                try profile.resolvePcmInput(playback_owner.?.arena.allocator(), endpoint);
            }
            const frontend = if (u.field(value, "spatialFormat") == .null) "WindowsSonic" else try u.string(u.field(value, "spatialFormat"));
            if (!validFormat(frontend)) return error.InvalidConfig;
            if (playback) |profile| try profile.validateSpatialFormat(frontend);
            if (std.mem.eql(u8, self.state, "running") or std.mem.eql(u8, self.state, "starting")) {
                if (self.session.?.ownerPid != owner or !std.mem.eql(u8, self.session.?.endpoint, endpoint) or !std.mem.eql(u8, self.session.?.config.spatialFormat, frontend)) return error.OwnerConflict;
                const prior = try u.json(self.session.?.playback);
                defer a.free(prior);
                const requested = try u.json(playback);
                defer a.free(requested);
                if (!std.mem.eql(u8, prior, requested)) return error.ActivePlaybackConfiguration;
                return self.status();
            }
            if (self.process != null or (!std.mem.eql(u8, self.state, "idle") and !std.mem.eql(u8, self.state, "stopped"))) return error.RecoveryRequired;
            var nonce: [16]u8 = undefined;
            std.crypto.random.bytes(&nonce);
            const ident = try u.fmt("{s}", .{std.fmt.fmtSliceHexLower(&nonce)});
            const output = try u.join(&.{ self.home, "sessions", ident });
            self.state = "starting";
            self.err = null;
            self.session = .{ .playback = playback, .activeConfigurationRevision = active_revision, .id = ident, .outputDirectory = output, .config = self.config, .ownerPid = owner, .endpoint = try a.dupe(u8, endpoint) };
            active_revision = null;
            if (self.playback_owner) |*prior| prior.deinit();
            self.playback_owner = playback_owner;
            playback_owner = null;
            if (self.pending_playback_owner) |*prior_pending| {
                prior_pending.deinit();
                self.pending_playback_owner = null;
            }
            self.session.?.config.spatialFormat = try a.dupe(u8, frontend);
            try self.save(); // Durable intent precedes endpoint and Hook effects.
            errdefer {
                self.state = "faulted";
                self.err = "Launch failed; inspect session logs";
                self.save() catch {};
            }
            const ready_name = try u.fmt("Local\\NSP.Ready.{s}", .{ident});
            defer a.free(ready_name);
            const ready_wide = try u.wide(ready_name);
            defer a.free(ready_wide);
            c.SetLastError(0);
            var ready_event: c.HANDLE = c.CreateEventW(null, c.TRUE, c.FALSE, ready_wide.ptr) orelse return error.ReadyEventCreate;
            defer if (ready_event) |event| {
                _ = c.CloseHandle(event);
            };
            if (c.GetLastError() == c.ERROR_ALREADY_EXISTS) return error.ReadyEventAlreadyExists;
            const script = try u.join(&.{ self.root, "modules/zig-scheduler/Run-GameTelemetry.ps1" });
            defer a.free(script);
            const exe = try std.fs.selfExePathAlloc(a);
            defer a.free(exe);
            const ownerText = try u.fmt("{d}", .{owner});
            defer a.free(ownerText);
            const tport = try u.fmt("{d}", .{self.telemetryPort});
            defer a.free(tport);
            const origin = try u.fmt("http://127.0.0.1:{d}", .{self.port});
            defer a.free(origin);
            const log = try u.fmt("{s}.log", .{output});
            defer a.free(log);
            var launchArgs = std.ArrayList([]const u8).init(a);
            defer launchArgs.deinit();
            try launchArgs.appendSlice(&.{ "powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script, "-OutputDirectory", output, "-SpatialFormat", frontend, "-Managed", "-OwnerPid", ownerText, "-Endpoint", endpoint, "-SchedulerExecutable", exe, "-TelemetryPython", self.python, "-TelemetryPort", tport, "-FrontendOrigin", origin, "-ReadyEvent", ready_name });
            if (playback) |settings| {
                // The existing orchestrator requires a new output directory.
                // Keep launch settings beside it until the orchestrator creates it.
                const path = try u.fmt("{s}.playback.json", .{output});
                try u.writeJson(path, settings);
                try launchArgs.appendSlice(&.{ "-PlaybackConfig", path });
            }
            if (self.config.fullTiming) try launchArgs.append("-FullTiming");
            self.process = try u.spawnLog(launchArgs.items, log);
            self.ready_event = ready_event;
            ready_event = null;
            self.session.?.orchestratorPid = self.process.?.pid;
            try self.save();
        } else if (std.mem.eql(u8, action, "select-output")) {
            const session = self.session orelse return error.NoOwnedSession;
            if (!std.mem.eql(u8, self.state, "running")) return error.SessionNotRunning;
            if (try u.number(u.field(value, "ownerPid")) != session.ownerPid or
                !std.mem.eql(u8, try u.string(u.field(value, "sessionId")), session.id)) return error.OwnerConflict;
            const profile = session.playback orelse return error.OutputRouteUnavailable;
            if (!std.mem.eql(u8, profile.outputBackend, "aoip") or std.mem.eql(u8, profile.sourcePolicy, "unified")) return error.OutputRouteUnavailable;
            const policy = try u.string(u.field(value, "sourcePolicy"));
            if (!std.mem.eql(u8, policy, "active") and !std.mem.eql(u8, policy, "fixed")) return error.InvalidSourcePolicy;
            const v = u.field(value, "sourceStream");
            const source: ?u64 = if (v == .null) null else try u.number(v);
            if (source) |i| {
                if (i > 3) return error.InvalidOutputSource;
            }
            const path = try u.join(&.{ session.outputDirectory, "observed", "output-route-request.json" });
            defer a.free(path);
            var revision = c.GetTickCount64();
            if (u.exists(path)) {
                var previous = try u.load(path);
                defer previous.deinit();
                revision = @max(revision, (try u.number(u.field(previous.value, "revision"))) + 1);
            }
            try u.writeJson(path, .{ .revision = revision, .sourcePolicy = policy, .sourceStream = source });
        } else if (std.mem.eql(u8, action, "reload-dsp")) {
            const session = self.session orelse return error.NoOwnedSession;
            if (!std.mem.eql(u8, self.state, "running")) return error.SessionNotRunning;
            if (u.field(value, "ownerPid") != .null or u.field(value, "sessionId") != .null) {
                if ((try u.number(u.field(value, "ownerPid"))) != session.ownerPid or
                    !std.mem.eql(u8, try u.string(u.field(value, "sessionId")), session.id)) return error.OwnerConflict;
            }
            const active_playback = session.playback orelse return error.DspReloadUnavailable;
            if (u.field(value, "playback") == .null) return error.PlaybackRequired;
            var next_owner: ?std.json.Parsed(Playback) = try std.json.parseFromValue(Playback, a, u.field(value, "playback"), .{ .allocate = .alloc_always });
            defer if (next_owner) |*parsed| parsed.deinit();
            try next_owner.?.value.validate();
            if (!try onlyLiveDspChanged(active_playback, next_owner.?.value)) return error.RestartRequiredForStructuralChange;
            const dsp = next_owner.?.value.processingConfig();
            try dsp.validate();
            const config_revision = if (u.field(value, "revision") != .null) blk: {
                const supplied = try u.string(u.field(value, "revision"));
                if (!validRevisionHex(supplied)) return error.InvalidConfigurationRevision;
                break :blk try a.dupe(u8, supplied);
            } else blk: {
                const encoded = try u.json(next_owner.?.value);
                defer a.free(encoded);
                const digest = sha256Hex(encoded);
                break :blk try a.dupe(u8, &digest);
            };
            errdefer a.free(config_revision);
            const path = try u.join(&.{ session.outputDirectory, "observed", "dsp-reload-request.json" });
            defer a.free(path);
            var revision = c.GetTickCount64();
            if (revision == 0) revision = 1;
            if (session.pendingDspRequestRevision) |prev| {
                revision = @max(revision, prev + 1);
            }
            if (u.exists(path)) {
                var previous = try u.load(path);
                defer previous.deinit();
                revision = @max(revision, (try u.number(u.field(previous.value, "revision"))) + 1);
            }
            var eq_channel_slices: [32][]const @import("output_processing.zig").EqBand = undefined;
            for (0..dsp.channels) |ch| {
                const ccount = @min(@as(usize, dsp.eq_channel_counts[ch]), @import("output_processing.zig").max_eq_bands);
                eq_channel_slices[ch] = dsp.eq_channel_bands[ch][0..ccount];
            }
            const gcount = @min(@as(usize, dsp.eq_global_count), @import("output_processing.zig").max_eq_bands);
            try u.writeJson(path, .{
                .revision = revision,
                .configRevision = config_revision,
                .processing = .{
                    .channels = dsp.channels,
                    .sampleRate = dsp.sample_rate,
                    .bypass = dsp.bypass,
                    .master = dsp.master,
                    .limiter = dsp.limiter,
                    .ceiling = dsp.ceiling,
                    .releaseMs = dsp.release_ms,
                    .lookaheadFrames = dsp.lookahead_frames,
                    .trim = dsp.trim[0..dsp.channels],
                    .delayFrames = dsp.delay_frames[0..dsp.channels],
                    .eq = .{
                        .enabled = dsp.eq_enabled,
                        .preampDb = dsp.eq_preamp_db,
                        .globalBands = dsp.eq_global_bands[0..gcount],
                        .channelBands = eq_channel_slices[0..dsp.channels],
                    },
                },
            });
            if (self.pending_playback_owner) |*prior_pending| prior_pending.deinit();
            self.pending_playback_owner = next_owner;
            next_owner = null;
            self.session.?.pendingConfigurationRevision = config_revision;
            self.session.?.pendingDspRequestRevision = revision;
            self.session.?.dspReloadError = null;
            try self.save();
        } else if (std.mem.eql(u8, action, "test-signal-start")) {
            const op = @import("output_processing.zig");
            const session = self.session orelse return error.SessionNotRunning;
            if (!std.mem.eql(u8, self.state, "running")) return error.SessionNotRunning;
            const active_playback = session.playback orelse return error.TestSignalUnavailable;
            const max_channels = active_playback.processingConfig().channels;
            const wf_val = u.field(value, "waveform");
            const wf_str = if (wf_val == .null) "pink" else try u.string(wf_val);
            const wf = op.TestSignalWaveform.fromName(wf_str) orelse return error.InvalidTestSignalWaveform;
            const channel = std.math.cast(u32, try u.number(u.field(value, "channel"))) orelse return error.InvalidTestSignalChannel;
            const freq_val = u.field(value, "frequencyHz");
            const freq = if (freq_val == .null) 1000.0 else try jsonFloat(freq_val);
            const level_val = u.field(value, "levelDbfs");
            const level = if (level_val == .null) op.test_signal_default_level_dbfs else try jsonFloat(level_val);
            const cfg = op.TestSignalConfig{
                .active = 1,
                .waveform = @intFromEnum(wf),
                .channel = channel,
                .frequency_hz = freq,
                .level_dbfs = level,
            };
            try cfg.validate(max_channels);
            const path = try u.join(&.{ session.outputDirectory, "observed", "test-signal-request.json" });
            defer a.free(path);
            var revision = c.GetTickCount64();
            if (revision == 0) revision = 1;
            if (self.test_signal_revision > 0) {
                revision = @max(revision, self.test_signal_revision + 1);
            }
            if (u.exists(path)) {
                var previous = u.load(path) catch null;
                defer if (previous) |*parsed| parsed.deinit();
                if (previous) |parsed| {
                    if (u.number(u.field(parsed.value, "revision"))) |prev_rev| {
                        revision = @max(revision, prev_rev + 1);
                    } else |_| {}
                }
            }
            try u.writeJson(path, .{
                .revision = revision,
                .active = true,
                .waveform = wf.toName(),
                .channel = channel,
                .frequencyHz = freq,
                .levelDbfs = level,
                .leaseSeconds = op.test_signal_default_lease_seconds,
            });
            self.test_signal_revision = revision;
            self.test_signal_pending_stop_revision = null;
            self.test_signal_active = true;
            self.test_signal_waveform = wf.toName();
            self.test_signal_channel = channel;
            self.test_signal_frequency_hz = freq;
            self.test_signal_level_dbfs = level;
            self.test_signal_expires_at_ms = c.GetTickCount64() + op.test_signal_default_lease_seconds * 1000;
            self.test_signal_error = null;
            return self.testSignalStatusJson();
        } else if (std.mem.eql(u8, action, "test-signal-stop")) {
            if (self.session) |session| {
                if (std.mem.eql(u8, self.state, "running")) {
                    const path = try u.join(&.{ session.outputDirectory, "observed", "test-signal-request.json" });
                    defer a.free(path);
                    var revision = c.GetTickCount64();
                    if (revision == 0) revision = 1;
                    if (self.test_signal_revision > 0) {
                        revision = @max(revision, self.test_signal_revision + 1);
                    }
                    if (u.exists(path)) {
                        var previous = u.load(path) catch null;
                        defer if (previous) |*parsed| parsed.deinit();
                        if (previous) |parsed| {
                            if (u.number(u.field(parsed.value, "revision"))) |prev_rev| {
                                revision = @max(revision, prev_rev + 1);
                            } else |_| {}
                        }
                    }
                    try u.writeJson(path, .{
                        .revision = revision,
                        .active = false,
                    });
                    self.test_signal_revision = revision;
                    self.test_signal_pending_stop_revision = revision;
                    self.test_signal_error = null;
                    self.syncTestSignalStatus();
                    return self.testSignalStatusJson();
                }
            }
            self.test_signal_active = false;
            self.test_signal_pending_stop_revision = null;
            self.test_signal_expires_at_ms = 0;
            self.test_signal_error = null;
            return self.testSignalStatusJson();
        } else if (std.mem.eql(u8, action, "test-signal-status")) {
            return self.testSignalStatusJson();
        } else if (std.mem.eql(u8, action, "stop-session")) {
            // Additive guarded stop for clients. Existing FSA requests retain
            // their original contract; clients must provide both owner and id.
            if (u.field(value, "ownerPid") != .null or u.field(value, "sessionId") != .null) {
                const session = self.session orelse return error.NoOwnedSession;
                if ((try u.number(u.field(value, "ownerPid"))) != session.ownerPid or
                    !std.mem.eql(u8, try u.string(u.field(value, "sessionId")), session.id)) return error.OwnerConflict;
            }
            if (self.process != null) {
                const stop = try u.fmt("{s}.stop", .{self.session.?.outputDirectory});
                defer a.free(stop);
                try u.write(stop, "stop");
                if (!std.mem.eql(u8, self.state, "stopping")) {
                    self.state = "stopping";
                    self.deadline = c.GetTickCount64() + 45000;
                    try self.save();
                }
            } else if (!std.mem.eql(u8, self.state, "idle") and !std.mem.eql(u8, self.state, "stopped")) return error.OwnershipUnknown;
        } else if (std.mem.eql(u8, action, "recover")) {
            // Desktop recovery must not race into a different owner's session.
            // Existing FSA/CLI recovery without identity fields stays compatible.
            if (u.field(value, "ownerPid") != .null or u.field(value, "sessionId") != .null) {
                const session = self.session orelse return error.NoOwnedSession;
                if ((try u.number(u.field(value, "ownerPid"))) != session.ownerPid or
                    !std.mem.eql(u8, try u.string(u.field(value, "sessionId")), session.id)) return error.OwnerConflict;
            }
            if (self.process != null or !self.reportClean(true)) return error.StopEvidenceRequired;
            const prior_state = self.state;
            const prior_error = self.err;
            self.state = "stopped";
            self.err = null;
            self.save() catch |err| {
                self.state = prior_state;
                self.err = prior_error;
                if (self.session) |*session| {
                    session.state = prior_state;
                    session.@"error" = prior_error;
                }
                return err;
            };
        } else if (std.mem.eql(u8, action, "configure")) {
            if (self.process != null or (!std.mem.eql(u8, self.state, "idle") and !std.mem.eql(u8, self.state, "stopped"))) return error.SessionActive;
            var candidate = self.config;
            var it = value.object.iterator();
            while (it.next()) |entry| {
                if (std.mem.eql(u8, entry.key_ptr.*, "spatialFormat")) {
                    const text = try u.string(entry.value_ptr.*);
                    if (!validFormat(text)) return error.InvalidConfig;
                    candidate.spatialFormat = try a.dupe(u8, text);
                } else if (std.mem.eql(u8, entry.key_ptr.*, "fullTiming")) {
                    if (entry.value_ptr.* != .bool) return error.InvalidConfig;
                    candidate.fullTiming = entry.value_ptr.bool;
                } else return error.InvalidConfig;
            }
            const path = try self.statePath("config.json");
            defer a.free(path);
            try u.writeJson(path, candidate);
            self.config = candidate;
        } else return error.UnsupportedCommand;
        return self.status();
    }
};
fn telemetryLive(port: u16) bool {
    const address = std.net.Address.parseIp4("127.0.0.1", port) catch return false;
    const stream = std.net.tcpConnectToAddress(address) catch return false;
    defer stream.close();
    var io = SocketIO.init(stream, 300) catch return false;
    io.writer().writeAll("GET /v1/status HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n") catch return false;
    var prefix: [12]u8 = undefined;
    io.reader().readNoEof(&prefix) catch return false;
    return std.mem.eql(u8, &prefix, "HTTP/1.1 200") or std.mem.eql(u8, &prefix, "HTTP/1.0 200");
}
pub fn sendResponse(stream: std.net.Stream, code: u16, mime: []const u8, body: []const u8) !void {
    var io = try SocketIO.init(stream, 2000);
    const headers = try u.fmt("HTTP/1.1 {d} Result\r\nContent-Type: {s}\r\nContent-Length: {d}\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n\r\n", .{ code, mime, body.len });
    defer a.free(headers);
    try io.writer().writeAll(headers);
    try io.writer().writeAll(body);
}
pub fn sendHead(stream: std.net.Stream, code: u16, mime: []const u8, length: usize) !void {
    var io = try SocketIO.init(stream, 2000);
    const headers = try u.fmt("HTTP/1.1 {d} Result\r\nContent-Type: {s}\r\nContent-Length: {d}\r\nConnection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n\r\n", .{ code, mime, length });
    defer a.free(headers);
    try io.writer().writeAll(headers);
}
pub fn staticFile(root: []const u8, path: []const u8) !struct { body: []u8, mime: []const u8 } {
    if (std.mem.indexOfAny(u8, path, "\\%?#") != null or std.mem.indexOf(u8, path, "..") != null) return error.InvalidPath;
    const base = if (std.mem.startsWith(u8, path, "/contracts/")) "contracts" else if (std.mem.startsWith(u8, path, "/replay/")) "build/wwise-visualization-replay" else "build/nsp-product/web";
    const relative = if (std.mem.startsWith(u8, path, "/contracts/")) path[11..] else if (std.mem.startsWith(u8, path, "/replay/")) path[8..] else if (std.mem.eql(u8, path, "/")) "index.html" else path[1..];
    const directory = try u.join(&.{ root, base });
    defer a.free(directory);
    const file = try u.join(&.{ directory, relative });
    defer a.free(file);
    const resolved = try std.fs.cwd().realpathAlloc(a, file);
    defer a.free(resolved);
    const resolvedBase = try std.fs.cwd().realpathAlloc(a, directory);
    defer a.free(resolvedBase);
    if (!std.mem.startsWith(u8, resolved, resolvedBase) or resolved.len <= resolvedBase.len or (resolved[resolvedBase.len] != '\\' and resolved[resolvedBase.len] != '/')) return error.InvalidPath;
    const ext = std.fs.path.extension(file);
    const mime = if (std.mem.eql(u8, ext, ".html")) "text/html; charset=utf-8" else if (std.mem.eql(u8, ext, ".js")) "text/javascript; charset=utf-8" else if (std.mem.eql(u8, ext, ".css")) "text/css; charset=utf-8" else if (std.mem.eql(u8, ext, ".json")) "application/json" else if (std.mem.eql(u8, ext, ".svg")) "image/svg+xml" else "application/octet-stream";
    return .{ .body = try u.read(file), .mime = mime };
}
fn handle(controller: *Controller, stream: std.net.Stream, token: []const u8) !bool {
    var io = try SocketIO.init(stream, http_request.default_timeout_ms);
    var buffer: [12288]u8 = undefined;
    const head = try http_request.readHead(&io, &buffer);
    const method = head.method;
    const path = head.path;
    var authorized = false;
    var origin = false;
    var size: usize = 0;
    const expected = try u.fmt("Bearer {s}", .{token});
    defer a.free(expected);
    var headers = head.headers();
    while (headers.next()) |header| {
        if (header.is("Authorization")) authorized = std.mem.eql(u8, header.value, expected);
        if (header.is("Origin")) origin = true;
        if (header.is("Content-Length")) size = try std.fmt.parseInt(usize, header.value, 10);
    }
    if (std.mem.eql(u8, method, "GET")) {
        if (std.mem.eql(u8, path, "/api/backend/status")) {
            const status = try controller.status();
            defer a.free(status);
            try sendResponse(stream, 200, "application/json", status);
        } else {
            try sendResponse(stream, 404, "application/json", "{\"error\":\"not-found\"}");
        }
        return false;
    }
    if (!std.mem.eql(u8, method, "POST") or !authorized or origin) {
        try sendResponse(stream, 403, "application/json", "{\"error\":\"unauthorized\"}");
        return false;
    }
    if (!std.mem.startsWith(u8, path, "/api/backend/") or size == 0 or size > http_request.max_body_bytes) return error.BadRequest;
    const body = try http_request.readBodyAlloc(a, &io, head.prefetched, size);
    defer a.free(body);
    var parsed = try u.parse(body);
    defer parsed.deinit();
    const action = path[13..];
    const exiting = std.mem.eql(u8, action, "exit");
    const result = controller.command(if (exiting) "stop-session" else action, parsed.value) catch |err| {
        const failure = try u.json(.{ .@"error" = @errorName(err) });
        defer a.free(failure);
        try sendResponse(stream, 409, "application/json", failure);
        return false;
    };
    defer a.free(result);
    if (exiting) controller.exitRequested = true;
    const clean = std.mem.eql(u8, controller.state, "idle") or std.mem.eql(u8, controller.state, "stopped");
    try sendResponse(stream, if (exiting and !clean) 409 else 200, "application/json", result);
    return exiting and clean;
}
pub fn serve(args: []const []const u8, root: []const u8, home: []const u8) !void {
    try std.fs.cwd().makePath(home);
    const lockPath = try u.join(&.{ home, "owner.lock" });
    defer a.free(lockPath);
    const lockW = try u.wide(lockPath);
    defer a.free(lockW);
    const lock = c.CreateFileW(lockW.ptr, c.GENERIC_READ | c.GENERIC_WRITE, 0, null, c.OPEN_ALWAYS, c.FILE_ATTRIBUTE_NORMAL, null);
    if (lock == c.INVALID_HANDLE_VALUE) return error.BackendAlreadyOwned;
    defer _ = c.CloseHandle(lock);
    const port = try std.fmt.parseInt(u16, u.option(args, "--port") orelse "8765", 10);
    var server = try (try std.net.Address.parseIp4("127.0.0.1", port)).listen(.{ .force_nonblocking = true });
    defer server.deinit();
    var controller = try Controller.init(root, home, u.option(args, "--python") orelse "python.exe", server.listen_address.getPort(), try std.fmt.parseInt(u16, u.option(args, "--telemetry-port") orelse "8766", 10));
    defer if (controller.ready_event) |event| {
        _ = c.CloseHandle(event);
    };
    var nonce: [32]u8 = undefined;
    std.crypto.random.bytes(&nonce);
    const token = try u.fmt("{s}", .{std.fmt.fmtSliceHexLower(&nonce)});
    defer a.free(token);
    const runtime = try u.join(&.{ home, "runtime.json" });
    defer a.free(runtime);
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig", .url = try u.fmt("http://127.0.0.1:{d}", .{controller.port}), .port = controller.port, .token = token });
    defer u.remove(runtime);
    while (true) {
        try controller.tick();
        if (controller.exitRequested and (std.mem.eql(u8, controller.state, "idle") or std.mem.eql(u8, controller.state, "stopped"))) break;
        const connection = server.accept() catch |err| {
            if (err != error.WouldBlock) return err;
            _ = try SocketIO.waitReadable(server.stream, 50);
            continue;
        };
        defer connection.stream.close();
        if (handle(&controller, connection.stream, token) catch false) break;
    }
}
const RuntimeEndpoint = struct {
    port: u16,
    token: []u8,
    from_cache: bool,
    fn deinit(self: RuntimeEndpoint) void {
        a.free(self.token);
    }
};
const RuntimeCache = struct {
    mutex: std.Thread.Mutex = .{},
    path: ?[]u8 = null,
    mtime: i128 = 0,
    port: u16 = 0,
    token: ?[]u8 = null,
    loads: usize = 0,
    fn clearLocked(self: *RuntimeCache) void {
        if (self.path) |p| a.free(p);
        if (self.token) |t| a.free(t);
        self.path = null;
        self.token = null;
        self.mtime = 0;
        self.port = 0;
    }
    fn invalidate(self: *RuntimeCache, path: []const u8) void {
        self.mutex.lock();
        defer self.mutex.unlock();
        if (self.path) |cached| {
            if (std.mem.eql(u8, cached, path)) self.clearLocked();
        }
    }
    fn get(self: *RuntimeCache, path: []const u8, force_reload: bool) !RuntimeEndpoint {
        self.mutex.lock();
        defer self.mutex.unlock();
        const stat = std.fs.cwd().statFile(path) catch |err| {
            self.clearLocked();
            return err;
        };
        if (!force_reload) {
            if (self.path) |cached_path| {
                if (self.token) |cached_token| {
                    if (std.mem.eql(u8, cached_path, path) and self.mtime == stat.mtime) {
                        return .{ .port = self.port, .token = try a.dupe(u8, cached_token), .from_cache = true };
                    }
                }
            }
        }
        var runtime = u.load(path) catch |err| {
            self.clearLocked();
            return err;
        };
        defer runtime.deinit();
        if (!std.mem.eql(u8, u.string(u.field(runtime.value, "scheduler")) catch "", "zig")) {
            self.clearLocked();
            return error.BackendIsNotZig;
        }
        const port: u16 = std.math.cast(u16, u.number(u.field(runtime.value, "port")) catch |err| {
            self.clearLocked();
            return err;
        }) orelse {
            self.clearLocked();
            return error.InvalidPort;
        };
        const token = u.string(u.field(runtime.value, "token")) catch |err| {
            self.clearLocked();
            return err;
        };
        const cached_path = try a.dupe(u8, path);
        errdefer a.free(cached_path);
        const cached_token = try a.dupe(u8, token);
        errdefer a.free(cached_token);
        const caller_token = try a.dupe(u8, token);
        errdefer a.free(caller_token);
        self.clearLocked();
        self.path = cached_path;
        self.mtime = stat.mtime;
        self.port = port;
        self.token = cached_token;
        self.loads += 1;
        return .{ .port = port, .token = caller_token, .from_cache = false };
    }
};
var runtime_cache = RuntimeCache{};
fn sendBackendRequest(port: u16, token: []const u8, action: []const u8, body: []const u8) ![]u8 {
    const stream = try std.net.tcpConnectToAddress(try std.net.Address.parseIp4("127.0.0.1", port));
    defer stream.close();
    var io = try SocketIO.init(stream, 2000);
    const message = try u.fmt("POST /api/backend/{s} HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Bearer {s}\r\nContent-Type: application/json\r\nContent-Length: {d}\r\nConnection: close\r\n\r\n{s}", .{ action, token, body.len, body });
    defer a.free(message);
    try io.writer().writeAll(message);
    const reply = try io.reader().readAllAlloc(a, 1024 * 1024);
    defer a.free(reply);
    if (std.mem.startsWith(u8, reply, "HTTP/1.1 403 ") or std.mem.startsWith(u8, reply, "HTTP/1.0 403 ")) return error.BackendUnauthorized;
    if (!std.mem.startsWith(u8, reply, "HTTP/1.1 200 ")) return error.BackendRejected;
    const start = (std.mem.indexOf(u8, reply, "\r\n\r\n") orelse return error.BadResponse) + 4;
    return a.dupe(u8, reply[start..]);
}
pub fn request(home: []const u8, action: []const u8, value: anytype) ![]u8 {
    const path = try u.join(&.{ home, "runtime.json" });
    defer a.free(path);
    const body = try u.json(value);
    defer a.free(body);
    var retried = false;
    while (true) {
        const endpoint = try runtime_cache.get(path, retried);
        defer endpoint.deinit();
        const response = sendBackendRequest(endpoint.port, endpoint.token, action, body) catch |err| {
            const stale_err = err == error.ConnectionRefused or err == error.BackendUnauthorized;
            if (!retried and endpoint.from_cache and stale_err) {
                runtime_cache.invalidate(path);
                retried = true;
                continue;
            }
            if (stale_err) runtime_cache.invalidate(path);
            return if (err == error.BackendUnauthorized) error.BackendRejected else err;
        };
        return response;
    }
}

test "replacement backend retires an orphan and repeated recovery has consistent status" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    try temp.dir.makePath("observed");
    const dead: u32 = 0xfffffffc;
    const session_path = try u.join(&.{ home, "session.json" });
    defer a.free(session_path);
    try u.writeJson(session_path, .{ .id = "reboot", .outputDirectory = home, .ownerPid = dead, .orchestratorPid = dead, .endpoint = "fixture", .state = "running" });
    const marker = try u.join(&.{ home, "observed/hook-session.json" });
    defer a.free(marker);
    try u.writeJson(marker, .{ .hookGeneration = 2, .pid = dead, .created = @as(u64, 1) });
    const config_path = try u.join(&.{ home, "observed/hook-config-test.bin" });
    defer a.free(config_path);
    var config = std.mem.zeroes(c.HookConfig);
    config.magic = c.NSP_HOOK_MAGIC;
    config.size = @sizeOf(c.HookConfig);
    config.host_pid = dead;
    config.target_created = 1;
    try u.write(config_path, std.mem.asBytes(&config));
    const runtime = try u.join(&.{ home, "runtime.json" });
    defer a.free(runtime);
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig" });
    var controller = try Controller.init(home, home, "unused", 0, 0);
    const Audio = struct {
        fn absent() anyerror!u32 {
            return error.NoAudioHost;
        }
    };
    controller.audioPid = Audio.absent;
    try std.testing.expectEqualStrings("recovery-required", controller.state);
    var empty = try u.parse("{}");
    defer empty.deinit();
    // Stop has no owned child after a restart. Recovery must still work.
    try std.testing.expectError(error.OwnershipUnknown, controller.command("stop-session", empty.value));
    config.host_pid = c.GetCurrentProcessId();
    try u.write(config_path, std.mem.asBytes(&config));
    try std.testing.expectError(error.StopEvidenceRequired, controller.command("recover", empty.value));
    config.host_pid = dead;
    try u.write(config_path, std.mem.asBytes(&config));
    var wrong = try u.parse("{\"ownerPid\":1,\"sessionId\":\"other\"}");
    defer wrong.deinit();
    try std.testing.expectError(error.OwnerConflict, controller.command("recover", wrong.value));
    const started = c.GetTickCount64();
    const recovered = try controller.command("recover", empty.value);
    defer a.free(recovered);
    var readback = try u.parse(recovered);
    defer readback.deinit();
    try std.testing.expectEqualStrings("stopped", try u.string(u.field(readback.value, "sessionState")));
    try std.testing.expect(u.field(readback.value, "error") == .null);
    const repeated = try controller.command("recover", empty.value);
    defer a.free(repeated);
    const status = try controller.command("status", empty.value);
    defer a.free(status);
    var observed = try u.parse(status);
    defer observed.deinit();
    try std.testing.expectEqualStrings("stopped", try u.string(u.field(observed.value, "sessionState")));
    var saved = try u.load(session_path);
    defer saved.deinit();
    try std.testing.expectEqualStrings("stopped", try u.string(u.field(saved.value, "state")));
    const report = try u.join(&.{ home, "endpoint.json" });
    defer a.free(report);
    try std.testing.expect(!u.exists(report));
    const restarted = try Controller.init(home, home, "unused", 0, 0);
    try std.testing.expectEqualStrings("idle", restarted.state);
    std.debug.print("orphan recovery and repeated state readback: {d} ms\n", .{c.GetTickCount64() - started});

    // Exercise the actual control adapter against a replacement HTTP backend.
    // The owned fixture supplies audio-host absence without touching real audio.
    const lock_path = try u.join(&.{ home, "owner.lock" });
    defer a.free(lock_path);
    const wide = try u.wide(lock_path);
    defer a.free(wide);
    const lock = c.CreateFileW(wide.ptr, c.GENERIC_READ | c.GENERIC_WRITE, 0, null, c.OPEN_ALWAYS, c.FILE_ATTRIBUTE_NORMAL, null);
    try std.testing.expect(lock != c.INVALID_HANDLE_VALUE);
    defer _ = c.CloseHandle(lock);
    var server = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
    defer server.deinit();
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig", .port = server.listen_address.getPort(), .token = "owned-test" });
    const Server = struct {
        fn run(listener: *std.net.Server, manager: *Controller, stop: *std.atomic.Value(bool)) void {
            while (!stop.load(.acquire)) {
                const connection = listener.accept() catch {
                    c.Sleep(1);
                    continue;
                };
                defer connection.stream.close();
                _ = handle(manager, connection.stream, "owned-test") catch {};
            }
        }
    };
    for ([_][]const u8{ "status", "stop", "emergency-stop", "start" }) |mode| {
        controller.state = "recovery-required";
        controller.err = "Previous session requires confirmed stop and endpoint restore";
        try controller.save();
        var stop = std.atomic.Value(bool).init(false);
        const thread = try std.Thread.spawn(.{}, Server.run, .{ &server, &controller, &stop });
        defer {
            stop.store(true, .release);
            thread.join();
        }
        const before = std.time.nanoTimestamp();
        if (std.mem.eql(u8, mode, "start")) {
            // An invalid new format stops before audio effects, after recovery.
            try std.testing.expectEqual(@as(u8, 20), try @import("control.zig").run(&.{ "scheduler", mode, "--owner-pid", "1", "--endpoint", "fixture", "--spatial-format", "InvalidFormat" }, home, home));
            const failure_path = try u.join(&.{ home, "last-error.json" });
            defer a.free(failure_path);
            var failure = try u.load(failure_path);
            defer failure.deinit();
            try std.testing.expectEqualStrings("InvalidConfig", try u.string(u.field(failure.value, "error")));
        } else {
            try std.testing.expectEqual(@as(u8, 10), try @import("control.zig").run(&.{ "scheduler", mode, "--request-id", "owned-recovery" }, home, home));
        }
        for (0..3) |_| try std.testing.expectEqual(@as(u8, 10), try @import("control.zig").run(&.{ "scheduler", "status" }, home, home));
        const latest = try request(home, "status", struct {}{});
        defer a.free(latest);
        var checked = try u.parse(latest);
        defer checked.deinit();
        try std.testing.expectEqualStrings("stopped", try u.string(u.field(checked.value, "sessionState")));
        try std.testing.expect(u.field(checked.value, "error") == .null);
        var disk = try u.load(session_path);
        defer disk.deinit();
        try std.testing.expectEqualStrings("stopped", try u.string(u.field(disk.value, "state")));
        std.debug.print("{s} recovery + 3 adapter reads + backend read: {d} us\n", .{ mode, @divTrunc(std.time.nanoTimestamp() - before, 1000) });
    }
}

test "telemetryLive queries /v1/status and maps 200 and 404" {
    var server = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
    defer server.deinit();
    const port = server.listen_address.getPort();
    var saw_status_path = std.atomic.Value(u32).init(0);
    const MockTelemetry = struct {
        fn run(listener: *std.net.Server, seen: *std.atomic.Value(u32)) void {
            const replies = [_][]const u8{
                "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: 17\r\nConnection: close\r\n\r\n{\"status\":\"live\"}",
                "HTTP/1.1 404 Not Found\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: 34\r\nConnection: close\r\n\r\n{\"error\":\"not-found-or-not-ready\"}",
            };
            for (replies) |reply| {
                const connection = while (true) {
                    const accepted = listener.accept() catch |err| {
                        if (err != error.WouldBlock) return;
                        _ = SocketIO.waitReadable(listener.stream, 50) catch return;
                        continue;
                    };
                    break accepted;
                };
                defer connection.stream.close();
                var io = SocketIO.init(connection.stream, 2000) catch return;
                var req: [256]u8 = undefined;
                const count = io.read(&req) catch return;
                if (std.mem.startsWith(u8, req[0..count], "GET /v1/status HTTP/1.1\r\n")) {
                    _ = seen.fetchAdd(1, .release);
                }
                io.writer().writeAll(reply) catch return;
            }
        }
    };
    const thread = try std.Thread.spawn(.{}, MockTelemetry.run, .{ &server, &saw_status_path });
    var thread_joined = false;
    defer if (!thread_joined) thread.join();
    try std.testing.expect(telemetryLive(port));
    try std.testing.expect(!telemetryLive(port));
    thread.join();
    thread_joined = true;
    try std.testing.expectEqual(@as(u32, 2), saw_status_path.load(.acquire));
}

test "runtime.json cache parses once and reloads on token or port change" {
    var temp = std.testing.tmpDir(.{});
    defer temp.cleanup();
    const home = try temp.dir.realpathAlloc(a, ".");
    defer a.free(home);
    const runtime = try u.join(&.{ home, "runtime.json" });
    defer a.free(runtime);
    var controller = Controller{ .root = home, .home = home, .python = "unused", .port = 0, .telemetryPort = 0 };
    var server1 = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
    var server1_open = true;
    defer if (server1_open) server1.deinit();
    const tokens = [_][]const u8{ "token-1", "token-2", "token-3" };
    var token_index = std.atomic.Value(usize).init(0);
    var stop1 = std.atomic.Value(bool).init(false);
    const MockBackend = struct {
        fn run(listener: *std.net.Server, manager: *Controller, stop: *std.atomic.Value(bool), idx: *std.atomic.Value(usize), all_tokens: *const [3][]const u8) void {
            while (!stop.load(.acquire)) {
                const connection = listener.accept() catch |err| {
                    if (err != error.WouldBlock) break;
                    _ = SocketIO.waitReadable(listener.stream, 20) catch break;
                    continue;
                };
                defer connection.stream.close();
                _ = handle(manager, connection.stream, all_tokens[idx.load(.acquire)]) catch {};
            }
        }
    };
    const thread1 = try std.Thread.spawn(.{}, MockBackend.run, .{ &server1, &controller, &stop1, &token_index, &tokens });
    var thread1_joined = false;
    defer if (!thread1_joined) {
        stop1.store(true, .release);
        thread1.join();
    };
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig", .port = server1.listen_address.getPort(), .token = "token-1" });
    runtime_cache.invalidate(runtime);
    const loads_before = runtime_cache.loads;
    for (0..3) |_| {
        const reply = try request(home, "status", struct {}{});
        defer a.free(reply);
        var parsed = try u.parse(reply);
        defer parsed.deinit();
        try std.testing.expectEqualStrings("ready", try u.string(u.field(parsed.value, "backend")));
    }
    try std.testing.expectEqual(loads_before + 1, runtime_cache.loads);

    // Rotate token on same port; cache reloads transparently via mtime or 403.
    token_index.store(1, .release);
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig", .port = server1.listen_address.getPort(), .token = "token-2" });
    const after_token = try request(home, "status", struct {}{});
    defer a.free(after_token);
    try std.testing.expectEqual(loads_before + 2, runtime_cache.loads);

    // Stop server1 and move backend to a new port and token.
    stop1.store(true, .release);
    thread1.join();
    thread1_joined = true;
    server1.deinit();
    server1_open = false;

    var server2 = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
    defer server2.deinit();
    var stop2 = std.atomic.Value(bool).init(false);
    token_index.store(2, .release);
    const thread2 = try std.Thread.spawn(.{}, MockBackend.run, .{ &server2, &controller, &stop2, &token_index, &tokens });
    defer {
        stop2.store(true, .release);
        thread2.join();
    }
    try u.writeJson(runtime, .{ .pid = c.GetCurrentProcessId(), .scheduler = "zig", .port = server2.listen_address.getPort(), .token = "token-3" });
    const after_port = try request(home, "status", struct {}{});
    defer a.free(after_port);
    try std.testing.expectEqual(loads_before + 3, runtime_cache.loads);
}

test "SocketIO.waitReadable wakes immediately on connect and honors timeout" {
    var server = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
    defer server.deinit();
    try std.testing.expect(!(try SocketIO.waitReadable(server.stream, 50)));
    const Client = struct {
        fn connect(address: std.net.Address) void {
            c.Sleep(5);
            const stream = std.net.tcpConnectToAddress(address) catch return;
            stream.close();
        }
    };
    const before = std.time.nanoTimestamp();
    const thread = try std.Thread.spawn(.{}, Client.connect, .{server.listen_address});
    defer thread.join();
    try std.testing.expect(try SocketIO.waitReadable(server.stream, 2000));
    const elapsed_ms = @divTrunc(std.time.nanoTimestamp() - before, 1_000_000);
    try std.testing.expect(elapsed_ms < 500);
    const connection = try server.accept();
    connection.stream.close();
}

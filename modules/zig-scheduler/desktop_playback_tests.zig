const std = @import("std");
const Config = @import("desktop_playback.zig").Config;
fn valid() Config {
    return .{ .bridgeDll = "C:\\fixture\\bridge.dll", .asioDll = "C:\\fixture\\asio.dll", .driver = "asio:test" };
}

test "Unified slot profile and primary policy require the expected source and format" {
    var value = valid();
    value.unifiedSlotProfile = .dtsxHtCompact;
    try std.testing.expectError(error.UnifiedInputRequired, value.validate());
    value.sourcePolicy = "unified";
    try value.validate();
    try std.testing.expectError(error.CompactSlotsRequireActiveDtsxHt, value.validateSpatialFormat(null));
    try std.testing.expectError(error.CompactSlotsRequireActiveDtsxHt, value.validateSpatialFormat("WindowsSonic"));
    try value.validateSpatialFormat("DTSXForHomeTheater");
    value.unifiedSlotProfile = .standard;
    value.unifiedPrimaryPolicy = .objectCount;
    try value.validateSpatialFormat(null);
    try value.validate();
    value.sourcePolicy = "fixed";
    try std.testing.expectError(error.UnifiedInputRequired, value.validate());
}

test "virtual bass requires notebook rendering and bounded independent settings" {
    var value = valid();
    value.outputLayout = "2.0";
    value.notebookVirtualBass = .{ .enabled = true };
    try std.testing.expectError(error.UnsupportedOutputLayout, value.validate());
    value.outputLayout = "7.1.4";
    try std.testing.expectError(error.LsacAdapterRequired, value.validate());
    value = wasapi();
    value.notebookFilterFile = "C:/fixture/filters.nbf";
    value.lsac = null;
    value.notebookVirtualBass = .{ .enabled = true };
    try value.validate();
    value.notebookVirtualBass.?.amount = 0.6;
    try std.testing.expectError(error.InvalidVirtualBass, value.validate());
    value.notebookVirtualBass.?.amount = 0.18;
    value.notebookVirtualBass.?.highpassHz = 50;
    try std.testing.expectError(error.InvalidVirtualBass, value.validate());
    value.notebookVirtualBass.?.highpassHz = 130;
    value.notebookVirtualBass.?.enabled = false;
    try value.validate();
    value.notebookVirtualBass.?.highpassHz = 0;
    value.notebookVirtualBass.?.enabled = true;
    try value.validate();
}

test "LIRA and ROAR share the notebook DSP and explicit WASAPI output" {
    var value = Config{ .bridgeDll = "C:\\fixture\\bridge.dll", .outputBackend = "wasapi", .outputLayout = "2.0", .wasapi = .{ .dllPath = "C:\\fixture\\wasapi.dll", .endpointId = "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}" }, .renderer = "lira", .rendererDll = "C:\\fixture\\lira.dll", .notebookFilterFile = "C:\\fixture\\same-filters.nbf", .notebookVirtualBass = .{ .enabled = true, .amount = 0.26, .highpassHz = 0 }, .master = 3.2 };
    try value.validate();
    const before = value.processingConfig();
    value.renderer = "roar";
    value.mode = "olr";
    try value.validate();
    try std.testing.expectEqual(before.master, value.processingConfig().master);
    try std.testing.expectEqual(@as(f64, 0), value.notebookVirtualBass.?.highpassHz);
}

test "FSA JSON selects explicit shared WASAPI endpoint without ASIO driver" {
    var value = wasapi();
    try value.validate();
    try std.testing.expectEqual(@as(usize, 2), value.channelCount());
    try std.testing.expectEqualStrings("2.0", value.deviceLayout());
    try std.testing.expectEqual(@as(u32, 714), (try value.preset()).code);
    value.lsac.?.gain = 0.5;
    value.lsac.?.limiter = .{ .enabled = true, .ceiling = 0.8 };
    try value.validate();
    try std.testing.expectEqual(@as(f64, 0.5), value.processingConfig().master);
    try std.testing.expect(value.processingConfig().limiter);
    try std.testing.expectEqual(@as(f64, 0.8), value.processingConfig().ceiling);
    value.wasapi.?.mode = "exclusive";
    value.wasapi.?.periodFrames = 128;
    try value.validate();
    value.wasapi.?.periodFrames = 143;
    try value.validate();
    value.wasapi.?.periodFrames = 480;
    try value.validate();
    value.wasapi.?.periodFrames = 1920;
    try value.validate();
    value.wasapi.?.periodFrames = 1921;
    try std.testing.expectError(error.InvalidWasapiPeriod, value.validate());
    value.wasapi.?.periodFrames = 480;
    value.wasapi.?.mode = "invalid";
    try std.testing.expectError(error.InvalidWasapiMode, value.validate());
    value.wasapi.?.mode = "shared";
    value.wasapi.?.periodFrames = 127;
    try std.testing.expectError(error.InvalidWasapiPeriod, value.validate());
    value.wasapi.?.periodFrames = 480;
    value.wasapi.?.endpointId = "default";
    try std.testing.expectError(error.InvalidWasapiEndpoint, value.validate());
    value.wasapi.?.endpointId = "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}";
    value.lsac.?.enabled = false;
    try std.testing.expectError(error.WasapiRequiresLsac48000, value.validate());
    value.lsac.?.enabled = true;
    value.sourcePolicy = "active";
    try std.testing.expectError(error.WasapiRequiresFixedSource, value.validate());
    value.sourcePolicy = "fixed";
    value.wasapi = null;
    try std.testing.expectError(error.WasapiConfigRequired, value.validate());
}

test "FSA playback profile selects native AoIP without ASIO paths" {
    var value = Config{ .bridgeDll = "C:\\fixture\\bridge.dll", .outputBackend = "aoip", .aoip = .{ .interfaceIp = "192.168.50.1", .masterIp = "192.168.50.2", .mac = "f0d7afd04b1d" } };
    try value.validate();
    try std.testing.expect(value.asioDll.len == 0 and value.driver.len == 0);
    value.sourcePolicy = "active";
    try value.validate();
    value.sourcePolicy = "unknown";
    try std.testing.expectError(error.InvalidSourcePolicy, value.validate());
    value.sourcePolicy = "fixed";
    value.driver = "asio:test";
    try value.validate();
    value.asioDll = "C:\\fixture\\asio.dll";
    value.outputBackend = "asio";
    try value.validate();
    value.outputBackend = "aoip";
    value.aoip = null;
    try std.testing.expectError(error.AoipConfigRequired, value.validate());
}

test "diagnostic archives default off and are independent of playback DSP" {
    var value = valid();
    try value.validate();
    const baseline = value.processingConfig();
    try std.testing.expect(baseline.limiter and baseline.ceiling == 0.99 and !baseline.neutral());
    try std.testing.expect(!value.recording.pcm and !value.recording.telemetrySnapshots);
    value.recording.pcm = true;
    try value.validate();
    try std.testing.expect(!value.recording.telemetrySnapshots and std.meta.eql(value.processingConfig(), baseline));
    value.recording.pcm = false;
    value.recording.telemetrySnapshots = true;
    try value.validate();
    try std.testing.expect(!value.recording.pcm and std.meta.eql(value.processingConfig(), baseline));
}

test "seven layouts share channel counts, routing and DSP dimensions across backends" {
    for (@import("layout_presets.zig").presets) |preset| {
        var value = valid();
        value.outputLayout = preset.id;
        for ([_][]const u8{ "roar", "lira" }) |backend| {
            value.renderer = backend;
            value.rendererDll = "C:\\fixture\\lira.dll";
            try value.validate();
            try std.testing.expectEqual(preset.labels.len, value.channelCount());
            try std.testing.expectEqual(preset.labels.len, (try value.sources()).len);
            try std.testing.expectEqual(preset.labels.len, (try value.physical()).len);
            try std.testing.expectEqual(preset.labels.len, value.processingConfig().channels);
            const labels = try value.labels();
            for (preset.labels, 0..) |label, i| try std.testing.expectEqualStrings(label, labels[i]);
        }
    }
}
test "calibration cardinality, DVS wiring and reserved 6DoF slot fail before startup" {
    var value = valid();
    value.outputLayout = "9.1.6";
    value.outputProcessing = .{ .trim = &([_]f64{1} ** 12) };
    try std.testing.expectError(error.InvalidCalibrationChannelCount, value.validate());
    value.outputProcessing = null;
    value.channelOrder = "dvs-speakers";
    try std.testing.expectError(error.DvsOrderRequires714, value.validate());
    value.channelOrder = "olr";
    value.roarCustomLayout = .{ .measurementFile = "C:\\future\\measurement.json" };
    try value.validate();
    value.outputLayout = "roar-custom-6dof";
    try std.testing.expectError(error.ReservedCustomLayoutNotReady, value.validate());
    value.outputLayout = "9.1.6";
    value.renderer = "lira";
    value.rendererDll = "C:\\fixture\\lira.dll";
    try std.testing.expectError(error.RoarOptionsWithLiraBackend, value.validate());
}
test "desktop config separates ROAR backend from its OLR mode and LIRA" {
    var value = valid();
    try value.validate();
    value.renderer = "lira";
    try std.testing.expectError(error.InvalidDesktopPlaybackPath, value.validate());
    value.rendererDll = "C:\\fixture\\lira.dll";
    try value.validate();
    value.channelOrder = "dvs-speakers";
    value.sourceStream = 3;
    value.sampleRate = 96000;
    value.bufferFrames = 128;
    value.master = 0.25;
    try value.validate();
}
test "legacy OLR selector resolves only to ROAR OLR, not a third backend" {
    const selection = @import("desktop_playback.zig").select;
    const current = try selection("roar", "olr");
    const legacy = try selection("olr", null);
    try std.testing.expectEqualStrings("roar", current.backend);
    try std.testing.expectEqualStrings(current.backend, legacy.backend);
    try std.testing.expectEqualStrings(current.mode.?, legacy.mode.?);
    const lira = try selection("lira", null);
    try std.testing.expectEqualStrings("lira", lira.backend);
    try std.testing.expect(lira.mode == null);
    try std.testing.expectError(error.InvalidRendererMode, selection("lira", "olr"));
    try std.testing.expectError(error.InvalidRendererMode, selection("roar", "obr"));
    try std.testing.expectError(error.InvalidRendererMode, selection("olr", "obr"));
    var old = valid();
    old.renderer = "olr";
    try old.validate();
}
test "invalid playback cannot reach endpoint activation" {
    var value = valid();
    value.renderer = "other";
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value = valid();
    value.bridgeDll = "relative.dll";
    try std.testing.expectError(error.InvalidDesktopPlaybackPath, value.validate());
    value = valid();
    value.master = std.math.nan(f64);
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value = valid();
    value.sourceStream = 4;
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value = valid();
    value.bufferFrames = 65537;
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value = valid();
    value.sampleRate = 0;
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value = valid();
    value.channelOrder = "guess";
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
}

test "legacy JSON defaults and partial DSP preserve the existing processing contract" {
    const text =
        \\{"bridgeDll":"C:\\fixture\\bridge.dll","asioDll":"C:\\fixture\\asio.dll","driver":"asio:test",
        \\"master":0.5,"outputProcessing":{"trim":[0.5,1,1,1,1,1,1,1,1,1,1,1],"delayFrames":[0,2,0,0,0,0,0,0,0,0,0,0],"limiter":{"enabled":true,"ceiling":0.8,"releaseMs":25,"lookaheadFrames":13}}}
    ;
    var parsed = try std.json.parseFromSlice(Config, std.testing.allocator, text, .{});
    defer parsed.deinit();
    try parsed.value.validate();
    const p = parsed.value.processingConfig();
    try std.testing.expect(p.master == 0.5 and p.trim[0] == 0.5 and p.trim[1] == 1 and p.delay_frames[1] == 2);
    try std.testing.expect(p.channels == 12 and p.sample_rate == 48000 and p.limiter and p.ceiling == 0.8 and p.release_ms == 25 and p.lookahead_frames == 13);
    const old = valid();
    try old.validate();
    const default_dsp = old.processingConfig();
    try std.testing.expect(default_dsp.limiter and default_dsp.ceiling == 0.99 and default_dsp.lookahead_frames == 48 and default_dsp.master == 1);
    try std.testing.expectEqual(@as(u32, 48), default_dsp.timing().lookahead_frames);
    try std.testing.expectEqualStrings("linked-true-peak-4x", default_dsp.limiterDetector());
    for (0..12) |ch| try std.testing.expect(default_dsp.trim[ch] == 1 and default_dsp.delay_frames[ch] == 0);
    var zero_lookahead = valid();
    zero_lookahead.outputProcessing = .{ .limiter = .{ .lookaheadFrames = 0 } };
    try zero_lookahead.validate();
    const zero_dsp = zero_lookahead.processingConfig();
    try std.testing.expect(zero_dsp.limiter and zero_dsp.lookahead_frames == 0 and zero_dsp.timing().lookahead_frames == 0);
    try std.testing.expectEqualStrings("linked-sample-peak", zero_dsp.limiterDetector());
    var opt_out = valid();
    opt_out.outputProcessing = .{ .limiter = .{ .enabled = false } };
    try opt_out.validate();
    const neutral = opt_out.processingConfig();
    try std.testing.expect(!neutral.limiter and neutral.neutral() and neutral.lookahead_frames == 48 and neutral.timing().lookahead_frames == 0 and neutral.master == 1);
    try std.testing.expectEqualStrings("bypassed", neutral.limiterDetector());
}

test "DSP resource limits and malformed arrays reject before session creation" {
    const options = @import("desktop_playback.zig");
    var value = valid();
    var trims = [_]f64{1} ** 12;
    var delays = [_]u32{0} ** 12;
    var dsp = options.OutputProcessing{ .trim = &trims, .delayFrames = &delays };
    trims[11] = -1;
    value.outputProcessing = dsp;
    try std.testing.expectError(error.InvalidOutputConfig, value.validate());
    trims[11] = 1;
    delays[0] = 48001;
    value.outputProcessing = dsp;
    try std.testing.expectError(error.InvalidOutputConfig, value.validate());
    delays[0] = 0;
    dsp.limiter.ceiling = 0;
    value.outputProcessing = dsp;
    try std.testing.expectError(error.InvalidOutputConfig, value.validate());
    dsp.limiter.ceiling = 1;
    dsp.limiter.lookaheadFrames = 4801;
    value.outputProcessing = dsp;
    try std.testing.expectError(error.InvalidOutputConfig, value.validate());
    const malformed =
        \\{"bridgeDll":"C:\\b.dll","asioDll":"C:\\a.dll","driver":"asio:test","outputProcessing":{"trim":[1,1]}}
    ;
    try std.testing.expectError(error.InvalidCalibrationChannelCount, options.parse(std.testing.allocator, malformed));
}

test "routing addresses physical outputs separately from standard speaker DSP order" {
    const options = @import("desktop_playback.zig");
    var value = valid();
    value.channelOrder = "dvs-speakers";
    value.routing = options.Routing{ .physicalChannels = &.{ 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 } };
    try value.validate();
    const sources = try value.sources();
    const physical = try value.physical();
    const labels = try value.labels();
    try std.testing.expect(sources[1] == 2 and physical[1] == 10);
    try std.testing.expectEqualStrings("C", labels[1]);
    value.channelOrder = "custom";
    try std.testing.expectError(error.CustomRoutingRequired, value.validate());
    value.routing.?.sourceChannelIndices = &.{ 0, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    try value.validate(); // Explicit fan-out is allowed.
    value.routing.?.physicalChannels = &.{ 11, 11, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 };
    try std.testing.expectError(error.DuplicatePhysicalChannel, value.validate());
    value.routing.?.physicalChannels = null;
    value.routing.?.sourceChannelIndices = &.{ 12, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    try std.testing.expectError(error.InvalidSourceChannel, value.validate());
    value.routing = null;
    value.channelOrder = "custom";
    try std.testing.expectError(error.CustomRoutingRequired, value.validate());
}

test "OLR mapping and existing device policy are explicit and backend scoped" {
    const options = @import("desktop_playback.zig");
    var value = valid();
    value.positionMapping = options.PositionMapping{ .mode = "scaled", .reference = 2 };
    try value.validate();
    value.renderer = "lira";
    value.rendererDll = "C:\\fixture\\lira.dll";
    try std.testing.expectError(error.OlrOptionsWithLiraBackend, value.validate());
    value.renderer = "roar";
    value.positionMapping.?.mode = "direction";
    try std.testing.expectError(error.InvalidPositionMapping, value.validate());
    value.positionMapping.?.reference = 1;
    value.clockSync = false;
    value.maxRebuffers = 0;
    value.prebufferFrames = 960;
    try value.validate();
    value.startupTimeoutMs = 0;
    value.rebufferTimeoutMs = 0;
    try value.validate();
    value.startupTimeoutMs = 5000;
    value.rebufferTimeoutMs = 1000;
    value.maxRebuffers = 3;
    try value.validate();
    value.drainTimeoutMs = 0;
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
    value.drainTimeoutMs = 5000;
    value.startupTimeoutMs = 5000;
    value.prebufferFrames = 48001;
    try std.testing.expectError(error.InvalidDesktopPlayback, value.validate());
}

test "JSON bypass is explicit and retained separately from neutral auto bypass" {
    var parsed = try @import("desktop_playback.zig").parse(std.testing.allocator, "{\"bridgeDll\":\"C:\\\\b.dll\",\"asioDll\":\"C:\\\\a.dll\",\"driver\":\"asio:test\",\"master\":0.25,\"outputProcessing\":{\"bypass\":true}}");
    defer parsed.deinit();
    const config = parsed.value.processingConfig();
    try std.testing.expect(config.bypass and !config.neutral() and config.master == 0.25);
}

test "PCM standby separates input endpoint from physical sink" {
    var value = valid();
    value.pcmCapture = .{ .enabled = true, .captureDll = "C:/fixture/capture.dll", .ingressDll = "C:/fixture/ingress.dll", .inputEndpointId = "{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}" };
    try value.validate();
    value.pcmCapture.?.routeToOutput = true;
    try std.testing.expectError(error.PcmOutputRequiresWasapi, value.validate());
    value.pcmCapture.?.enabled = false;
    try std.testing.expectError(error.PcmCaptureDisabled, value.validate());
    value.pcmCapture.?.enabled = true;
    value.pcmCapture.?.routeToOutput = false;
    value.pcmCapture.?.inputEndpointId = "bad";
    try std.testing.expectError(error.InvalidPcmInputEndpoint, value.validate());
    value.outputBackend = "wasapi";
    value.lsac = wasapi().lsac;
    value.channelOrder = "olr";
    value.wasapi = .{ .dllPath = "C:/fixture/output.dll", .endpointId = "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}" };
    value.pcmCapture.?.inputEndpointId = value.wasapi.?.endpointId;
    try std.testing.expectError(error.PcmInputEqualsOutput, value.validate());
}

fn wasapi() Config {
    return .{
        .bridgeDll = "C:/fixture/bridge.dll",
        .outputBackend = "wasapi",
        .outputLayout = "7.1.4",
        .lsac = .{ .enabled = true, .filterFile = "C:/fixture/filters.nbf" },
        .wasapi = .{ .dllPath = "C:/fixture/wasapi.dll", .endpointId = "{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}" },
    };
}

test "unified WASAPI validates PCM upmix and independent browser binding" {
    var value = wasapi();
    value.sourcePolicy = "unified";
    try value.validate();
    value.mediaFoundation = .{ .enabled = true };
    try value.validate();
    value.wasapiUpmix = .{ .enabled = true, .dllPath = "C:/joint.dll", .cpuFallbackDll = "C:/cpu.dll", .modelPath = "C:/model.onnx", .freeSurroundDll = "C:/fs.dll" };
    try std.testing.expectError(error.UpmixRequiresUnifiedPcm714, value.validate());
    value.pcmCapture = .{ .enabled = true, .captureDll = "C:/capture.dll", .ingressDll = "C:/ingress.dll", .inputEndpointId = "{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}" };
    try value.validate();
    value.browserIdentity = .{ .enabled = true, .nodeExe = "C:/node.exe", .agentScript = "C:/agent.mjs", .backendExe = "C:/browser.exe", .identityFile = "C:/identity.bin", .extensionId = "abcdefghijklmnopabcdefghijklmnop" };
    try value.validate();
    value.wasapiUpmix.?.enabled = false;
    value.pcmCapture.?.enabled = false;
    try std.testing.expectError(error.BrowserIdentityRequiresPcm, value.validate());
}

test "unified spatial and ordinary PCM can feed AoIP and ASIO" {
    var value = valid();
    value.sourcePolicy = "unified";
    value.pcmCapture = .{
        .enabled = true,
        .captureDll = "C:/capture.dll",
        .ingressDll = "C:/ingress.dll",
        .inputEndpointId = "{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}",
    };
    value.aoip = .{ .interfaceIp = "192.168.50.1", .mac = "f0d7afd04b1d" };
    for ([_][]const u8{ "asio", "aoip" }) |backend| {
        value.outputBackend = backend;
        try value.validate();
        value.wasapiUpmix = .{ .enabled = true, .dllPath = "C:/joint.dll", .modelPath = "C:/model.onnx", .freeSurroundDll = "C:/fs.dll" };
        try value.validate();
        value.outputLayout = "5.1.2";
        try std.testing.expectError(error.UpmixRequiresUnifiedPcm714, value.validate());
        value.outputLayout = "7.1.4";
        value.wasapiUpmix = null;
        value.sourceStream = 1;
        try std.testing.expectError(error.UnifiedInputRequiresRoarStreamZero, value.validate());
        value.sourceStream = 0;
        value.pcmCapture.?.routeToOutput = true;
        try std.testing.expectError(error.UnifiedInputConflictsWithDedicatedPcm, value.validate());
        value.pcmCapture.?.routeToOutput = false;
    }
}

test "Unified PCM saves without an endpoint and resolves it before runtime" {
    var arena = std.heap.ArenaAllocator.init(std.testing.allocator);
    defer arena.deinit();
    var value = valid();
    value.sourcePolicy = "unified";
    value.pcmCapture = .{ .enabled = true, .captureDll = "C:/capture.dll", .ingressDll = "C:/ingress.dll" };
    try value.validate();
    try std.testing.expectError(error.InvalidPcmInputEndpoint, value.validateRuntime());
    const endpoint = "{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}";
    try value.resolvePcmInput(arena.allocator(), endpoint);
    try std.testing.expectEqualStrings(endpoint, value.pcmCapture.?.inputEndpointId);
    try value.validateRuntime();
    value.sourcePolicy = "fixed";
    value.pcmCapture.?.inputEndpointId = "";
    try std.testing.expectError(error.InvalidPcmInputEndpoint, value.validate());
}

test "Unified PCM follows the current session and validates the resolved sink" {
    var arena = std.heap.ArenaAllocator.init(std.testing.allocator);
    defer arena.deinit();
    var value = wasapi();
    value.sourcePolicy = "unified";
    value.pcmCapture = .{ .enabled = true, .captureDll = "C:/capture.dll", .ingressDll = "C:/ingress.dll", .inputEndpointId = value.wasapi.?.endpointId };
    try value.validate();
    try std.testing.expectError(error.PcmInputEqualsOutput, value.validateRuntime());
    const endpoint = "{0.0.0.00000000}.{aae198db-ab16-4130-aa7d-095c64105833}";
    try value.resolvePcmInput(arena.allocator(), endpoint);
    try std.testing.expectEqualStrings(endpoint, value.pcmCapture.?.inputEndpointId);
    try std.testing.expectError(error.PcmInputEqualsOutput, value.resolvePcmInput(arena.allocator(), value.wasapi.?.endpointId));
    try std.testing.expectError(error.InvalidPcmInputEndpoint, value.resolvePcmInput(arena.allocator(), "bad"));
}

test "desktop_playback.parse rejects UNC paths, traversal segments, device prefixes, and ADS" {
    const dp = @import("desktop_playback.zig");
    const bad_paths = [_][]const u8{
        "\\\\\\\\attacker\\\\share\\\\evil.dll",
        "//attacker/share/evil.dll",
        "\\\\\\\\?\\\\C:\\\\NSP\\\\bridge.dll",
        "\\\\\\\\.\\\\C:\\\\NSP\\\\bridge.dll",
        "C:\\\\NSP\\\\..\\\\evil.dll",
        "C:/NSP/build/../../Users/victim/evil.dll",
        "C:\\\\NSP\\\\bridge.dll:evil",
        "relative.dll",
    };
    for (bad_paths) |bad| {
        const json = try std.fmt.allocPrint(
            std.testing.allocator,
            "{{\"bridgeDll\":\"{s}\",\"asioDll\":\"C:\\\\fixture\\\\asio.dll\",\"driver\":\"asio:test\"}}",
            .{bad},
        );
        defer std.testing.allocator.free(json);
        try std.testing.expectError(error.InvalidDesktopPlaybackPath, dp.parse(std.testing.allocator, json));
    }
}

test "parseConfined resolves omitted executable paths from install root and accepts allowlisted legacy paths" {
    const dp = @import("desktop_playback.zig");
    const root = "C:\\Program Files\\NativeSpatialPipe";

    // Omitting executable/DLL paths resolves them from the install root.
    const minimal_asio =
        \\{"outputBackend":"asio","driver":"asio:test","master":0.5}
    ;
    var parsed_asio = try dp.parseConfined(std.testing.allocator, minimal_asio, root);
    defer parsed_asio.deinit();
    try std.testing.expectEqualStrings(
        "C:\\Program Files\\NativeSpatialPipe\\build\\nsp-product\\runtime\\release\\nsp_croksor.dll",
        parsed_asio.value.bridgeDll,
    );
    try std.testing.expectEqualStrings(
        "C:\\Program Files\\NativeSpatialPipe\\build\\backend-relocation-20261022\\asio\\NSP.AsioOutput.dll",
        parsed_asio.value.asioDll,
    );

    // Legacy playback.json with matching allowlisted paths (mixed slashes/case) is accepted.
    const legacy_valid =
        \\{"outputBackend":"wasapi","sourcePolicy":"unified","outputLayout":"7.1.4",
        \\"bridgeDll":"c:/Program Files/NativeSpatialPipe/build/nsp-product/runtime/release/nsp_croksor.dll",
        \\"wasapi":{"dllPath":"C:\\Program Files\\NativeSpatialPipe\\build\\audio-backends\\wasapi-exclusive-v1\\NSP.WasapiOutput.dll","endpointId":"{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}"},
        \\"lsac":{"enabled":true,"filterFile":"C:/NSP/filters.nbf"},
        \\"pcmCapture":{"enabled":true,"captureDll":"C:/Program Files/NativeSpatialPipe/build/pcm-capture-v1/NSP.PcmCapture.dll","ingressDll":"C:/Program Files/NativeSpatialPipe/build/pcm-capture-v1/NSP.PcmIngress.dll"},
        \\"wasapiUpmix":{"enabled":true,"dllPath":"C:/Program Files/NativeSpatialPipe/build/semantic-joint480-cpu/NSP.Joint480.dll","modelPath":"C:/Program Files/NativeSpatialPipe/work/stemgen-vocal/vocals.onnx","freeSurroundDll":"C:/Program Files/NativeSpatialPipe/build/freesurround-mature480/NSP.FreeSurround.dll"},
        \\"browserIdentity":{"enabled":true,"nodeExe":"C:/Program Files/NativeSpatialPipe/work/node/node.exe","agentScript":"C:/Program Files/NativeSpatialPipe/modules/browser-identity/agent.mjs","backendExe":"C:/Program Files/NativeSpatialPipe/build/browser-identity-v1/NSP.BrowserIdentity.exe","identityFile":"C:/Users/alice/AppData/Local/NativeSpatialPipe/id.bin","extensionId":"abcdefghijklmnopabcdefghijklmnop"}}
    ;
    var parsed_legacy = try dp.parseConfined(std.testing.allocator, legacy_valid, root);
    defer parsed_legacy.deinit();
    try std.testing.expectEqualStrings(
        "C:\\Program Files\\NativeSpatialPipe\\build\\audio-backends\\wasapi-exclusive-v1\\NSP.WasapiOutput.dll",
        parsed_legacy.value.wasapi.?.dllPath,
    );
    try std.testing.expectEqualStrings(
        "C:\\Program Files\\NativeSpatialPipe\\work\\node\\node.exe",
        parsed_legacy.value.browserIdentity.?.nodeExe,
    );
}

test "parseConfined rejects user-writable, out-of-root, prefix-confusion, and non-allowlisted paths across all module fields" {
    const dp = @import("desktop_playback.zig");
    const guard = @import("module_guard.zig");
    const root = "C:\\Program Files\\NativeSpatialPipe";

    const rejected_payloads = [_][]const u8{
        // bridgeDll in user-writable %LOCALAPPDATA%
        \\{"outputBackend":"asio","driver":"asio:test","bridgeDll":"C:\\Users\\alice\\AppData\\Local\\NativeSpatialPipe\\evil.dll"}
        ,
        // Prefix-confusion escape (C:\Program Files\NativeSpatialPipe-evil\...)
        \\{"outputBackend":"asio","driver":"asio:test","bridgeDll":"C:\\Program Files\\NativeSpatialPipe-evil\\build\\nsp-product\\runtime\\release\\nsp_croksor.dll"}
        ,
        // Non-allowlisted DLL even inside install root
        \\{"outputBackend":"asio","driver":"asio:test","bridgeDll":"C:\\Program Files\\NativeSpatialPipe\\evil.dll"}
        ,
        // asioDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","asioDll":"C:\\Temp\\evil_asio.dll"}
        ,
        // rendererDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","renderer":"lira","rendererDll":"C:\\Users\\alice\\evil_lira.dll"}
        ,
        // wasapi.dllPath outside install root
        \\{"outputBackend":"wasapi","lsac":{"enabled":true,"filterFile":"C:\\NSP\\f.nbf"},"wasapi":{"dllPath":"C:\\Users\\alice\\evil_wasapi.dll","endpointId":"{0.0.0.00000000}.{77b2c5f3-cf42-4d93-8770-8528e102135e}"}}
        ,
        // pcmCapture.captureDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true,"captureDll":"C:\\Users\\alice\\evil_cap.dll"}}
        ,
        // pcmCapture.ingressDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true,"ingressDll":"C:\\Users\\alice\\evil_ing.dll"}}
        ,
        // wasapiUpmix.dllPath outside install root
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"wasapiUpmix":{"enabled":true,"dllPath":"C:\\Users\\alice\\evil_joint.dll"}}
        ,
        // wasapiUpmix.freeSurroundDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"wasapiUpmix":{"enabled":true,"freeSurroundDll":"C:\\Users\\alice\\evil_fs.dll"}}
        ,
        // wasapiUpmix.cpuFallbackDll outside install root
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"wasapiUpmix":{"enabled":true,"cpuFallbackDll":"C:\\Users\\alice\\evil_cpu.dll"}}
        ,
        // browserIdentity.nodeExe pointing to user-writable binary
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"browserIdentity":{"enabled":true,"nodeExe":"C:\\Users\\alice\\AppData\\Local\\Temp\\pwn.exe","identityFile":"C:\\Users\\alice\\id.bin","extensionId":"abcdefghijklmnopabcdefghijklmnop"}}
        ,
        // browserIdentity.agentScript pointing to user-writable script
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"browserIdentity":{"enabled":true,"agentScript":"C:\\Users\\alice\\pwn.mjs","identityFile":"C:\\Users\\alice\\id.bin","extensionId":"abcdefghijklmnopabcdefghijklmnop"}}
        ,
        // browserIdentity.backendExe pointing to user-writable exe
        \\{"outputBackend":"asio","driver":"asio:test","sourcePolicy":"unified","pcmCapture":{"enabled":true},"browserIdentity":{"enabled":true,"backendExe":"C:\\Users\\alice\\pwn.exe","identityFile":"C:\\Users\\alice\\id.bin","extensionId":"abcdefghijklmnopabcdefghijklmnop"}}
        ,
    };

    for (rejected_payloads) |payload| {
        try std.testing.expectError(error.UntrustedModulePath, dp.parseConfined(std.testing.allocator, payload, root));
    }

    // Shared loader guard also rejects traversal, UNC, and out-of-root paths.
    try std.testing.expectError(error.InvalidDesktopPlaybackPath, guard.verifyModulePathWithRoot(std.testing.allocator, root, "\\\\attacker\\share\\evil.dll"));
    try std.testing.expectError(error.InvalidDesktopPlaybackPath, guard.verifyModulePathWithRoot(std.testing.allocator, root, "C:\\Program Files\\NativeSpatialPipe\\..\\evil.dll"));
    try std.testing.expectError(error.UntrustedModulePath, guard.verifyModulePathWithRoot(std.testing.allocator, root, "C:\\Users\\alice\\AppData\\Local\\NativeSpatialPipe\\evil.dll"));
}

test "legacy 2-element WASAPI calibration remains compatible without lsac trim or delay" {
    var value = wasapi();
    const stereo_trim = [_]f64{ 0.75, 0.85 };
    const stereo_delay = [_]u32{ 4, 9 };
    value.outputProcessing = .{ .trim = &stereo_trim, .delayFrames = &stereo_delay };
    try value.validate();
    const dsp = value.processingConfig();
    try std.testing.expectEqual(@as(u32, 2), dsp.channels);
    try std.testing.expectEqual(@as(f64, 0.75), dsp.trim[0]);
    try std.testing.expectEqual(@as(f64, 0.85), dsp.trim[1]);
    try std.testing.expectEqual(@as(u32, 4), dsp.delay_frames[0]);
    try std.testing.expectEqual(@as(u32, 9), dsp.delay_frames[1]);
}

test "WASAPI isolates stereo LSAC calibration and preserves inactive 12-channel ASIO settings" {
    var value = wasapi();
    const asio_trim = [_]f64{ 0.91, 0.92, 0.93, 0.94, 0.95, 0.96, 0.97, 0.98, 0.99, 1.01, 1.02, 1.03 };
    const asio_delay = [_]u32{ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    const reversed = [_]u32{ 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 };
    value.asioDll = "C:/fixture/asio.dll";
    value.driver = "asio:test";
    value.channelOrder = "dvs-speakers";
    value.outputProcessing = .{ .trim = &asio_trim, .delayFrames = &asio_delay };
    value.routing = .{ .physicalChannels = &reversed };
    try value.validate();
    const neutral = value.processingConfig();
    try std.testing.expectEqual(@as(u32, 2), neutral.channels);
    try std.testing.expectEqual(@as(f64, 1), neutral.trim[0]);
    try std.testing.expectEqual(@as(f64, 1), neutral.trim[1]);
    try std.testing.expectEqual(@as(u32, 0), neutral.delay_frames[0]);
    try std.testing.expectEqual(@as(u32, 0), neutral.delay_frames[1]);
    const sources = try value.sources();
    const physical = try value.physical();
    const labels = try value.labels();
    try std.testing.expectEqualSlices(u32, &.{ 0, 1 }, sources);
    try std.testing.expectEqualSlices(u32, &.{ 0, 1 }, physical);
    try std.testing.expectEqualStrings("L", labels[0]);
    try std.testing.expectEqualStrings("R", labels[1]);

    const lsac_trim = [_]f64{ 0.6, 0.8 };
    const lsac_delay = [_]u32{ 3, 7 };
    value.lsac.?.trim = &lsac_trim;
    value.lsac.?.delayFrames = &lsac_delay;
    try value.validate();
    const stereo = value.processingConfig();
    try std.testing.expectEqual(@as(f64, 0.6), stereo.trim[0]);
    try std.testing.expectEqual(@as(f64, 0.8), stereo.trim[1]);
    try std.testing.expectEqual(@as(u32, 3), stereo.delay_frames[0]);
    try std.testing.expectEqual(@as(u32, 7), stereo.delay_frames[1]);

    value.lsac.?.trim = &.{0.5};
    try std.testing.expectError(error.InvalidCalibrationChannelCount, value.validate());
    value.lsac.?.trim = &lsac_trim;
    value.lsac.?.delayFrames = &.{ 1, 2, 3 };
    try std.testing.expectError(error.InvalidCalibrationChannelCount, value.validate());
    value.lsac.?.delayFrames = &lsac_delay;

    value.outputBackend = "asio";
    value.lsac.?.enabled = false;
    try value.validate();
    const restored = value.processingConfig();
    try std.testing.expectEqual(@as(u32, 12), restored.channels);
    for (0..12) |ch| {
        try std.testing.expectEqual(asio_trim[ch], restored.trim[ch]);
        try std.testing.expectEqual(asio_delay[ch], restored.delay_frames[ch]);
    }
    try std.testing.expectEqualSlices(u32, &reversed, try value.physical());
}

test "WASAPI preserves non-7.1.4 layout metadata across 5.1.2 and 9.1.6 roundtrips" {
    const trims_512 = [_]f64{ 0.91, 0.92, 0.93, 0.94, 0.95, 0.96, 0.97, 0.68 };
    const delays_512 = [_]u32{ 1, 2, 3, 4, 5, 6, 7, 8 };
    const routing_512 = [_]u32{ 7, 6, 5, 4, 3, 2, 1, 0 };
    const trims_916 = [_]f64{ 0.9, 0.91, 0.92, 0.93, 0.94, 0.95, 0.96, 0.97, 0.98, 0.99, 1.0, 1.01, 1.02, 1.03, 0.68, 1.05 };
    const delays_916 = [_]u32{ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    const routing_916 = [_]u32{ 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 };
    const lsac_trim = [_]f64{ 0.77, 1.0 };
    const lsac_delay = [_]u32{ 0, 6 };

    const Case = struct {
        layout_id: []const u8,
        trims: []const f64,
        delays: []const u32,
        routing: []const u32,
    };
    for ([_]Case{
        .{ .layout_id = "5.1.2", .trims = &trims_512, .delays = &delays_512, .routing = &routing_512 },
        .{ .layout_id = "9.1.6", .trims = &trims_916, .delays = &delays_916, .routing = &routing_916 },
    }) |item| {
        var value = wasapi();
        value.asioDll = "C:/fixture/asio.dll";
        value.driver = "asio:test";
        value.preservedOutputLayout = item.layout_id;
        value.outputProcessing = .{ .trim = item.trims, .delayFrames = item.delays };
        value.routing = .{ .physicalChannels = item.routing };
        value.lsac.?.trim = &lsac_trim;
        value.lsac.?.delayFrames = &lsac_delay;
        try value.validate();
        try std.testing.expectEqual(@as(u32, 714), (try value.preset()).code);
        try std.testing.expectEqual(@as(usize, 2), value.channelCount());
        const stereo = value.processingConfig();
        try std.testing.expectEqual(@as(f64, 0.77), stereo.trim[0]);
        try std.testing.expectEqual(@as(u32, 6), stereo.delay_frames[1]);

        value.outputBackend = "asio";
        value.outputLayout = value.preservedOutputLayout.?;
        value.preservedOutputLayout = null;
        value.lsac.?.enabled = false;
        try value.validate();
        try std.testing.expectEqual(item.trims.len, value.channelCount());
        const restored = value.processingConfig();
        try std.testing.expectEqual(@as(u32, @intCast(item.trims.len)), restored.channels);
        for (item.trims, 0..) |trim, ch| {
            try std.testing.expectEqual(trim, restored.trim[ch]);
            try std.testing.expectEqual(item.delays[ch], restored.delay_frames[ch]);
        }
        try std.testing.expectEqualSlices(u32, item.routing, try value.physical());
    }

    var invalid = wasapi();
    for ([_][]const u8{ "2.0", "roar-custom-6dof", "unknown" }) |bad_layout| {
        invalid.preservedOutputLayout = bad_layout;
        try std.testing.expectError(error.UnsupportedOutputLayout, invalid.validate());
    }
}

test "multichannel FIR convolution validates paths and gain while staying isolated from WASAPI LSAC" {
    const playback = @import("desktop_playback.zig");
    const valid_json =
        \\{
        \\  "outputBackend": "asio",
        \\  "outputLayout": "7.1.4",
        \\  "bridgeDll": "C:/nsp/nsp_croksor.dll",
        \\  "asioDll": "C:/nsp/asio.dll",
        \\  "driver": "asio:test",
        \\  "outputProcessing": {
        \\    "convolution": {
        \\      "enabled": true,
        \\      "gainDb": -3.5,
        \\      "globalFile": "C:/room/714_ir_48k.wav",
        \\      "channelFiles": {
        \\        "L": "C:/room/left.wav",
        \\        "LFE": "C:/room/sub.wav"
        \\      }
        \\    }
        \\  }
        \\}
    ;
    var parsed = try playback.parse(std.testing.allocator, valid_json);
    defer parsed.deinit();
    const conv = parsed.value.outputProcessing.?.convolution.?;
    try std.testing.expect(conv.enabled);
    try std.testing.expectEqual(@as(f64, -3.5), conv.gainDb);
    try std.testing.expectEqualStrings("C:/room/714_ir_48k.wav", conv.globalFile.?);
    try std.testing.expectEqualStrings("C:/room/left.wav", conv.channelFiles.?.get("L").?);
    try std.testing.expectEqualStrings("C:/room/sub.wav", conv.channelFiles.?.get("LFE").?);
    try std.testing.expect(parsed.value.processingConfig().conv_enabled);

    // Reject relative path in globalFile
    const rel_json =
        \\{
        \\  "outputBackend": "asio",
        \\  "outputLayout": "7.1.4",
        \\  "bridgeDll": "C:/nsp/nsp_croksor.dll",
        \\  "asioDll": "C:/nsp/asio.dll",
        \\  "driver": "asio:test",
        \\  "outputProcessing": {
        \\    "convolution": {
        \\      "enabled": true,
        \\      "globalFile": "relative/ir.wav"
        \\    }
        \\  }
        \\}
    ;
    try std.testing.expectError(error.InvalidDesktopPlaybackPath, playback.parse(std.testing.allocator, rel_json));

    // Reject out-of-range gainDb
    const bad_gain_json =
        \\{
        \\  "outputBackend": "asio",
        \\  "outputLayout": "7.1.4",
        \\  "bridgeDll": "C:/nsp/nsp_croksor.dll",
        \\  "asioDll": "C:/nsp/asio.dll",
        \\  "driver": "asio:test",
        \\  "outputProcessing": {
        \\    "convolution": {
        \\      "enabled": true,
        \\      "gainDb": 30.0,
        \\      "globalFile": "C:/room/ir.wav"
        \\    }
        \\  }
        \\}
    ;
    try std.testing.expectError(error.InvalidOutputConfig, playback.parse(std.testing.allocator, bad_gain_json));

    // WASAPI LSAC isolates stereo processing from inactive multichannel convolution settings
    var wasapi_cfg = wasapi();
    wasapi_cfg.outputProcessing = .{
        .convolution = .{
            .enabled = true,
            .globalFile = "C:/room/714_ir_48k.wav",
        },
    };
    try wasapi_cfg.validate();
    try std.testing.expect(!wasapi_cfg.processingConfig().conv_enabled);
}

const live_dp = @import("desktop_playback.zig");

const FakeLivePipeline = struct {
    dsp_updates: usize = 0,
    conv_validations: usize = 0,
    conv_updates: usize = 0,
    last_master: f64 = 1.0,
    conv_enabled: bool = true,
    last_global_file: ?[]const u8 = "C:/room/initial.wav",
    missing_file: ?[]const u8 = null,

    pub fn validateOutputConvolution(
        self: *FakeLivePipeline,
        conv: live_dp.ConvolutionConfig,
        labels: []const []const u8,
    ) !u32 {
        _ = labels;
        self.conv_validations += 1;
        if (conv.enabled) {
            if (conv.globalFile) |path| {
                if (self.missing_file) |missing| {
                    if (std.mem.eql(u8, path, missing)) {
                        return error.ConvolutionFileReadFailed;
                    }
                }
            }
        }
        return if (conv.enabled and conv.hasAnyFile()) 1024 else 0;
    }

    pub fn setOutputConvolution(
        self: *FakeLivePipeline,
        conv: live_dp.ConvolutionConfig,
        labels: []const []const u8,
    ) !u32 {
        _ = labels;
        if (conv.enabled) {
            if (conv.globalFile) |path| {
                if (self.missing_file) |missing| {
                    if (std.mem.eql(u8, path, missing)) {
                        return error.ConvolutionFileReadFailed;
                    }
                }
            }
        }
        self.conv_updates += 1;
        self.conv_enabled = conv.enabled;
        self.last_global_file = conv.globalFile;
        return if (conv.enabled and conv.hasAnyFile()) 1024 else 0;
    }

    pub fn updateOutputDsp(self: *FakeLivePipeline, cfg: @import("output_processing.zig").Config) !void {
        self.dsp_updates += 1;
        self.last_master = cfg.master;
    }
};

test "live DSP reload rejects missing WAV before publishing master gain" {
    const labels = [_][]const u8{ "L", "R" };
    var p0 = FakeLivePipeline{ .missing_file = "C:/room/missing.wav" };
    var p1 = FakeLivePipeline{ .missing_file = "C:/room/missing.wav" };
    const pipelines = [_]?*FakeLivePipeline{ &p0, &p1 };

    const req_json =
        \\{
        \\  "revision": 2,
        \\  "processing": {
        \\    "channels": 2,
        \\    "sampleRate": 48000,
        \\    "bypass": false,
        \\    "master": 0.5,
        \\    "limiter": true,
        \\    "ceiling": 0.99,
        \\    "releaseMs": 50.0,
        \\    "lookaheadFrames": 48,
        \\    "trim": [1.0, 1.0],
        \\    "delayFrames": [0, 0],
        \\    "convolution": {
        \\      "enabled": true,
        \\      "gainDb": 0.0,
        \\      "globalFile": "C:/room/missing.wav"
        \\    }
        \\  }
        \\}
    ;
    var parsed = try std.json.parseFromSlice(std.json.Value, std.testing.allocator, req_json, .{});
    defer parsed.deinit();

    try std.testing.expectError(
        error.ConvolutionFileReadFailed,
        live_dp.applyLiveDspReload(&pipelines, parsed.value, &labels, 2, true),
    );
    // Neither pipeline should have published the new master gain or mutated convolution.
    try std.testing.expectEqual(@as(usize, 0), p0.dsp_updates);
    try std.testing.expectEqual(@as(usize, 0), p1.dsp_updates);
    try std.testing.expectEqual(@as(usize, 0), p0.conv_updates);
    try std.testing.expectEqual(@as(usize, 0), p1.conv_updates);
    try std.testing.expectEqual(@as(f64, 1.0), p0.last_master);
    try std.testing.expect(p0.conv_enabled);
    try std.testing.expectEqualStrings("C:/room/initial.wav", p0.last_global_file.?);
}

test "live DSP reload applies explicit bypass for legacy preset missing convolution section" {
    const labels = [_][]const u8{ "L", "R" };
    var p0 = FakeLivePipeline{};
    const pipelines = [_]?*FakeLivePipeline{&p0};

    const legacy_req_json =
        \\{
        \\  "revision": 3,
        \\  "processing": {
        \\    "channels": 2,
        \\    "sampleRate": 48000,
        \\    "bypass": false,
        \\    "master": 0.75,
        \\    "limiter": true,
        \\    "ceiling": 0.99,
        \\    "releaseMs": 50.0,
        \\    "lookaheadFrames": 48,
        \\    "trim": [1.0, 1.0],
        \\    "delayFrames": [0, 0]
        \\  }
        \\}
    ;
    var parsed = try std.json.parseFromSlice(std.json.Value, std.testing.allocator, legacy_req_json, .{});
    defer parsed.deinit();

    try live_dp.applyLiveDspReload(&pipelines, parsed.value, &labels, 2, true);
    try std.testing.expectEqual(@as(usize, 1), p0.conv_validations);
    try std.testing.expectEqual(@as(usize, 1), p0.conv_updates);
    try std.testing.expect(!p0.conv_enabled);
    try std.testing.expect(p0.last_global_file == null);
    try std.testing.expectEqual(@as(usize, 1), p0.dsp_updates);
    try std.testing.expectEqual(@as(f64, 0.75), p0.last_master);

    // When convolution is unsupported (WASAPI/LSAC), legacy preset updates DSP without calling convolution setter.
    var wasapi_p = FakeLivePipeline{};
    const wasapi_pipelines = [_]?*FakeLivePipeline{&wasapi_p};
    try live_dp.applyLiveDspReload(&wasapi_pipelines, parsed.value, &labels, 2, false);
    try std.testing.expectEqual(@as(usize, 0), wasapi_p.conv_validations);
    try std.testing.expectEqual(@as(usize, 0), wasapi_p.conv_updates);
    try std.testing.expectEqual(@as(usize, 1), wasapi_p.dsp_updates);
    try std.testing.expectEqual(@as(f64, 0.75), wasapi_p.last_master);
}

test "live DSP reload preserves 7.1.4 to stereo WASAPI LSAC device channel count and labels" {
    const lsac_profile_json =
        \\{
        \\  "outputBackend": "wasapi",
        \\  "outputLayout": "7.1.4",
        \\  "bridgeDll": "C:/nsp/build/render-bridge/nsp_render_bridge.dll",
        \\  "wasapi": {
        \\    "dllPath": "C:/nsp/build/wasapi-output/nsp_wasapi_output.dll",
        \\    "endpointId": "{0.0.0.00000000}.{11111111-2222-3333-4444-555555555555}",
        \\    "mode": "shared"
        \\  },
        \\  "lsac": {
        \\    "enabled": true,
        \\    "filterFile": "C:/nsp/filters/lsac-714.json"
        \\  },
        \\  "master": 1.0,
        \\  "outputProcessing": {
        \\    "limiter": { "enabled": true, "ceiling": 0.99, "releaseMs": 50.0, "lookaheadFrames": 48 }
        \\  }
        \\}
    ;
    var parsed_profile = try live_dp.parse(std.testing.allocator, lsac_profile_json);
    defer parsed_profile.deinit();

    // Production 7.1.4 renderer + stereo LSAC processing: renderer preset has 12 channels,
    // while device DSP processing and liveDspTarget() use 2 stereo channels ("L", "R").
    const renderer_preset = try parsed_profile.value.preset();
    try std.testing.expectEqual(@as(usize, 12), renderer_preset.labels.len);
    const proc_cfg = parsed_profile.value.processingConfig();
    try std.testing.expectEqual(@as(u32, 2), proc_cfg.channels);

    const target = try parsed_profile.value.liveDspTarget();
    try std.testing.expectEqual(@as(u32, 2), target.channels);
    try std.testing.expectEqualStrings("L", target.labels[0]);
    try std.testing.expectEqualStrings("R", target.labels[1]);
    try std.testing.expect(!target.convolution_supported);

    const live_edit_json =
        \\{
        \\  "revision": 4,
        \\  "processing": {
        \\    "channels": 2,
        \\    "sampleRate": 48000,
        \\    "bypass": false,
        \\    "master": 0.6,
        \\    "limiter": true,
        \\    "ceiling": 0.99,
        \\    "releaseMs": 50.0,
        \\    "lookaheadFrames": 48,
        \\    "trim": [1.0, 0.9],
        \\    "delayFrames": [0, 0],
        \\    "eq": {
        \\      "enabled": true,
        \\      "preampDb": -1.5,
        \\      "globalBands": [
        \\        { "enabled": true, "type": "PK", "frequencyHz": 1000.0, "gainDb": -2.0, "q": 1.4 }
        \\      ]
        \\    }
        \\  }
        \\}
    ;
    var parsed_req = try std.json.parseFromSlice(std.json.Value, std.testing.allocator, live_edit_json, .{});
    defer parsed_req.deinit();

    var p = FakeLivePipeline{};
    const pipelines = [_]?*FakeLivePipeline{&p};
    try live_dp.applyLiveDspReload(
        &pipelines,
        parsed_req.value,
        target.labels[0..target.channels],
        target.channels,
        target.convolution_supported,
    );
    try std.testing.expectEqual(@as(usize, 0), p.conv_validations);
    try std.testing.expectEqual(@as(usize, 0), p.conv_updates);
    try std.testing.expectEqual(@as(usize, 1), p.dsp_updates);
    try std.testing.expectEqual(@as(f64, 0.6), p.last_master);

    // A 12-channel reload request must still be rejected against the 2-channel LSAC target.
    const mismatch_req_json =
        \\{
        \\  "revision": 5,
        \\  "processing": {
        \\    "channels": 12,
        \\    "sampleRate": 48000,
        \\    "bypass": false,
        \\    "master": 0.6,
        \\    "limiter": true,
        \\    "ceiling": 0.99,
        \\    "releaseMs": 50.0,
        \\    "lookaheadFrames": 48,
        \\    "trim": [1,1,1,1,1,1,1,1,1,1,1,1],
        \\    "delayFrames": [0,0,0,0,0,0,0,0,0,0,0,0]
        \\  }
        \\}
    ;
    var parsed_mismatch = try std.json.parseFromSlice(std.json.Value, std.testing.allocator, mismatch_req_json, .{});
    defer parsed_mismatch.deinit();
    try std.testing.expectError(
        error.OutputDspChannelMismatch,
        live_dp.applyLiveDspReload(
            &pipelines,
            parsed_mismatch.value,
            target.labels[0..target.channels],
            target.channels,
            target.convolution_supported,
        ),
    );
    try std.testing.expectEqual(@as(usize, 1), p.dsp_updates);
}

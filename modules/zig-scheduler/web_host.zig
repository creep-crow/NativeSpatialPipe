//! HTTP configuration, status, and live DSP reload. Never starts/stops sessions.
const std = @import("std");
const u = @import("common.zig");
const backend = @import("backend.zig");
const playback = @import("desktop_playback.zig");
const presets = @import("presets.zig");
const http_request = @import("http_request.zig");
const module_guard = @import("module_guard.zig");
const SocketIO = @import("socket_io.zig").SocketIO;
const c = @cImport({
    @cDefine("_WIN32_WINNT", "0x0A00");
    @cDefine("UNICODE", "1");
    @cDefine("_UNICODE", "1");
    @cInclude("../fsa-integration/native/web_contract.h");
});
const a = u.a;
// Predefined registry handles are tagged integers, not aligned HKEY objects.
extern "advapi32" fn RegOpenKeyExW(key: ?*anyopaque, subkey: [*:0]const u16, options: u32, access: u32, result: *c.HKEY) callconv(std.os.windows.WINAPI) c_long;

const ComGuid = extern struct {
    data1: u32,
    data2: u16,
    data3: u16,
    data4: [8]u8,
};
const PropertyKey = extern struct {
    fmtid: ComGuid,
    pid: u32,
};
const PropVariant = extern struct {
    vt: u16 = 0,
    wReserved1: u16 = 0,
    wReserved2: u16 = 0,
    wReserved3: u16 = 0,
    pwszVal: ?[*:0]u16 = null,
    _pad: u64 = 0,
};
const IPropertyStore = extern struct {
    vtbl: *const Vtbl,
    const Vtbl = extern struct {
        queryInterface: *const anyopaque,
        addRef: *const anyopaque,
        release: *const fn (*IPropertyStore) callconv(std.os.windows.WINAPI) u32,
        getCount: *const anyopaque,
        getAt: *const anyopaque,
        getValue: *const fn (*IPropertyStore, *const PropertyKey, *PropVariant) callconv(std.os.windows.WINAPI) i32,
    };
};
const IMMDevice = extern struct {
    vtbl: *const Vtbl,
    const Vtbl = extern struct {
        queryInterface: *const anyopaque,
        addRef: *const anyopaque,
        release: *const fn (*IMMDevice) callconv(std.os.windows.WINAPI) u32,
        // Activate is intentionally opaque: /api/web/endpoints is strictly read-only
        // and must never activate IAudioClient or disturb running playback.
        activate: *const anyopaque,
        openPropertyStore: *const fn (*IMMDevice, u32, *?*IPropertyStore) callconv(std.os.windows.WINAPI) i32,
        getId: *const fn (*IMMDevice, *?[*:0]u16) callconv(std.os.windows.WINAPI) i32,
    };
};
const IMMDeviceCollection = extern struct {
    vtbl: *const Vtbl,
    const Vtbl = extern struct {
        queryInterface: *const anyopaque,
        addRef: *const anyopaque,
        release: *const fn (*IMMDeviceCollection) callconv(std.os.windows.WINAPI) u32,
        getCount: *const fn (*IMMDeviceCollection, *u32) callconv(std.os.windows.WINAPI) i32,
        item: *const fn (*IMMDeviceCollection, u32, *?*IMMDevice) callconv(std.os.windows.WINAPI) i32,
    };
};
const IMMDeviceEnumerator = extern struct {
    vtbl: *const Vtbl,
    const Vtbl = extern struct {
        queryInterface: *const anyopaque,
        addRef: *const anyopaque,
        release: *const fn (*IMMDeviceEnumerator) callconv(std.os.windows.WINAPI) u32,
        enumAudioEndpoints: *const fn (*IMMDeviceEnumerator, u32, u32, *?*IMMDeviceCollection) callconv(std.os.windows.WINAPI) i32,
        getDefaultAudioEndpoint: *const fn (*IMMDeviceEnumerator, u32, u32, *?*IMMDevice) callconv(std.os.windows.WINAPI) i32,
    };
};
const CLSID_MMDeviceEnumerator = ComGuid{
    .data1 = 0xbcde0395,
    .data2 = 0xe52f,
    .data3 = 0x467c,
    .data4 = .{ 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e },
};
const IID_IMMDeviceEnumerator = ComGuid{
    .data1 = 0xa95664d2,
    .data2 = 0x9614,
    .data3 = 0x4f35,
    .data4 = .{ 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 },
};
const PKEY_Device_FriendlyName = PropertyKey{
    .fmtid = .{
        .data1 = 0xa45c254e,
        .data2 = 0xdf1c,
        .data3 = 0x4efd,
        .data4 = .{ 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 },
    },
    .pid = 14,
};
extern "ole32" fn CoInitializeEx(pvReserved: ?*anyopaque, dwCoInit: u32) callconv(std.os.windows.WINAPI) i32;
extern "ole32" fn CoUninitialize() callconv(std.os.windows.WINAPI) void;
extern "ole32" fn CoCreateInstance(rclsid: *const ComGuid, pUnkOuter: ?*anyopaque, dwClsContext: u32, riid: *const ComGuid, ppv: *?*anyopaque) callconv(std.os.windows.WINAPI) i32;
extern "ole32" fn CoTaskMemFree(pv: ?*anyopaque) callconv(std.os.windows.WINAPI) void;
extern "ole32" fn PropVariantClear(pvar: *PropVariant) callconv(std.os.windows.WINAPI) i32;
const Context = struct { root: []const u8, home: []const u8, ini: []const u8, port: u16, token: []const u8, owner: u32, language: []const u8 = "en", isolated_preview: bool = false };

fn send(stream: std.net.Stream, code: u16, value: anytype) !void {
    const bytes = try u.json(value);
    defer a.free(bytes);
    try backend.sendResponse(stream, code, "application/json; charset=utf-8", bytes);
}
fn revision(bytes: ?[]const u8) [64]u8 {
    var digest: [32]u8 = undefined;
    std.crypto.hash.sha2.Sha256.hash(bytes orelse "<missing>", &digest, .{});
    return std.fmt.bytesToHex(digest, .lower);
}
fn iniPlayback(ctx: Context) ![]u8 {
    const path = try u.wide(ctx.ini);
    defer a.free(path);
    var result: [32768]u16 = undefined;
    const count = c.GetPrivateProfileStringW(std.unicode.utf8ToUtf16LeStringLiteral("NSP"), std.unicode.utf8ToUtf16LeStringLiteral("PlaybackConfig"), std.unicode.utf8ToUtf16LeStringLiteral(""), &result, result.len, path.ptr);
    if (count == result.len - 1) return error.ConfigPathTooLong;
    if (count > 0) {
        const text = try std.unicode.utf16LeToUtf8Alloc(a, result[0..count]);
        errdefer a.free(text);
        if (!std.fs.path.isAbsolute(text)) return error.InvalidConfigPath;
        const legacy = try u.join(&.{ std.fs.path.dirname(ctx.ini) orelse return error.InvalidConfigPath, "playback.json" });
        defer a.free(legacy);
        const normalized = try std.fs.path.resolve(a, &.{text});
        defer a.free(normalized);
        const old = try std.fs.path.resolve(a, &.{legacy});
        defer a.free(old);
        if (!std.ascii.eqlIgnoreCase(normalized, old)) return text;
        a.free(text);
    }
    return u.join(&.{ ctx.home, "playback.json" });
}
fn migratePlayback(ctx: Context) !void {
    const target = try iniPlayback(ctx);
    defer a.free(target);
    const default = try u.join(&.{ ctx.home, "playback.json" });
    defer a.free(default);
    if (!std.mem.eql(u8, target, default) or u.exists(target)) return;
    const legacy = try u.join(&.{ std.fs.path.dirname(ctx.ini) orelse return error.InvalidConfigPath, "playback.json" });
    defer a.free(legacy);
    const bytes = u.read(legacy) catch |err| switch (err) {
        error.FileNotFound => return,
        else => return err,
    };
    defer a.free(bytes);
    if (playback.parseConfined(a, bytes, ctx.root)) |parsed| {
        parsed.deinit();
    } else |err| if (err == error.UntrustedModulePath) {
        std.debug.print("Warning: legacy playback.json contains module paths outside the install root; elevated runtime will reject untrusted module paths\n", .{});
    }
    // Preserve even malformed JSON for repair through the existing API. Never
    // delete the source or replace an existing user configuration.
    try std.fs.cwd().makePath(ctx.home);
    var nonce: [8]u8 = undefined;
    std.crypto.random.bytes(&nonce);
    const temp = try u.fmt("{s}.migrate-{s}", .{ target, std.fmt.fmtSliceHexLower(&nonce) });
    defer a.free(temp);
    defer u.remove(temp);
    try u.write(temp, bytes);
    const from = try u.wide(temp);
    defer a.free(from);
    const to = try u.wide(target);
    defer a.free(to);
    if (c.MoveFileExW(from.ptr, to.ptr, c.MOVEFILE_WRITE_THROUGH) == 0) {
        const code = c.GetLastError();
        if (code != c.ERROR_FILE_EXISTS and code != c.ERROR_ALREADY_EXISTS) return error.PlaybackMigrationFailed;
    }
}
fn configPath(ctx: Context, id: []const u8) ![]u8 {
    if (std.mem.eql(u8, id, "playback")) return iniPlayback(ctx);
    if (std.mem.eql(u8, id, "backend")) return u.join(&.{ ctx.home, "config.json" });
    return error.UnknownConfiguration;
}
fn validate(ctx: Context, id: []const u8, bytes: []const u8) !void {
    if (std.mem.eql(u8, id, "playback")) {
        var parsed = try playback.parseConfined(a, bytes, ctx.root);
        parsed.deinit();
    } else if (std.mem.eql(u8, id, "backend")) {
        var parsed = try std.json.parseFromSlice(backend.Config, a, bytes, .{ .allocate = .alloc_always });
        defer parsed.deinit();
        if (parsed.value.version != 1 or !backend.validFormat(parsed.value.spatialFormat)) return error.InvalidConfig;
    } else return error.UnknownConfiguration;
}
fn defaultPlayback(ctx: Context) ![]u8 {
    const bridge = try u.join(&.{ ctx.root, module_guard.defaultRelativePath(.bridge_dll) });
    defer a.free(bridge);
    const asio = try u.join(&.{ ctx.root, module_guard.defaultRelativePath(.asio_dll) });
    defer a.free(asio);
    const lira = try u.join(&.{ ctx.root, module_guard.defaultRelativePath(.renderer_dll) });
    defer a.free(lira);
    return u.json(playback.Config{ .bridgeDll = bridge, .asioDll = asio, .rendererDll = lira, .driver = "" });
}
fn installedFile(allocator: std.mem.Allocator, root: []const u8, relative: []const u8) !?[]const u8 {
    const path = try std.fs.path.join(allocator, &.{ root, relative });
    const file = std.fs.cwd().openFile(path, .{}) catch return null;
    defer file.close();
    return if ((try file.stat()).kind == .file) path else null;
}
const FormDefaults = struct {
    pcmCapture: struct { captureDll: ?[]const u8, ingressDll: ?[]const u8, inputEndpointId: ?[]const u8 },
    wasapiUpmix: struct { dllPath: ?[]const u8, modelPath: ?[]const u8, freeSurroundDll: ?[]const u8, cpuFallbackDll: ?[]const u8 },
};
fn formDefaults(ctx: Context, allocator: std.mem.Allocator) !FormDefaults {
    var endpoint: ?[]const u8 = null;
    if (fsaSnapshot(ctx)) |snapshot| {
        if (c.GetTickCount64() -| snapshot.observedMs <= 10000) {
            const id = try std.unicode.utf16LeToUtf8Alloc(allocator, std.mem.sliceTo(&snapshot.endpoint, 0));
            if (playback.validRenderEndpoint(id)) endpoint = id;
        }
    }
    return .{
        .pcmCapture = .{
            .captureDll = try installedFile(allocator, ctx.root, module_guard.defaultRelativePath(.pcm_capture_dll)),
            .ingressDll = try installedFile(allocator, ctx.root, module_guard.defaultRelativePath(.pcm_ingress_dll)),
            .inputEndpointId = endpoint,
        },
        .wasapiUpmix = .{
            .dllPath = try installedFile(allocator, ctx.root, module_guard.defaultRelativePath(.upmix_dll)),
            .modelPath = try installedFile(allocator, ctx.root, module_guard.defaultRelativePath(.upmix_model)),
            .freeSurroundDll = try installedFile(allocator, ctx.root, module_guard.defaultRelativePath(.upmix_free_surround_dll)),
            .cpuFallbackDll = null,
        },
    };
}
const ValidationErrorDetail = struct {
    code: []const u8,
    field: ?[]const u8 = null,
    expected: []const u8,
};
fn validIpv4(text: []const u8, allow_loopback: bool) bool {
    var parts = std.mem.splitScalar(u8, text, '.');
    var octets: [4]u8 = undefined;
    for (&octets) |*v| {
        const part = parts.next() orelse return false;
        v.* = std.fmt.parseInt(u8, part, 10) catch return false;
    }
    if (parts.next() != null) return false;
    if (octets[0] == 0 or octets[0] >= 224) return false;
    if (!allow_loopback and octets[0] == 127) return false;
    return true;
}
fn validAbsPath(path: []const u8) bool {
    module_guard.validateSafeDrivePath(path) catch return false;
    return true;
}
fn describePlaybackError(allocator: std.mem.Allocator, err: anyerror, bytes: ?[]const u8) ValidationErrorDetail {
    const code = @errorName(err);
    var parsed_cfg: ?std.json.Parsed(playback.Config) = if (bytes) |raw| blk: {
        const json = if (std.mem.startsWith(u8, raw, "\xef\xbb\xbf")) raw[3..] else raw;
        break :blk std.json.parseFromSlice(playback.Config, allocator, json, .{ .allocate = .alloc_always }) catch null;
    } else null;
    defer if (parsed_cfg) |*p| p.deinit();

    if (err == error.UnifiedInputRequired) return .{ .code = code, .field = "sourcePolicy", .expected = "unified" };
    if (err == error.ReservedCustomLayoutNotReady or err == error.UnsupportedOutputLayout) return .{ .code = code, .field = "outputLayout", .expected = "5.1.2 | 5.1.4 | 7.1.2 | 7.1.4 | 7.1.6 | 9.1.4 | 9.1.6" };
    if (err == error.InvalidRendererMode or err == error.RoarOptionsWithLiraBackend) return .{ .code = code, .field = "renderer", .expected = "roar | lira" };
    if (err == error.ConflictingLsacConfig or err == error.LsacFilterRequired or err == error.LsacAdapterRequired) return .{ .code = code, .field = "lsac.filterFile", .expected = "Absolute path to LSAC FIR filter file with WASAPI 7.1.4" };
    if (err == error.LsacRequires714Wasapi) return .{ .code = code, .field = "outputLayout", .expected = "7.1.4 with outputBackend=wasapi" };
    if (err == error.UpmixRequiresUnifiedPcm714) return .{ .code = code, .field = "wasapiUpmix.enabled", .expected = "sourcePolicy=unified, pcmCapture.enabled=true, outputLayout=7.1.4" };
    if (err == error.UpmixPathRequired) {
        if (parsed_cfg) |p| {
            if (p.value.wasapiUpmix) |upmix| {
                if (upmix.dllPath == null) return .{ .code = code, .field = "wasapiUpmix.dllPath", .expected = "Absolute path to Joint DLL" };
                if (upmix.modelPath == null) return .{ .code = code, .field = "wasapiUpmix.modelPath", .expected = "Absolute path to model file" };
                if (upmix.freeSurroundDll == null) return .{ .code = code, .field = "wasapiUpmix.freeSurroundDll", .expected = "Absolute path to FreeSurround DLL" };
            }
        }
        return .{ .code = code, .field = "wasapiUpmix.dllPath", .expected = "Absolute paths for Joint DLL, model file, and FreeSurround DLL" };
    }
    if (err == error.InvalidSourcePolicy or err == error.UnifiedInputRequiresRoarStreamZero or err == error.UnifiedInputConflictsWithDedicatedPcm or err == error.WasapiRequiresFixedSource) {
        return .{ .code = code, .field = "sourcePolicy", .expected = "fixed | active | unified" };
    }
    if (err == error.InvalidOutputBackend or err == error.PcmOutputRequiresWasapi) return .{ .code = code, .field = "outputBackend", .expected = "asio | aoip | wasapi" };
    if (err == error.AoipConfigRequired) return .{ .code = code, .field = "aoip.interfaceIp", .expected = "AoIP network settings required when outputBackend=aoip" };
    if (err == error.AoipRequires48000) return .{ .code = code, .field = "sampleRate", .expected = "48000" };
    if (err == error.WasapiConfigRequired or err == error.InvalidWasapiEndpoint) return .{ .code = code, .field = "wasapi.endpointId", .expected = "{0.0.0.00000000}.{GUID}" };
    if (err == error.InvalidWasapiMode) return .{ .code = code, .field = "wasapi.mode", .expected = "shared | exclusive" };
    if (err == error.InvalidWasapiPeriod) return .{ .code = code, .field = "wasapi.periodFrames", .expected = "128..1920" };
    if (err == error.WasapiRequiresLsac48000) return .{ .code = code, .field = "sampleRate", .expected = "48000 with LSAC enabled" };
    if (err == error.InvalidPcmInputEndpoint or err == error.PcmInputEqualsOutput) return .{ .code = code, .field = "pcmCapture.inputEndpointId", .expected = "Valid WASAPI render endpoint ID distinct from output endpoint" };
    if (err == error.PcmCaptureDisabled or err == error.BrowserIdentityRequiresPcm) return .{ .code = code, .field = "pcmCapture.enabled", .expected = "true" };
    if (err == error.CustomRoutingRequired or err == error.InvalidSourceChannelCount or err == error.CustomRoutingNeedsCustomOrder or err == error.DvsOrderRequires714 or err == error.UnknownOutputOrder) {
        return .{ .code = code, .field = "channelOrder", .expected = "olr | dvs-speakers (7.1.4 only) | custom" };
    }
    if (err == error.InvalidSourceChannel) {
        if (parsed_cfg) |p| {
            const count: usize = if (p.value.lsacEnabled()) 2 else if (p.value.preset()) |pr| pr.labels.len else |_| 12;
            if (p.value.routing) |route| {
                if (route.sourceChannelIndices) |indices| {
                    for (indices, 0..) |idx, i| {
                        if (idx >= count) {
                            const field = std.fmt.allocPrint(allocator, "routing.sourceChannelIndices.{d}", .{i}) catch "channelOrder";
                            return .{ .code = code, .field = field, .expected = "0..(channelCount-1)" };
                        }
                    }
                }
            }
        }
        return .{ .code = code, .field = "channelOrder", .expected = "0..(channelCount-1)" };
    }
    if (err == error.InvalidPhysicalChannelCount) return .{ .code = code, .field = "routing.physicalChannels.0", .expected = "One physical channel per layout channel" };
    if (err == error.InvalidPhysicalChannel) {
        if (parsed_cfg) |p| {
            if (p.value.routing) |route| {
                if (route.physicalChannels) |indices| {
                    for (indices, 0..) |idx, i| {
                        if (idx > 255) {
                            const field = std.fmt.allocPrint(allocator, "routing.physicalChannels.{d}", .{i}) catch "routing.physicalChannels.0";
                            return .{ .code = code, .field = field, .expected = "1..256" };
                        }
                    }
                }
            }
        }
        return .{ .code = code, .field = "routing.physicalChannels.0", .expected = "1..256" };
    }
    if (err == error.DuplicatePhysicalChannel) {
        if (parsed_cfg) |p| {
            if (p.value.routing) |route| {
                if (route.physicalChannels) |indices| {
                    for (indices, 0..) |idx, i| {
                        for (indices[0..i]) |prev| {
                            if (prev == idx) {
                                const field = std.fmt.allocPrint(allocator, "routing.physicalChannels.{d}", .{i}) catch "routing.physicalChannels.0";
                                return .{ .code = code, .field = field, .expected = "Unique 1-based physical channel per output slot" };
                            }
                        }
                    }
                }
            }
        }
        return .{ .code = code, .field = "routing.physicalChannels.0", .expected = "Unique 1-based physical channel per output slot" };
    }
    if (err == error.InvalidCalibrationChannelCount) {
        const prefix = if (parsed_cfg != null and std.mem.eql(u8, parsed_cfg.?.value.outputBackend, "wasapi")) "lsac.trim.0" else "outputProcessing.trim.0";
        return .{ .code = code, .field = prefix, .expected = "Calibration channel count must match output layout" };
    }
    if (err == error.OlrOptionsWithLiraBackend) return .{ .code = code, .field = "positionMapping.mode", .expected = "Only valid when renderer=roar" };
    if (err == error.InvalidPositionMapping) {
        if (parsed_cfg) |p| {
            if (p.value.positionMapping) |mapping| {
                if (!std.mem.eql(u8, mapping.mode, "scaled") and !std.mem.eql(u8, mapping.mode, "direction")) {
                    return .{ .code = code, .field = "positionMapping.mode", .expected = "scaled | direction" };
                }
            }
        }
        return .{ .code = code, .field = "positionMapping.reference", .expected = "> 0 (must be 1 when mode=direction)" };
    }
    if (err == error.InvalidVirtualBass) {
        if (parsed_cfg) |p| {
            if (p.value.virtualBass()) |bass| {
                if (!std.math.isFinite(bass.amount) or bass.amount < 0 or bass.amount > 0.5) {
                    return .{ .code = code, .field = "lsac.virtualBass.amount", .expected = "0..0.5" };
                }
            }
        }
        return .{ .code = code, .field = "lsac.virtualBass.highpassHz", .expected = "0 or 80..180" };
    }
    if (err == error.InvalidAoipIp) {
        if (parsed_cfg) |p| {
            if (p.value.aoip) |aoip| {
                const master = std.mem.trim(u8, aoip.masterIp, " \t\r\n");
                if (master.len != 0 and !validIpv4(master, true)) {
                    return .{ .code = code, .field = "aoip.masterIp", .expected = "Valid unicast IPv4 or empty" };
                }
            }
        }
        return .{ .code = code, .field = "aoip.interfaceIp", .expected = "Valid non-loopback unicast IPv4" };
    }
    if (err == error.InvalidAoipConfig) {
        if (parsed_cfg) |p| {
            if (p.value.aoip) |aoip| {
                if (aoip.txLatencyUs < 250 or aoip.txLatencyUs > 100000) return .{ .code = code, .field = "aoip.txLatencyUs", .expected = "250..100000" };
                if (aoip.framesPerPacket != 0 and (aoip.framesPerPacket < 2 or aoip.framesPerPacket > 256)) return .{ .code = code, .field = "aoip.framesPerPacket", .expected = "0 or 2..256" };
                var mac_ok = aoip.mac.len == 12;
                if (mac_ok) {
                    for (aoip.mac) |ch| {
                        if (!std.ascii.isHex(ch)) {
                            mac_ok = false;
                            break;
                        }
                    }
                }
                if (!mac_ok) return .{ .code = code, .field = "aoip.mac", .expected = "12 hexadecimal characters" };
                var name_ok = aoip.name.len > 0 and aoip.name.len <= 31;
                if (name_ok) {
                    for (aoip.name) |ch| {
                        if (ch < 32 or ch > 126) {
                            name_ok = false;
                            break;
                        }
                    }
                }
                if (!name_ok) return .{ .code = code, .field = "aoip.name", .expected = "1..31 printable ASCII characters" };
                if (aoip.prebufferFrames < 32 or aoip.prebufferFrames > 4800) return .{ .code = code, .field = "aoip.prebufferFrames", .expected = "32..4800" };
            }
        }
        return .{ .code = code, .field = "aoip.interfaceIp", .expected = "Valid AoIP network parameters" };
    }
    if (err == error.InvalidDesktopPlayback) {
        if (parsed_cfg) |p| {
            const v = p.value;
            if (!std.mem.eql(u8, v.renderer, "roar") and !std.mem.eql(u8, v.renderer, "olr") and !std.mem.eql(u8, v.renderer, "lira")) {
                return .{ .code = code, .field = "renderer", .expected = "roar | lira" };
            }
            if (std.mem.eql(u8, v.outputBackend, "asio") and (!std.mem.startsWith(u8, v.driver, "asio:") or v.driver.len > 4095 or std.mem.indexOfScalar(u8, v.driver, 0) != null)) {
                return .{ .code = code, .field = "driver", .expected = "asio:{CLSID}" };
            }
            if (v.sourceStream > 3) return .{ .code = code, .field = "sourceStream", .expected = "0..3" };
            if (v.bufferFrames > 65536) return .{ .code = code, .field = "bufferFrames", .expected = "0..65536" };
            if (!std.math.isFinite(v.sampleRate) or v.sampleRate < 8000 or v.sampleRate > 384000) return .{ .code = code, .field = "sampleRate", .expected = "8000..384000" };
            if (!std.math.isFinite(v.master) or v.master < 0 or v.master > 16) return .{ .code = code, .field = "master", .expected = "0..16" };
            if (v.prebufferFrames > 48000) return .{ .code = code, .field = "prebufferFrames", .expected = "0..48000" };
            if (v.drainTimeoutMs == 0) return .{ .code = code, .field = "drainTimeoutMs", .expected = ">= 1" };
            if (!std.mem.eql(u8, v.channelOrder, "olr") and !std.mem.eql(u8, v.channelOrder, "dvs-speakers") and !std.mem.eql(u8, v.channelOrder, "custom")) {
                return .{ .code = code, .field = "channelOrder", .expected = "olr | dvs-speakers | custom" };
            }
        }
        return .{ .code = code, .field = "driver", .expected = "Valid playback settings" };
    }
    if (err == error.InvalidDesktopPlaybackPath) {
        if (parsed_cfg) |p| {
            const v = p.value;
            if (v.lsacEnabled()) {
                if (v.filterFile()) |f| if (!validAbsPath(f)) return .{ .code = code, .field = "lsac.filterFile", .expected = "Absolute file path" };
            }
            if (v.wasapiUpmix) |upmix| if (upmix.enabled) {
                if (upmix.dllPath) |f| if (!validAbsPath(f)) return .{ .code = code, .field = "wasapiUpmix.dllPath", .expected = "Absolute file path" };
                if (upmix.modelPath) |f| if (!validAbsPath(f)) return .{ .code = code, .field = "wasapiUpmix.modelPath", .expected = "Absolute file path" };
                if (upmix.freeSurroundDll) |f| if (!validAbsPath(f)) return .{ .code = code, .field = "wasapiUpmix.freeSurroundDll", .expected = "Absolute file path" };
                if (upmix.cpuFallbackDll) |f| if (!validAbsPath(f)) return .{ .code = code, .field = "wasapiUpmix.cpuFallbackDll", .expected = "Absolute file path" };
            };
            if (std.mem.eql(u8, v.outputBackend, "wasapi")) {
                if (v.wasapi) |w| if (!validAbsPath(w.dllPath)) return .{ .code = code, .field = "wasapi.dllPath", .expected = "Absolute file path" };
            } else if (std.mem.eql(u8, v.outputBackend, "asio")) {
                if (!validAbsPath(v.asioDll)) return .{ .code = code, .field = "asioDll", .expected = "Absolute file path" };
            }
            if (v.pcmCapture) |capture| if (capture.enabled) {
                if (!validAbsPath(capture.captureDll)) return .{ .code = code, .field = "pcmCapture.captureDll", .expected = "Absolute file path" };
                if (!validAbsPath(capture.ingressDll)) return .{ .code = code, .field = "pcmCapture.ingressDll", .expected = "Absolute file path" };
            };
            if (!validAbsPath(v.bridgeDll)) return .{ .code = code, .field = "bridgeDll", .expected = "Absolute file path" };
            if (std.mem.eql(u8, v.renderer, "lira") and !validAbsPath(v.rendererDll)) return .{ .code = code, .field = "rendererDll", .expected = "Absolute file path" };
        }
        return .{ .code = code, .field = "bridgeDll", .expected = "Absolute file path (<= 1024 characters)" };
    }
    if (err == error.InvalidOutputConfig) {
        if (parsed_cfg) |p| {
            const v = p.value;
            const proc = v.processingConfig();
            const use_lsac = v.lsacEnabled();
            const limiter_prefix = if (use_lsac and v.lsac != null and v.lsac.?.limiter != null) "lsac.limiter" else "outputProcessing.limiter";
            const gain_field = if (use_lsac and v.lsac != null and v.lsac.?.gain != null) "lsac.gain" else "master";
            const cal_prefix = if (use_lsac) "lsac" else "outputProcessing";
            if (!std.math.isFinite(proc.master) or proc.master < 0 or proc.master > 16) return .{ .code = code, .field = gain_field, .expected = "0..16" };
            if (!std.math.isFinite(proc.ceiling) or proc.ceiling <= 0 or proc.ceiling > 1) {
                const f = std.fmt.allocPrint(allocator, "{s}.ceiling", .{limiter_prefix}) catch "outputProcessing.limiter.ceiling";
                return .{ .code = code, .field = f, .expected = "(0, 1]" };
            }
            if (!std.math.isFinite(proc.release_ms) or proc.release_ms < 0 or proc.release_ms > 10000) {
                const f = std.fmt.allocPrint(allocator, "{s}.releaseMs", .{limiter_prefix}) catch "outputProcessing.limiter.releaseMs";
                return .{ .code = code, .field = f, .expected = "0..10000" };
            }
            if (proc.lookahead_frames > 4800) {
                const f = std.fmt.allocPrint(allocator, "{s}.lookaheadFrames", .{limiter_prefix}) catch "outputProcessing.limiter.lookaheadFrames";
                return .{ .code = code, .field = f, .expected = "0..4800" };
            }
            for (0..proc.channels) |ch| {
                if (!std.math.isFinite(proc.trim[ch]) or proc.trim[ch] < 0 or proc.trim[ch] > 16) {
                    const f = std.fmt.allocPrint(allocator, "{s}.trim.{d}", .{ cal_prefix, ch }) catch "outputProcessing.trim.0";
                    return .{ .code = code, .field = f, .expected = "0..16" };
                }
                if (proc.delay_frames[ch] > 48000) {
                    const f = std.fmt.allocPrint(allocator, "{s}.delayFrames.{d}", .{ cal_prefix, ch }) catch "outputProcessing.delayFrames.0";
                    return .{ .code = code, .field = f, .expected = "0..48000" };
                }
            }
            if (v.outputProcessing) |op| {
                if (op.eq) |eq| {
                    if (!std.math.isFinite(eq.preampDb) or eq.preampDb < -24 or eq.preampDb > 24) {
                        return .{ .code = code, .field = "outputProcessing.eq.preampDb", .expected = "-24..24" };
                    }
                    if (eq.globalBands) |bands| {
                        if (bands.len > @import("output_processing.zig").max_eq_bands) {
                            return .{ .code = code, .field = "outputProcessing.eq.globalBands", .expected = "0..16 bands" };
                        }
                        for (bands, 0..) |band, i| {
                            if (@import("output_processing.zig").EqFilterType.fromName(band.type) == null) {
                                const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.globalBands.{d}.type", .{i}) catch "outputProcessing.eq.globalBands.0.type";
                                return .{ .code = code, .field = f, .expected = "PK, LS, HS, LP, HP, NO, or AP" };
                            }
                            if (!std.math.isFinite(band.frequencyHz) or band.frequencyHz < 10 or band.frequencyHz > 23900) {
                                const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.globalBands.{d}.frequencyHz", .{i}) catch "outputProcessing.eq.globalBands.0.frequencyHz";
                                return .{ .code = code, .field = f, .expected = "10..23900" };
                            }
                            if (!std.math.isFinite(band.gainDb) or band.gainDb < -24 or band.gainDb > 24) {
                                const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.globalBands.{d}.gainDb", .{i}) catch "outputProcessing.eq.globalBands.0.gainDb";
                                return .{ .code = code, .field = f, .expected = "-24..24" };
                            }
                            if (!std.math.isFinite(band.q) or band.q < 0.1 or band.q > 30) {
                                const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.globalBands.{d}.q", .{i}) catch "outputProcessing.eq.globalBands.0.q";
                                return .{ .code = code, .field = f, .expected = "0.1..30" };
                            }
                        }
                    }
                    if (eq.channelBands) |cb| {
                        const channel_names = [_][]const u8{ "L", "R", "C", "LFE", "Ls", "Rs", "Lrs", "Rrs", "Ltf", "Rtf", "Ltr", "Rtr", "Lw", "Rw", "Ltm", "Rtm" };
                        for (channel_names) |ch_name| {
                            if (cb.get(ch_name)) |bands| {
                                if (bands.len > @import("output_processing.zig").max_eq_bands) {
                                    const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.channelBands.{s}", .{ch_name}) catch "outputProcessing.eq.channelBands";
                                    return .{ .code = code, .field = f, .expected = "0..16 bands" };
                                }
                                for (bands, 0..) |band, i| {
                                    if (@import("output_processing.zig").EqFilterType.fromName(band.type) == null) {
                                        const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.channelBands.{s}.{d}.type", .{ ch_name, i }) catch "outputProcessing.eq.channelBands";
                                        return .{ .code = code, .field = f, .expected = "PK, LS, HS, LP, HP, NO, or AP" };
                                    }
                                    if (!std.math.isFinite(band.frequencyHz) or band.frequencyHz < 10 or band.frequencyHz > 23900) {
                                        const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.channelBands.{s}.{d}.frequencyHz", .{ ch_name, i }) catch "outputProcessing.eq.channelBands";
                                        return .{ .code = code, .field = f, .expected = "10..23900" };
                                    }
                                    if (!std.math.isFinite(band.gainDb) or band.gainDb < -24 or band.gainDb > 24) {
                                        const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.channelBands.{s}.{d}.gainDb", .{ ch_name, i }) catch "outputProcessing.eq.channelBands";
                                        return .{ .code = code, .field = f, .expected = "-24..24" };
                                    }
                                    if (!std.math.isFinite(band.q) or band.q < 0.1 or band.q > 30) {
                                        const f = std.fmt.allocPrint(allocator, "outputProcessing.eq.channelBands.{s}.{d}.q", .{ ch_name, i }) catch "outputProcessing.eq.channelBands";
                                        return .{ .code = code, .field = f, .expected = "0.1..30" };
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return .{ .code = code, .field = "master", .expected = "Valid DSP processing parameters" };
    }
    if (err == error.UntrustedModulePath) return .{ .code = code, .field = null, .expected = "Allowlisted module path inside installation root" };
    if (err == error.InvalidPresetName) return .{ .code = code, .field = "name", .expected = "1..64 safe filename characters without path separators, '..', control characters, or reserved Windows names" };
    if (err == error.PresetNotFound) return .{ .code = code, .field = "name", .expected = "Existing preset name" };
    if (err == error.PresetAlreadyExists) return .{ .code = code, .field = "name", .expected = "Unique preset name or explicit overwrite=true" };
    return .{ .code = code, .field = null, .expected = "Valid JSON matching playback configuration schema" };
}
fn describeValidationError(allocator: std.mem.Allocator, id: []const u8, err: anyerror, bytes: ?[]const u8) ValidationErrorDetail {
    if (std.mem.eql(u8, id, "backend")) {
        if (err == error.InvalidConfig) {
            if (bytes) |raw| {
                var parsed = std.json.parseFromSlice(backend.Config, allocator, raw, .{ .allocate = .alloc_always }) catch null;
                defer if (parsed) |*p| p.deinit();
                if (parsed) |p| {
                    if (p.value.version != 1) return .{ .code = "InvalidConfig", .field = "version", .expected = "1" };
                    if (!backend.validFormat(p.value.spatialFormat)) return .{ .code = "InvalidConfig", .field = "spatialFormat", .expected = "Supported Windows spatial format" };
                }
            }
        }
        return .{ .code = @errorName(err), .field = null, .expected = "Valid backend defaults configuration" };
    }
    return describePlaybackError(allocator, err, bytes);
}
fn sendValidationError(stream: std.net.Stream, detail: ValidationErrorDetail) !void {
    try send(stream, 400, .{ .@"error" = detail.code, .field = detail.field, .expected = detail.expected });
}
fn getConfig(ctx: Context, id: []const u8, stream: std.net.Stream) !void {
    const path = try configPath(ctx, id);
    defer a.free(path);
    const saved = u.read(path) catch |err| switch (err) {
        error.FileNotFound => null,
        else => return err,
    };
    defer if (saved) |bytes| a.free(bytes);
    const defaults = if (saved == null) (if (std.mem.eql(u8, id, "playback")) try defaultPlayback(ctx) else try u.json(backend.Config{})) else null;
    defer if (defaults) |bytes| a.free(bytes);
    const bytes = saved orelse defaults.?;
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const suggestions = if (std.mem.eql(u8, id, "playback")) try formDefaults(ctx, arena.allocator()) else null;
    // Preserve malformed files for repair rather than replacing them with defaults.
    var parsed = u.parse(bytes) catch {
        const detail = ValidationErrorDetail{ .code = "InvalidJson", .field = null, .expected = "Valid JSON object" };
        return send(stream, 200, .{ .id = id, .path = path, .exists = saved != null, .revision = &revision(saved), .config = @as(?u.Value, null), .raw = bytes, .validationError = "InvalidJson", .validationErrorDetail = detail, .formDefaults = suggestions, .apply = "saved-only" });
    };
    defer parsed.deinit();
    var validation_error: ?[]const u8 = null;
    var validation_detail: ?ValidationErrorDetail = null;
    validate(ctx, id, bytes) catch |err| {
        validation_error = @errorName(err);
        validation_detail = describeValidationError(arena.allocator(), id, err, bytes);
    };
    try send(stream, 200, .{ .id = id, .path = path, .exists = saved != null, .revision = &revision(saved), .config = parsed.value, .validationError = validation_error, .validationErrorDetail = validation_detail, .formDefaults = suggestions, .apply = if (std.mem.eql(u8, id, "playback")) "fsa-restart-for-output" else "backend-restart" });
}
const FileLock = struct {
    raw: c.HANDLE,
    fn acquire(lock_path: []const u8) !FileLock {
        try std.fs.cwd().makePath(std.fs.path.dirname(lock_path) orelse return error.InvalidConfigPath);
        const lockw = try u.wide(lock_path);
        defer a.free(lockw);
        const raw = c.CreateFileW(lockw.ptr, c.GENERIC_WRITE, 0, null, c.OPEN_ALWAYS, c.FILE_ATTRIBUTE_NORMAL, null);
        if (raw == c.INVALID_HANDLE_VALUE) return error.ConfigurationBusy;
        return .{ .raw = raw };
    }
    fn acquireForConfig(path: []const u8) !FileLock {
        const lockpath = try u.fmt("{s}.web.lock", .{path});
        defer a.free(lockpath);
        return acquire(lockpath);
    }
    fn deinit(self: FileLock) void {
        _ = c.CloseHandle(self.raw);
    }
};
const PriorConfig = struct {
    bytes: ?[]u8,
    fn deinit(self: PriorConfig) void {
        if (self.bytes) |value| a.free(value);
    }
    fn writeBackup(self: PriorConfig, path: []const u8) !void {
        if (self.bytes) |value| {
            const backup = try u.fmt("{s}.bak", .{path});
            defer a.free(backup);
            try u.write(backup, value);
        }
    }
};
fn verifyRevision(path: []const u8, expected_revision: []const u8, stream: std.net.Stream) !?PriorConfig {
    const prior = u.read(path) catch |err| if (err == error.FileNotFound) null else return err;
    if (!std.mem.eql(u8, expected_revision, &revision(prior))) {
        defer if (prior) |value| a.free(value);
        try send(stream, 409, .{ .@"error" = "RevisionConflict" });
        return null;
    }
    return .{ .bytes = prior };
}
const BackendStatus = struct {
    observed: ?std.json.Parsed(u.Value) = null,
    running: bool = false,
    active_revision: ?[]const u8 = null,
    active_playback: ?std.json.Parsed(playback.Config) = null,
    fn query(home: []const u8) BackendStatus {
        const reply = backend.request(home, "status", .{}) catch return .{};
        defer a.free(reply);
        var observed = u.parse(reply) catch return .{};
        if (!std.mem.eql(u8, u.string(u.field(observed.value, "sessionState")) catch "", "running")) {
            observed.deinit();
            return .{};
        }
        const session_val = u.field(observed.value, "session");
        const active_val = u.field(session_val, "playback");
        const active_playback = if (active_val != .null) std.json.parseFromValue(playback.Config, a, active_val, .{ .allocate = .alloc_always }) catch null else null;
        return .{ .observed = observed, .running = true, .active_revision = u.string(u.field(session_val, "activeConfigurationRevision")) catch null, .active_playback = active_playback };
    }
    fn deinit(self: *BackendStatus) void {
        if (self.active_playback) |*parsed| parsed.deinit();
        if (self.observed) |*parsed| parsed.deinit();
    }
};
const LiveReloadResult = struct {
    parsed: ?std.json.Parsed(u.Value) = null,
    active_rev: ?[]const u8 = null,
    pending_rev: ?[]const u8 = null,
    dsp_err: ?[]const u8 = null,
    applied_live: bool = false,
    pending_live: bool = false,
    apply_state: []const u8 = "next-session",
    fn request(home: []const u8, next_playback: playback.Config, new_rev: []const u8) !LiveReloadResult {
        const reloaded = try backend.request(home, "reload-dsp", .{ .playback = next_playback, .revision = new_rev });
        defer a.free(reloaded);
        const parsed = u.parse(reloaded) catch null;
        const session = if (parsed) |value| u.field(value.value, "session") else @as(u.Value, .null);
        const active_rev: ?[]const u8 = u.string(u.field(session, "activeConfigurationRevision")) catch null;
        const pending_rev: ?[]const u8 = u.string(u.field(session, "pendingConfigurationRevision")) catch null;
        const dsp_err: ?[]const u8 = u.string(u.field(session, "dspReloadError")) catch null;
        const applied_live = if (active_rev) |rev| std.mem.eql(u8, rev, new_rev) else false;
        const pending_live = if (pending_rev) |rev| (!applied_live and std.mem.eql(u8, rev, new_rev)) else false;
        const apply_state: []const u8 = if (applied_live) "live-applied" else if (pending_live) "live-pending" else if (dsp_err != null) "live-failed" else "next-session";
        return .{ .parsed = parsed, .active_rev = active_rev, .pending_rev = pending_rev, .dsp_err = dsp_err, .applied_live = applied_live, .pending_live = pending_live, .apply_state = apply_state };
    }
    fn deinit(self: *LiveReloadResult) void {
        if (self.parsed) |*value| value.deinit();
    }
};
fn putConfig(ctx: Context, id: []const u8, bytes: []const u8, stream: std.net.Stream) !void {
    const Request = struct { revision: []const u8, config: u.Value };
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    var parsed = std.json.parseFromSlice(Request, a, bytes, .{ .allocate = .alloc_always }) catch |err| {
        return sendValidationError(stream, describeValidationError(arena.allocator(), id, err, null));
    };
    defer parsed.deinit();
    const encoded = try u.json(parsed.value.config);
    defer a.free(encoded);
    validate(ctx, id, encoded) catch |err| {
        return sendValidationError(stream, describeValidationError(arena.allocator(), id, err, encoded));
    };
    const path = try configPath(ctx, id);
    defer a.free(path);
    // Serialize Web saves and require external editors to respect revisions.
    const lock = try FileLock.acquireForConfig(path);
    defer lock.deinit();
    const prior = (try verifyRevision(path, parsed.value.revision, stream)) orelse return;
    defer prior.deinit();
    try prior.writeBackup(path);
    try u.write(path, encoded);
    // FSA resolves the same user default; default saves do not require write
    // access to the installation INI. Explicit custom paths are already set.
    try getConfig(ctx, id, stream);
}
fn applyDsp(ctx: Context, bytes: []const u8, stream: std.net.Stream) !void {
    const Request = struct { revision: []const u8, config: u.Value };
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    var parsed = std.json.parseFromSlice(Request, a, bytes, .{ .allocate = .alloc_always }) catch |err| {
        return sendValidationError(stream, describeValidationError(arena.allocator(), "playback", err, null));
    };
    defer parsed.deinit();
    const encoded = try u.json(parsed.value.config);
    defer a.free(encoded);
    var next_playback = playback.parseConfined(a, encoded, ctx.root) catch |err| {
        return sendValidationError(stream, describeValidationError(arena.allocator(), "playback", err, encoded));
    };
    defer next_playback.deinit();
    const path = try configPath(ctx, "playback");
    defer a.free(path);
    const lock = try FileLock.acquireForConfig(path);
    defer lock.deinit();
    const prior = (try verifyRevision(path, parsed.value.revision, stream)) orelse return;
    defer prior.deinit();
    var backend_status = BackendStatus.query(ctx.home);
    defer backend_status.deinit();
    var active_matches_live = false;
    if (backend_status.running) {
        const active_parsed = backend_status.active_playback orelse return send(stream, 409, .{ .@"error" = "DspReloadUnavailable" });
        if (!try backend.onlyLiveDspChanged(active_parsed.value, next_playback.value)) return send(stream, 409, .{ .@"error" = "RestartRequiredForStructuralChange" });
        active_matches_live = true;
    }
    try u.write(path, encoded);
    const new_rev = revision(encoded);
    const suggestions = try formDefaults(ctx, arena.allocator());
    if (active_matches_live) {
        var reload = LiveReloadResult.request(ctx.home, next_playback.value, &new_rev) catch return send(stream, 409, .{ .@"error" = "DspReloadFailed" });
        defer reload.deinit();
        return send(stream, 200, .{
            .id = "playback",
            .path = path,
            .exists = true,
            .revision = &new_rev,
            .config = parsed.value.config,
            .validationError = @as(?[]const u8, null),
            .validationErrorDetail = @as(?ValidationErrorDetail, null),
            .formDefaults = suggestions,
            .apply = reload.apply_state,
            .appliedLive = reload.applied_live,
            .pendingLive = reload.pending_live,
            .activeConfigurationRevision = reload.active_rev,
            .pendingConfigurationRevision = reload.pending_rev,
            .dspReloadError = reload.dsp_err,
        });
    }
    try send(stream, 200, .{
        .id = "playback",
        .path = path,
        .exists = true,
        .revision = &new_rev,
        .config = parsed.value.config,
        .validationError = @as(?[]const u8, null),
        .validationErrorDetail = @as(?ValidationErrorDetail, null),
        .formDefaults = suggestions,
        .apply = "next-session",
        .appliedLive = false,
        .pendingLive = false,
        .activeConfigurationRevision = @as(?[]const u8, null),
        .pendingConfigurationRevision = @as(?[]const u8, null),
        .dspReloadError = @as(?[]const u8, null),
    });
}
fn testSignalStart(ctx: Context, bytes: []const u8, stream: std.net.Stream) !void {
    const op = @import("output_processing.zig");
    const Request = struct {
        waveform: []const u8 = "pink",
        channel: u32,
        frequencyHz: f64 = 1000.0,
        levelDbfs: f64 = op.test_signal_default_level_dbfs,
    };
    var parsed = std.json.parseFromSlice(Request, a, bytes, .{ .allocate = .alloc_always }) catch {
        return send(stream, 400, .{
            .@"error" = "InvalidTestSignalConfig",
            .field = @as(?[]const u8, null),
            .expected = "JSON object with waveform (pink|white|sine), channel (0..31), frequencyHz (20..20000), levelDbfs (-60..-6)",
        });
    };
    defer parsed.deinit();
    const wf = op.TestSignalWaveform.fromName(parsed.value.waveform) orelse {
        return send(stream, 400, .{
            .@"error" = "InvalidTestSignalWaveform",
            .field = "waveform",
            .expected = "pink | white | sine",
        });
    };
    if (!std.math.isFinite(parsed.value.frequencyHz) or parsed.value.frequencyHz < op.test_signal_min_freq_hz or parsed.value.frequencyHz > op.test_signal_max_freq_hz) {
        return send(stream, 400, .{
            .@"error" = "InvalidTestSignalFrequency",
            .field = "frequencyHz",
            .expected = "20..20000",
        });
    }
    if (!std.math.isFinite(parsed.value.levelDbfs) or parsed.value.levelDbfs < op.test_signal_min_level_dbfs or parsed.value.levelDbfs > op.test_signal_max_level_dbfs) {
        return send(stream, 400, .{
            .@"error" = "InvalidTestSignalLevel",
            .field = "levelDbfs",
            .expected = "-60..-6",
        });
    }
    var backend_status = BackendStatus.query(ctx.home);
    defer backend_status.deinit();
    if (!backend_status.running) {
        return send(stream, 409, .{ .@"error" = "SessionNotRunning" });
    }
    const max_channels: u32 = if (backend_status.active_playback) |active| active.value.processingConfig().channels else 32;
    if (parsed.value.channel >= max_channels or parsed.value.channel >= 32) {
        return send(stream, 400, .{
            .@"error" = "InvalidTestSignalChannel",
            .field = "channel",
            .expected = "0..(channelCount-1)",
        });
    }
    const reply = backend.request(ctx.home, "test-signal-start", .{
        .waveform = wf.toName(),
        .channel = parsed.value.channel,
        .frequencyHz = parsed.value.frequencyHz,
        .levelDbfs = parsed.value.levelDbfs,
    }) catch return send(stream, 409, .{ .@"error" = "TestSignalUnavailable" });
    defer a.free(reply);
    try backend.sendResponse(stream, 200, "application/json; charset=utf-8", reply);
}
fn sendInactiveTestSignal(stream: std.net.Stream) !void {
    const op = @import("output_processing.zig");
    return send(stream, 200, .{
        .active = false,
        .running = false,
        .stopPending = false,
        .channelCount = @as(u32, 0),
        .waveform = "pink",
        .channel = @as(u32, 0),
        .frequencyHz = @as(f64, 1000.0),
        .levelDbfs = op.test_signal_default_level_dbfs,
        .remainingSeconds = @as(u64, 0),
        .leaseSeconds = op.test_signal_default_lease_seconds,
        .@"error" = @as(?[]const u8, null),
    });
}
fn sessionConfirmedAbsent(home: []const u8) bool {
    const reply = backend.request(home, "status", .{}) catch |err| {
        return err == error.FileNotFound;
    };
    defer a.free(reply);
    var observed = u.parse(reply) catch return false;
    defer observed.deinit();
    const state = u.string(u.field(observed.value, "sessionState")) catch return false;
    if (state.len == 0) return false;
    return !std.mem.eql(u8, state, "running") and !std.mem.eql(u8, state, "starting");
}
fn testSignalStop(ctx: Context, stream: std.net.Stream) !void {
    const reply = backend.request(ctx.home, "test-signal-stop", .{}) catch |err| {
        if (err == error.FileNotFound or sessionConfirmedAbsent(ctx.home)) {
            return sendInactiveTestSignal(stream);
        }
        return send(stream, 503, .{ .@"error" = "TestSignalStopFailed" });
    };
    defer a.free(reply);
    try backend.sendResponse(stream, 200, "application/json; charset=utf-8", reply);
}
fn testSignalStatus(ctx: Context, stream: std.net.Stream) !void {
    const reply = backend.request(ctx.home, "test-signal-status", .{}) catch |err| {
        if (err == error.FileNotFound) {
            return sendInactiveTestSignal(stream);
        }
        return send(stream, 503, .{ .@"error" = "TestSignalUnavailable" });
    };
    defer a.free(reply);
    try backend.sendResponse(stream, 200, "application/json; charset=utf-8", reply);
}
fn presetsDir(ctx: Context) ![]u8 {
    return u.join(&.{ ctx.home, "presets" });
}
fn presetPath(ctx: Context, name: []const u8) ![]u8 {
    const dir = try presetsDir(ctx);
    defer a.free(dir);
    const filename = try u.fmt("{s}.json", .{name});
    defer a.free(filename);
    return u.join(&.{ dir, filename });
}
fn fileModifiedMs(path: []const u8) i64 {
    const file = std.fs.cwd().openFile(path, .{}) catch return 0;
    defer file.close();
    const stat = file.stat() catch return 0;
    const ms = @divFloor(stat.mtime, std.time.ns_per_ms);
    return if (ms < 0) 0 else @intCast(ms);
}
const PresetSummary = struct {
    name: []const u8,
    revision: []const u8,
    modifiedMs: i64,
    active: bool,
    liveCompatible: ?bool,
    valid: bool,
};
fn presetSummaryLessThan(_: void, lhs: PresetSummary, rhs: PresetSummary) bool {
    return std.mem.lessThan(u8, lhs.name, rhs.name);
}
fn listPresets(ctx: Context, stream: std.net.Stream) !void {
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const alloc = arena.allocator();

    var backend_status = BackendStatus.query(ctx.home);
    defer backend_status.deinit();

    const playback_path = try configPath(ctx, "playback");
    defer a.free(playback_path);
    const playback_bytes = u.read(playback_path) catch null;
    defer if (playback_bytes) |bytes| a.free(bytes);
    const playback_rev = if (playback_bytes != null) revision(playback_bytes) else undefined;
    const effective_active_rev: ?[]const u8 = if (backend_status.running)
        backend_status.active_revision
    else if (playback_bytes != null)
        &playback_rev
    else
        null;

    const dir_path = try presetsDir(ctx);
    defer a.free(dir_path);
    var dir = std.fs.cwd().openDir(dir_path, .{ .iterate = true }) catch |err| switch (err) {
        error.FileNotFound => return send(stream, 200, .{
            .presets = &[_]PresetSummary{},
            .sessionRunning = backend_status.running,
            .activeRevision = effective_active_rev,
        }),
        else => return err,
    };
    defer dir.close();

    var items = std.ArrayList(PresetSummary).init(alloc);
    var iter = dir.iterate();
    while (try iter.next()) |entry| {
        if (entry.kind != .file) continue;
        if (!std.mem.endsWith(u8, entry.name, ".json")) continue;
        const name = entry.name[0 .. entry.name.len - ".json".len];
        if (!presets.isValidName(name)) continue;
        const file_path = try std.fs.path.join(alloc, &.{ dir_path, entry.name });
        const bytes = u.read(file_path) catch continue;
        defer a.free(bytes);
        const rev_buf = revision(bytes);
        const rev_copy = try alloc.dupe(u8, &rev_buf);
        const name_copy = try alloc.dupe(u8, name);
        const modified_ms = fileModifiedMs(file_path);
        var valid = false;
        var live_compatible: ?bool = if (backend_status.running) false else null;
        if (playback.parseConfined(a, bytes, ctx.root)) |parsed| {
            defer parsed.deinit();
            valid = true;
            if (backend_status.running) {
                live_compatible = if (backend_status.active_playback) |ap| (backend.onlyLiveDspChanged(ap.value, parsed.value) catch false) else false;
            }
        } else |_| {}
        const active = if (effective_active_rev) |ar| std.mem.eql(u8, rev_copy, ar) else false;
        try items.append(.{
            .name = name_copy,
            .revision = rev_copy,
            .modifiedMs = modified_ms,
            .active = active,
            .liveCompatible = live_compatible,
            .valid = valid,
        });
    }
    std.mem.sort(PresetSummary, items.items, {}, presetSummaryLessThan);
    try send(stream, 200, .{
        .presets = items.items,
        .sessionRunning = backend_status.running,
        .activeRevision = effective_active_rev,
    });
}
fn getPreset(ctx: Context, raw_name: []const u8, stream: std.net.Stream) !void {
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const name = presets.decodeAndValidateName(a, raw_name) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, null));
    };
    defer a.free(name);
    const path = try presetPath(ctx, name);
    defer a.free(path);
    const bytes = u.read(path) catch |err| switch (err) {
        error.FileNotFound => return send(stream, 404, .{ .@"error" = "PresetNotFound", .field = "name", .expected = "Existing preset name" }),
        else => return err,
    };
    defer a.free(bytes);
    const rev = revision(bytes);
    const modified_ms = fileModifiedMs(path);
    var parsed = u.parse(bytes) catch {
        const detail = ValidationErrorDetail{ .code = "InvalidJson", .field = null, .expected = "Valid JSON object" };
        return send(stream, 200, .{
            .name = name,
            .path = path,
            .revision = &rev,
            .modifiedMs = modified_ms,
            .config = @as(?u.Value, null),
            .raw = bytes,
            .validationError = "InvalidJson",
            .validationErrorDetail = detail,
        });
    };
    defer parsed.deinit();
    var validation_error: ?[]const u8 = null;
    var validation_detail: ?ValidationErrorDetail = null;
    if (playback.parseConfined(a, bytes, ctx.root)) |validated| {
        validated.deinit();
    } else |err| {
        validation_error = @errorName(err);
        validation_detail = describePlaybackError(arena.allocator(), err, bytes);
    }
    try send(stream, 200, .{
        .name = name,
        .path = path,
        .revision = &rev,
        .modifiedMs = modified_ms,
        .config = parsed.value,
        .validationError = validation_error,
        .validationErrorDetail = validation_detail,
    });
}
fn findCollidingPreset(dir_path: []const u8, name: []const u8) !bool {
    var dir = std.fs.cwd().openDir(dir_path, .{ .iterate = true }) catch |err| switch (err) {
        error.FileNotFound => return false,
        else => return err,
    };
    defer dir.close();
    var iter = dir.iterate();
    while (try iter.next()) |entry| {
        if (entry.kind != .file) continue;
        if (!std.ascii.endsWithIgnoreCase(entry.name, ".json")) continue;
        const stem = entry.name[0 .. entry.name.len - ".json".len];
        if (presets.namesCollide(stem, name)) return true;
    }
    return false;
}
fn writeCreateOnly(path: []const u8, bytes: []const u8) !bool {
    if (std.fs.path.dirname(path)) |parent| try std.fs.cwd().makePath(parent);
    var nonce: [8]u8 = undefined;
    std.crypto.random.bytes(&nonce);
    const tmp = try u.fmt("{s}.{s}.tmp", .{ path, std.fmt.fmtSliceHexLower(&nonce) });
    defer a.free(tmp);
    const file = try std.fs.cwd().createFile(tmp, .{});
    {
        errdefer file.close();
        try file.writeAll(bytes);
        try file.sync();
    }
    file.close();
    defer u.remove(tmp);
    const from = try u.wide(tmp);
    defer a.free(from);
    const to = try u.wide(path);
    defer a.free(to);
    if (c.MoveFileExW(from.ptr, to.ptr, c.MOVEFILE_WRITE_THROUGH) == 0) {
        const code = c.GetLastError();
        if (code == c.ERROR_FILE_EXISTS or code == c.ERROR_ALREADY_EXISTS) return false;
        return error.AtomicReplaceFailed;
    }
    return true;
}
fn putPreset(ctx: Context, raw_name: []const u8, bytes: []const u8, stream: std.net.Stream) !void {
    const Request = struct { config: u.Value, overwrite: bool = false };
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const name = presets.decodeAndValidateName(a, raw_name) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, null));
    };
    defer a.free(name);
    var parsed = std.json.parseFromSlice(Request, a, bytes, .{ .allocate = .alloc_always }) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, null));
    };
    defer parsed.deinit();
    const encoded = try u.json(parsed.value.config);
    defer a.free(encoded);
    var validated = playback.parseConfined(a, encoded, ctx.root) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, encoded));
    };
    validated.deinit();
    const dir_path = try presetsDir(ctx);
    defer a.free(dir_path);
    const lockpath = try u.join(&.{ dir_path, ".presets.web.lock" });
    defer a.free(lockpath);
    const lock = try FileLock.acquire(lockpath);
    defer lock.deinit();
    const path = try presetPath(ctx, name);
    defer a.free(path);
    if (!parsed.value.overwrite) {
        if (try findCollidingPreset(dir_path, name)) {
            return send(stream, 409, .{ .@"error" = "PresetAlreadyExists", .field = "name", .expected = "Unique preset name or explicit overwrite=true" });
        }
        if (!try writeCreateOnly(path, encoded)) {
            return send(stream, 409, .{ .@"error" = "PresetAlreadyExists", .field = "name", .expected = "Unique preset name or explicit overwrite=true" });
        }
    } else {
        try u.write(path, encoded);
    }
    const rev = revision(encoded);
    const modified_ms = fileModifiedMs(path);
    try send(stream, 200, .{
        .name = name,
        .path = path,
        .revision = &rev,
        .modifiedMs = modified_ms,
        .config = parsed.value.config,
    });
}
fn deletePreset(ctx: Context, raw_name: []const u8, stream: std.net.Stream) !void {
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const name = presets.decodeAndValidateName(a, raw_name) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, null));
    };
    defer a.free(name);
    const path = try presetPath(ctx, name);
    defer a.free(path);
    std.fs.cwd().deleteFile(path) catch |err| switch (err) {
        error.FileNotFound => return send(stream, 404, .{ .@"error" = "PresetNotFound", .field = "name", .expected = "Existing preset name" }),
        else => return err,
    };
    try send(stream, 200, .{ .deleted = true, .name = name });
}
fn activatePreset(ctx: Context, raw_name: []const u8, bytes: []const u8, stream: std.net.Stream) !void {
    const Request = struct { revision: []const u8 };
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const name = presets.decodeAndValidateName(a, raw_name) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, null));
    };
    defer a.free(name);
    var parsed_req = std.json.parseFromSlice(Request, a, bytes, .{ .allocate = .alloc_always }) catch |err| {
        return sendValidationError(stream, describeValidationError(arena.allocator(), "playback", err, null));
    };
    defer parsed_req.deinit();
    const preset_path = try presetPath(ctx, name);
    defer a.free(preset_path);
    const preset_bytes = u.read(preset_path) catch |err| switch (err) {
        error.FileNotFound => return send(stream, 404, .{ .@"error" = "PresetNotFound", .field = "name", .expected = "Existing preset name" }),
        else => return err,
    };
    defer a.free(preset_bytes);
    var next_playback = playback.parseConfined(a, preset_bytes, ctx.root) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, preset_bytes));
    };
    defer next_playback.deinit();
    var preset_json = u.parse(preset_bytes) catch |err| {
        return sendValidationError(stream, describePlaybackError(arena.allocator(), err, preset_bytes));
    };
    defer preset_json.deinit();

    const path = try configPath(ctx, "playback");
    defer a.free(path);
    const lock = try FileLock.acquireForConfig(path);
    defer lock.deinit();

    const prior = (try verifyRevision(path, parsed_req.value.revision, stream)) orelse return;
    defer prior.deinit();
    try prior.writeBackup(path);
    try u.write(path, preset_bytes);
    const new_rev = revision(preset_bytes);
    const suggestions = try formDefaults(ctx, arena.allocator());

    var backend_status = BackendStatus.query(ctx.home);
    defer backend_status.deinit();
    if (backend_status.running) {
        const live_compatible = if (backend_status.active_playback) |active_parsed| try backend.onlyLiveDspChanged(active_parsed.value, next_playback.value) else false;
        if (live_compatible) {
            var reload = LiveReloadResult.request(ctx.home, next_playback.value, &new_rev) catch {
                return send(stream, 200, .{
                    .id = "playback",
                    .preset = name,
                    .path = path,
                    .exists = true,
                    .revision = &new_rev,
                    .config = preset_json.value,
                    .validationError = @as(?[]const u8, null),
                    .validationErrorDetail = @as(?ValidationErrorDetail, null),
                    .formDefaults = suggestions,
                    .apply = "live-failed",
                    .appliedLive = false,
                    .pendingLive = false,
                    .requiresRestart = false,
                    .liveCompatible = @as(?bool, true),
                    .activeConfigurationRevision = backend_status.active_revision,
                    .pendingConfigurationRevision = @as(?[]const u8, null),
                    .dspReloadError = @as(?[]const u8, "DspReloadFailed"),
                });
            };
            defer reload.deinit();
            return send(stream, 200, .{
                .id = "playback",
                .preset = name,
                .path = path,
                .exists = true,
                .revision = &new_rev,
                .config = preset_json.value,
                .validationError = @as(?[]const u8, null),
                .validationErrorDetail = @as(?ValidationErrorDetail, null),
                .formDefaults = suggestions,
                .apply = reload.apply_state,
                .appliedLive = reload.applied_live,
                .pendingLive = reload.pending_live,
                .requiresRestart = false,
                .liveCompatible = @as(?bool, true),
                .activeConfigurationRevision = reload.active_rev,
                .pendingConfigurationRevision = reload.pending_rev,
                .dspReloadError = reload.dsp_err,
            });
        }
        return send(stream, 200, .{
            .id = "playback",
            .preset = name,
            .path = path,
            .exists = true,
            .revision = &new_rev,
            .config = preset_json.value,
            .validationError = @as(?[]const u8, null),
            .validationErrorDetail = @as(?ValidationErrorDetail, null),
            .formDefaults = suggestions,
            .apply = "restart-required",
            .appliedLive = false,
            .pendingLive = false,
            .requiresRestart = true,
            .liveCompatible = @as(?bool, false),
            .activeConfigurationRevision = backend_status.active_revision,
            .pendingConfigurationRevision = @as(?[]const u8, null),
            .dspReloadError = @as(?[]const u8, null),
        });
    }
    try send(stream, 200, .{
        .id = "playback",
        .preset = name,
        .path = path,
        .exists = true,
        .revision = &new_rev,
        .config = preset_json.value,
        .validationError = @as(?[]const u8, null),
        .validationErrorDetail = @as(?ValidationErrorDetail, null),
        .formDefaults = suggestions,
        .apply = "next-session",
        .appliedLive = false,
        .pendingLive = false,
        .requiresRestart = false,
        .liveCompatible = @as(?bool, null),
        .activeConfigurationRevision = @as(?[]const u8, null),
        .pendingConfigurationRevision = @as(?[]const u8, null),
        .dspReloadError = @as(?[]const u8, null),
    });
}
fn fsaSnapshot(ctx: Context) ?c.FSA_WebSnapshot {
    if (ctx.isolated_preview) return null;
    const mapping = c.OpenFileMappingW(c.FILE_MAP_READ, 0, std.unicode.utf8ToUtf16LeStringLiteral("Local\\NSP-FSA-Web-v1"));
    if (mapping != null) {
        defer _ = c.CloseHandle(mapping);
        const view = c.MapViewOfFile(mapping, c.FILE_MAP_READ, 0, 0, @sizeOf(c.FSA_WebSnapshot));
        if (view != null) {
            defer _ = c.UnmapViewOfFile(view);
            const src: *volatile c.FSA_WebSnapshot = @ptrCast(@alignCast(view.?));
            for (0..4) |_| {
                const seq = src.sequence;
                if (seq & 1 != 0) continue;
                @fence(.acquire);
                const snapshot = src.*;
                @fence(.acquire);
                if (src.sequence == seq and snapshot.magic == c.FSA_WEB_MAGIC and snapshot.version == 1 and snapshot.size == @sizeOf(c.FSA_WebSnapshot) and (ctx.owner == 0 or snapshot.pid == ctx.owner)) return snapshot;
            }
        }
    }
    return null;
}
fn status(ctx: Context, stream: std.net.Stream) !void {
    const observed_snapshot = fsaSnapshot(ctx);
    const known = observed_snapshot != null;
    const snapshot = observed_snapshot orelse std.mem.zeroes(c.FSA_WebSnapshot);
    const endpoint = try std.unicode.utf16LeToUtf8Alloc(a, std.mem.sliceTo(&snapshot.endpoint, 0));
    defer a.free(endpoint);
    const message = try std.unicode.utf16LeToUtf8Alloc(a, std.mem.sliceTo(&snapshot.status, 0));
    defer a.free(message);
    const reply = backend.request(ctx.home, "status", .{}) catch null;
    defer if (reply) |bytes| a.free(bytes);
    var observed: ?std.json.Parsed(u.Value) = if (reply) |bytes| u.parse(bytes) catch null else null;
    defer if (observed) |*value| value.deinit();
    const session_active = if (observed) |value| blk: {
        const state = u.string(u.field(value.value, "sessionState")) catch "";
        break :blk std.mem.eql(u8, state, "running") or std.mem.eql(u8, state, "starting");
    } else false;
    const active_revision: ?[]const u8 = if (session_active) u.string(u.field(u.field(observed.?.value, "session"), "activeConfigurationRevision")) catch null else null;
    const pending_revision: ?[]const u8 = if (session_active) u.string(u.field(u.field(observed.?.value, "session"), "pendingConfigurationRevision")) catch null else null;
    const dsp_reload_error: ?[]const u8 = if (session_active) u.string(u.field(u.field(observed.?.value, "session"), "dspReloadError")) catch null else null;
    try send(stream, 200, .{ .control = false, .fsa = .{ .known = known, .stale = !known or c.GetTickCount64() -| snapshot.observedMs > 10000, .pid = snapshot.pid, .mode = snapshot.mode, .availableModes = snapshot.available, .locked = snapshot.locked != 0, .starting = snapshot.starting != 0, .nspCode = snapshot.nspCode, .endpoint = endpoint, .message = message }, .backend = if (observed) |value| value.value else @as(u.Value, .null), .activeConfigurationRevision = active_revision, .pendingConfigurationRevision = pending_revision, .dspReloadError = dsp_reload_error });
}
fn drivers(stream: std.net.Stream) !void {
    var result = std.ArrayList(struct { name: []const u8, driver: []const u8 }).init(a);
    defer {
        for (result.items) |item| {
            a.free(item.name);
            a.free(item.driver);
        }
        result.deinit();
    }
    var key: c.HKEY = null;
    if (RegOpenKeyExW(@ptrFromInt(@as(usize, 0xffffffff80000002)), std.unicode.utf8ToUtf16LeStringLiteral("SOFTWARE\\ASIO"), 0, c.KEY_READ, &key) == 0) {
        defer _ = c.RegCloseKey(key);
        var index: u32 = 0;
        while (index < 256) : (index += 1) {
            var name: [256]u16 = undefined;
            var length: u32 = name.len;
            const rc = c.RegEnumKeyExW(key, index, &name, &length, null, null, null, null);
            if (rc == c.ERROR_NO_MORE_ITEMS) break;
            if (rc != 0) continue;
            name[length] = 0;
            var child: c.HKEY = null;
            if (c.RegOpenKeyExW(key, &name, 0, c.KEY_READ, &child) != 0) continue;
            defer _ = c.RegCloseKey(child);
            var clsid: [128]u16 = std.mem.zeroes([128]u16);
            var size: u32 = @sizeOf(@TypeOf(clsid));
            var kind: u32 = 0;
            if (c.RegQueryValueExW(child, std.unicode.utf8ToUtf16LeStringLiteral("CLSID"), null, &kind, @ptrCast(&clsid), &size) != 0 or kind != c.REG_SZ or size < 4 or size > @sizeOf(@TypeOf(clsid))) continue;
            clsid[127] = 0;
            const label = try std.unicode.utf16LeToUtf8Alloc(a, name[0..length]);
            errdefer a.free(label);
            const guid = try std.unicode.utf16LeToUtf8Alloc(a, std.mem.sliceTo(&clsid, 0));
            defer a.free(guid);
            const driver = try u.fmt("asio:{s}", .{guid});
            errdefer a.free(driver);
            try result.append(.{ .name = label, .driver = driver });
        }
    }
    try send(stream, 200, .{ .drivers = result.items });
}
const RenderEndpoint = struct {
    id: []const u8,
    name: []const u8,
    isDefault: bool,
};
fn endpointLessThan(_: void, lhs: RenderEndpoint, rhs: RenderEndpoint) bool {
    if (lhs.isDefault != rhs.isDefault) return lhs.isDefault;
    const min_len = @min(lhs.name.len, rhs.name.len);
    for (0..min_len) |i| {
        const a_ch = std.ascii.toLower(lhs.name[i]);
        const b_ch = std.ascii.toLower(rhs.name[i]);
        if (a_ch != b_ch) return a_ch < b_ch;
    }
    if (lhs.name.len != rhs.name.len) return lhs.name.len < rhs.name.len;
    return std.mem.lessThan(u8, lhs.id, rhs.id);
}
fn endpoints(stream: std.net.Stream) !void {
    var arena = std.heap.ArenaAllocator.init(a);
    defer arena.deinit();
    const alloc = arena.allocator();

    var result = std.ArrayList(RenderEndpoint).init(alloc);
    const COINIT_MULTITHREADED: u32 = 0x0;
    const RPC_E_CHANGED_MODE: i32 = @bitCast(@as(u32, 0x80010106));
    const CLSCTX_INPROC_SERVER: u32 = 0x1;
    const eRender: u32 = 0;
    const eConsole: u32 = 0;
    const DEVICE_STATE_ACTIVE: u32 = 0x1;
    const STGM_READ: u32 = 0x0;
    const VT_LPWSTR: u16 = 31;

    const com_hr = CoInitializeEx(null, COINIT_MULTITHREADED);
    const should_uninit = com_hr >= 0;
    if (!should_uninit and com_hr != RPC_E_CHANGED_MODE) {
        return send(stream, 200, .{ .endpoints = result.items });
    }
    defer if (should_uninit) CoUninitialize();

    var raw_enum: ?*anyopaque = null;
    if (CoCreateInstance(&CLSID_MMDeviceEnumerator, null, CLSCTX_INPROC_SERVER, &IID_IMMDeviceEnumerator, &raw_enum) < 0 or raw_enum == null) {
        return send(stream, 200, .{ .endpoints = result.items });
    }
    const enumerator: *IMMDeviceEnumerator = @ptrCast(@alignCast(raw_enum.?));
    defer _ = enumerator.vtbl.release(enumerator);

    var default_id: ?[]u8 = null;
    var default_dev: ?*IMMDevice = null;
    if (enumerator.vtbl.getDefaultAudioEndpoint(enumerator, eRender, eConsole, &default_dev) >= 0 and default_dev != null) {
        defer _ = default_dev.?.vtbl.release(default_dev.?);
        var default_id_w: ?[*:0]u16 = null;
        if (default_dev.?.vtbl.getId(default_dev.?, &default_id_w) >= 0 and default_id_w != null) {
            defer CoTaskMemFree(default_id_w.?);
            default_id = std.unicode.utf16LeToUtf8Alloc(alloc, std.mem.span(default_id_w.?)) catch null;
        }
    }

    var collection: ?*IMMDeviceCollection = null;
    if (enumerator.vtbl.enumAudioEndpoints(enumerator, eRender, DEVICE_STATE_ACTIVE, &collection) < 0 or collection == null) {
        return send(stream, 200, .{ .endpoints = result.items });
    }
    defer _ = collection.?.vtbl.release(collection.?);

    var count: u32 = 0;
    if (collection.?.vtbl.getCount(collection.?, &count) < 0) {
        return send(stream, 200, .{ .endpoints = result.items });
    }
    const limit: u32 = @min(count, 256);
    var idx: u32 = 0;
    while (idx < limit) : (idx += 1) {
        var dev: ?*IMMDevice = null;
        if (collection.?.vtbl.item(collection.?, idx, &dev) < 0 or dev == null) continue;
        defer _ = dev.?.vtbl.release(dev.?);

        var id_w: ?[*:0]u16 = null;
        if (dev.?.vtbl.getId(dev.?, &id_w) < 0 or id_w == null) continue;
        defer CoTaskMemFree(id_w.?);

        const id = std.unicode.utf16LeToUtf8Alloc(alloc, std.mem.span(id_w.?)) catch continue;
        if (!playback.validRenderEndpoint(id)) continue;

        var friendly: []const u8 = id;
        var store: ?*IPropertyStore = null;
        if (dev.?.vtbl.openPropertyStore(dev.?, STGM_READ, &store) >= 0 and store != null) {
            defer _ = store.?.vtbl.release(store.?);
            var pv = PropVariant{};
            if (store.?.vtbl.getValue(store.?, &PKEY_Device_FriendlyName, &pv) >= 0) {
                defer _ = PropVariantClear(&pv);
                if (pv.vt == VT_LPWSTR and pv.pwszVal != null) {
                    if (std.unicode.utf16LeToUtf8Alloc(alloc, std.mem.span(pv.pwszVal.?))) |label| {
                        if (label.len > 0) friendly = label;
                    } else |_| {}
                }
            }
        }
        const is_default = if (default_id) |def| std.ascii.eqlIgnoreCase(id, def) else false;
        try result.append(.{
            .id = id,
            .name = friendly,
            .isDefault = is_default,
        });
    }
    std.mem.sort(RenderEndpoint, result.items, {}, endpointLessThan);
    try send(stream, 200, .{ .endpoints = result.items });
}
fn staticRoutePath(path: []const u8) []const u8 {
    return if (std.mem.indexOfScalar(u8, path, '?')) |query| path[0..query] else path;
}
fn handle(ctx: Context, stream: std.net.Stream) !void {
    var io = try SocketIO.init(stream, http_request.default_timeout_ms);
    var buffer: [http_request.max_header_bytes + http_request.max_body_bytes]u8 = undefined;
    const head = try http_request.readHead(&io, &buffer);
    const method = head.method;
    const path = head.path;
    if (path.len == 0 or path[0] != '/') return error.BadRequest;
    const authority = try u.fmt("127.0.0.1:{d}", .{ctx.port});
    defer a.free(authority);
    const origin_expected = try u.fmt("http://{s}", .{authority});
    defer a.free(origin_expected);
    var host_ok = false;
    var host_seen = false;
    var origin_ok = true;
    var authorized = false;
    var size: usize = 0;
    var length_seen = false;
    var json_type = false;
    var headers = head.headers();
    while (headers.next()) |header| {
        if (header.is("Host")) {
            if (host_seen) return error.BadRequest;
            host_seen = true;
            host_ok = std.mem.eql(u8, header.value, authority);
        }
        if (header.is("Origin")) origin_ok = origin_ok and std.mem.eql(u8, header.value, origin_expected);
        if (header.is("X-NSP-Token")) authorized = std.mem.eql(u8, header.value, ctx.token);
        if (header.is("Sec-Fetch-Site") and std.mem.eql(u8, header.value, "cross-site")) origin_ok = false;
        if (header.is("Transfer-Encoding")) return error.BadRequest;
        if (header.is("Content-Type")) json_type = std.mem.eql(u8, header.value, "application/json");
        if (header.is("Content-Length")) {
            if (length_seen) return error.BadRequest;
            length_seen = true;
            size = try std.fmt.parseInt(usize, header.value, 10);
        }
    }
    if (!host_ok or !origin_ok) return send(stream, 403, .{ .@"error" = "OriginRejected" });
    const is_get = std.mem.eql(u8, method, "GET");
    const is_head = std.mem.eql(u8, method, "HEAD");
    if (is_get or is_head) {
        if (std.mem.eql(u8, path, "/ui-language.js")) {
            const body = if (std.mem.eql(u8, ctx.language, "zh")) "document.documentElement.lang=\"zh-CN\";" else "document.documentElement.lang=\"en\";";
            if (is_head) return backend.sendHead(stream, 200, "text/javascript; charset=utf-8", body.len);
            return backend.sendResponse(stream, 200, "text/javascript; charset=utf-8", body);
        }
        if (is_get) {
            if (std.mem.eql(u8, path, "/api/web/bootstrap")) return send(stream, 200, .{ .token = ctx.token, .language = ctx.language, .control = false, .pid = c.GetCurrentProcessId(), .ownerPid = ctx.owner, .elevated = false, .configs = .{ "playback", "backend" } });
            if (std.mem.eql(u8, path, "/api/web/status")) return status(ctx, stream);
            if (std.mem.eql(u8, path, "/api/web/drivers")) return drivers(stream);
            if (std.mem.eql(u8, path, "/api/web/endpoints")) return endpoints(stream);
            if (std.mem.eql(u8, path, "/api/web/test-signal/status")) {
                if (!authorized) return send(stream, 403, .{ .@"error" = "WriteAuthorizationRequired" });
                return testSignalStatus(ctx, stream);
            }
            if (std.mem.startsWith(u8, path, "/api/web/config/")) return getConfig(ctx, path[16..], stream);
            if (presets.parseRoute(path)) |preset_route| {
                switch (preset_route) {
                    .list => return listPresets(ctx, stream),
                    .item => |raw_name| return getPreset(ctx, raw_name, stream),
                    .activate => return send(stream, 404, .{ .@"error" = "NotFound" }),
                }
            }
        }
        if (std.mem.startsWith(u8, path, "/api/")) {
            if (is_head) return backend.sendHead(stream, 405, "application/json; charset=utf-8", 0);
            return send(stream, 404, .{ .@"error" = "NotFound" });
        }
        const file = backend.staticFile(ctx.root, staticRoutePath(path)) catch {
            if (is_head) return backend.sendHead(stream, 404, "application/json; charset=utf-8", 0);
            return send(stream, 404, .{ .@"error" = "NotFound" });
        };
        defer a.free(file.body);
        if (is_head) return backend.sendHead(stream, 200, file.mime, file.body.len);
        return backend.sendResponse(stream, 200, file.mime, file.body);
    }
    const preset_route = presets.parseRoute(path);
    const is_put_config = std.mem.eql(u8, method, "PUT") and std.mem.startsWith(u8, path, "/api/web/config/");
    const is_apply_dsp = std.mem.eql(u8, method, "POST") and std.mem.eql(u8, path, "/api/web/dsp/apply");
    const is_test_signal_start = std.mem.eql(u8, method, "POST") and std.mem.eql(u8, path, "/api/web/test-signal/start");
    const is_test_signal_stop = std.mem.eql(u8, method, "POST") and std.mem.eql(u8, path, "/api/web/test-signal/stop");
    const is_put_preset = std.mem.eql(u8, method, "PUT") and preset_route != null and preset_route.? == .item;
    const is_delete_preset = std.mem.eql(u8, method, "DELETE") and preset_route != null and preset_route.? == .item;
    const is_activate_preset = std.mem.eql(u8, method, "POST") and preset_route != null and preset_route.? == .activate;
    if (!is_put_config and !is_apply_dsp and !is_test_signal_start and !is_test_signal_stop and !is_put_preset and !is_delete_preset and !is_activate_preset) return send(stream, 405, .{ .@"error" = "ControlNotExposed" });
    if (!authorized or !json_type) return send(stream, 403, .{ .@"error" = "WriteAuthorizationRequired" });
    const allow_empty_body = is_delete_preset or is_test_signal_stop;
    if ((!allow_empty_body and size == 0) or size > http_request.max_body_bytes) return send(stream, 413, .{ .@"error" = "BodyTooLarge" });
    const body = try http_request.readBodyInto(&io, &buffer, head, size);
    if (is_apply_dsp) {
        try applyDsp(ctx, body, stream);
    } else if (is_test_signal_start) {
        try testSignalStart(ctx, body, stream);
    } else if (is_test_signal_stop) {
        try testSignalStop(ctx, stream);
    } else if (is_put_preset) {
        try putPreset(ctx, preset_route.?.item, body, stream);
    } else if (is_delete_preset) {
        try deletePreset(ctx, preset_route.?.item, stream);
    } else if (is_activate_preset) {
        try activatePreset(ctx, preset_route.?.activate, body, stream);
    } else {
        try putConfig(ctx, path[16..], body, stream);
    }
}
pub fn serve(args: []const []const u8, root: []const u8, home: []const u8) !void {
    var process_token: c.HANDLE = null;
    if (c.OpenProcessToken(c.GetCurrentProcess(), c.TOKEN_QUERY, &process_token) == 0) return error.TokenUnavailable;
    defer _ = c.CloseHandle(process_token);
    var elevation = std.mem.zeroes(c.TOKEN_ELEVATION);
    var token_size: u32 = 0;
    if (c.GetTokenInformation(process_token, c.TokenElevation, &elevation, @sizeOf(c.TOKEN_ELEVATION), &token_size) == 0) return error.TokenUnavailable;
    if (elevation.TokenIsElevated != 0) return error.WebHostRequiresUserToken;
    const ini = u.option(args, "--fsa-config") orelse return error.FsaConfigRequired;
    const port = try std.fmt.parseInt(u16, u.option(args, "--port") orelse "8767", 10);
    const owner = try std.fmt.parseInt(u32, u.option(args, "--owner-pid") orelse "0", 10);
    var nonce: [32]u8 = undefined;
    std.crypto.random.bytes(&nonce);
    const token = std.fmt.bytesToHex(nonce, .lower);
    const requested_language = u.option(args, "--ui-language") orelse "en";
    const language: []const u8 = if (std.mem.eql(u8, requested_language, "zh")) "zh" else "en";
    const ctx = Context{ .root = root, .home = home, .ini = ini, .port = port, .token = &token, .owner = owner, .language = language, .isolated_preview = u.flag(args, "--isolated-preview") };
    try migratePlayback(ctx);
    const process = if (owner != 0) c.OpenProcess(c.PROCESS_QUERY_LIMITED_INFORMATION, 0, owner) else null;
    if (owner != 0 and process == null) return error.OwnerUnavailable;
    defer if (process != null) {
        _ = c.CloseHandle(process);
    };
    const address = try std.net.Address.parseIp4("127.0.0.1", port);
    const bind_deadline = c.GetTickCount64() + 3000;
    var server = while (true) {
        const opened = address.listen(.{ .force_nonblocking = true }) catch |err| {
            if (err != error.AddressInUse or owner == 0 or c.GetTickCount64() >= bind_deadline) return err;
            c.Sleep(100); // Previous owner's host may still be observing FSA exit.
            continue;
        };
        break opened;
    };
    defer server.deinit();
    while (true) {
        if (process != null) {
            var code: u32 = 0;
            if (c.GetExitCodeProcess(process, &code) == 0 or code != c.STILL_ACTIVE) break;
        }
        const connection = server.accept() catch |err| {
            if (err != error.WouldBlock) return err;
            _ = try SocketIO.waitReadable(server.stream, 50);
            continue;
        };
        defer connection.stream.close();
        handle(ctx, connection.stream) catch |err| {
            var arena = std.heap.ArenaAllocator.init(a);
            defer arena.deinit();
            sendValidationError(connection.stream, describeValidationError(arena.allocator(), "playback", err, null)) catch {};
        };
        // An unread rejected body followed by closesocket can turn the reply
        // into a TCP reset on Windows. Half-close and drain within fixed bounds.
        _ = u.c.shutdown(@intFromPtr(connection.stream.handle), u.c.SD_SEND);
        var drain = SocketIO.init(connection.stream, 100) catch continue;
        var discarded: usize = 0;
        var discard: [4096]u8 = undefined;
        while (discarded < 131072) {
            const count = drain.read(&discard) catch break;
            if (count == 0) break;
            discarded += count;
        }
    }
}

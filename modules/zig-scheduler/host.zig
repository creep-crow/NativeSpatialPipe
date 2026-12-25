const std = @import("std");
const u = @import("common.zig");
const n = @import("native.zig");
const routing = @import("routing.zig");
const primary_election = @import("primary_election.zig");
const playback = @import("output_playback.zig");
const asio = @import("asio_control.zig");
const teardown = @import("host_teardown.zig");
const SocketIO = @import("socket_io.zig").SocketIO;
const a = u.a;
const c = u.c;

fn tickMs() u64 {
    return c.GetTickCount64();
}

fn sleepMs(ms: u64) void {
    c.Sleep(@intCast(ms));
}
const Telemetry = struct {
    process: u.Process,
    control: std.net.Stream,
    secret: [32]u8,
    udp: std.net.Address,
    healthy: bool = true,
    info: []u8,
    pub fn start(root: []const u8, python: []const u8, port: []const u8, origin: []const u8, output_layout: []const u8, observed: []const u8) !Telemetry {
        var listener = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{ .force_nonblocking = true });
        defer listener.deinit();
        var secret: [32]u8 = undefined;
        std.crypto.random.bytes(&secret);
        const secretHex = try u.fmt("{s}", .{std.fmt.fmtSliceHexLower(&secret)});
        defer a.free(secretHex);
        const controlPort = try u.fmt("{d}", .{listener.listen_address.getPort()});
        defer a.free(controlPort);
        const script = try u.join(&.{ root, "modules/telemetry/standalone.py" });
        defer a.free(script);
        var process = try u.spawn(&.{ python, script, "--control-port", controlPort, "--secret", secretHex, "--http-port", port, "--origin", origin, "--output-layout", output_layout, "--observed-dir", observed });
        errdefer process.terminateAndClose(0);
        const deadline = c.GetTickCount64() + 10000;
        var stream: ?std.net.Stream = null;
        while (c.GetTickCount64() < deadline) {
            const connection = listener.accept() catch |err| {
                if (err != error.WouldBlock) return err;
                if (try u.done(&process) != null) return error.TelemetryExited;
                c.Sleep(10);
                continue;
            };
            stream = connection.stream;
            break;
        }
        const control = stream orelse return error.TelemetryTimeout;
        errdefer control.close();
        var io = try SocketIO.init(control, 10000);
        var buffered = std.io.bufferedReader(io.reader());
        const auth = try buffered.reader().readUntilDelimiterAlloc(a, '\n', 4096);
        defer a.free(auth);
        var parsed = try u.parse(auth);
        defer parsed.deinit();
        if (!std.mem.eql(u8, try u.string(u.field(parsed.value, "secret")), secretHex)) return error.TelemetryAuthentication;
        const info = try buffered.reader().readUntilDelimiterAlloc(a, '\n', 4096);
        defer a.free(info);
        var details = try u.parse(info);
        defer details.deinit();
        if (u.field(details.value, "error") != .null) return error.TelemetryStart;
        const address = u.field(details.value, "udp");
        if (address != .array or address.array.items.len != 2) return error.TelemetryAddress;
        const udp = try std.net.Address.parseIp4(try u.string(address.array.items[0]), @intCast(try u.number(address.array.items[1])));
        return .{ .process = process, .control = control, .secret = secret, .udp = udp, .info = try a.dupe(u8, info) };
    }
    pub fn query(self: *Telemetry, command: []const u8) ![]u8 {
        if (!self.healthy) return error.TelemetryUnavailable;
        errdefer self.healthy = false;
        const msg = try u.json(command);
        defer a.free(msg);
        var io = try SocketIO.init(self.control, 2000);
        try io.writer().writeAll(msg);
        try io.writer().writeAll("\n");
        var buffered = std.io.bufferedReader(io.reader());
        return buffered.reader().readUntilDelimiterAlloc(a, '\n', 8 * 1024 * 1024);
    }
    pub fn close(self: *Telemetry) void {
        const result = self.query("stop") catch null;
        if (result) |bytes| a.free(bytes);
        self.control.close();
        self.process.terminateAndClose(3000);
        a.free(self.info);
    }
};
const Recorder = struct {
    telemetry: *Telemetry,
    out: []const u8,
    stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    failure: ?[]const u8 = null,
    pub fn run(self: *Recorder) void {
        self.loop() catch |err| {
            self.failure = @errorName(err);
        };
    }
    fn headerNumber(bytes: []const u8, key: []const u8) ?u64 {
        const start = (std.mem.indexOf(u8, bytes[0..@min(bytes.len, 2048)], key) orelse return null) + key.len;
        var end = start;
        while (end < bytes.len and std.ascii.isDigit(bytes[end])) : (end += 1) {}
        return std.fmt.parseInt(u64, bytes[start..end], 10) catch null;
    }
    fn loop(self: *Recorder) !void {
        const path = try u.join(&.{ self.out, "telemetry-snapshots.jsonl" });
        defer a.free(path);
        const file = try std.fs.cwd().createFile(path, .{ .exclusive = true });
        defer file.close();
        var lastEpoch: ?u64 = null;
        var lastSeq: ?u64 = null;
        while (!self.stop.load(.acquire)) {
            const bytes = try self.telemetry.query("snapshot");
            defer a.free(bytes);
            const epoch = headerNumber(bytes, "\"streamEpoch\": ");
            const seq = headerNumber(bytes, "\"telemetrySeq\": ");
            if (epoch != null and seq != null and (epoch != lastEpoch or seq != lastSeq)) {
                try file.writeAll(bytes);
                try file.writeAll("\n");
                lastEpoch = epoch;
                lastSeq = seq;
            }
            c.Sleep(100);
        }
    }
};
const Bridge = struct {
    pipelines: []n.Pipeline,
    receiver: *n.Receiver,
    telemetry: *Telemetry,
    out: []const u8,
    stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    routes: routing.Routes = .{},
    selected: ?usize = null,
    audioRoute: ?*@import("output_route.zig").Route = null,
    audioAutomatic: bool = false,
    unified: bool = false,
    unified_slot_profile: ?[]const u8 = null,
    unified_primary_policy: ?[]const u8 = null,
    renderer_layout: []const u8,
    device_layout: []const u8,
    lsac_enabled: bool,
    audioSelected: ?usize = null,
    routeRevision: u64 = 0,
    routeError: ?[]const u8 = null,
    dspPipelines: [4]?*n.Pipeline = .{ null, null, null, null },
    dspPipelineCount: usize = 0,
    dspRevision: u64 = 0,
    dspAppliedRevision: u64 = 0,
    dspAppliedConfigRevisionBuf: [64]u8 = undefined,
    dspAppliedConfigRevisionLen: usize = 0,
    dspError: ?[]const u8 = null,
    testSignalRevision: u64 = 0,
    testSignalActive: bool = false,
    testSignalWaveform: u32 = 0,
    testSignalChannel: u32 = 0,
    testSignalFrequencyHz: f64 = 1000.0,
    testSignalLevelDbfs: f64 = -20.0,
    testSignalExpiresAtMs: u64 = 0,
    testSignalError: ?[]const u8 = null,
    epoch: u64 = 0,
    attached: bool = false,
    forwarded: u64 = 0,
    dropped: u64 = 0,
    frame: u64 = 0,
    failure: ?[]const u8 = null,
    socket: c.SOCKET = c.INVALID_SOCKET,
    packet: [32 + 160 * 1968 + 64]u8 = undefined,
    objectBuffer: [32 + 160 * 1968]u8 = undefined,
    pub fn run(self: *Bridge) void {
        self.loop() catch |err| {
            self.failure = @errorName(err);
        };
    }
    fn loop(self: *Bridge) !void {
        self.socket = c.socket(c.AF_INET, c.SOCK_DGRAM, c.IPPROTO_UDP);
        if (self.socket == c.INVALID_SOCKET) return error.UdpSocket;
        defer {
            _ = c.closesocket(self.socket);
            self.socket = c.INVALID_SOCKET;
        }
        var nonblock: c_ulong = 1;
        _ = c.ioctlsocket(self.socket, @as(c_long, @bitCast(@as(u32, 0x8004667e))), &nonblock);
        const sendBuffer: c_int = 1024 * 1024;
        _ = c.setsockopt(self.socket, c.SOL_SOCKET, c.SO_SNDBUF, @ptrCast(&sendBuffer), 4);
        var nextPoll: u64 = 0;
        var nextReport: u64 = 0;
        while (!self.stop.load(.acquire)) {
            const now = c.GetTickCount64();
            if (now >= nextPoll) {
                nextPoll = now + 100;
                var sizes: [4]?u64 = .{ null, null, null, null };
                for (self.pipelines, 0..) |*pipeline, i| sizes[i] = pipeline.progress();
                const next = self.routes.update(now, sizes);
                if (if (self.unified) null else self.audioRoute) |route| {
                    const path = try u.join(&.{ self.out, "output-route-request.json" });
                    defer a.free(path);
                    if (u.exists(path)) {
                        var request = try u.load(path);
                        defer request.deinit();
                        const revision = try u.number(u.field(request.value, "revision"));
                        if (revision > self.routeRevision) {
                            const policy = try u.string(u.field(request.value, "sourcePolicy"));
                            self.audioAutomatic = std.mem.eql(u8, policy, "active");
                            const source = u.field(request.value, "sourceStream");
                            const target = if (self.audioAutomatic) next else if (source == .null) null else @as(?usize, @intCast(try u.number(source)));
                            if (route.select(target)) |_| {
                                self.audioSelected = target;
                                self.routeRevision = revision;
                                self.routeError = null;
                            } else |err| {
                                self.routeError = @errorName(err);
                            }
                            nextReport = 0;
                        }
                    }
                    if (self.audioAutomatic and self.audioSelected != next) {
                        if (route.select(next)) |_| {
                            self.audioSelected = next;
                            self.routeError = null;
                            nextReport = 0;
                        } else |err| {
                            self.routeError = @errorName(err);
                        }
                    }
                }
                {
                    const dsp_path = try u.join(&.{ self.out, "dsp-reload-request.json" });
                    defer a.free(dsp_path);
                    if (u.exists(dsp_path)) {
                        var request = u.load(dsp_path) catch null;
                        defer if (request) |*parsed| parsed.deinit();
                        if (request) |parsed| {
                            if (u.number(u.field(parsed.value, "revision"))) |revision| {
                                if (revision > self.dspRevision) {
                                    const config_rev: ?[]const u8 = u.string(u.field(parsed.value, "configRevision")) catch null;
                                    var apply_err: ?anyerror = null;
                                    if (self.dspPipelineCount == 0) {
                                        apply_err = error.NoDspPipelineAvailable;
                                    } else if (parseDspConfig(parsed.value)) |cfg| {
                                        var applied_count: usize = 0;
                                        for (self.dspPipelines[0..self.dspPipelineCount]) |maybe_pipeline| {
                                            if (maybe_pipeline) |pipeline| {
                                                pipeline.updateOutputDsp(cfg) catch |err| {
                                                    apply_err = err;
                                                    continue;
                                                };
                                                applied_count += 1;
                                            }
                                        }
                                        if (apply_err == null and applied_count == 0) {
                                            apply_err = error.NoDspPipelineAvailable;
                                        }
                                    } else |err| {
                                        apply_err = err;
                                    }
                                    self.dspRevision = revision;
                                    self.dspError = if (apply_err) |err| @errorName(err) else null;
                                    if (apply_err == null) {
                                        self.dspAppliedRevision = revision;
                                        if (config_rev) |rev| {
                                            if (rev.len <= self.dspAppliedConfigRevisionBuf.len) {
                                                @memcpy(self.dspAppliedConfigRevisionBuf[0..rev.len], rev);
                                                self.dspAppliedConfigRevisionLen = rev.len;
                                            }
                                        }
                                    }
                                    const status_path = try u.join(&.{ self.out, "dsp-reload-status.json" });
                                    defer a.free(status_path);
                                    const applied_cfg_rev: ?[]const u8 = if (self.dspAppliedConfigRevisionLen > 0) self.dspAppliedConfigRevisionBuf[0..self.dspAppliedConfigRevisionLen] else null;
                                    u.writeJson(status_path, .{
                                        .revision = self.dspRevision,
                                        .configRevision = config_rev,
                                        .applied = apply_err == null,
                                        .@"error" = self.dspError,
                                        .appliedRevision = if (self.dspAppliedRevision > 0) @as(?u64, self.dspAppliedRevision) else null,
                                        .appliedConfigRevision = applied_cfg_rev,
                                    }) catch {};
                                    nextReport = 0;
                                }
                            } else |_| {}
                        }
                    }
                }
                {
                    const test_path = try u.join(&.{ self.out, "test-signal-request.json" });
                    defer a.free(test_path);
                    if (u.exists(test_path)) {
                        var request = u.load(test_path) catch null;
                        defer if (request) |*parsed| parsed.deinit();
                        if (request) |parsed| {
                            if (u.number(u.field(parsed.value, "revision"))) |revision| {
                                if (revision > self.testSignalRevision) {
                                    var apply_err: ?anyerror = null;
                                    var next_cfg = @import("output_processing.zig").TestSignalConfig{};
                                    var lease_seconds: u64 = @import("output_processing.zig").test_signal_default_lease_seconds;
                                    if (self.dspPipelineCount == 0) {
                                        apply_err = error.NoDspPipelineAvailable;
                                    } else if (parseTestSignalRequest(parsed.value)) |req_parsed| {
                                        next_cfg = req_parsed.config;
                                        lease_seconds = req_parsed.lease_seconds;
                                        var applied_count: usize = 0;
                                        for (self.dspPipelines[0..self.dspPipelineCount]) |maybe_pipeline| {
                                            if (maybe_pipeline) |pipeline| {
                                                pipeline.setTestSignal(next_cfg) catch |err| {
                                                    apply_err = err;
                                                    continue;
                                                };
                                                applied_count += 1;
                                            }
                                        }
                                        if (apply_err == null and applied_count == 0) {
                                            apply_err = error.NoDspPipelineAvailable;
                                        }
                                    } else |err| {
                                        apply_err = err;
                                    }
                                    self.testSignalRevision = revision;
                                    self.testSignalError = if (apply_err) |err| @errorName(err) else null;
                                    if (apply_err == null) {
                                        self.testSignalActive = next_cfg.active != 0;
                                        if (self.testSignalActive) {
                                            self.testSignalWaveform = next_cfg.waveform;
                                            self.testSignalChannel = next_cfg.channel;
                                            self.testSignalFrequencyHz = next_cfg.frequency_hz;
                                            self.testSignalLevelDbfs = next_cfg.level_dbfs;
                                            self.testSignalExpiresAtMs = now + lease_seconds * 1000;
                                        } else {
                                            self.testSignalExpiresAtMs = 0;
                                        }
                                    }
                                    self.writeTestSignalStatus(now);
                                }
                            } else |_| {}
                        }
                    }
                    if (self.testSignalActive and now >= self.testSignalExpiresAtMs) {
                        const stop_cfg = @import("output_processing.zig").TestSignalConfig{ .active = 0 };
                        for (self.dspPipelines[0..self.dspPipelineCount]) |maybe_pipeline| {
                            if (maybe_pipeline) |pipeline| {
                                pipeline.setTestSignal(stop_cfg) catch {};
                            }
                        }
                        self.testSignalActive = false;
                        self.testSignalExpiresAtMs = 0;
                        self.testSignalError = null;
                        self.writeTestSignalStatus(now);
                    }
                }
                if (next != self.selected) {
                    if (self.selected) |i| try self.pipelines[i].enable(false);
                    if (next) |i| {
                        try self.pipelines[i].enable(false);
                        try self.pipelines[i].enable(true);
                        self.epoch = if (self.attached) self.epoch + 2 else 1;
                        self.attached = true;
                    }
                    self.selected = next;
                    nextReport = 0;
                }
                if (now >= nextReport) {
                    self.report(now) catch {};
                    nextReport = now + 1000;
                }
            }
            if (self.selected) |i| try self.pump(&self.pipelines[i]);
            c.Sleep(5);
        }
    }
    fn report(self: *Bridge, now: u64) !void {
        const Row = struct { pipeline: usize, outputBytes: ?u64, ageSeconds: ?f64, progressUpdates: u64, @"error": ?[]const u8 };
        var rows: [4]Row = undefined;
        for (self.routes.rows[0..self.pipelines.len], 0..) |row, i| rows[i] = .{ .pipeline = i, .outputBytes = row.size, .ageSeconds = if (row.last) |v| @as(f64, @floatFromInt(now - v)) / 1000 else null, .progressUpdates = row.updates, .@"error" = if (row.failed) "read-error" else null };
        const path = try u.join(&.{ self.out, "telemetry-routing.json" });
        defer a.free(path);
        var buffer: [4096]u8 = undefined;
        var ingress = if (self.unified) self.pipelines[0].unifiedStats(&buffer) catch null else null;
        defer if (ingress) |*parsed| parsed.deinit();
        var receiver_buffer: [2048]u8 = undefined;
        var receiver_status = self.receiver.routeStatus(&receiver_buffer) catch null;
        defer if (receiver_status) |*parsed| parsed.deinit();
        const applied_cfg_rev: ?[]const u8 = if (self.dspAppliedConfigRevisionLen > 0) self.dspAppliedConfigRevisionBuf[0..self.dspAppliedConfigRevisionLen] else null;
        try u.writeJson(path, .{ .policy = "latest-active-render-output", .progressSource = "renderer-memory-counter", .pollSeconds = @as(f64, 0.1), .staleAfterSeconds = @as(f64, 1), .selectedPipeline = self.selected, .selectionChanges = self.routes.changes, .routes = rows[0..self.pipelines.len], .audioSourcePolicy = if (self.unified) "unified" else if (self.audioRoute == null) "external" else if (self.audioAutomatic) "active" else "fixed", .audioSourcePipeline = if (self.unified) @as(?usize, 0) else self.audioSelected, .rendererInstances = self.pipelines.len, .unifiedInput = if (ingress) |parsed| parsed.value else @as(u.Value, .null), .routeRevision = self.routeRevision, .routeError = self.routeError, .dspRevision = self.dspRevision, .dspAppliedRevision = self.dspAppliedRevision, .dspAppliedConfigRevision = applied_cfg_rev, .dspError = self.dspError, .unifiedSlotProfile = self.unified_slot_profile, .unifiedPrimaryPolicy = self.unified_primary_policy, .receiverRoutes = if (receiver_status) |parsed| parsed.value else @as(u.Value, .null), .rendererLayout = self.renderer_layout, .deviceLayout = self.device_layout, .adapter = if (self.lsac_enabled) "LSAC" else @as(?[]const u8, null) });
    }
    fn jsonFloat(v: u.Value) !f64 {
        return switch (v) {
            .float => v.float,
            .integer => @floatFromInt(v.integer),
            else => error.ExpectedNumber,
        };
    }
    const ParsedTestSignalRequest = struct {
        config: @import("output_processing.zig").TestSignalConfig,
        lease_seconds: u64,
    };
    fn parseTestSignalRequest(v: u.Value) !ParsedTestSignalRequest {
        const op = @import("output_processing.zig");
        if (v != .object) return error.InvalidTestSignalConfig;
        const active = u.yes(u.field(v, "active"));
        if (!active) {
            return .{
                .config = .{ .active = 0 },
                .lease_seconds = op.test_signal_default_lease_seconds,
            };
        }
        const wf_str = try u.string(u.field(v, "waveform"));
        const wf = op.TestSignalWaveform.fromName(wf_str) orelse return error.InvalidTestSignalWaveform;
        const channel = std.math.cast(u32, try u.number(u.field(v, "channel"))) orelse return error.InvalidTestSignalChannel;
        const freq_val = u.field(v, "frequencyHz");
        const freq = if (freq_val == .null) 1000.0 else try jsonFloat(freq_val);
        const level_val = u.field(v, "levelDbfs");
        const level = if (level_val == .null) op.test_signal_default_level_dbfs else try jsonFloat(level_val);
        const lease_val = u.field(v, "leaseSeconds");
        const raw_lease = if (lease_val == .null) op.test_signal_default_lease_seconds else try u.number(lease_val);
        const lease_seconds = std.math.clamp(raw_lease, 1, op.test_signal_default_lease_seconds);
        const cfg = op.TestSignalConfig{
            .active = 1,
            .waveform = @intFromEnum(wf),
            .channel = channel,
            .frequency_hz = freq,
            .level_dbfs = level,
        };
        try cfg.validate(32);
        return .{ .config = cfg, .lease_seconds = lease_seconds };
    }
    fn writeTestSignalStatus(self: *Bridge, now: u64) void {
        const op = @import("output_processing.zig");
        const status_path = u.join(&.{ self.out, "test-signal-status.json" }) catch return;
        defer a.free(status_path);
        const wf_name: []const u8 = switch (self.testSignalWaveform) {
            @intFromEnum(op.TestSignalWaveform.white) => "white",
            @intFromEnum(op.TestSignalWaveform.sine) => "sine",
            else => "pink",
        };
        const remaining_ms: u64 = if (self.testSignalActive and self.testSignalExpiresAtMs > now) self.testSignalExpiresAtMs - now else 0;
        u.writeJson(status_path, .{
            .revision = self.testSignalRevision,
            .active = self.testSignalActive,
            .waveform = wf_name,
            .channel = self.testSignalChannel,
            .frequencyHz = self.testSignalFrequencyHz,
            .levelDbfs = self.testSignalLevelDbfs,
            .remainingMs = remaining_ms,
            .@"error" = self.testSignalError,
        }) catch {};
    }
    fn parseEqBand(v: u.Value) !@import("output_processing.zig").EqBand {
        if (v != .object) return error.InvalidOutputConfig;
        const enabled_val = u.field(v, "enabled");
        const enabled: u32 = switch (enabled_val) {
            .bool => |b| @intFromBool(b),
            .integer => |enabled_int| if (enabled_int == 0 or enabled_int == 1) @intCast(enabled_int) else return error.InvalidOutputConfig,
            else => return error.InvalidOutputConfig,
        };
        const filter_type: u32 = blk: {
            const ft_num = u.field(v, "filter_type");
            if (ft_num != .null) {
                break :blk std.math.cast(u32, try u.number(ft_num)) orelse return error.InvalidOutputConfig;
            }
            const ft_str = try u.string(u.field(v, "type"));
            const parsed_type = @import("output_processing.zig").EqFilterType.fromName(ft_str) orelse return error.InvalidOutputConfig;
            break :blk @intFromEnum(parsed_type);
        };
        const freq_val = if (u.field(v, "frequency_hz") != .null) u.field(v, "frequency_hz") else u.field(v, "frequencyHz");
        const gain_val = if (u.field(v, "gain_db") != .null) u.field(v, "gain_db") else u.field(v, "gainDb");
        const band = @import("output_processing.zig").EqBand{
            .enabled = enabled,
            .filter_type = filter_type,
            .frequency_hz = try jsonFloat(freq_val),
            .gain_db = try jsonFloat(gain_val),
            .q = try jsonFloat(u.field(v, "q")),
        };
        try band.validate();
        return band;
    }
    fn parseDspConfig(v: u.Value) !@import("output_processing.zig").Config {
        const processing = u.field(v, "processing");
        if (processing != .object) return error.InvalidDspReloadRequest;
        var cfg = @import("output_processing.zig").Config{
            .channels = std.math.cast(u32, try u.number(u.field(processing, "channels"))) orelse return error.InvalidOutputConfig,
            .sample_rate = std.math.cast(u32, try u.number(u.field(processing, "sampleRate"))) orelse return error.InvalidOutputConfig,
            .bypass = u.yes(u.field(processing, "bypass")),
            .master = try jsonFloat(u.field(processing, "master")),
            .limiter = u.yes(u.field(processing, "limiter")),
            .ceiling = try jsonFloat(u.field(processing, "ceiling")),
            .release_ms = try jsonFloat(u.field(processing, "releaseMs")),
            .lookahead_frames = std.math.cast(u32, try u.number(u.field(processing, "lookaheadFrames"))) orelse return error.InvalidOutputConfig,
        };
        if (cfg.channels == 0 or cfg.channels > 32) return error.InvalidOutputConfig;
        const trims = u.field(processing, "trim");
        if (trims != .array or trims.array.items.len < cfg.channels) return error.InvalidOutputConfig;
        for (0..cfg.channels) |ch| cfg.trim[ch] = try jsonFloat(trims.array.items[ch]);
        const delays = u.field(processing, "delayFrames");
        if (delays != .array or delays.array.items.len < cfg.channels) return error.InvalidOutputConfig;
        for (0..cfg.channels) |ch| cfg.delay_frames[ch] = std.math.cast(u32, try u.number(delays.array.items[ch])) orelse return error.InvalidOutputConfig;
        const eq_val = u.field(processing, "eq");
        if (eq_val != .null) {
            if (eq_val != .object) return error.InvalidOutputConfig;
            cfg.eq_enabled = u.yes(u.field(eq_val, "enabled"));
            const preamp_val = u.field(eq_val, "preampDb");
            if (preamp_val != .null) cfg.eq_preamp_db = try jsonFloat(preamp_val);
            const gbands = u.field(eq_val, "globalBands");
            if (gbands != .null) {
                if (gbands != .array or gbands.array.items.len > @import("output_processing.zig").max_eq_bands) return error.InvalidOutputConfig;
                cfg.eq_global_count = @intCast(gbands.array.items.len);
                for (gbands.array.items, 0..) |item, i| {
                    cfg.eq_global_bands[i] = try parseEqBand(item);
                }
            }
            const cbands = u.field(eq_val, "channelBands");
            if (cbands != .null) {
                if (cbands != .array or cbands.array.items.len > cfg.channels) return error.InvalidOutputConfig;
                for (cbands.array.items, 0..) |ch_arr, ch| {
                    if (ch_arr != .array or ch_arr.array.items.len > @import("output_processing.zig").max_eq_bands) return error.InvalidOutputConfig;
                    cfg.eq_channel_counts[ch] = @intCast(ch_arr.array.items.len);
                    for (ch_arr.array.items, 0..) |item, i| {
                        cfg.eq_channel_bands[ch][i] = try parseEqBand(item);
                    }
                }
            }
        }
        try cfg.validate();
        return cfg;
    }
    fn send(self: *Bridge, bytes: []const u8) void {
        const result = c.sendto(self.socket, @ptrCast(bytes.ptr), @intCast(bytes.len), 0, @ptrCast(&self.telemetry.udp.any), @intCast(self.telemetry.udp.getOsSockLen()));
        if (result != bytes.len) self.dropped += 1;
    }
    fn pump(self: *Bridge, pipeline: *n.Pipeline) !void {
        const max = 32 + 160 * 1968;
        const packet = &self.packet;
        @memcpy(packet[0..32], &self.telemetry.secret);
        const upmix_meter_bytes = 8 * 16;
        var raw: [32 + 16 * 480 * 4 + upmix_meter_bytes]u8 = undefined;
        for (0..16) |_| {
            const size = pipeline.tap(pipeline.handle, &raw, raw.len);
            if (size == 0) break;
            if (size < 32 or size > raw.len or !std.mem.eql(u8, raw[0..4], "NSPT")) return error.RawTapFormat;
            const trailer: usize = switch (std.mem.readInt(u16, raw[4..6], .little)) {
                1 => 0,
                2 => upmix_meter_bytes,
                else => return error.RawTapFormat,
            };
            if (size != 32 + @as(usize, std.mem.readInt(u16, raw[6..8], .little)) * 480 * 4 + trailer) return error.RawTapFormat;
            self.epoch = @max(self.epoch, std.mem.readInt(u64, raw[16..24], .little));
            std.mem.writeInt(u64, raw[16..24], self.epoch, .little);
            @memcpy(packet[32 .. 32 + size], raw[0..size]);
            self.send(packet[0 .. 32 + size]);
            self.forwarded += 1;
        }
        const objects = &self.objectBuffer;
        for (0..16) |_| {
            const size = pipeline.objects(pipeline.handle, objects.ptr, objects.len);
            if (size == 0) break;
            if (size < 32 or size > max) return error.ObjectTapFormat;
            self.epoch = @max(self.epoch, std.mem.readInt(u64, objects[16..24], .little));
            std.mem.writeInt(u64, objects[16..24], self.epoch, .little);
            self.frame += 1;
            const count = (size + 47999) / 48000;
            for (0..count) |i| {
                @memcpy(packet[32..36], "NSPF");
                std.mem.writeInt(u64, packet[36..44], self.frame, .little);
                std.mem.writeInt(u16, packet[44..46], @intCast(i), .little);
                std.mem.writeInt(u16, packet[46..48], @intCast(count), .little);
                const chunk = objects[i * 48000 .. @min(size, (i + 1) * 48000)];
                @memcpy(packet[48 .. 48 + chunk.len], chunk);
                self.send(packet[0 .. 48 + chunk.len]);
            }
        }
    }
};
fn reportPcmUnavailable(out: []const u8, err: anyerror) !void {
    const path = try u.join(&.{ out, "pcm-capture.json" });
    defer a.free(path);
    try u.writeJson(path, .{ .state = "unavailable", .errorName = @errorName(err), .spatialCaptureAction = "unchanged" });
}

fn publishReady(out: []const u8, event: c.HANDLE) !void {
    if (event) |handle| {
        if (c.SetEvent(handle) == 0) return error.ReadyEventSignal;
        return;
    }
    // Diagnostic host invocations without an orchestrator use the file marker.
    const path = try u.join(&.{ out, "ready.txt" });
    defer a.free(path);
    try u.write(path, "ready");
}

pub fn run(args: []const []const u8, root: []const u8) !void {
    const out = u.option(args, "--out") orelse return error.OutputRequired;
    const pid = try std.fmt.parseInt(u32, u.option(args, "--pid") orelse return error.PidRequired, 10);
    const owner = try std.fmt.parseInt(u32, u.option(args, "--owner-pid") orelse return error.OwnerRequired, 10);
    const stopFile = u.option(args, "--stop-file") orelse return error.StopFileRequired;
    const fixture = u.flag(args, "--fixture");
    const created = if (fixture) (try u.processIdentity(pid)) orelse return error.TargetExited else try u.checkTarget(pid);
    if (try u.processIdentity(owner) == null) return error.OwnerExited;
    const ready_event: c.HANDLE = if (u.option(args, "--ready-event")) |name| blk: {
        const wide = try u.wide(name);
        defer a.free(wide);
        break :blk c.OpenEventW(c.EVENT_MODIFY_STATE, c.FALSE, wide.ptr) orelse return error.ReadyEventOpen;
    } else null;
    defer if (ready_event) |event| {
        _ = c.CloseHandle(event);
    };
    if (u.exists(out)) return error.OutputExists;
    try std.fs.cwd().makePath(out);
    // The scheduler owns setup only; all audio submission stays inside native DLLs.
    if (c.SetEnvironmentVariableW((try u.wide("NSP_RENDER_MMCSS")).ptr, (try u.wide("1")).ptr) == 0) return error.RendererMmcssEnvironment;
    const Playback = @import("desktop_playback.zig").Config;
    var desktop: ?std.json.Parsed(Playback) = null;
    defer if (desktop) |*parsed| parsed.deinit();
    if (u.option(args, "--playback-config")) |path| {
        const bytes = try u.read(path);
        defer a.free(bytes);
        desktop = try @import("desktop_playback.zig").parseConfined(a, bytes, root);
        if (u.flag(args, "--record-pcm") or u.flag(args, "--archive-telemetry")) return error.DuplicatePlaybackConfiguration;
        for ([_][]const u8{ "--output-layout", "--renderer", "--renderer-mode", "--render-bridge-dll", "--lira-renderer-dll", "--spatial-renderer-dll", "--asio-driver", "--asio-dll", "--asio-stream", "--asio-channel-order" }) |key| {
            if (u.option(args, key) != null) return error.DuplicatePlaybackConfiguration;
        }
    }
    const output_layout = if (desktop) |settings| (try settings.value.preset()).id else u.option(args, "--output-layout") orelse "7.1.4";
    const preset = @import("layout_presets.zig").get(output_layout) orelse return error.UnsupportedOutputLayout;
    const output_channels = preset.labels.len;
    const recording = if (desktop) |settings| settings.value.recording else @import("desktop_playback.zig").Recording{ .pcm = u.flag(args, "--record-pcm"), .telemetrySnapshots = u.flag(args, "--archive-telemetry") };
    const dll = if (desktop) |settings| try a.dupe(u8, settings.value.bridgeDll) else if (u.option(args, "--render-bridge-dll")) |path| try a.dupe(u8, path) else try u.join(&.{ root, n.default_render_bridge });
    defer a.free(dll);
    if (desktop) |settings| {
        try settings.value.validateSpatialFormat(u.option(args, "--active-spatial-format"));
        try settings.value.validateRuntime();
    }
    const unified = if (desktop) |settings| std.mem.eql(u8, settings.value.sourcePolicy, "unified") else false;
    var pipeline_storage: [4]n.Pipeline = undefined;
    const pipelines = pipeline_storage[0..if (unified) @as(usize, 1) else 4];
    var initialized_pipelines: usize = 0;
    var capture_may_have_started = false;
    var producer_stopped = false;
    errdefer if (!capture_may_have_started) {
        for (pipelines[0..initialized_pipelines]) |*pipeline| pipeline.close();
    };
    const requested_renderer = if (desktop) |settings| settings.value.renderer else u.option(args, "--renderer") orelse "roar";
    const selection = try @import("desktop_playback.zig").select(if (std.mem.eql(u8, requested_renderer, "spatial")) "lira" else requested_renderer, if (desktop) |settings| settings.value.mode else u.option(args, "--renderer-mode"));
    const renderer = selection.backend;
    const lira_dll = if (desktop != null and std.mem.eql(u8, renderer, "lira")) desktop.?.value.rendererDll else if (std.mem.eql(u8, renderer, "lira")) u.option(args, "--lira-renderer-dll") orelse u.option(args, "--spatial-renderer-dll") orelse return error.LiraRendererDllRequired else null;
    if (lira_dll != null and (u.option(args, "--position-mode") != null or u.option(args, "--position-reference") != null)) return error.OlrOptionsWithLiraBackend;
    const mapping = if (desktop) |settings| settings.value.positionMapping else null;
    if (mapping != null and (u.option(args, "--position-mode") != null or u.option(args, "--position-reference") != null)) return error.DuplicatePositionConfiguration;
    const position_mode = if (mapping) |value| value.mode else u.option(args, "--position-mode") orelse "scaled";
    if (!std.mem.eql(u8, position_mode, "direction") and !std.mem.eql(u8, position_mode, "scaled")) return error.InvalidPositionMode;
    const radius_scaled = std.mem.eql(u8, position_mode, "scaled");
    const radius_reference = if (mapping) |value| value.reference else if (u.option(args, "--position-reference")) |v| try std.fmt.parseFloat(f64, v) else 1.0;
    if (!std.math.isFinite(radius_reference) or radius_reference <= 0) return error.InvalidPositionReference;
    if (!radius_scaled and radius_reference != 1.0) return error.ReferenceRequiresScaledMode;
    const first = try u.fmt("{s}/stream-0", .{out});
    defer a.free(first);
    try std.fs.cwd().makePath(first);
    const firstPath = try u.join(&.{ first, "roar-714.f32" });
    defer a.free(firstPath);
    const notebook_file = if (desktop) |settings| settings.value.filterFile() else null;
    const notebook_bass = if (desktop) |settings| settings.value.virtualBass() else null;
    pipelines[0] = if (unified) try n.Pipeline.initUnified(dll, firstPath, radius_scaled, radius_reference, desktop.?.value) else if (notebook_file) |file| try n.Pipeline.initNotebookLive(dll, firstPath, 128, radius_scaled, radius_reference, file, recording.pcm, notebook_bass, lira_dll) else try n.Pipeline.initLive(dll, firstPath, 64, radius_scaled, radius_reference, lira_dll, preset.code, recording.pcm);
    initialized_pipelines = 1;
    var telemetry = try Telemetry.start(root, u.option(args, "--python") orelse "python.exe", u.option(args, "--telemetry-port") orelse "8766", u.option(args, "--origin") orelse "http://127.0.0.1:8765", if (desktop) |settings| settings.value.deviceLayout() else output_layout, out);
    defer telemetry.close();
    const infoPath = try u.join(&.{ out, "telemetry-service.json" });
    defer a.free(infoPath);
    try u.write(infoPath, telemetry.info);
    for (1..pipelines.len) |i| {
        const directory = try u.fmt("{s}/stream-{d}", .{ out, i });
        defer a.free(directory);
        try std.fs.cwd().makePath(directory);
        const path = try u.join(&.{ directory, "roar-714.f32" });
        defer a.free(path);
        pipelines[i] = if (notebook_file) |file| try n.Pipeline.initNotebookLive(dll, path, 32, radius_scaled, radius_reference, file, recording.pcm, notebook_bass, lira_dll) else try n.Pipeline.initLive(dll, path, 8, radius_scaled, radius_reference, lira_dll, preset.code, recording.pcm);
        initialized_pipelines += 1;
    }
    const pcm_settings = if (desktop) |settings| settings.value.pcmCapture else null;
    var pcm: ?@import("pcm_capture.zig").Session = null;
    if (pcm_settings) |settings| {
        if (settings.enabled) {
            if (@import("pcm_capture.zig").Session.init(settings, desktop.?.value, pid, out, radius_scaled, radius_reference, lira_dll, preset.code, if (unified) &pipelines[0] else null)) |session| {
                pcm = session;
            } else |err| {
                reportPcmUnavailable(out, err) catch {};
                if (settings.routeToOutput) return err;
            }
        }
    }
    defer if (pcm) |*session| session.deinit();
    // Explicit opt-in, fixed selected source; no automatic switching/merging.
    var audio: ?*playback.Session = null;
    var audio_source: usize = 0;
    var audio_order: []const u8 = "olr";
    var audio_sources = @import("output_layout.zig").identity;
    var audio_physical = audio_sources;
    var audio_labels: [16][]const u8 = [_][]const u8{""} ** 16;
    @memcpy(audio_labels[0..output_channels], preset.labels);
    var audio_config: ?asio.Backend.Config = null;
    const aoip_path = u.option(args, "--aoip-config");
    const aoip_profile = if (desktop) |settings| (if (std.mem.eql(u8, settings.value.outputBackend, "aoip")) settings.value.aoip else null) else null;
    const aoip_enabled = aoip_path != null or aoip_profile != null;
    const wasapi_profile = if (desktop) |settings| (if (std.mem.eql(u8, settings.value.outputBackend, "wasapi")) settings.value.wasapi else null) else null;
    var wasapi: ?@import("wasapi_control.zig").Session = null;
    const wasapi_source: usize = if (desktop) |settings| @intCast(settings.value.sourceStream) else 0;
    const wasapi_pipeline = if (pcm_settings != null and pcm_settings.?.enabled and pcm_settings.?.routeToOutput) &pcm.?.pipeline.? else &pipelines[wasapi_source];
    const wasapi_report = try u.join(&.{ out, "wasapi-output.json" });
    defer a.free(wasapi_report);
    if (wasapi_profile) |settings| {
        if (aoip_enabled) return error.DuplicateOutputBackend;
        for ([_][]const u8{ "--asio-driver", "--asio-dll", "--asio-stream", "--asio-channel-order" }) |key| {
            if (u.option(args, key) != null) return error.DuplicateOutputBackend;
        }
        if (wasapi_source >= pipelines.len) return error.InvalidWasapiStream;
        wasapi = try @import("wasapi_control.zig").Session.init(settings.dllPath, settings.endpointId, desktop.?.value.drainTimeoutMs, settings.mode, settings.periodFrames);
        wasapi.?.bind(&wasapi_pipeline.lib, wasapi_pipeline.handle, desktop.?.value.processingConfig(), desktop.?.value.loudness()) catch |err| {
            wasapi.?.deinit();
            wasapi = null;
            return err;
        };
    }
    defer if (wasapi) |*session| {
        const pcm_routed = pcm_settings != null and pcm_settings.?.enabled and pcm_settings.?.routeToOutput;
        const can_retry = if (pcm_routed)
            (!capture_may_have_started or (pcm != null and pcm.?.stopped))
        else
            (!capture_may_have_started or producer_stopped);
        if (teardown.ensurePipelineFinished(
            wasapi_pipeline,
            can_retry,
            teardown.default_finish_timeout_ms,
            teardown.default_finish_poll_ms,
            tickMs,
            sleepMs,
        )) {
            session.drain() catch {};
            session.report(wasapi_report, wasapi_profile.?.endpointId, @intCast(wasapi_source)) catch {};
            session.deinit();
        } else {
            std.debug.print("host teardown fault: wasapi pipeline did not finish within {d}ms; retaining session context\n", .{teardown.default_finish_timeout_ms});
        }
    };
    defer if (pcm) |*session| session.stopAndFinish();
    var aoip_source: ?usize = null;
    var aoip_selected: ?usize = null;
    const aoip_automatic = if (desktop) |settings| std.mem.eql(u8, settings.value.sourcePolicy, "active") else false;
    var outputRoute: ?@import("output_route.zig").Route = null;
    defer if (outputRoute) |*route| route.deinit();
    if (aoip_enabled) {
        if (aoip_path != null and aoip_profile != null) return error.DuplicateOutputBackend;
        for ([_][]const u8{ "--asio-driver", "--asio-dll", "--asio-stream", "--asio-channel-order" }) |key| {
            if (u.option(args, key) != null) return error.DuplicateOutputBackend;
        }
        const source = if (u.option(args, "--aoip-stream")) |v| try std.fmt.parseInt(usize, v, 10) else if (desktop) |settings| @as(usize, settings.value.sourceStream) else 0;
        if (source >= pipelines.len) return error.InvalidAoipStream;
        const json = if (aoip_path) |path| try u.read(path) else try u.json(aoip_profile.?);
        defer a.free(json);
        const processing = if (desktop) |settings| settings.value.processingConfig() else @import("output_processing.zig").Config{ .channels = @intCast(output_channels) };
        const network = try @import("aoip_config.zig").parse(a, json);
        outputRoute = try @import("output_route.zig").Route.init(dll, network, @intCast(output_channels));
        for (pipelines, 0..) |*pipeline, i| try pipeline.bindAoipRoute(processing, outputRoute.?.handle, @intCast(i));
        if (!aoip_automatic) {
            try outputRoute.?.select(source);
            aoip_selected = source;
        }
        aoip_source = 0; // all source slots share the same network fault status.
    }
    if (if (aoip_enabled or wasapi_profile != null) @as(?[]const u8, null) else if (desktop) |settings| @as(?[]const u8, settings.value.driver) else u.option(args, "--asio-driver")) |driver| {
        const device_dll = if (desktop) |settings| settings.value.asioDll else u.option(args, "--asio-dll") orelse return error.AsioDllRequired;
        var config = try asio.Backend.Config.init(device_dll, driver);
        audio_order = if (desktop) |settings| settings.value.channelOrder else u.option(args, "--asio-channel-order") orelse "olr";
        if (desktop) |settings| {
            try settings.value.applyOutput(&config);
            @memcpy(audio_sources[0..output_channels], try settings.value.sources());
            @memcpy(audio_physical[0..output_channels], try settings.value.physical());
            audio_labels = try settings.value.labels();
        } else {
            const options = @import("desktop_playback.zig").Config{ .bridgeDll = dll, .asioDll = device_dll, .driver = driver, .outputLayout = output_layout, .channelOrder = audio_order };
            try options.applyOutput(&config);
            @memcpy(audio_sources[0..output_channels], try options.sources());
            audio_labels = try options.labels();
        }
        if (u.flag(args, "--asio-fixed-clock")) config.clock_sync = false;
        if (u.option(args, "--asio-startup-timeout-ms")) |v| config.startup_timeout_ms = try std.fmt.parseInt(u32, v, 10);
        const source = if (desktop) |settings| @as(usize, settings.value.sourceStream) else if (u.option(args, "--asio-stream")) |v| try std.fmt.parseInt(usize, v, 10) else 0;
        if (source >= pipelines.len) return error.InvalidAsioStream;
        audio_source = source;
        audio_config = config;
        audio = try playback.Session.create(a, config);
        pipelines[source].bindOutput(audio.?.stream) catch |err| {
            audio.?.finish();
            audio.?.destroy();
            audio = null;
            return err;
        };
    }
    defer if (audio) |session| {
        const can_retry = !capture_may_have_started or producer_stopped;
        if (teardown.ensurePipelineFinished(
            &pipelines[audio_source],
            can_retry,
            teardown.default_finish_timeout_ms,
            teardown.default_finish_poll_ms,
            tickMs,
            sleepMs,
        )) {
            session.finish();
            const status = session.stream.snapshot();
            const path = u.join(&.{ out, "asio-output.json" }) catch null;
            if (path) |p| {
                defer a.free(p);
                u.writeJson(p, .{ .outputLayout = output_layout, .outputChannels = output_channels, .renderer = renderer, .rendererMode = selection.mode, .rendererDelayFrames = @as(u32, if (lira_dll != null) 512 else 0), .state = @tagName(status.state), .receivedFrames = status.received_frames, .outputOrder = audio_order, .outputChannelLabels = audio_labels[0..output_channels], .sourceChannelIndices = audio_sources[0..output_channels], .physicalChannelIndices = audio_physical[0..output_channels], .outputHandoff = .{ .mode = "rust-pool-lease", .pcmCopiesBeforeAsioSubmit = @as(u32, 0), .poolBlocksReceived = status.pool_blocks_received, .poolBlocksReleased = status.pool_blocks_released, .dspTailFrames = status.dsp_tail_frames }, .outputProcessing = .{ .bypass = audio_config.?.processing.bypass, .effectiveBypass = status.dsp_bypassed, .placement = "rust-output-pool", .master = audio_config.?.processing.master, .trim = audio_config.?.processing.trim[0..output_channels], .delayFrames = audio_config.?.processing.delay_frames[0..output_channels], .limiter = .{ .enabled = audio_config.?.processing.limiter, .ceiling = audio_config.?.processing.ceiling, .releaseMs = audio_config.?.processing.release_ms, .lookaheadFrames = audio_config.?.processing.lookahead_frames } }, .playbackPolicy = .{ .lifetime = "session", .noInput = "silence", .clockSync = audio_config.?.clock_sync, .prebufferFrames = audio_config.?.prebuffer_frames, .startupTimeoutMs = @as(u32, 0), .rebufferTimeoutMs = @as(u32, 0), .maxRebuffers = @as(u32, 0), .drainTimeoutMs = audio_config.?.drain_timeout_ms }, .submittedFrames = status.submitted_frames, .callbacks = status.callbacks, .starvationFrames = status.starvation_frames, .rebuffers = status.rebuffers, .deviceSampleRate = status.device_sample_rate, .deviceBufferFrames = status.device_buffer_frames, .bufferedSourceFrames = status.buffered_source_frames, .sourceFrame = status.source_frame, .calibrationMaxFrames = status.calibration_max_frames, .lookaheadFrames = status.lookahead_frames, .prebufferFrames = status.prebuffer_frames, .rebufferWaitNs = status.rebuffer_wait_ns, .errorDetail = std.mem.sliceTo(&session.detail, 0), .failure = if (status.failure) |err| @errorName(err) else @as(?[]const u8, null) }) catch {};
            }
            session.destroy();
        } else {
            std.debug.print("host teardown fault: asio pipeline did not finish within {d}ms; retaining session context\n", .{teardown.default_finish_timeout_ms});
        }
    };
    const auto_primary = unified and (desktop.?.value.unifiedPrimaryPolicy == .objectCount or
        u.flag(args, "--experimental-auto-primary"));
    var receiver = try n.Receiver.init(root, pid, pipelines, u.flag(args, "--full-timing"), unified, auto_primary, recording.rawStreamStats);
    errdefer if (!capture_may_have_started) {
        // Hook has not started, so no producer can publish into this mapping.
        // Join the receiver before releasing its borrowed pipeline handles.
        while (receiver.finishFn(receiver.handle, null, 0) == 0) c.Sleep(5);
        while (true) {
            receiver.close() catch {
                c.Sleep(5);
                continue;
            };
            break;
        }
    };
    const snapshot = if (auto_primary) try u.symbol(
        *const fn (?*const anyopaque, u32, *u32, *u64) callconv(.C) c_int,
        &receiver.lib,
        "nsp_receiver_route_snapshot",
    ) else null;
    const set_primary = if (auto_primary) try u.symbol(
        *const fn (?*anyopaque, i32) callconv(.C) c_int,
        &pipelines[0].lib,
        "nsp_pipeline_request_primary_lane",
    ) else null;
    var election = primary_election.Election.init(.{});
    var candidates: [8]primary_election.Candidate = undefined;
    var last_capture = [_]u64{0} ** candidates.len;
    for (&candidates, 0..) |*candidate, slot| candidate.* = .{
        .pipeline = slot,
        .dynamic_objects = 0,
        .last_progress_ms = 0,
        .eligible = false,
    };
    // PCM ingress begins only after every output callback has been configured.
    if (pcm) |*session| {
        session.startIngress() catch |err| {
            reportPcmUnavailable(out, err) catch {};
            if (pcm_settings.?.routeToOutput) return err;
            session.stopAndFinish();
        };
    }
    // Resolve the current layout before checking the live Hook baseline.
    if (!fixture) n.refreshProfile(root, u.option(args, "--python") orelse "python.exe");
    var hook = try n.Hook.init(root, out, pid, owner, created, fixture);
    defer {
        u.remove(hook.path);
        a.free(hook.path);
    }
    if (!fixture) {
        const legacy = try u.checkModules(pid);
        var baseline = try hook.call("baseline");
        defer baseline.deinit();
        if (!u.yes(u.field(baseline.value, "baselineVerified"))) return error.BaselineNotVerified;
        hook.config.legacy_stopped = @intFromBool(legacy);
    }
    const capture = try u.join(&.{ root, "build/capture-scheduler-mmcss/nsp_native_capture.dll" });
    defer a.free(capture);
    const send = try u.join(&.{ root, "build/native-send/nsp_native_send.dll" });
    defer a.free(send);
    try n.Hook.text(&hook.config.capture, capture);
    try n.Hook.text(&hook.config.send, send);
    try n.Hook.text(&hook.config.mapping, receiver.mapping);
    try n.Hook.text(&hook.config.event, receiver.event);
    const marker = try u.join(&.{ out, "hook-session.json" });
    defer a.free(marker);
    try u.writeJson(marker, .{ .pid = pid, .created = created, .ownerPid = owner, .hookGeneration = 2, .scheduler = "zig" });
    var bridge = Bridge{ .pipelines = pipelines, .receiver = &receiver, .telemetry = &telemetry, .out = out, .unified = unified, .unified_slot_profile = if (unified) @tagName(desktop.?.value.unifiedSlotProfile) else null, .unified_primary_policy = if (unified) (if (auto_primary) "objectCount" else "legacy") else null, .renderer_layout = output_layout, .device_layout = if (desktop) |settings| settings.value.deviceLayout() else output_layout, .lsac_enabled = notebook_file != null, .audioRoute = if (outputRoute) |*route| route else null, .audioAutomatic = aoip_automatic, .audioSelected = aoip_selected };
    if (aoip_enabled) {
        for (pipelines, 0..) |*pipeline, i| {
            bridge.dspPipelines[i] = pipeline;
        }
        bridge.dspPipelineCount = pipelines.len;
    } else if (wasapi_profile != null) {
        bridge.dspPipelines[0] = wasapi_pipeline;
        bridge.dspPipelineCount = 1;
    } else if (audio != null) {
        bridge.dspPipelines[0] = &pipelines[audio_source];
        bridge.dspPipelineCount = 1;
    }
    var thread = try std.Thread.spawn(.{}, Bridge.run, .{&bridge});
    errdefer if (!capture_may_have_started) {
        bridge.stop.store(true, .release);
        thread.join();
    };
    var recorder = Recorder{ .telemetry = &telemetry, .out = out };
    var recordThread: ?std.Thread = if (recording.telemetrySnapshots) try std.Thread.spawn(.{}, Recorder.run, .{&recorder}) else null;
    defer teardown.joinRecordThread(&recorder, &recordThread);
    // Establish cleanup before the first Hook activation attempt, including timeouts.
    capture_may_have_started = true;
    var activation = hook.call("start") catch |err| {
        const failure = u.join(&.{ out, "start-error.json" }) catch null;
        if (failure) |path| {
            defer a.free(path);
            u.writeJson(path, .{ .errorName = @errorName(err) }) catch {};
        }
        if (pcm) |*session| session.stopAndFinish();
        try shutdown(&hook, &receiver, pipelines, &bridge, &thread, &recorder, &recordThread, out, &producer_stopped);
        return err;
    };
    activation.deinit();
    publishReady(out, ready_event) catch |err| {
        if (pcm) |*session| session.stopAndFinish();
        try shutdown(&hook, &receiver, pipelines, &bridge, &thread, &recorder, &recordThread, out, &producer_stopped);
        return err;
    };
    const deadline = if (u.option(args, "--duration-ms")) |v| c.GetTickCount64() + try std.fmt.parseInt(u64, v, 10) else std.math.maxInt(u64);
    var nextCheck: u64 = 0;
    var reportedAoipFault: u32 = 0;
    while (c.GetTickCount64() < deadline and !u.exists(stopFile)) {
        if (aoip_source) |source| {
            const fault = try pipelines[source].aoipFault();
            if (fault != reportedAoipFault) {
                const path = try u.join(&.{ out, "aoip-output-fault.json" });
                defer a.free(path);
                try u.writeJson(path, .{ .fault = fault, .captureAction = "unchanged" });
                reportedAoipFault = fault;
            }
        }
        if (audio) |session| {
            if (session.stream.snapshot().failure != null) break;
        }
        if (wasapi) |*session| {
            session.pollVolume();
            session.report(wasapi_report, wasapi_profile.?.endpointId, @intCast(wasapi_source)) catch {};
            if (session.failed()) break;
        }
        if (pcm) |*session| session.report(out, pcm_settings.?) catch {};
        if (receiver.failed(receiver.handle) != 0) break;
        if (snapshot) |read| {
            const now = c.GetTickCount64();
            for (&candidates, 0..) |*candidate, slot| {
                var count: u32 = 0;
                var capture_ns: u64 = 0;
                if (read(receiver.handle, @intCast(slot), &count, &capture_ns) == 1 and capture_ns != last_capture[slot]) {
                    last_capture[slot] = capture_ns;
                    candidate.dynamic_objects = count;
                    candidate.last_progress_ms = now;
                    candidate.eligible = true;
                }
            }
            const decision = election.update(now, &candidates, null);
            if (decision.changed) {
                const lane: i32 = if (decision.selected) |slot| @intCast(slot) else -1;
                if (set_primary.?(pipelines[0].handle, lane) != 0) break;
            }
        }
        if (c.GetTickCount64() >= nextCheck) {
            nextCheck = c.GetTickCount64() + 1000;
            var status = hook.call("status") catch {
                break;
            };
            const active = (u.number(u.field(status.value, "state")) catch 0) == 1;
            status.deinit();
            if (!active) break;
        }
        c.Sleep(100);
    }
    if (pcm) |*session| session.stopAndFinish();
    try shutdown(&hook, &receiver, pipelines, &bridge, &thread, &recorder, &recordThread, out, &producer_stopped);
    if (wasapi) |*session| {
        try session.drain();
        if (session.failed()) return error.WasapiOutputFailed;
    }
    if (audio) |session| {
        session.finish();
        if (session.stream.snapshot().failure != null) return error.AsioOutputFailed;
    }
}
fn shutdown(hook: *n.Hook, receiver: *n.Receiver, pipelines: []n.Pipeline, bridge: *Bridge, thread: *std.Thread, recorder: *Recorder, recordThread: *?std.Thread, out: []const u8, producer_stopped: *bool) !void {
    // Never free a mapping/renderer until Hook stop and receiver join are proven.
    var first_err: ?anyerror = null;
    var stats: ?std.json.Parsed(u.Value) = null;
    while (stats == null) {
        const identity = u.processIdentity(hook.pid) catch |err| {
            teardown.recordError(&first_err, err);
            break;
        };
        if (identity != hook.config.target_created) break;
        var result = hook.call("stop") catch {
            var inventory = u.modules(hook.pid) catch {
                c.Sleep(1000);
                continue;
            };
            defer inventory.deinit();
            if (!inventory.has("nsp_managed_hook_v2.dll")) break;
            if (hook.config.fixture == 0) {
                var baseline = hook.call("baseline") catch {
                    c.Sleep(1000);
                    continue;
                };
                defer baseline.deinit();
                if (u.yes(u.field(baseline.value, "baselineVerified"))) break;
            }
            c.Sleep(1000);
            continue;
        };
        if (!u.yes(u.field(result.value, "hookBytesRestored"))) {
            result.deinit();
            c.Sleep(1000);
            continue;
        }
        stats = result;
    }
    defer if (stats) |*v| v.deinit();
    var expected: u64 = receiver.received(receiver.handle);
    if (stats) |v| expected = u.number(u.field(v.value, "copies")) catch expected;
    const deadline = c.GetTickCount64() + 5000;
    while (receiver.received(receiver.handle) < expected and c.GetTickCount64() < deadline) c.Sleep(5);
    // The bridge queries receiver diagnostics. Join it before finishing or
    // destroying that handle; the final tap drain below covers pending output.
    bridge.stop.store(true, .release);
    thread.join();
    var report = while (true) {
        const r = receiver.finish() catch {
            c.Sleep(1000);
            continue;
        };
        break r;
    };
    defer report.deinit();
    producer_stopped.* = true;
    receiver.close() catch |err| {
        teardown.recordError(&first_err, err);
    };
    teardown.joinRecordThread(recorder, recordThread);
    // Renderer finish joins its producer; drain EOS from still-live tap handles
    // only after the bridge thread has joined, before destroying each pipeline.
    bridge.socket = c.socket(c.AF_INET, c.SOCK_DGRAM, c.IPPROTO_UDP);
    defer {
        if (bridge.socket != c.INVALID_SOCKET) _ = c.closesocket(bridge.socket);
    }
    if (bridge.socket != c.INVALID_SOCKET) {
        var nonblock: c_ulong = 1;
        _ = c.ioctlsocket(bridge.socket, @as(c_long, @bitCast(@as(u32, 0x8004667e))), &nonblock);
    }
    var passed = u.yes(u.field(report.value, "passed")) and (u.number(u.field(report.value, "received")) catch 0) == expected;
    if (stats) |v| {
        passed = passed and u.yes(u.field(v.value, "captureLibraryReleased")) and u.yes(u.field(v.value, "transportLibraryReleased"));
        for ([_][]const u8{ "queueDropped", "budgetRejected", "queueRemaining", "concurrentRejected", "faults", "sendErrors" }) |key| passed = passed and (u.number(u.field(v.value, key)) catch 1) == 0;
    }
    const SummaryCtx = struct {
        bridge: *Bridge,
        out: []const u8,
    };
    var summary_ctx = SummaryCtx{ .bridge = bridge, .out = out };
    const handleSummary = struct {
        fn run(ctx: *SummaryCtx, pipeline: *n.Pipeline, i: usize, summary_value: u.Value, err_slot: *?anyerror, ok: *bool) void {
            if (ctx.bridge.selected == i and ctx.bridge.socket != c.INVALID_SOCKET) {
                for (0..16) |_| {
                    ctx.bridge.pump(pipeline) catch |err| {
                        teardown.recordError(err_slot, err);
                        break;
                    };
                }
            }
            const enqueued = u.number(u.field(summary_value, "enqueued")) catch 0;
            ok.* = ok.* and (u.yes(u.field(summary_value, "passed")) or (enqueued == 0 and u.field(summary_value, "error") == .null and u.yes(u.field(summary_value, "threadStopped")) and (u.number(u.field(summary_value, "queueDropped")) catch 1) == 0));
            if (u.fmt("{s}/stream-{d}/native-summary.json", .{ ctx.out, i })) |path| {
                defer a.free(path);
                u.writeJson(path, summary_value) catch |err| {
                    teardown.recordError(err_slot, err);
                };
            } else |err| {
                teardown.recordError(err_slot, err);
            }
        }
    }.run;
    teardown.runPipelineShutdown(pipelines, &first_err, &passed, &summary_ctx, handleSummary);
    if (u.join(&.{ out, "observer.json" })) |reportPath| {
        defer a.free(reportPath);
        u.writeJson(reportPath, .{ .scheduler = "zig", .finalStats = if (stats) |v| v.value else @as(u.Value, .null), .nativeTransport = report.value, .streamSummary = .{ .passed = passed }, .telemetryBridgeError = bridge.failure, .telemetryRecordError = recorder.failure, .bridgeForwardedOutputBlocks = bridge.forwarded, .bridgeSendErrors = bridge.dropped }) catch |err| {
            teardown.recordError(&first_err, err);
        };
    } else |err| {
        teardown.recordError(&first_err, err);
    }
    c.Sleep(200);
    const final = finalTelemetry(bridge) catch null;
    if (final) |bytes| {
        defer a.free(bytes);
        if (u.join(&.{ out, "telemetry-summary.json" })) |path| {
            defer a.free(path);
            u.write(path, bytes) catch |err| {
                teardown.recordError(&first_err, err);
            };
        } else |err| {
            teardown.recordError(&first_err, err);
        }
    }
    try teardown.finalizeShutdown(first_err, passed);
}
fn finalTelemetry(bridge: *Bridge) ![]u8 {
    const status = try bridge.telemetry.query("status");
    defer a.free(status);
    const snapshot = try bridge.telemetry.query("snapshot");
    defer a.free(snapshot);
    const history600 = try bridge.telemetry.query("history600");
    defer a.free(history600);
    const history3600 = try bridge.telemetry.query("history3600");
    defer a.free(history3600);
    return u.fmt("{{\"status\":{s},\"snapshot\":{s},\"history600\":{s},\"history3600\":{s},\"bridgeForwardedOutputBlocks\":{d},\"bridgeSendErrors\":{d}}}", .{ status, snapshot, history600, history3600, bridge.forwarded, bridge.dropped });
}

test "Process.terminateAndClose terminates hung child and clears handle" {
    var child = try u.spawn(&.{ "python.exe", "-c", "import time; time.sleep(30)" });
    const pid = child.pid;
    try std.testing.expect((try u.processIdentity(pid)) != null);
    child.terminateAndClose(0);
    try std.testing.expect(child.handle == null);
    try std.testing.expect((try u.processIdentity(pid)) == null);
}

test "Telemetry.start terminates child and releases port on authentication failure" {
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const root_dir = try tmp.dir.realpathAlloc(a, ".");
    defer a.free(root_dir);
    const script_path = try u.join(&.{ root_dir, "modules/telemetry/standalone.py" });
    defer a.free(script_path);
    const pid_path = try u.join(&.{ root_dir, "child.pid" });
    defer a.free(pid_path);
    try u.write(
        script_path,
        "import argparse, json, os, socket, time\n" ++
            "p = argparse.ArgumentParser()\n" ++
            "p.add_argument('--control-port', type=int, required=True)\n" ++
            "p.add_argument('--secret', required=True)\n" ++
            "p.add_argument('--http-port', type=int, required=True)\n" ++
            "p.add_argument('--origin', default='')\n" ++
            "p.add_argument('--output-layout', default='7.1.4')\n" ++
            "p.add_argument('--observed-dir', required=True)\n" ++
            "args = p.parse_args()\n" ++
            "srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)\n" ++
            "if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):\n" ++
            "    srv.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)\n" ++
            "srv.bind(('127.0.0.1', args.http_port))\n" ++
            "srv.listen(1)\n" ++
            "with open(os.path.join(args.observed_dir, 'child.pid'), 'w', encoding='utf-8') as f:\n" ++
            "    f.write(str(os.getpid()))\n" ++
            "ctrl = socket.create_connection(('127.0.0.1', args.control_port), timeout=5)\n" ++
            "ctrl.sendall((json.dumps({'secret': 'wrong'}) + '\\n').encode('utf-8'))\n" ++
            "time.sleep(30)\n",
    );
    var probe = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{});
    const port = probe.listen_address.getPort();
    probe.deinit();
    const port_str = try u.fmt("{d}", .{port});
    defer a.free(port_str);
    try std.testing.expectError(
        error.TelemetryAuthentication,
        Telemetry.start(root_dir, "python.exe", port_str, "http://127.0.0.1:8765", "7.1.4", root_dir),
    );
    const pid_bytes = try u.read(pid_path);
    defer a.free(pid_bytes);
    const child_pid = try std.fmt.parseInt(u32, std.mem.trim(u8, pid_bytes, " \r\n\t"), 10);
    try std.testing.expect((try u.processIdentity(child_pid)) == null);
    var rebound = try (try std.net.Address.parseIp4("127.0.0.1", port)).listen(.{});
    rebound.deinit();
}

test "Telemetry.close terminates hung child and releases port after timeout" {
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const root_dir = try tmp.dir.realpathAlloc(a, ".");
    defer a.free(root_dir);
    const script_path = try u.join(&.{ root_dir, "modules/telemetry/standalone.py" });
    defer a.free(script_path);
    try u.write(
        script_path,
        "import argparse, json, socket, time\n" ++
            "p = argparse.ArgumentParser()\n" ++
            "p.add_argument('--control-port', type=int, required=True)\n" ++
            "p.add_argument('--secret', required=True)\n" ++
            "p.add_argument('--http-port', type=int, required=True)\n" ++
            "p.add_argument('--origin', default='')\n" ++
            "p.add_argument('--output-layout', default='7.1.4')\n" ++
            "p.add_argument('--observed-dir', required=True)\n" ++
            "args = p.parse_args()\n" ++
            "srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)\n" ++
            "if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):\n" ++
            "    srv.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)\n" ++
            "srv.bind(('127.0.0.1', args.http_port))\n" ++
            "srv.listen(1)\n" ++
            "ctrl = socket.create_connection(('127.0.0.1', args.control_port), timeout=5)\n" ++
            "ctrl.sendall((json.dumps({'secret': args.secret}) + '\\n').encode('utf-8'))\n" ++
            "ctrl.sendall((json.dumps({'udp': ['127.0.0.1', 9999]}) + '\\n').encode('utf-8'))\n" ++
            "time.sleep(30)\n",
    );
    var probe = try (try std.net.Address.parseIp4("127.0.0.1", 0)).listen(.{});
    const port = probe.listen_address.getPort();
    probe.deinit();
    const port_str = try u.fmt("{d}", .{port});
    defer a.free(port_str);
    var telemetry = try Telemetry.start(root_dir, "python.exe", port_str, "http://127.0.0.1:8765", "7.1.4", root_dir);
    const child_pid = telemetry.process.pid;
    try std.testing.expect((try u.processIdentity(child_pid)) != null);
    const started_ms = c.GetTickCount64();
    telemetry.close();
    const elapsed_ms = c.GetTickCount64() - started_ms;
    try std.testing.expect(!telemetry.healthy);
    try std.testing.expect(elapsed_ms >= 4_000 and elapsed_ms < 15_000);
    try std.testing.expect(telemetry.process.handle == null);
    try std.testing.expect((try u.processIdentity(child_pid)) == null);
    var rebound = try (try std.net.Address.parseIp4("127.0.0.1", port)).listen(.{});
    rebound.deinit();
}

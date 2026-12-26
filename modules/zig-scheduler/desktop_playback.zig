//! Shared immutable per-session playback settings; also used by FSA/CLI clients.
const std = @import("std");
const processing = @import("output_processing.zig");
const layout = @import("output_layout.zig");
const module_guard = @import("module_guard.zig");
pub const Limiter = struct { enabled: bool = true, ceiling: f64 = 0.99, releaseMs: f64 = 50, lookaheadFrames: u32 = 48 };
pub const LoudnessLevel = extern struct { splDb: f64, lowDb: f64, highDb: f64 };
pub const Loudness = struct {
    referenceSplDb: f64,
    levels: []const LoudnessLevel,

    fn validate(self: Loudness) !void {
        if (!std.math.isFinite(self.referenceSplDb) or self.referenceSplDb < 20 or self.referenceSplDb > 100 or
            self.levels.len < 2 or self.levels.len > 16) return error.InvalidLoudnessProfile;
        var prior: f64 = 19;
        for (self.levels) |level| {
            if (!std.math.isFinite(level.splDb) or level.splDb <= prior or level.splDb < 20 or
                !std.math.isFinite(level.lowDb) or level.lowDb < 0 or level.lowDb > 4 or
                !std.math.isFinite(level.highDb) or level.highDb < 0 or level.highDb > 1)
                return error.InvalidLoudnessProfile;
            prior = level.splDb;
        }
        const reference = self.levels[self.levels.len - 1];
        if (reference.splDb != self.referenceSplDb or reference.lowDb != 0 or reference.highDb != 0)
            return error.InvalidLoudnessProfile;
    }
};
pub const EqBand = struct {
    enabled: bool = true,
    type: []const u8 = "PK",
    frequencyHz: f64 = 1000,
    gainDb: f64 = 0,
    q: f64 = 1.41,

    pub fn toNative(self: EqBand) !processing.EqBand {
        const filter_type = processing.EqFilterType.fromName(self.type) orelse return error.InvalidOutputConfig;
        const band = processing.EqBand{
            .enabled = @intFromBool(self.enabled),
            .filter_type = @intFromEnum(filter_type),
            .frequency_hz = self.frequencyHz,
            .gain_db = self.gainDb,
            .q = self.q,
        };
        try band.validate();
        return band;
    }
};

pub const EqChannelBands = struct {
    L: ?[]const EqBand = null,
    R: ?[]const EqBand = null,
    C: ?[]const EqBand = null,
    LFE: ?[]const EqBand = null,
    Ls: ?[]const EqBand = null,
    Rs: ?[]const EqBand = null,
    Lrs: ?[]const EqBand = null,
    Rrs: ?[]const EqBand = null,
    Ltf: ?[]const EqBand = null,
    Rtf: ?[]const EqBand = null,
    Ltr: ?[]const EqBand = null,
    Rtr: ?[]const EqBand = null,
    Lw: ?[]const EqBand = null,
    Rw: ?[]const EqBand = null,
    Ltm: ?[]const EqBand = null,
    Rtm: ?[]const EqBand = null,

    pub fn get(self: EqChannelBands, label: []const u8) ?[]const EqBand {
        if (std.mem.eql(u8, label, "L")) return self.L;
        if (std.mem.eql(u8, label, "R")) return self.R;
        if (std.mem.eql(u8, label, "C")) return self.C;
        if (std.mem.eql(u8, label, "LFE")) return self.LFE;
        if (std.mem.eql(u8, label, "Ls")) return self.Ls;
        if (std.mem.eql(u8, label, "Rs")) return self.Rs;
        if (std.mem.eql(u8, label, "Lrs")) return self.Lrs;
        if (std.mem.eql(u8, label, "Rrs")) return self.Rrs;
        if (std.mem.eql(u8, label, "Ltf")) return self.Ltf;
        if (std.mem.eql(u8, label, "Rtf")) return self.Rtf;
        if (std.mem.eql(u8, label, "Ltr")) return self.Ltr;
        if (std.mem.eql(u8, label, "Rtr")) return self.Rtr;
        if (std.mem.eql(u8, label, "Lw")) return self.Lw;
        if (std.mem.eql(u8, label, "Rw")) return self.Rw;
        if (std.mem.eql(u8, label, "Ltm")) return self.Ltm;
        if (std.mem.eql(u8, label, "Rtm")) return self.Rtm;
        return null;
    }

    pub fn validate(self: EqChannelBands) !void {
        const all = [_]?[]const EqBand{
            self.L,   self.R,   self.C,   self.LFE,
            self.Ls,  self.Rs,  self.Lrs, self.Rrs,
            self.Ltf, self.Rtf, self.Ltr, self.Rtr,
            self.Lw,  self.Rw,  self.Ltm, self.Rtm,
        };
        for (all) |maybe_bands| {
            if (maybe_bands) |bands| {
                if (bands.len > processing.max_eq_bands) return error.InvalidOutputConfig;
                for (bands) |band| _ = try band.toNative();
            }
        }
    }
};

pub const EqConfig = struct {
    enabled: bool = false,
    preampDb: f64 = 0,
    globalBands: ?[]const EqBand = null,
    channelBands: ?EqChannelBands = null,

    pub fn validate(self: EqConfig) !void {
        if (!std.math.isFinite(self.preampDb) or self.preampDb < -24 or self.preampDb > 24)
            return error.InvalidOutputConfig;
        if (self.globalBands) |bands| {
            if (bands.len > processing.max_eq_bands) return error.InvalidOutputConfig;
            for (bands) |band| _ = try band.toNative();
        }
        if (self.channelBands) |channels| try channels.validate();
    }
};

pub const ConvolutionChannelFiles = struct {
    L: ?[]const u8 = null,
    R: ?[]const u8 = null,
    C: ?[]const u8 = null,
    LFE: ?[]const u8 = null,
    Ls: ?[]const u8 = null,
    Rs: ?[]const u8 = null,
    Lrs: ?[]const u8 = null,
    Rrs: ?[]const u8 = null,
    Ltf: ?[]const u8 = null,
    Rtf: ?[]const u8 = null,
    Ltr: ?[]const u8 = null,
    Rtr: ?[]const u8 = null,
    Lw: ?[]const u8 = null,
    Rw: ?[]const u8 = null,
    Ltm: ?[]const u8 = null,
    Rtm: ?[]const u8 = null,

    pub fn get(self: ConvolutionChannelFiles, label: []const u8) ?[]const u8 {
        if (std.mem.eql(u8, label, "L")) return self.L;
        if (std.mem.eql(u8, label, "R")) return self.R;
        if (std.mem.eql(u8, label, "C")) return self.C;
        if (std.mem.eql(u8, label, "LFE")) return self.LFE;
        if (std.mem.eql(u8, label, "Ls")) return self.Ls;
        if (std.mem.eql(u8, label, "Rs")) return self.Rs;
        if (std.mem.eql(u8, label, "Lrs")) return self.Lrs;
        if (std.mem.eql(u8, label, "Rrs")) return self.Rrs;
        if (std.mem.eql(u8, label, "Ltf")) return self.Ltf;
        if (std.mem.eql(u8, label, "Rtf")) return self.Rtf;
        if (std.mem.eql(u8, label, "Ltr")) return self.Ltr;
        if (std.mem.eql(u8, label, "Rtr")) return self.Rtr;
        if (std.mem.eql(u8, label, "Lw")) return self.Lw;
        if (std.mem.eql(u8, label, "Rw")) return self.Rw;
        if (std.mem.eql(u8, label, "Ltm")) return self.Ltm;
        if (std.mem.eql(u8, label, "Rtm")) return self.Rtm;
        return null;
    }

    pub fn hasAnyFile(self: ConvolutionChannelFiles) bool {
        const all = [_]?[]const u8{
            self.L,   self.R,   self.C,   self.LFE,
            self.Ls,  self.Rs,  self.Lrs, self.Rrs,
            self.Ltf, self.Rtf, self.Ltr, self.Rtr,
            self.Lw,  self.Rw,  self.Ltm, self.Rtm,
        };
        for (all) |maybe_path| {
            if (maybe_path) |path| if (path.len != 0) return true;
        }
        return false;
    }

    pub fn validate(self: ConvolutionChannelFiles) !void {
        const all = [_]?[]const u8{
            self.L,   self.R,   self.C,   self.LFE,
            self.Ls,  self.Rs,  self.Lrs, self.Rrs,
            self.Ltf, self.Rtf, self.Ltr, self.Rtr,
            self.Lw,  self.Rw,  self.Ltm, self.Rtm,
        };
        for (all) |maybe_path| {
            if (maybe_path) |path| {
                if (path.len != 0) try module_guard.validateSafeDrivePath(path);
            }
        }
    }
};

pub const ConvolutionConfig = struct {
    enabled: bool = false,
    gainDb: f64 = 0,
    globalFile: ?[]const u8 = null,
    channelFiles: ?ConvolutionChannelFiles = null,

    pub fn hasAnyFile(self: ConvolutionConfig) bool {
        if (self.globalFile) |path| if (path.len != 0) return true;
        if (self.channelFiles) |channels| if (channels.hasAnyFile()) return true;
        return false;
    }

    pub fn validate(self: ConvolutionConfig) !void {
        if (!std.math.isFinite(self.gainDb) or self.gainDb < -24 or self.gainDb > 24)
            return error.InvalidOutputConfig;
        if (self.globalFile) |path| {
            if (path.len != 0) try module_guard.validateSafeDrivePath(path);
        }
        if (self.channelFiles) |channels| try channels.validate();
    }
};

pub const OutputProcessing = struct {
    bypass: bool = false,
    // Always renderer-standard order, before device routing; source is 48 kHz.
    trim: ?[]const f64 = null,
    delayFrames: ?[]const u32 = null,
    limiter: Limiter = .{},
    loudness: ?Loudness = null,
    eq: ?EqConfig = null,
    convolution: ?ConvolutionConfig = null,
};
pub const PositionMapping = struct { mode: []const u8 = "scaled", reference: f64 = 1 };
pub const Routing = struct { sourceChannelIndices: ?[]const u32 = null, physicalChannels: ?[]const u32 = null };
pub const RoarCustomLayout = struct { version: u32 = 1, measurementFile: ?[]const u8 = null };
pub const Recording = struct { pcm: bool = false, telemetrySnapshots: bool = false, rawStreamStats: bool = false };
pub const Wasapi = struct { dllPath: []const u8 = "", endpointId: []const u8, mode: []const u8 = "shared", periodFrames: u32 = 480 };
pub const BrowserIdentity = struct { enabled: bool = false, nodeExe: []const u8 = "", agentScript: []const u8 = "", backendExe: []const u8 = "", identityFile: []const u8 = "", devtoolsUrl: []const u8 = "http://127.0.0.1:9229", devtoolsActivePortFile: ?[]const u8 = null, metadataPort: u16 = 8784, extensionId: []const u8 = "", leaseMs: u32 = 500, sourceTabId: u32 = 0 };
pub const PcmCapture = struct { enabled: bool = false, captureDll: []const u8 = "", ingressDll: []const u8 = "", inputEndpointId: []const u8 = "", sourcePid: u32 = 0, routeToOutput: bool = false, browserIdentity: ?BrowserIdentity = null };
pub const MediaFoundation = struct { enabled: bool = false };
pub const Upmix = struct {
    enabled: bool = false,
    dllPath: ?[]const u8 = null,
    cpuFallbackDll: ?[]const u8 = null,
    modelPath: ?[]const u8 = null,
    freeSurroundDll: ?[]const u8 = null,
};
pub const Lsac = struct {
    enabled: bool = false,
    filterFile: ?[]const u8 = null,
    virtualBass: ?NotebookBass = null,
    loudness: ?Loudness = null,
    gain: ?f64 = null,
    limiter: ?Limiter = null,
    trim: ?[]const f64 = null,
    delayFrames: ?[]const u32 = null,
};
pub const NotebookBass = struct { enabled: bool = false, amount: f64 = 0.18, highpassHz: f64 = 130 };
// Backend identity and backend-specific mode are separate. Legacy `olr` is
// accepted only as shorthand for ROAR's OLR mode, never as another backend.
pub const Selection = struct { backend: []const u8, mode: ?[]const u8 };
pub fn select(renderer: []const u8, mode: ?[]const u8) !Selection {
    if (std.mem.eql(u8, renderer, "roar") or std.mem.eql(u8, renderer, "olr")) {
        if (mode) |value| if (!std.mem.eql(u8, value, "olr")) return error.InvalidRendererMode;
        return .{ .backend = "roar", .mode = "olr" };
    }
    if (std.mem.eql(u8, renderer, "lira")) {
        if (mode != null) return error.InvalidRendererMode;
        return .{ .backend = "lira", .mode = null };
    }
    return error.InvalidDesktopPlayback;
}
pub const UnifiedSlotProfile = enum(u32) { standard = 0, dtsxHtCompact = 1 };
pub const UnifiedPrimaryPolicy = enum { legacy, objectCount };

pub const Config = struct {
    outputBackend: []const u8 = "asio",
    sourcePolicy: []const u8 = "fixed",
    unifiedSlotProfile: UnifiedSlotProfile = .standard,
    unifiedPrimaryPolicy: UnifiedPrimaryPolicy = .legacy,
    aoip: ?@import("aoip_config.zig").File = null,
    wasapi: ?Wasapi = null,
    pcmCapture: ?PcmCapture = null,
    mediaFoundation: ?MediaFoundation = null,
    wasapiUpmix: ?Upmix = null,
    lsac: ?Lsac = null,
    browserIdentity: ?BrowserIdentity = null,
    recording: Recording = .{},
    outputLayout: []const u8 = "7.1.4",
    preservedOutputLayout: ?[]const u8 = null,
    roarCustomLayout: ?RoarCustomLayout = null,
    renderer: []const u8 = "roar",
    mode: ?[]const u8 = null,
    bridgeDll: []const u8 = "",
    notebookFilterFile: ?[]const u8 = null,
    notebookVirtualBass: ?NotebookBass = null,
    rendererDll: []const u8 = "",
    asioDll: []const u8 = "",
    driver: []const u8 = "",
    sourceStream: u32 = 0,
    channelOrder: []const u8 = "olr",
    sampleRate: f64 = 48000,
    bufferFrames: u32 = 0,
    master: f64 = 1,
    outputProcessing: ?OutputProcessing = null,
    positionMapping: ?PositionMapping = null,
    routing: ?Routing = null,
    clockSync: bool = true,
    prebufferFrames: u32 = 0,
    // Deprecated compatibility fields: no-input output is always resident.
    startupTimeoutMs: u32 = 0,
    rebufferTimeoutMs: u32 = 0,
    maxRebuffers: u32 = 0,
    drainTimeoutMs: u32 = 5000,
    pub fn browserBinding(self: Config) ?BrowserIdentity {
        return self.browserIdentity orelse if (self.pcmCapture) |capture| capture.browserIdentity else null;
    }
    pub fn lsacEnabled(self: Config) bool {
        return if (self.lsac) |adapter| adapter.enabled else self.notebookFilterFile != null;
    }
    pub fn filterFile(self: Config) ?[]const u8 {
        if (!self.lsacEnabled()) return null;
        return if (self.lsac) |adapter| adapter.filterFile else self.notebookFilterFile;
    }
    pub fn virtualBass(self: Config) ?NotebookBass {
        if (!self.lsacEnabled()) return null;
        return if (self.lsac) |adapter| adapter.virtualBass else self.notebookVirtualBass;
    }
    pub fn preset(self: Config) !layout.presets.Preset {
        if (std.mem.eql(u8, self.outputLayout, "roar-custom-6dof")) return error.ReservedCustomLayoutNotReady;
        // Legacy stereo profiles described the device output, not the renderer.
        if (self.lsac == null and self.notebookFilterFile != null and std.mem.eql(u8, self.outputLayout, "2.0"))
            return layout.presets.get("7.1.4").?;
        return layout.presets.get(self.outputLayout) orelse error.UnsupportedOutputLayout;
    }
    pub fn deviceLayout(self: Config) []const u8 {
        return if (self.lsacEnabled()) "2.0" else self.outputLayout;
    }
    pub fn channelCount(self: Config) usize {
        return if (self.lsacEnabled()) 2 else (self.preset() catch unreachable).labels.len;
    }
    pub fn processingConfig(self: Config) processing.Config {
        const supplied = self.outputProcessing orelse OutputProcessing{};
        const lsac_enabled = self.lsacEnabled();
        const adapter = if (lsac_enabled) self.lsac else null;
        const gain = if (adapter) |profile| profile.gain orelse self.master else self.master;
        const limiter = if (adapter) |profile| profile.limiter orelse supplied.limiter else supplied.limiter;
        const count = self.channelCount();
        var result = processing.Config{ .channels = @intCast(count), .bypass = supplied.bypass, .master = gain, .limiter = limiter.enabled, .ceiling = limiter.ceiling, .release_ms = limiter.releaseMs, .lookahead_frames = limiter.lookaheadFrames };
        if (lsac_enabled) {
            const trim = if (adapter) |profile| profile.trim else null;
            const delay_frames = if (adapter) |profile| profile.delayFrames else null;
            if (trim) |values| {
                @memcpy(result.trim[0..count], values);
            } else if (supplied.trim) |values| {
                if (values.len == count) @memcpy(result.trim[0..count], values);
            }
            if (delay_frames) |values| {
                @memcpy(result.delay_frames[0..count], values);
            } else if (supplied.delayFrames) |values| {
                if (values.len == count) @memcpy(result.delay_frames[0..count], values);
            }
        } else {
            if (supplied.trim) |values| @memcpy(result.trim[0..count], values);
            if (supplied.delayFrames) |values| @memcpy(result.delay_frames[0..count], values);
        }
        if (supplied.eq) |eq| {
            result.eq_enabled = eq.enabled;
            result.eq_preamp_db = eq.preampDb;
            if (eq.globalBands) |bands| {
                const n = @min(bands.len, processing.max_eq_bands);
                result.eq_global_count = @intCast(n);
                for (bands[0..n], 0..) |band, i| {
                    result.eq_global_bands[i] = band.toNative() catch .{
                        .enabled = @intFromBool(band.enabled),
                        .filter_type = @intFromEnum(processing.EqFilterType.fromName(band.type) orelse .pk),
                        .frequency_hz = band.frequencyHz,
                        .gain_db = band.gainDb,
                        .q = band.q,
                    };
                }
            }
            if (eq.channelBands) |channel_bands| {
                const stereo = [_][]const u8{ "L", "R" };
                const device_labels = if (lsac_enabled) &stereo else (self.preset() catch unreachable).labels;
                for (0..count) |ch| {
                    if (channel_bands.get(device_labels[ch])) |bands| {
                        const n = @min(bands.len, processing.max_eq_bands);
                        result.eq_channel_counts[ch] = @intCast(n);
                        for (bands[0..n], 0..) |band, i| {
                            result.eq_channel_bands[ch][i] = band.toNative() catch .{
                                .enabled = @intFromBool(band.enabled),
                                .filter_type = @intFromEnum(processing.EqFilterType.fromName(band.type) orelse .pk),
                                .frequency_hz = band.frequencyHz,
                                .gain_db = band.gainDb,
                                .q = band.q,
                            };
                        }
                    }
                }
            }
        }
        if (!lsac_enabled) {
            if (supplied.convolution) |conv| {
                result.conv_enabled = conv.enabled and conv.hasAnyFile();
            }
        }
        return result;
    }
    pub fn loudness(self: Config) ?Loudness {
        if (!self.lsacEnabled()) return null;
        return if (self.lsac) |adapter| adapter.loudness else if (self.outputProcessing) |output| output.loudness else null;
    }
    pub fn sources(self: Config) ![]const u32 {
        const count = self.channelCount();
        if (std.mem.eql(u8, self.outputBackend, "aoip") or std.mem.eql(u8, self.outputBackend, "wasapi")) return layout.identity[0..count];
        if (std.mem.eql(u8, self.channelOrder, "custom")) {
            const route = self.routing orelse return error.CustomRoutingRequired;
            const indices = route.sourceChannelIndices orelse return error.CustomRoutingRequired;
            if (indices.len != count) return error.InvalidSourceChannelCount;
            for (indices) |index| if (index >= count) return error.InvalidSourceChannel;
            return indices;
        }
        if (self.routing) |route| if (route.sourceChannelIndices != null) return error.CustomRoutingNeedsCustomOrder;
        if (std.mem.eql(u8, self.channelOrder, "olr")) return layout.identity[0..count];
        if (std.mem.eql(u8, self.channelOrder, "dvs-speakers")) {
            if (!std.mem.eql(u8, self.outputLayout, "7.1.4")) return error.DvsOrderRequires714;
            return &layout.dvs_sources;
        }
        return error.UnknownOutputOrder;
    }
    pub fn physical(self: Config) ![]const u32 {
        const count = self.channelCount();
        if (std.mem.eql(u8, self.outputBackend, "aoip") or std.mem.eql(u8, self.outputBackend, "wasapi")) return layout.identity[0..count];
        const indices = if (self.routing) |route| route.physicalChannels orelse layout.identity[0..count] else layout.identity[0..count];
        if (indices.len != count) return error.InvalidPhysicalChannelCount;
        for (indices, 0..) |index, i| {
            if (index > 255) return error.InvalidPhysicalChannel;
            for (indices[0..i]) |previous| if (previous == index) return error.DuplicatePhysicalChannel;
        }
        return indices;
    }
    pub const LiveDspTarget = struct {
        channels: u32,
        labels: [16][]const u8 = [_][]const u8{""} ** 16,
        convolution_supported: bool,
    };
    pub fn liveDspTarget(self: Config) !LiveDspTarget {
        const stereo = [_][]const u8{ "L", "R" };
        const definition = try self.preset();
        const device_labels: []const []const u8 = if (self.lsacEnabled()) &stereo else definition.labels;
        var target = LiveDspTarget{
            .channels = @intCast(device_labels.len),
            .convolution_supported = !std.mem.eql(u8, self.outputBackend, "wasapi"),
        };
        @memcpy(target.labels[0..device_labels.len], device_labels);
        return target;
    }
    pub fn labels(self: Config) ![16][]const u8 {
        var result: [16][]const u8 = [_][]const u8{""} ** 16;
        const definition = try self.preset();
        const stereo = [_][]const u8{ "L", "R" };
        const labels_for_device = if (self.lsacEnabled()) &stereo else definition.labels;
        for (try self.sources(), 0..) |source, i| result[i] = labels_for_device[source];
        return result;
    }
    /// Apply existing controls only; no driver operation or scheduling here.
    pub fn applyOutput(self: Config, target: anytype) !void {
        const source = try self.sources();
        const physical_channels = try self.physical();
        target.source_channels = @intCast(self.channelCount());
        target.output_channels = @intCast(self.channelCount());
        for (0..self.channelCount()) |i| {
            target.sources[i] = source[i];
            target.physical[i] = @intCast(physical_channels[i]);
        }
        target.sample_rate = self.sampleRate;
        target.buffer_frames = @intCast(self.bufferFrames);
        target.processing = self.processingConfig();
        target.clock_sync = self.clockSync;
        target.prebuffer_frames = self.prebufferFrames;
        target.startup_timeout_ms = 0;
        target.rebuffer_timeout_ms = 0;
        target.max_rebuffers = 0;
        target.drain_timeout_ms = self.drainTimeoutMs;
    }
    pub fn validateSpatialFormat(self: Config, active_format: ?[]const u8) !void {
        if (self.unifiedSlotProfile == .dtsxHtCompact and
            !std.mem.eql(u8, active_format orelse "", "DTSXForHomeTheater"))
            return error.CompactSlotsRequireActiveDtsxHt;
    }

    /// Saved Unified profiles follow the session endpoint. Resolve it before
    /// loading capture or output modules.
    pub fn resolvePcmInput(self: *Config, allocator: std.mem.Allocator, endpoint: []const u8) !void {
        if (std.mem.eql(u8, self.sourcePolicy, "unified")) {
            if (self.pcmCapture) |*capture| {
                if (capture.enabled) {
                    if (!validRenderEndpoint(endpoint)) return error.InvalidPcmInputEndpoint;
                    capture.inputEndpointId = try allocator.dupe(u8, endpoint);
                }
            }
        }
        try self.validateRuntime();
    }

    pub fn validateRuntime(self: Config) !void {
        try self.validate();
        if (self.pcmCapture) |capture| {
            if (capture.enabled) {
                if (!validRenderEndpoint(capture.inputEndpointId)) return error.InvalidPcmInputEndpoint;
                if (self.wasapi) |sink| {
                    if (std.ascii.eqlIgnoreCase(sink.endpointId, capture.inputEndpointId))
                        return error.PcmInputEqualsOutput;
                }
            }
        }
    }

    pub fn validate(self: Config) !void {
        const network = std.mem.eql(u8, self.outputBackend, "aoip");
        const wasapi = std.mem.eql(u8, self.outputBackend, "wasapi");
        const unified = std.mem.eql(u8, self.sourcePolicy, "unified");
        if (!unified and (self.unifiedSlotProfile != .standard or self.unifiedPrimaryPolicy != .legacy))
            return error.UnifiedInputRequired;
        const core = try self.preset();
        if (self.preservedOutputLayout) |saved_layout| {
            if (layout.presets.get(saved_layout) == null) return error.UnsupportedOutputLayout;
        }
        const renderer = try select(self.renderer, self.mode);
        if (self.lsac != null and (self.notebookFilterFile != null or self.notebookVirtualBass != null or
            (self.outputProcessing != null and self.outputProcessing.?.loudness != null))) return error.ConflictingLsacConfig;
        if (self.lsacEnabled()) {
            if (!wasapi or core.code != 714) return error.LsacRequires714Wasapi;
            try absolute(self.filterFile() orelse return error.LsacFilterRequired);
            if (self.virtualBass()) |bass| {
                if (!std.math.isFinite(bass.amount) or bass.amount < 0 or bass.amount > 0.5 or !std.math.isFinite(bass.highpassHz) or (bass.highpassHz != 0 and (bass.highpassHz < 80 or bass.highpassHz > 180))) return error.InvalidVirtualBass;
            }
            if (self.loudness()) |profile| try profile.validate();
        } else if (self.notebookVirtualBass != null or (self.outputProcessing != null and self.outputProcessing.?.loudness != null)) {
            return error.LsacAdapterRequired;
        }
        if (self.wasapiUpmix) |upmix| if (upmix.enabled) {
            if (!unified or core.code != 714 or self.pcmCapture == null or !self.pcmCapture.?.enabled)
                return error.UpmixRequiresUnifiedPcm714;
            try absolute(upmix.dllPath orelse return error.UpmixPathRequired);
            try absolute(upmix.modelPath orelse return error.UpmixPathRequired);
            try absolute(upmix.freeSurroundDll orelse return error.UpmixPathRequired);
            if (upmix.cpuFallbackDll) |fallback| try absolute(fallback);
        };
        if (!unified and !std.mem.eql(u8, self.sourcePolicy, "fixed") and !std.mem.eql(u8, self.sourcePolicy, "active")) return error.InvalidSourcePolicy;
        if (unified and (!std.mem.eql(u8, renderer.backend, "roar") or self.sourceStream != 0))
            return error.UnifiedInputRequiresRoarStreamZero;
        if (unified and self.pcmCapture != null and self.pcmCapture.?.routeToOutput)
            return error.UnifiedInputConflictsWithDedicatedPcm;

        if (!network and !wasapi and !std.mem.eql(u8, self.outputBackend, "asio")) return error.InvalidOutputBackend;
        if (self.aoip) |settings| _ = try @import("aoip_config.zig").native(settings);
        if (network) {
            if (self.aoip == null) return error.AoipConfigRequired;
            // Keep inactive ASIO settings for switching back; native AoIP uses
            // standard renderer channels and its own buffering configuration.
            if (self.sampleRate != 48000) return error.AoipRequires48000;
        } else if (wasapi) {
            const settings = self.wasapi orelse return error.WasapiConfigRequired;
            if (!std.mem.eql(u8, settings.mode, "shared") and !std.mem.eql(u8, settings.mode, "exclusive")) return error.InvalidWasapiMode;
            if (settings.periodFrames < 128 or settings.periodFrames > 1920) return error.InvalidWasapiPeriod;
            try absolute(settings.dllPath);
            if (!validRenderEndpoint(settings.endpointId)) return error.InvalidWasapiEndpoint;
            if (self.sampleRate != 48000 or !self.lsacEnabled()) return error.WasapiRequiresLsac48000;
            if (!unified and !std.mem.eql(u8, self.sourcePolicy, "fixed")) return error.WasapiRequiresFixedSource;
            // Keep inactive ASIO channelOrder, routing, and multi-channel
            // outputProcessing settings for switching back; WASAPI always
            // outputs stereo L/R through LSAC.
        } else {
            if (!std.mem.startsWith(u8, self.driver, "asio:") or self.driver.len > 4095 or std.mem.indexOfScalar(u8, self.driver, 0) != null) return error.InvalidDesktopPlayback;
            try absolute(self.asioDll);
        }
        if (self.browserIdentity != null and self.pcmCapture != null and self.pcmCapture.?.browserIdentity != null)
            return error.ConflictingBrowserIdentityConfig;
        if (self.browserBinding()) |identity| {
            if (identity.enabled) {
                if (self.pcmCapture == null or !self.pcmCapture.?.enabled) return error.BrowserIdentityRequiresPcm;
                try absolute(identity.nodeExe);
                try absolute(identity.agentScript);
                try absolute(identity.backendExe);
                try absolute(identity.identityFile);
                if (identity.devtoolsActivePortFile) |file| try absolute(file);
                if (identity.leaseMs < 100 or identity.leaseMs > 5000 or identity.metadataPort == 0 or identity.extensionId.len != 32) return error.InvalidBrowserIdentity;
                for (identity.extensionId) |ch| {
                    if (ch < 'a' or ch > 'p') return error.InvalidBrowserIdentity;
                }
                if (!std.mem.startsWith(u8, identity.devtoolsUrl, "http://127.0.0.1:") and !std.mem.startsWith(u8, identity.devtoolsUrl, "http://localhost:")) return error.InvalidBrowserIdentity;
            }
        }
        if (self.pcmCapture) |capture| {
            if (capture.routeToOutput and !capture.enabled) return error.PcmCaptureDisabled;
            if (capture.enabled) {
                try absolute(capture.captureDll);
                try absolute(capture.ingressDll);
                if (!unified) {
                    if (!validRenderEndpoint(capture.inputEndpointId)) return error.InvalidPcmInputEndpoint;
                    if (self.wasapi) |sink| {
                        if (std.ascii.eqlIgnoreCase(sink.endpointId, capture.inputEndpointId))
                            return error.PcmInputEqualsOutput;
                    }
                }
                if (capture.routeToOutput and !wasapi) return error.PcmOutputRequiresWasapi;
            }
        }
        const count = self.channelCount();
        if (self.roarCustomLayout) |custom| {
            if (std.mem.eql(u8, self.renderer, "lira")) return error.RoarOptionsWithLiraBackend;
            if (custom.version != 1) return error.InvalidCustomLayoutSlot;
            if (custom.measurementFile) |path| try absolute(path);
        }
        if (self.lsac) |adapter| {
            if (adapter.trim) |v| if (v.len != 2) return error.InvalidCalibrationChannelCount;
            if (adapter.delayFrames) |v| if (v.len != 2) return error.InvalidCalibrationChannelCount;
        }
        if (!wasapi) {
            if (self.outputProcessing) |dsp| {
                if (dsp.trim) |v| if (v.len != count) return error.InvalidCalibrationChannelCount;
                if (dsp.delayFrames) |v| if (v.len != count) return error.InvalidCalibrationChannelCount;
            }
        }
        if (self.sourceStream > 3 or self.bufferFrames > 65536 or !std.math.isFinite(self.sampleRate) or self.sampleRate < 8000 or self.sampleRate > 384000 or
            !std.math.isFinite(self.master) or self.master < 0 or self.master > 16 or
            self.prebufferFrames > 48000 or self.drainTimeoutMs == 0 or
            (!std.mem.eql(u8, self.channelOrder, "olr") and !std.mem.eql(u8, self.channelOrder, "dvs-speakers") and !std.mem.eql(u8, self.channelOrder, "custom"))) return error.InvalidDesktopPlayback;
        try absolute(self.bridgeDll);
        if (std.mem.eql(u8, self.renderer, "lira")) try absolute(self.rendererDll);
        _ = try self.sources();
        _ = try self.physical();
        if (self.outputProcessing) |dsp| {
            if (dsp.eq) |eq| try eq.validate();
            if (dsp.convolution) |conv| try conv.validate();
        }
        try self.processingConfig().validate();
        if (self.positionMapping) |mapping| {
            if (std.mem.eql(u8, self.renderer, "lira")) return error.OlrOptionsWithLiraBackend;
            if ((!std.mem.eql(u8, mapping.mode, "scaled") and !std.mem.eql(u8, mapping.mode, "direction")) or
                !std.math.isFinite(mapping.reference) or mapping.reference <= 0 or
                (std.mem.eql(u8, mapping.mode, "direction") and mapping.reference != 1)) return error.InvalidPositionMapping;
        }
    }
    /// Resolves omitted executable/DLL paths to allowlisted install-root defaults
    /// and rejects any legacy path pointing outside the allowlisted install module.
    pub fn confineToInstallRoot(self: *Config, allocator: std.mem.Allocator, root: []const u8) !void {
        self.bridgeDll = try confineRequired(allocator, root, .bridge_dll, self.bridgeDll);
        if (std.mem.eql(u8, self.renderer, "lira")) {
            self.rendererDll = try confineRequired(allocator, root, .renderer_dll, self.rendererDll);
        } else if (self.rendererDll.len != 0) {
            self.rendererDll = try module_guard.validateAllowlistedPath(allocator, root, .renderer_dll, self.rendererDll);
        }
        if (std.mem.eql(u8, self.outputBackend, "asio")) {
            self.asioDll = try confineRequired(allocator, root, .asio_dll, self.asioDll);
        } else if (self.asioDll.len != 0) {
            self.asioDll = try module_guard.validateAllowlistedPath(allocator, root, .asio_dll, self.asioDll);
        }
        if (self.wasapi) |*sink| {
            if (std.mem.eql(u8, self.outputBackend, "wasapi") or sink.dllPath.len != 0) {
                sink.dllPath = try confineRequired(allocator, root, .wasapi_dll, sink.dllPath);
            }
        }
        if (self.pcmCapture) |*capture| {
            if (capture.enabled) {
                capture.captureDll = try confineRequired(allocator, root, .pcm_capture_dll, capture.captureDll);
                capture.ingressDll = try confineRequired(allocator, root, .pcm_ingress_dll, capture.ingressDll);
            } else {
                if (capture.captureDll.len != 0) capture.captureDll = try module_guard.validateAllowlistedPath(allocator, root, .pcm_capture_dll, capture.captureDll);
                if (capture.ingressDll.len != 0) capture.ingressDll = try module_guard.validateAllowlistedPath(allocator, root, .pcm_ingress_dll, capture.ingressDll);
            }
            if (capture.browserIdentity) |*identity| {
                try confineBrowserIdentity(allocator, root, identity);
            }
        }
        if (self.browserIdentity) |*identity| {
            try confineBrowserIdentity(allocator, root, identity);
        }
        if (self.wasapiUpmix) |*upmix| {
            if (upmix.enabled) {
                upmix.dllPath = try confineOptionalRequired(allocator, root, .upmix_dll, upmix.dllPath);
                upmix.modelPath = try confineOptionalRequired(allocator, root, .upmix_model, upmix.modelPath);
                upmix.freeSurroundDll = try confineOptionalRequired(allocator, root, .upmix_free_surround_dll, upmix.freeSurroundDll);
                if (upmix.cpuFallbackDll) |fallback| {
                    if (fallback.len != 0) upmix.cpuFallbackDll = try module_guard.validateAllowlistedPath(allocator, root, .upmix_cpu_fallback_dll, fallback);
                }
            } else {
                if (upmix.dllPath) |p| if (p.len != 0) {
                    upmix.dllPath = try module_guard.validateAllowlistedPath(allocator, root, .upmix_dll, p);
                };
                if (upmix.modelPath) |p| if (p.len != 0) {
                    upmix.modelPath = try module_guard.validateAllowlistedPath(allocator, root, .upmix_model, p);
                };
                if (upmix.freeSurroundDll) |p| if (p.len != 0) {
                    upmix.freeSurroundDll = try module_guard.validateAllowlistedPath(allocator, root, .upmix_free_surround_dll, p);
                };
                if (upmix.cpuFallbackDll) |p| if (p.len != 0) {
                    upmix.cpuFallbackDll = try module_guard.validateAllowlistedPath(allocator, root, .upmix_cpu_fallback_dll, p);
                };
            }
        }
    }

    fn confineBrowserIdentity(allocator: std.mem.Allocator, root: []const u8, identity: *BrowserIdentity) !void {
        if (identity.enabled) {
            identity.nodeExe = try confineRequired(allocator, root, .browser_node_exe, identity.nodeExe);
            identity.agentScript = try confineRequired(allocator, root, .browser_agent_script, identity.agentScript);
            identity.backendExe = try confineRequired(allocator, root, .browser_backend_exe, identity.backendExe);
        } else {
            if (identity.nodeExe.len != 0) identity.nodeExe = try module_guard.validateAllowlistedPath(allocator, root, .browser_node_exe, identity.nodeExe);
            if (identity.agentScript.len != 0) identity.agentScript = try module_guard.validateAllowlistedPath(allocator, root, .browser_agent_script, identity.agentScript);
            if (identity.backendExe.len != 0) identity.backendExe = try module_guard.validateAllowlistedPath(allocator, root, .browser_backend_exe, identity.backendExe);
        }
    }

    fn confineRequired(allocator: std.mem.Allocator, root: []const u8, kind: module_guard.ModuleKind, supplied: []const u8) ![]u8 {
        if (supplied.len == 0) return module_guard.resolveInstallModule(allocator, root, kind);
        return module_guard.validateAllowlistedPath(allocator, root, kind, supplied);
    }

    fn confineOptionalRequired(allocator: std.mem.Allocator, root: []const u8, kind: module_guard.ModuleKind, supplied: ?[]const u8) ![]u8 {
        if (supplied) |value| {
            if (value.len != 0) return module_guard.validateAllowlistedPath(allocator, root, kind, value);
        }
        return module_guard.resolveInstallModule(allocator, root, kind);
    }

    fn absolute(path: []const u8) !void {
        try module_guard.validateSafeDrivePath(path);
    }
};
pub fn validRenderEndpoint(id: []const u8) bool {
    const prefix = "{0.0.0.00000000}.";
    if (!std.mem.startsWith(u8, id, prefix) or id.len != prefix.len + 38) return false;
    const guid = id[prefix.len..];
    if (guid[0] != '{' or guid[37] != '}') return false;
    for (guid[1..37], 1..) |ch, i| {
        if (i == 9 or i == 14 or i == 19 or i == 24) {
            if (ch != '-') return false;
        } else if (!std.ascii.isHex(ch)) return false;
    }
    return true;
}

/// Windows editors may write a UTF-8 BOM; it is not part of the JSON document.
/// The same typed validation is used before endpoint/session side effects.
pub fn parse(allocator: std.mem.Allocator, bytes: []const u8) !std.json.Parsed(Config) {
    const json = if (std.mem.startsWith(u8, bytes, "\xef\xbb\xbf")) bytes[3..] else bytes;
    var result = try std.json.parseFromSlice(Config, allocator, json, .{ .allocate = .alloc_always });
    errdefer result.deinit();
    try result.value.validate();
    return result;
}

/// Parses playback.json and confines every executable/DLL path to the allowlisted
/// install root before running full validation. Omitted module paths are resolved
/// from `root`; legacy paths outside the allowlisted install module are rejected.
pub fn parseConfined(allocator: std.mem.Allocator, bytes: []const u8, root: []const u8) !std.json.Parsed(Config) {
    const json = if (std.mem.startsWith(u8, bytes, "\xef\xbb\xbf")) bytes[3..] else bytes;
    var result = try std.json.parseFromSlice(Config, allocator, json, .{ .allocate = .alloc_always });
    errdefer result.deinit();
    try result.value.confineToInstallRoot(result.arena.allocator(), root);
    try result.value.validate();
    return result;
}

fn jsonField(v: std.json.Value, key: []const u8) std.json.Value {
    return if (v == .object) v.object.get(key) orelse .null else .null;
}

fn jsonBool(v: std.json.Value) bool {
    return v == .bool and v.bool;
}

fn jsonInt(v: std.json.Value) !u64 {
    return if (v == .integer and v.integer >= 0) @intCast(v.integer) else error.ExpectedInteger;
}

fn jsonString(v: std.json.Value) ![]const u8 {
    return if (v == .string) v.string else error.ExpectedString;
}

fn jsonFloat(v: std.json.Value) !f64 {
    return switch (v) {
        .float => v.float,
        .integer => @floatFromInt(v.integer),
        else => error.ExpectedNumber,
    };
}

fn parseLiveEqBand(v: std.json.Value) !processing.EqBand {
    if (v != .object) return error.InvalidOutputConfig;
    const enabled_val = jsonField(v, "enabled");
    const enabled: u32 = switch (enabled_val) {
        .bool => |b| @intFromBool(b),
        .integer => |enabled_int| if (enabled_int == 0 or enabled_int == 1) @intCast(enabled_int) else return error.InvalidOutputConfig,
        else => return error.InvalidOutputConfig,
    };
    const filter_type: u32 = blk: {
        const ft_num = jsonField(v, "filter_type");
        if (ft_num != .null) {
            break :blk std.math.cast(u32, try jsonInt(ft_num)) orelse return error.InvalidOutputConfig;
        }
        const ft_str = try jsonString(jsonField(v, "type"));
        const parsed_type = processing.EqFilterType.fromName(ft_str) orelse return error.InvalidOutputConfig;
        break :blk @intFromEnum(parsed_type);
    };
    const freq_val = if (jsonField(v, "frequency_hz") != .null) jsonField(v, "frequency_hz") else jsonField(v, "frequencyHz");
    const gain_val = if (jsonField(v, "gain_db") != .null) jsonField(v, "gain_db") else jsonField(v, "gainDb");
    const band = processing.EqBand{
        .enabled = enabled,
        .filter_type = filter_type,
        .frequency_hz = try jsonFloat(freq_val),
        .gain_db = try jsonFloat(gain_val),
        .q = try jsonFloat(jsonField(v, "q")),
    };
    try band.validate();
    return band;
}

pub fn parseLiveDspConfig(v: std.json.Value) !processing.Config {
    const proc_val = jsonField(v, "processing");
    if (proc_val != .object) return error.InvalidDspReloadRequest;
    var cfg = processing.Config{
        .channels = std.math.cast(u32, try jsonInt(jsonField(proc_val, "channels"))) orelse return error.InvalidOutputConfig,
        .sample_rate = std.math.cast(u32, try jsonInt(jsonField(proc_val, "sampleRate"))) orelse return error.InvalidOutputConfig,
        .bypass = jsonBool(jsonField(proc_val, "bypass")),
        .master = try jsonFloat(jsonField(proc_val, "master")),
        .limiter = jsonBool(jsonField(proc_val, "limiter")),
        .ceiling = try jsonFloat(jsonField(proc_val, "ceiling")),
        .release_ms = try jsonFloat(jsonField(proc_val, "releaseMs")),
        .lookahead_frames = std.math.cast(u32, try jsonInt(jsonField(proc_val, "lookaheadFrames"))) orelse return error.InvalidOutputConfig,
    };
    if (cfg.channels == 0 or cfg.channels > 32) return error.InvalidOutputConfig;
    const trims = jsonField(proc_val, "trim");
    if (trims != .array or trims.array.items.len < cfg.channels) return error.InvalidOutputConfig;
    for (0..cfg.channels) |ch| cfg.trim[ch] = try jsonFloat(trims.array.items[ch]);
    const delays = jsonField(proc_val, "delayFrames");
    if (delays != .array or delays.array.items.len < cfg.channels) return error.InvalidOutputConfig;
    for (0..cfg.channels) |ch| cfg.delay_frames[ch] = std.math.cast(u32, try jsonInt(delays.array.items[ch])) orelse return error.InvalidOutputConfig;
    const eq_val = jsonField(proc_val, "eq");
    if (eq_val != .null) {
        if (eq_val != .object) return error.InvalidOutputConfig;
        cfg.eq_enabled = jsonBool(jsonField(eq_val, "enabled"));
        const preamp_val = jsonField(eq_val, "preampDb");
        if (preamp_val != .null) cfg.eq_preamp_db = try jsonFloat(preamp_val);
        const gbands = jsonField(eq_val, "globalBands");
        if (gbands != .null) {
            if (gbands != .array or gbands.array.items.len > processing.max_eq_bands) return error.InvalidOutputConfig;
            cfg.eq_global_count = @intCast(gbands.array.items.len);
            for (gbands.array.items, 0..) |item, i| {
                cfg.eq_global_bands[i] = try parseLiveEqBand(item);
            }
        }
        const cbands = jsonField(eq_val, "channelBands");
        if (cbands != .null) {
            if (cbands != .array or cbands.array.items.len > cfg.channels) return error.InvalidOutputConfig;
            for (cbands.array.items, 0..) |ch_arr, ch| {
                if (ch_arr != .array or ch_arr.array.items.len > processing.max_eq_bands) return error.InvalidOutputConfig;
                cfg.eq_channel_counts[ch] = @intCast(ch_arr.array.items.len);
                for (ch_arr.array.items, 0..) |item, i| {
                    cfg.eq_channel_bands[ch][i] = try parseLiveEqBand(item);
                }
            }
        }
    }
    try cfg.validate();
    return cfg;
}

pub fn parseLiveConvolutionConfig(root_val: std.json.Value) !?ConvolutionConfig {
    const proc_val = jsonField(root_val, "processing");
    if (proc_val != .object) return null;
    const conv_val = jsonField(proc_val, "convolution");
    if (conv_val == .null) return null;
    if (conv_val != .object) return error.InvalidOutputConfig;
    var conv = ConvolutionConfig{
        .enabled = jsonBool(jsonField(conv_val, "enabled")),
    };
    const gain_val = jsonField(conv_val, "gainDb");
    if (gain_val != .null) conv.gainDb = try jsonFloat(gain_val);
    const global_val = jsonField(conv_val, "globalFile");
    if (global_val == .string and global_val.string.len > 0) conv.globalFile = global_val.string;
    const ch_val = jsonField(conv_val, "channelFiles");
    if (ch_val == .object) {
        var files = ConvolutionChannelFiles{};
        if (jsonField(ch_val, "L") == .string) files.L = jsonField(ch_val, "L").string;
        if (jsonField(ch_val, "R") == .string) files.R = jsonField(ch_val, "R").string;
        if (jsonField(ch_val, "C") == .string) files.C = jsonField(ch_val, "C").string;
        if (jsonField(ch_val, "LFE") == .string) files.LFE = jsonField(ch_val, "LFE").string;
        if (jsonField(ch_val, "Ls") == .string) files.Ls = jsonField(ch_val, "Ls").string;
        if (jsonField(ch_val, "Rs") == .string) files.Rs = jsonField(ch_val, "Rs").string;
        if (jsonField(ch_val, "Lrs") == .string) files.Lrs = jsonField(ch_val, "Lrs").string;
        if (jsonField(ch_val, "Rrs") == .string) files.Rrs = jsonField(ch_val, "Rrs").string;
        if (jsonField(ch_val, "Ltf") == .string) files.Ltf = jsonField(ch_val, "Ltf").string;
        if (jsonField(ch_val, "Rtf") == .string) files.Rtf = jsonField(ch_val, "Rtf").string;
        if (jsonField(ch_val, "Ltr") == .string) files.Ltr = jsonField(ch_val, "Ltr").string;
        if (jsonField(ch_val, "Rtr") == .string) files.Rtr = jsonField(ch_val, "Rtr").string;
        if (jsonField(ch_val, "Lw") == .string) files.Lw = jsonField(ch_val, "Lw").string;
        if (jsonField(ch_val, "Rw") == .string) files.Rw = jsonField(ch_val, "Rw").string;
        if (jsonField(ch_val, "Ltm") == .string) files.Ltm = jsonField(ch_val, "Ltm").string;
        if (jsonField(ch_val, "Rtm") == .string) files.Rtm = jsonField(ch_val, "Rtm").string;
        conv.channelFiles = files;
    }
    try conv.validate();
    return conv;
}

/// Prepares and validates the complete live DSP + convolution reload request before
/// publishing any change to any pipeline. On convolution-capable backends (ASIO/AoIP),
/// an omitted or disabled `convolution` section applies an explicit bypass so legacy
/// presets never leave a previously loaded IR active.
pub fn applyLiveDspReload(
    pipelines: anytype,
    request_val: std.json.Value,
    labels: []const []const u8,
    expected_channels: u32,
    convolution_supported: bool,
) !void {
    var first_pipeline: @TypeOf(pipelines[0]) = null;
    for (pipelines) |maybe_pipeline| {
        if (maybe_pipeline != null) {
            first_pipeline = maybe_pipeline;
            break;
        }
    }
    const validator = first_pipeline orelse return error.NoDspPipelineAvailable;

    const cfg = try parseLiveDspConfig(request_val);
    if (expected_channels > 0 and cfg.channels != expected_channels) {
        return error.OutputDspChannelMismatch;
    }
    if (cfg.channels > labels.len) {
        return error.InvalidOutputConfig;
    }

    var effective_conv: ?ConvolutionConfig = null;
    if (convolution_supported) {
        const parsed_conv = try parseLiveConvolutionConfig(request_val);
        const conv = if (parsed_conv) |c|
            (if (c.enabled) c else ConvolutionConfig{ .enabled = false })
        else
            ConvolutionConfig{ .enabled = false };
        _ = try validator.validateOutputConvolution(conv, labels[0..cfg.channels]);
        effective_conv = conv;
    }

    for (pipelines) |maybe_pipeline| {
        if (maybe_pipeline) |pipeline| {
            if (effective_conv) |conv| {
                _ = try pipeline.setOutputConvolution(conv, labels[0..cfg.channels]);
            }
            try pipeline.updateOutputDsp(cfg);
        }
    }
}

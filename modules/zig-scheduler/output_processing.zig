//! DSP configuration only. Runtime PCM processing belongs to Rust.
const std = @import("std");
pub const max_eq_bands: usize = 16;
pub const max_eq_tail_frames: u32 = 4800;

pub const EqFilterType = enum(u32) {
    pk = 0,
    ls = 1,
    hs = 2,
    lp = 3,
    hp = 4,
    no = 5,
    ap = 6,

    pub fn fromName(name: []const u8) ?EqFilterType {
        if (std.mem.eql(u8, name, "PK")) return .pk;
        if (std.mem.eql(u8, name, "LS")) return .ls;
        if (std.mem.eql(u8, name, "HS")) return .hs;
        if (std.mem.eql(u8, name, "LP")) return .lp;
        if (std.mem.eql(u8, name, "HP")) return .hp;
        if (std.mem.eql(u8, name, "NO")) return .no;
        if (std.mem.eql(u8, name, "AP")) return .ap;
        return null;
    }
};

pub const EqBand = extern struct {
    enabled: u32 = 0,
    filter_type: u32 = 0,
    frequency_hz: f64 = 1000,
    gain_db: f64 = 0,
    q: f64 = 1.41,

    pub fn validate(self: EqBand) !void {
        if (self.enabled > 1 or self.filter_type > @intFromEnum(EqFilterType.ap) or
            !std.math.isFinite(self.frequency_hz) or self.frequency_hz < 10 or self.frequency_hz > 23900 or
            !std.math.isFinite(self.gain_db) or self.gain_db < -24 or self.gain_db > 24 or
            !std.math.isFinite(self.q) or self.q < 0.1 or self.q > 30)
            return error.InvalidOutputConfig;
    }

    pub fn tailFrames(self: EqBand, sample_rate: u32) u32 {
        if (self.enabled == 0) return 0;
        if (self.filter_type <= @intFromEnum(EqFilterType.hs) and self.gain_db == 0) return 0;
        const sr: f64 = @floatFromInt(sample_rate);
        const f_eff = @max(@min(self.frequency_hz, sr * 0.5 - self.frequency_hz), 1.0);
        const q_eff = @max(self.q, 0.5 / self.q) * (1.0 + @abs(self.gain_db) / 8.0);
        const raw = @ceil((14.0 * q_eff * sr) / (std.math.pi * f_eff));
        const bounded = std.math.clamp(raw, 16.0, @as(f64, @floatFromInt(max_eq_tail_frames)));
        return @intFromFloat(bounded);
    }
};

pub const Config = struct {
    channels: u32 = 12,
    sample_rate: u32 = 48000,
    master: f64 = 1,
    trim: [32]f64 = [_]f64{1} ** 32,
    delay_frames: [32]u32 = [_]u32{0} ** 32,
    limiter: bool = true,
    ceiling: f64 = 0.99,
    release_ms: f64 = 50,
    lookahead_frames: u32 = 48,
    bypass: bool = false,
    eq_enabled: bool = false,
    eq_preamp_db: f64 = 0,
    eq_global_count: u32 = 0,
    eq_global_bands: [max_eq_bands]EqBand = [_]EqBand{.{}} ** max_eq_bands,
    eq_channel_counts: [32]u32 = [_]u32{0} ** 32,
    eq_channel_bands: [32][max_eq_bands]EqBand = [_][max_eq_bands]EqBand{[_]EqBand{.{}} ** max_eq_bands} ** 32,
    pub const true_peak_min_lookahead_frames: u32 = 6;
    pub fn eqActive(config: Config) bool {
        if (!config.eq_enabled) return false;
        if (config.eq_preamp_db != 0) return true;
        const gcount = @min(@as(usize, config.eq_global_count), max_eq_bands);
        for (config.eq_global_bands[0..gcount]) |band| {
            if (band.enabled != 0) return true;
        }
        const ch_count = @min(@as(usize, config.channels), 32);
        for (0..ch_count) |ch| {
            const ccount = @min(@as(usize, config.eq_channel_counts[ch]), max_eq_bands);
            for (config.eq_channel_bands[ch][0..ccount]) |band| {
                if (band.enabled != 0) return true;
            }
        }
        return false;
    }
    pub fn neutral(config: Config) bool {
        if (config.master != 1 or config.limiter or config.eqActive()) return false;
        for (0..config.channels) |ch| if (config.trim[ch] != 1 or config.delay_frames[ch] != 0) return false;
        return true;
    }
    pub fn limiterDetector(config: Config) []const u8 {
        if (!config.limiter or config.bypass) return "bypassed";
        return if (config.lookahead_frames >= true_peak_min_lookahead_frames) "linked-true-peak-4x" else "linked-sample-peak";
    }
    pub fn validate(config: Config) !void {
        if (config.channels == 0 or config.channels > 32 or config.sample_rate != 48000 or
            !std.math.isFinite(config.master) or config.master < 0 or config.master > 16 or
            !std.math.isFinite(config.ceiling) or config.ceiling <= 0 or config.ceiling > 1 or
            !std.math.isFinite(config.release_ms) or config.release_ms < 0 or config.release_ms > 10000 or
            config.lookahead_frames > 4800 or
            !std.math.isFinite(config.eq_preamp_db) or config.eq_preamp_db < -24 or config.eq_preamp_db > 24 or
            config.eq_global_count > max_eq_bands) return error.InvalidOutputConfig;
        for (0..config.eq_global_count) |i| {
            try config.eq_global_bands[i].validate();
        }
        for (0..config.channels) |ch| {
            if (!std.math.isFinite(config.trim[ch]) or config.trim[ch] < 0 or config.trim[ch] > 16 or
                config.delay_frames[ch] > 48000 or config.eq_channel_counts[ch] > max_eq_bands) return error.InvalidOutputConfig;
            for (0..config.eq_channel_counts[ch]) |i| {
                try config.eq_channel_bands[ch][i].validate();
            }
        }
    }
    pub fn eqTailFrames(config: Config) u32 {
        if (config.bypass or !config.eq_enabled) return 0;
        var global_tail: u32 = 0;
        const gcount = @min(@as(usize, config.eq_global_count), max_eq_bands);
        for (config.eq_global_bands[0..gcount]) |band| {
            global_tail = @min(global_tail +| band.tailFrames(config.sample_rate), max_eq_tail_frames);
        }
        var max_ch_tail: u32 = 0;
        const ch_count = @min(@as(usize, config.channels), 32);
        for (0..ch_count) |ch| {
            var ch_tail: u32 = 0;
            const ccount = @min(@as(usize, config.eq_channel_counts[ch]), max_eq_bands);
            for (config.eq_channel_bands[ch][0..ccount]) |band| {
                ch_tail = @min(ch_tail +| band.tailFrames(config.sample_rate), max_eq_tail_frames);
            }
            max_ch_tail = @max(max_ch_tail, ch_tail);
        }
        return @min(global_tail +| max_ch_tail, max_eq_tail_frames);
    }
    pub fn timing(config: Config) Timing {
        var delay: u32 = 0;
        if (!config.bypass) for (config.delay_frames[0..config.channels]) |value| {
            delay = @max(delay, value);
        };
        const ahead = if (config.limiter and !config.bypass) config.lookahead_frames else 0;
        const eq_tail = if (!config.bypass) config.eqTailFrames() else 0;
        return .{ .calibration_max_frames = delay, .lookahead_frames = ahead, .eq_tail_frames = eq_tail, .tail_frames = delay + ahead + eq_tail };
    }
};
pub const Timing = struct { calibration_max_frames: u32, lookahead_frames: u32, eq_tail_frames: u32 = 0, tail_frames: u32 };

pub const NativeConfig = extern struct {
    size: u32 = @sizeOf(NativeConfig),
    version: u32 = 2,
    channels: u32,
    sample_rate: u32,
    bypass: u32,
    limiter: u32,
    lookahead_frames: u32,
    reserved: u32 = 0,
    master: f64,
    ceiling: f64,
    release_ms: f64,
    trim: [32]f64,
    delay_frames: [32]u32,
    eq_enabled: u32,
    eq_global_count: u32,
    eq_preamp_db: f64,
    eq_global_bands: [max_eq_bands]EqBand,
    eq_channel_counts: [32]u32,
    eq_channel_bands: [32][max_eq_bands]EqBand,
    pub fn from(config: Config) NativeConfig {
        return .{
            .channels = config.channels,
            .sample_rate = config.sample_rate,
            .bypass = @intFromBool(config.bypass),
            .limiter = @intFromBool(config.limiter),
            .lookahead_frames = config.lookahead_frames,
            .master = config.master,
            .ceiling = config.ceiling,
            .release_ms = config.release_ms,
            .trim = config.trim,
            .delay_frames = config.delay_frames,
            .eq_enabled = @intFromBool(config.eq_enabled),
            .eq_global_count = config.eq_global_count,
            .eq_preamp_db = config.eq_preamp_db,
            .eq_global_bands = config.eq_global_bands,
            .eq_channel_counts = config.eq_channel_counts,
            .eq_channel_bands = config.eq_channel_bands,
        };
    }
};

pub const test_signal_abi_version: u32 = 1;
pub const test_signal_min_freq_hz: f64 = 20.0;
pub const test_signal_max_freq_hz: f64 = 20000.0;
pub const test_signal_min_level_dbfs: f64 = -60.0;
pub const test_signal_max_level_dbfs: f64 = -6.0;
pub const test_signal_default_level_dbfs: f64 = -20.0;
pub const test_signal_default_lease_seconds: u64 = 60;

pub const TestSignalWaveform = enum(u32) {
    pink = 0,
    white = 1,
    sine = 2,

    pub fn fromName(name: []const u8) ?TestSignalWaveform {
        if (std.mem.eql(u8, name, "pink")) return .pink;
        if (std.mem.eql(u8, name, "white")) return .white;
        if (std.mem.eql(u8, name, "sine")) return .sine;
        return null;
    }

    pub fn toName(self: TestSignalWaveform) []const u8 {
        return switch (self) {
            .pink => "pink",
            .white => "white",
            .sine => "sine",
        };
    }
};

pub const TestSignalConfig = extern struct {
    size: u32 = @sizeOf(TestSignalConfig),
    version: u32 = test_signal_abi_version,
    active: u32 = 0,
    waveform: u32 = @intFromEnum(TestSignalWaveform.pink),
    channel: u32 = 0,
    reserved: u32 = 0,
    frequency_hz: f64 = 1000.0,
    level_dbfs: f64 = test_signal_default_level_dbfs,

    pub fn validate(self: TestSignalConfig, max_channels: u32) !void {
        if (self.size != @sizeOf(TestSignalConfig) or self.version != test_signal_abi_version) {
            return error.InvalidTestSignalConfig;
        }
        if (self.active > 1) return error.InvalidTestSignalConfig;
        if (self.active == 0) return;
        if (self.waveform > @intFromEnum(TestSignalWaveform.sine)) return error.InvalidTestSignalWaveform;
        if (max_channels == 0 or self.channel >= max_channels or self.channel >= 32) return error.InvalidTestSignalChannel;
        if (!std.math.isFinite(self.frequency_hz) or self.frequency_hz < test_signal_min_freq_hz or self.frequency_hz > test_signal_max_freq_hz) {
            return error.InvalidTestSignalFrequency;
        }
        if (!std.math.isFinite(self.level_dbfs) or self.level_dbfs < test_signal_min_level_dbfs or self.level_dbfs > test_signal_max_level_dbfs) {
            return error.InvalidTestSignalLevel;
        }
    }
};


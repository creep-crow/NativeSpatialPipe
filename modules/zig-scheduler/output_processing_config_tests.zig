const std = @import("std");
const p = @import("output_processing.zig");

test "versioned Rust DSP configuration and timing contract" {
    var config = p.Config{ .channels = 2, .limiter = true, .lookahead_frames = 48 };
    config.delay_frames[1] = 96;
    try config.validate();
    const native = p.NativeConfig.from(config);
    try std.testing.expectEqual(@as(usize, 17480), @sizeOf(p.NativeConfig));
    try std.testing.expectEqual(@as(u32, 2), native.version);
    try std.testing.expectEqual(@as(u32, 144), config.timing().tail_frames);
    config.bypass = true;
    try std.testing.expectEqual(@as(u32, 0), config.timing().tail_frames);
}

test "invalid configuration rejected before native creation" {
    var config = p.Config{ .channels = 0 };
    try std.testing.expectError(error.InvalidOutputConfig, config.validate());
    config.channels = 2;
    config.delay_frames[1] = 48001;
    try std.testing.expectError(error.InvalidOutputConfig, config.validate());
}

test "parametric EQ validation and neutral passthrough rules" {
    var config = p.Config{ .channels = 2, .limiter = false };
    try config.validate();
    try std.testing.expect(config.neutral());

    // Enabled EQ with 0 dB preamp and no enabled bands remains neutral.
    config.eq_enabled = true;
    config.eq_global_count = 1;
    config.eq_global_bands[0] = .{ .enabled = 0, .filter_type = @intFromEnum(p.EqFilterType.pk), .frequency_hz = 1000, .gain_db = 6, .q = 1.41 };
    try config.validate();
    try std.testing.expect(config.neutral());

    // Enabling a band makes config non-neutral.
    config.eq_global_bands[0].enabled = 1;
    try config.validate();
    try std.testing.expect(!config.neutral());

    // Out-of-range frequency, gain, Q, preamp, and filter type rejected.
    var bad_freq = config;
    bad_freq.eq_global_bands[0].frequency_hz = 9.9;
    try std.testing.expectError(error.InvalidOutputConfig, bad_freq.validate());
    bad_freq.eq_global_bands[0].frequency_hz = 23901;
    try std.testing.expectError(error.InvalidOutputConfig, bad_freq.validate());

    var bad_gain = config;
    bad_gain.eq_global_bands[0].gain_db = 24.5;
    try std.testing.expectError(error.InvalidOutputConfig, bad_gain.validate());

    var bad_q = config;
    bad_q.eq_global_bands[0].q = 0.05;
    try std.testing.expectError(error.InvalidOutputConfig, bad_q.validate());
    bad_q.eq_global_bands[0].q = 30.5;
    try std.testing.expectError(error.InvalidOutputConfig, bad_q.validate());

    var bad_preamp = config;
    bad_preamp.eq_preamp_db = -25;
    try std.testing.expectError(error.InvalidOutputConfig, bad_preamp.validate());

    var bad_type = config;
    bad_type.eq_global_bands[0].filter_type = 99;
    try std.testing.expectError(error.InvalidOutputConfig, bad_type.validate());
}

test "default output config enables peak limiter below 0 dBFS and allows explicit opt-out" {
    const default_cfg = p.Config{};
    try default_cfg.validate();
    try std.testing.expect(default_cfg.limiter);
    try std.testing.expect(default_cfg.ceiling > 0 and default_cfg.ceiling < 1);
    try std.testing.expectEqual(@as(f64, 0.99), default_cfg.ceiling);
    try std.testing.expectEqual(@as(u32, 48), default_cfg.lookahead_frames);
    try std.testing.expectEqual(@as(u32, 48), default_cfg.timing().lookahead_frames);
    try std.testing.expectEqualStrings("linked-true-peak-4x", default_cfg.limiterDetector());
    try std.testing.expect(!default_cfg.neutral());

    var zero_lookahead = default_cfg;
    zero_lookahead.lookahead_frames = 0;
    try zero_lookahead.validate();
    try std.testing.expectEqual(@as(u32, 0), zero_lookahead.timing().lookahead_frames);
    try std.testing.expectEqualStrings("linked-sample-peak", zero_lookahead.limiterDetector());

    var five_lookahead = default_cfg;
    five_lookahead.lookahead_frames = 5;
    try five_lookahead.validate();
    try std.testing.expectEqual(@as(u32, 5), five_lookahead.timing().lookahead_frames);
    try std.testing.expectEqualStrings("linked-sample-peak", five_lookahead.limiterDetector());

    var six_lookahead = default_cfg;
    six_lookahead.lookahead_frames = 6;
    try six_lookahead.validate();
    try std.testing.expectEqual(@as(u32, 6), six_lookahead.timing().lookahead_frames);
    try std.testing.expectEqualStrings("linked-true-peak-4x", six_lookahead.limiterDetector());

    var opt_out = default_cfg;
    opt_out.limiter = false;
    try opt_out.validate();
    try std.testing.expect(opt_out.neutral());
    try std.testing.expectEqual(@as(u32, 0), opt_out.timing().lookahead_frames);
    try std.testing.expectEqualStrings("bypassed", opt_out.limiterDetector());

    var bypassed = default_cfg;
    bypassed.bypass = true;
    try bypassed.validate();
    try std.testing.expectEqual(@as(u32, 0), bypassed.timing().lookahead_frames);
    try std.testing.expectEqualStrings("bypassed", bypassed.limiterDetector());
}

test "bounded EQ filter tail timing in Zig matches Rust DSP contract" {
    var config = p.Config{ .channels = 2, .limiter = false, .lookahead_frames = 0, .eq_enabled = true };

    // Preamp-only EQ is memoryless and adds zero filter tail.
    config.eq_preamp_db = -6.0;
    try config.validate();
    try std.testing.expectEqual(@as(u32, 0), config.timing().eq_tail_frames);
    try std.testing.expectEqual(@as(u32, 0), config.timing().tail_frames);

    // 1 kHz LP Q=0.707 with zero delay and lookahead produces a deterministic non-zero tail (152 frames).
    config.eq_preamp_db = 0.0;
    config.eq_global_count = 1;
    config.eq_global_bands[0] = .{
        .enabled = 1,
        .filter_type = @intFromEnum(p.EqFilterType.lp),
        .frequency_hz = 1000.0,
        .gain_db = 0.0,
        .q = 0.707,
    };
    try config.validate();
    try std.testing.expectEqual(@as(u32, 152), config.timing().eq_tail_frames);
    try std.testing.expectEqual(@as(u32, 152), config.timing().tail_frames);

    // Tail sums with delay and lookahead.
    config.delay_frames[0] = 32;
    config.limiter = true;
    config.lookahead_frames = 48;
    try std.testing.expectEqual(@as(u32, 32 + 48 + 152), config.timing().tail_frames);

    // Bypass suppresses EQ tail.
    config.bypass = true;
    try std.testing.expectEqual(@as(u32, 0), config.timing().eq_tail_frames);
    try std.testing.expectEqual(@as(u32, 0), config.timing().tail_frames);
    config.bypass = false;

    // Extreme low-frequency high-Q filter is bounded to max_eq_tail_frames (4800).
    config.delay_frames[0] = 0;
    config.limiter = false;
    config.lookahead_frames = 0;
    config.eq_global_bands[0] = .{
        .enabled = 1,
        .filter_type = @intFromEnum(p.EqFilterType.lp),
        .frequency_hz = 20.0,
        .gain_db = 0.0,
        .q = 30.0,
    };
    try config.validate();
    try std.testing.expectEqual(p.max_eq_tail_frames, config.timing().eq_tail_frames);
    try std.testing.expectEqual(p.max_eq_tail_frames, config.timing().tail_frames);
}

test "FIR convolution tail frames integrate into timing and disable neutral passthrough" {
    var config = p.Config{ .channels = 12, .limiter = false, .lookahead_frames = 0 };
    try std.testing.expect(config.neutral());
    try std.testing.expectEqual(@as(u32, 0), config.timing().conv_tail_frames);

    config.conv_enabled = true;
    config.conv_tail_frames = 65535;
    try std.testing.expect(!config.neutral());
    try std.testing.expectEqual(@as(u32, 65535), config.timing().conv_tail_frames);
    try std.testing.expectEqual(@as(u32, 65535), config.timing().tail_frames);

    config.delay_frames[0] = 24;
    config.limiter = true;
    config.lookahead_frames = 48;
    try std.testing.expectEqual(@as(u32, 24 + 48 + 65535), config.timing().tail_frames);

    config.bypass = true;
    try std.testing.expectEqual(@as(u32, 0), config.timing().conv_tail_frames);
    try std.testing.expectEqual(@as(u32, 0), config.timing().tail_frames);
}

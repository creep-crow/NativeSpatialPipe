const std = @import("std");
const p = @import("output_processing.zig");

test "versioned Rust DSP configuration and timing contract" {
    var config = p.Config{ .channels = 2, .limiter = true, .lookahead_frames = 48 };
    config.delay_frames[1] = 96;
    try config.validate();
    const native = p.NativeConfig.from(config);
    try std.testing.expectEqual(@as(usize, 440), @sizeOf(p.NativeConfig));
    try std.testing.expectEqual(@as(u32, 1), native.version);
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

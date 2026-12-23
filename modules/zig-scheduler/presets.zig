//! Cross-platform preset name validation, percent-decoding, and route parsing.
const std = @import("std");

pub const max_name_len: usize = 64;

pub const Route = union(enum) {
    list,
    item: []const u8,
    activate: []const u8,
};

const api_prefix = "/api/web/presets";
const api_item_prefix = "/api/web/presets/";
const activate_suffix = "/activate";

pub fn parseRoute(path: []const u8) ?Route {
    if (std.mem.indexOfScalar(u8, path, '?') != null) return null;
    if (std.mem.eql(u8, path, api_prefix)) return .list;
    if (!std.mem.startsWith(u8, path, api_item_prefix)) return null;
    const rest = path[api_item_prefix.len..];
    if (std.mem.endsWith(u8, rest, activate_suffix)) {
        return .{ .activate = rest[0 .. rest.len - activate_suffix.len] };
    }
    return .{ .item = rest };
}

fn hexValue(ch: u8) ?u8 {
    return switch (ch) {
        '0'...'9' => ch - '0',
        'a'...'f' => ch - 'a' + 10,
        'A'...'F' => ch - 'A' + 10,
        else => null,
    };
}

fn isReservedWindowsName(name: []const u8) bool {
    const stem = if (std.mem.indexOfScalar(u8, name, '.')) |dot| name[0..dot] else name;
    const trimmed = std.mem.trimRight(u8, stem, " ");
    const reserved = [_][]const u8{
        "CON",  "PRN",  "AUX",  "NUL",
        "COM1", "COM2", "COM3", "COM4",
        "COM5", "COM6", "COM7", "COM8",
        "COM9", "LPT1", "LPT2", "LPT3",
        "LPT4", "LPT5", "LPT6", "LPT7",
        "LPT8", "LPT9",
    };
    for (reserved) |entry| {
        if (std.ascii.eqlIgnoreCase(trimmed, entry)) return true;
    }
    return false;
}

pub fn isValidName(name: []const u8) bool {
    if (name.len == 0 or name.len > max_name_len) return false;
    if (!std.unicode.utf8ValidateSlice(name)) return false;
    if (name[0] == ' ' or name[name.len - 1] == ' ' or name[name.len - 1] == '.') return false;
    if (std.mem.eql(u8, name, ".") or std.mem.eql(u8, name, "..")) return false;
    if (std.mem.indexOf(u8, name, "..") != null) return false;
    for (name) |ch| {
        if (ch < 0x20 or ch == 0x7f) return false;
        switch (ch) {
            '/', '\\', '<', '>', ':', '"', '|', '?', '*' => return false,
            else => {},
        }
    }
    if (isReservedWindowsName(name)) return false;
    return true;
}

pub fn namesCollide(lhs: []const u8, rhs: []const u8) bool {
    return std.ascii.eqlIgnoreCase(lhs, rhs);
}

pub fn decodeAndValidateName(allocator: std.mem.Allocator, raw: []const u8) ![]u8 {
    if (raw.len == 0 or raw.len > max_name_len * 3) return error.InvalidPresetName;
    var out = std.ArrayList(u8).init(allocator);
    errdefer out.deinit();
    var i: usize = 0;
    while (i < raw.len) {
        if (raw[i] == '%') {
            if (i + 2 >= raw.len) return error.InvalidPresetName;
            const hi = hexValue(raw[i + 1]) orelse return error.InvalidPresetName;
            const lo = hexValue(raw[i + 2]) orelse return error.InvalidPresetName;
            const byte = (hi << 4) | lo;
            if (byte == '/' or byte == '\\' or byte == 0) return error.InvalidPresetName;
            try out.append(byte);
            i += 3;
        } else {
            if (raw[i] == '/' or raw[i] == '\\' or raw[i] == 0) return error.InvalidPresetName;
            try out.append(raw[i]);
            i += 1;
        }
    }
    if (!isValidName(out.items)) return error.InvalidPresetName;
    return out.toOwnedSlice();
}

test "parseRoute recognizes list, item, and activate endpoints" {
    try std.testing.expect(parseRoute("/api/web/presets").? == .list);
    try std.testing.expectEqualStrings("daytime", parseRoute("/api/web/presets/daytime").?.item);
    try std.testing.expectEqualStrings("late-night", parseRoute("/api/web/presets/late-night/activate").?.activate);
    try std.testing.expectEqualStrings("../evil", parseRoute("/api/web/presets/../evil").?.item);
    try std.testing.expectEqualStrings("../evil", parseRoute("/api/web/presets/../evil/activate").?.activate);
    try std.testing.expect(parseRoute("/api/web/presets?foo=bar") == null);
    try std.testing.expect(parseRoute("/api/web/config/playback") == null);
}

test "decodeAndValidateName accepts safe names and rejects traversal, control chars, and reserved Windows names" {
    const allocator = std.testing.allocator;
    const valid = [_]struct { raw: []const u8, expected: []const u8 }{
        .{ .raw = "daytime", .expected = "daytime" },
        .{ .raw = "Late-Night%20Limiter", .expected = "Late-Night Limiter" },
        .{ .raw = "Daytime%207.1.4", .expected = "Daytime 7.1.4" },
        .{ .raw = "studio_v1.2", .expected = "studio_v1.2" },
    };
    for (valid) |item| {
        const decoded = try decodeAndValidateName(allocator, item.raw);
        defer allocator.free(decoded);
        try std.testing.expectEqualStrings(item.expected, decoded);
    }

    const invalid = [_][]const u8{
        "",
        ".",
        "..",
        "../secret",
        "a/b",
        "a\\b",
        "%2e%2e",
        "%2e%2e%2fsecret",
        "foo%2fbar",
        "foo%5cbar",
        "bad%00name",
        "bad%0aname",
        "bad%zz",
        " leading",
        "trailing ",
        "trailing.",
        "a..b",
        "bad:name",
        "bad*name",
        "CON",
        "con",
        "nul.json",
        "PRN",
        "AUX",
        "COM1",
        "lpt9.bak",
    };
    for (invalid) |bad| {
        try std.testing.expectError(error.InvalidPresetName, decodeAndValidateName(allocator, bad));
    }
}

test "namesCollide detects exact and Windows case-only preset collisions" {
    try std.testing.expect(namesCollide("Daytime", "Daytime"));
    try std.testing.expect(namesCollide("Daytime", "daytime"));
    try std.testing.expect(namesCollide("Late-Night Limiter", "late-night limiter"));
    try std.testing.expect(!namesCollide("Daytime", "Nighttime"));
}

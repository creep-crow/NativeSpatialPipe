//! Cross-platform HTTP/1.1 request framing, header iteration, and bounded body reading.
const std = @import("std");

pub const max_header_bytes: usize = 8192;
pub const max_body_bytes: usize = 65536;
pub const default_timeout_ms: u32 = 2000;

pub const Header = struct {
    name: []const u8,
    value: []const u8,

    pub fn is(self: Header, target: []const u8) bool {
        return std.ascii.eqlIgnoreCase(self.name, target);
    }
};

pub const HeaderIterator = struct {
    lines: std.mem.SplitIterator(u8, .sequence),

    pub fn next(self: *HeaderIterator) ?Header {
        while (self.lines.next()) |line| {
            const colon = std.mem.indexOfScalar(u8, line, ':') orelse continue;
            return .{
                .name = line[0..colon],
                .value = std.mem.trim(u8, line[colon + 1 ..], " \t"),
            };
        }
        return null;
    }
};

pub const Head = struct {
    method: []const u8,
    path: []const u8,
    header_block: []const u8,
    header_end: usize,
    bytes_read: usize,
    prefetched: []const u8,

    pub fn headers(self: Head) HeaderIterator {
        return .{ .lines = std.mem.splitSequence(u8, self.header_block, "\r\n") };
    }
};

pub fn readHead(reader: anytype, buffer: []u8) !Head {
    const limit = @min(buffer.len, max_header_bytes);
    var used: usize = 0;
    var end: usize = 0;
    while (used < limit) {
        const count = try reader.read(buffer[used..limit]);
        if (count == 0) return error.TruncatedRequest;
        used += count;
        if (std.mem.indexOf(u8, buffer[0..used], "\r\n\r\n")) |i| {
            end = i + 4;
            break;
        }
    }
    if (end == 0) return error.RequestTooLarge;
    var lines = std.mem.splitSequence(u8, buffer[0..end], "\r\n");
    var words = std.mem.splitScalar(u8, lines.next() orelse return error.BadRequest, ' ');
    const method = words.next() orelse return error.BadRequest;
    const path = words.next() orelse return error.BadRequest;
    return .{
        .method = method,
        .path = path,
        .header_block = lines.rest(),
        .header_end = end,
        .bytes_read = used,
        .prefetched = buffer[end..used],
    };
}

pub fn readBodyInto(reader: anytype, buffer: []u8, head: Head, size: usize) ![]const u8 {
    if (size > max_body_bytes or size > buffer.len - head.header_end) return error.RequestTooLarge;
    const target = head.header_end + size;
    var used = head.bytes_read;
    while (used < target) {
        const count = try reader.read(buffer[used..target]);
        if (count == 0) return error.TruncatedRequest;
        used += count;
    }
    return buffer[head.header_end..target];
}

pub fn readBodyAlloc(allocator: std.mem.Allocator, reader: anytype, prefetched: []const u8, size: usize) ![]u8 {
    if (size > max_body_bytes) return error.RequestTooLarge;
    const body = try allocator.alloc(u8, size);
    errdefer allocator.free(body);
    const have = @min(prefetched.len, size);
    @memcpy(body[0..have], prefetched[0..have]);
    var received: usize = have;
    while (received < size) {
        const count = try reader.read(body[received..size]);
        if (count == 0) return error.TruncatedRequest;
        received += count;
    }
    return body;
}

const ChunkedReader = struct {
    chunks: []const []const u8,
    chunk_index: usize = 0,
    offset: usize = 0,

    fn read(self: *ChunkedReader, out: []u8) error{}!usize {
        if (out.len == 0) return 0;
        while (self.chunk_index < self.chunks.len) {
            const chunk = self.chunks[self.chunk_index];
            if (self.offset < chunk.len) {
                const count = @min(out.len, chunk.len - self.offset);
                @memcpy(out[0..count], chunk[self.offset .. self.offset + count]);
                self.offset += count;
                if (self.offset == chunk.len) {
                    self.chunk_index += 1;
                    self.offset = 0;
                }
                return count;
            }
            self.chunk_index += 1;
            self.offset = 0;
        }
        return 0;
    }
};

test "readHead handles fragmented header reads and prefetched body bytes" {
    var reader = ChunkedReader{
        .chunks = &.{
            "POST /api/backend/start ",
            "HTTP/1.1\r\nHost: 127.0.0.1:8765\r\n",
            "Authorization: \t Bearer secret \t\r\n",
            "MalformedLineWithoutColon\r\n",
            "Content-Length: 11\r",
            "\n\r",
            "\n{\"ok\":",
            "true}",
        },
    };
    var buffer: [max_header_bytes + max_body_bytes]u8 = undefined;
    const head = try readHead(&reader, &buffer);

    try std.testing.expectEqualStrings("POST", head.method);
    try std.testing.expectEqualStrings("/api/backend/start", head.path);
    try std.testing.expectEqualStrings("{\"ok\":", head.prefetched);

    var it = head.headers();
    const h1 = it.next() orelse return error.TestUnexpectedResult;
    try std.testing.expect(h1.is("host"));
    try std.testing.expectEqualStrings("127.0.0.1:8765", h1.value);

    const h2 = it.next() orelse return error.TestUnexpectedResult;
    try std.testing.expect(h2.is("AUTHORIZATION"));
    try std.testing.expectEqualStrings("Bearer secret", h2.value);

    const h3 = it.next() orelse return error.TestUnexpectedResult;
    try std.testing.expect(h3.is("Content-Length"));
    try std.testing.expectEqualStrings("11", h3.value);

    try std.testing.expect(it.next() == null);

    const body = try readBodyInto(&reader, &buffer, head, 11);
    try std.testing.expectEqualStrings("{\"ok\":true}", body);
}

test "readHead returns TruncatedRequest on premature EOF" {
    var reader = ChunkedReader{
        .chunks = &.{"GET /api/web/status HTTP/1.1\r\nHost: 127.0.0.1:8767\r\n"},
    };
    var buffer: [max_header_bytes]u8 = undefined;
    try std.testing.expectError(error.TruncatedRequest, readHead(&reader, &buffer));
}

test "readHead returns RequestTooLarge when 8192 bytes contain no terminator" {
    const chunk = [_]u8{'A'} ** 1024;
    var reader = ChunkedReader{
        .chunks = &.{ &chunk, &chunk, &chunk, &chunk, &chunk, &chunk, &chunk, &chunk, &chunk },
    };
    var buffer: [max_header_bytes + 64]u8 = undefined;
    try std.testing.expectError(error.RequestTooLarge, readHead(&reader, &buffer));
}

test "readHead returns BadRequest when method or path is missing" {
    var empty_line_reader = ChunkedReader{ .chunks = &.{"\r\n\r\n"} };
    var buffer: [max_header_bytes]u8 = undefined;
    try std.testing.expectError(error.BadRequest, readHead(&empty_line_reader, &buffer));

    var method_only_reader = ChunkedReader{ .chunks = &.{"GET\r\n\r\n"} };
    try std.testing.expectError(error.BadRequest, readHead(&method_only_reader, &buffer));
}

test "readBodyAlloc reads prefetched and fragmented bytes and detects EOF" {
    var reader = ChunkedReader{
        .chunks = &.{
            "POST /api/backend/exit HTTP/1.1\r\nContent-Length: 10\r\n\r\n1234",
            "567",
            "890",
        },
    };
    var buffer: [max_header_bytes]u8 = undefined;
    const head = try readHead(&reader, &buffer);
    const body = try readBodyAlloc(std.testing.allocator, &reader, head.prefetched, 10);
    defer std.testing.allocator.free(body);
    try std.testing.expectEqualStrings("1234567890", body);

    var truncated_reader = ChunkedReader{
        .chunks = &.{
            "POST /api/backend/exit HTTP/1.1\r\nContent-Length: 10\r\n\r\n1234",
            "56",
        },
    };
    const truncated_head = try readHead(&truncated_reader, &buffer);
    try std.testing.expectError(
        error.TruncatedRequest,
        readBodyAlloc(std.testing.allocator, &truncated_reader, truncated_head.prefetched, 10),
    );
}

test "readBodyInto supports empty body, max boundary, and rejects oversized or truncated bodies" {
    var empty_reader = ChunkedReader{
        .chunks = &.{"DELETE /api/web/presets/demo HTTP/1.1\r\nHost: 127.0.0.1:8767\r\n\r\n"},
    };
    var buffer: [max_header_bytes + max_body_bytes]u8 = undefined;
    const empty_head = try readHead(&empty_reader, &buffer);
    const empty_body = try readBodyInto(&empty_reader, &buffer, empty_head, 0);
    try std.testing.expectEqual(@as(usize, 0), empty_body.len);

    try std.testing.expectError(
        error.RequestTooLarge,
        readBodyInto(&empty_reader, &buffer, empty_head, max_body_bytes + 1),
    );
    try std.testing.expectError(
        error.RequestTooLarge,
        readBodyAlloc(std.testing.allocator, &empty_reader, "", max_body_bytes + 1),
    );

    var truncated_reader = ChunkedReader{
        .chunks = &.{ "PUT /api/web/config/playback HTTP/1.1\r\n\r\n{", "\"a\":1" },
    };
    const truncated_head = try readHead(&truncated_reader, &buffer);
    try std.testing.expectError(
        error.TruncatedRequest,
        readBodyInto(&truncated_reader, &buffer, truncated_head, 12),
    );
}

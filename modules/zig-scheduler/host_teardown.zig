const std = @import("std");

pub const default_finish_timeout_ms: u64 = 5000;
pub const default_finish_poll_ms: u64 = 50;

pub fn recordError(first_err: *?anyerror, err: anyerror) void {
    if (first_err.* == null) first_err.* = err;
}

pub fn joinRecordThread(recorder: anytype, record_thread: *?std.Thread) void {
    recorder.stop.store(true, .release);
    if (record_thread.*) |worker| {
        worker.join();
        record_thread.* = null;
    }
}

pub fn ensurePipelineFinished(
    pipeline: anytype,
    can_retry_finish: bool,
    timeout_ms: u64,
    poll_ms: u64,
    now_ms: anytype,
    sleep_ms: anytype,
) bool {
    if (pipeline.finished) return true;
    const deadline = now_ms() +| timeout_ms;
    while (true) {
        if (can_retry_finish) {
            if (pipeline.finish()) |value| {
                var summary = value;
                summary.deinit();
            } else |_| {}
        }
        if (pipeline.finished) return true;
        if (now_ms() >= deadline) return false;
        sleep_ms(poll_ms);
    }
}

pub fn runPipelineShutdown(
    pipelines: anytype,
    first_err: *?anyerror,
    passed: *bool,
    ctx: anytype,
    comptime on_summary: anytype,
) void {
    for (pipelines, 0..) |*pipeline, i| {
        var summary = pipeline.finish() catch |err| {
            recordError(first_err, err);
            passed.* = false;
            if (pipeline.finished) pipeline.close();
            continue;
        };
        defer summary.deinit();
        on_summary(ctx, pipeline, i, summary.value, first_err, passed);
        pipeline.close();
    }
}

pub fn finalizeShutdown(first_err: ?anyerror, passed: bool) !void {
    if (first_err) |err| return err;
    if (!passed) return error.SessionValidationFailed;
}

const FakeRecorder = struct {
    stop: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),
    started: std.Thread.ResetEvent = .{},
    exited: std.atomic.Value(bool) = std.atomic.Value(bool).init(false),

    fn run(self: *FakeRecorder) void {
        self.started.set();
        while (!self.stop.load(.acquire)) {
            std.time.sleep(std.time.ns_per_ms);
        }
        self.exited.store(true, .release);
    }
};

const FakeSummary = struct {
    value: bool,
    deinited: *usize,

    fn deinit(self: *FakeSummary) void {
        self.deinited.* += 1;
    }
};

const FakePipeline = struct {
    finished: bool = false,
    finish_calls: usize = 0,
    close_calls: usize = 0,
    fail_until_call: usize = 0,
    always_fail: bool = false,
    fail_after_mark_finished: bool = false,
    summary_passed: bool = true,
    summary_deinits: usize = 0,

    fn finish(self: *FakePipeline) !FakeSummary {
        self.finish_calls += 1;
        if (self.always_fail) return error.PipelineFinish;
        if (self.fail_after_mark_finished) {
            self.finished = true;
            return error.OutOfMemory;
        }
        if (self.finish_calls <= self.fail_until_call) return error.PipelineFinish;
        self.finished = true;
        return .{ .value = self.summary_passed, .deinited = &self.summary_deinits };
    }

    fn close(self: *FakePipeline) void {
        self.close_calls += 1;
    }
};

var fake_clock_ms: u64 = 0;
var fake_sleep_calls: usize = 0;

fn fakeNowMs() u64 {
    return fake_clock_ms;
}

fn fakeSleepMs(ms: u64) void {
    fake_sleep_calls += 1;
    fake_clock_ms += ms;
}

test "joinRecordThread defer guard joins once on normal shutdown and on early unwind" {
    // Normal path: explicit join in shutdown followed by defer guard must not double-join.
    {
        var recorder = FakeRecorder{};
        var record_thread: ?std.Thread = try std.Thread.spawn(.{}, FakeRecorder.run, .{&recorder});
        defer joinRecordThread(&recorder, &record_thread);
        try recorder.started.timedWait(std.time.ns_per_s);
        joinRecordThread(&recorder, &record_thread);
        try std.testing.expect(record_thread == null);
        try std.testing.expect(recorder.exited.load(.acquire));
    }

    // Early unwind path: error before shutdown still joins recordThread via defer.
    var exited_on_unwind = false;
    const Helper = struct {
        fn runAndFail(exited_out: *bool) !void {
            var recorder = FakeRecorder{};
            var record_thread: ?std.Thread = try std.Thread.spawn(.{}, FakeRecorder.run, .{&recorder});
            defer {
                joinRecordThread(&recorder, &record_thread);
                exited_out.* = recorder.exited.load(.acquire) and record_thread == null;
            }
            try recorder.started.timedWait(std.time.ns_per_s);
            return error.EarlyTeardownFailure;
        }
    };
    try std.testing.expectError(error.EarlyTeardownFailure, Helper.runAndFail(&exited_on_unwind));
    try std.testing.expect(exited_on_unwind);
}

test "runPipelineShutdown finishes all remaining pipelines and preserves first error" {
    var pipelines = [_]FakePipeline{
        .{ .always_fail = true },
        .{ .fail_after_mark_finished = true },
        .{},
        .{},
    };
    var first_err: ?anyerror = null;
    var passed = true;
    const Ctx = struct {
        visited: [4]bool = .{ false, false, false, false },
        fail_index: usize = 2,
    };
    var ctx = Ctx{};
    const callback = struct {
        fn call(c: *Ctx, _: *FakePipeline, index: usize, summary_passed: bool, err_slot: *?anyerror, ok: *bool) void {
            c.visited[index] = true;
            ok.* = ok.* and summary_passed;
            if (index == c.fail_index) recordError(err_slot, error.WriteFailed);
        }
    }.call;

    runPipelineShutdown(&pipelines, &first_err, &passed, &ctx, callback);

    // Pipeline 0 failed before marking finished: must NOT be closed.
    try std.testing.expectEqual(@as(usize, 1), pipelines[0].finish_calls);
    try std.testing.expectEqual(@as(usize, 0), pipelines[0].close_calls);
    try std.testing.expect(!pipelines[0].finished);
    // Pipeline 1 failed after marking finished: must be closed.
    try std.testing.expectEqual(@as(usize, 1), pipelines[1].finish_calls);
    try std.testing.expectEqual(@as(usize, 1), pipelines[1].close_calls);
    try std.testing.expect(pipelines[1].finished);
    // Pipelines 2 and 3 still finish, run summary callback, and close despite earlier errors.
    for (2..4) |i| {
        try std.testing.expect(ctx.visited[i]);
        try std.testing.expect(pipelines[i].finished);
        try std.testing.expectEqual(@as(usize, 1), pipelines[i].close_calls);
        try std.testing.expectEqual(@as(usize, 1), pipelines[i].summary_deinits);
    }
    try std.testing.expect(!passed);
    try std.testing.expectError(error.PipelineFinish, finalizeShutdown(first_err, passed));
}

test "runPipelineShutdown records earlier processIdentity or receiver error without skipping pipelines" {
    var pipelines = [_]FakePipeline{ .{}, .{} };
    var first_err: ?anyerror = null;
    recordError(&first_err, error.ProcessAccessDenied);
    recordError(&first_err, error.ReceiverStillRunning);
    var passed = true;
    var visited: usize = 0;
    const callback = struct {
        fn call(count: *usize, _: *FakePipeline, _: usize, summary_passed: bool, _: *?anyerror, ok: *bool) void {
            count.* += 1;
            ok.* = ok.* and summary_passed;
        }
    }.call;

    runPipelineShutdown(&pipelines, &first_err, &passed, &visited, callback);

    try std.testing.expectEqual(@as(usize, 2), visited);
    try std.testing.expect(pipelines[0].finished and pipelines[0].close_calls == 1);
    try std.testing.expect(pipelines[1].finished and pipelines[1].close_calls == 1);
    try std.testing.expectError(error.ProcessAccessDenied, finalizeShutdown(first_err, passed));
}

test "ensurePipelineFinished retries when allowed and exits within bounded timeout on persistent failure" {
    // Already finished: returns immediately without sleeping or calling finish().
    {
        fake_clock_ms = 0;
        fake_sleep_calls = 0;
        var p = FakePipeline{ .finished = true };
        try std.testing.expect(ensurePipelineFinished(&p, true, 500, 50, fakeNowMs, fakeSleepMs));
        try std.testing.expectEqual(@as(usize, 0), p.finish_calls);
        try std.testing.expectEqual(@as(usize, 0), fake_sleep_calls);
    }

    // Transient failure recovers on retry when producer is stopped.
    {
        fake_clock_ms = 0;
        fake_sleep_calls = 0;
        var p = FakePipeline{ .fail_until_call = 2 };
        try std.testing.expect(ensurePipelineFinished(&p, true, 500, 50, fakeNowMs, fakeSleepMs));
        try std.testing.expect(p.finished);
        try std.testing.expectEqual(@as(usize, 3), p.finish_calls);
        try std.testing.expectEqual(@as(usize, 1), p.summary_deinits);
        try std.testing.expectEqual(@as(usize, 2), fake_sleep_calls);
    }

    // Persistent failure stops at bounded timeout and returns false so session context is retained.
    {
        fake_clock_ms = 0;
        fake_sleep_calls = 0;
        var p = FakePipeline{ .always_fail = true };
        try std.testing.expect(!ensurePipelineFinished(&p, true, 200, 50, fakeNowMs, fakeSleepMs));
        try std.testing.expect(!p.finished);
        try std.testing.expectEqual(@as(u64, 200), fake_clock_ms);
        try std.testing.expectEqual(@as(usize, 4), fake_sleep_calls);
    }

    // When producer is not proven stopped, never calls finish() and exits at bounded timeout.
    {
        fake_clock_ms = 0;
        fake_sleep_calls = 0;
        var p = FakePipeline{};
        try std.testing.expect(!ensurePipelineFinished(&p, false, 150, 50, fakeNowMs, fakeSleepMs));
        try std.testing.expectEqual(@as(usize, 0), p.finish_calls);
        try std.testing.expectEqual(@as(u64, 150), fake_clock_ms);
        try std.testing.expectEqual(@as(usize, 3), fake_sleep_calls);
    }
}

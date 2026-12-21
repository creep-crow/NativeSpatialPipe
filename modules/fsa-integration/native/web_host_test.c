#include <windows.h>
#undef NDEBUG
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <wchar.h>
#include "web_host.h"

typedef struct {
    ULONGLONG now;
    int probes;
    int ready_at;
    int cancel_at;
    int exit_at;
    unsigned sleeps;
} FakeWait;

static int fake_probe(void *ctx) {
    FakeWait *w = (FakeWait *)ctx;
    w->probes++;
    return w->ready_at > 0 && w->probes >= w->ready_at;
}
static int fake_cancel(void *ctx) {
    FakeWait *w = (FakeWait *)ctx;
    return w->cancel_at > 0 && w->probes >= w->cancel_at;
}
static int fake_exit(void *ctx) {
    FakeWait *w = (FakeWait *)ctx;
    return w->exit_at > 0 && w->probes >= w->exit_at;
}
static void fake_sleep(void *ctx, unsigned ms) {
    FakeWait *w = (FakeWait *)ctx;
    w->now += ms;
    w->sleeps++;
}
static ULONGLONG fake_now(void *ctx) {
    return ((FakeWait *)ctx)->now;
}

int main(void) {
    assert(!wcscmp(fsa_web_route_url(FSA_WEB_ROUTE_HOME), L"http://127.0.0.1:8767/"));
    assert(!wcscmp(fsa_web_route_url(FSA_WEB_ROUTE_CONFIG), L"http://127.0.0.1:8767/configuration.html"));

    FakeWait immediate = {.now = 1000, .ready_at = 1};
    assert(fsa_web_wait_ready(fake_probe, &immediate, fake_cancel, &immediate, fake_exit, &immediate, fake_sleep, &immediate, fake_now, &immediate, FSA_WEB_READY_TIMEOUT_MS, FSA_WEB_READY_INTERVAL_MS) == FSA_WEB_WAIT_READY);
    assert(immediate.probes == 1 && immediate.sleeps == 0);

    FakeWait delayed = {.now = 1000, .ready_at = 4};
    assert(fsa_web_wait_ready(fake_probe, &delayed, fake_cancel, &delayed, fake_exit, &delayed, fake_sleep, &delayed, fake_now, &delayed, FSA_WEB_READY_TIMEOUT_MS, FSA_WEB_READY_INTERVAL_MS) == FSA_WEB_WAIT_READY);
    assert(delayed.probes == 4 && delayed.sleeps == 3 && delayed.now == 1300);

    FakeWait timed_out = {.now = 1000};
    assert(fsa_web_wait_ready(fake_probe, &timed_out, fake_cancel, &timed_out, fake_exit, &timed_out, fake_sleep, &timed_out, fake_now, &timed_out, FSA_WEB_READY_TIMEOUT_MS, FSA_WEB_READY_INTERVAL_MS) == FSA_WEB_WAIT_TIMEOUT);
    assert(timed_out.now - 1000 == FSA_WEB_READY_TIMEOUT_MS && timed_out.sleeps == 30);

    FakeWait cancelled = {.now = 1000, .cancel_at = 2};
    assert(fsa_web_wait_ready(fake_probe, &cancelled, fake_cancel, &cancelled, fake_exit, &cancelled, fake_sleep, &cancelled, fake_now, &cancelled, FSA_WEB_READY_TIMEOUT_MS, FSA_WEB_READY_INTERVAL_MS) == FSA_WEB_WAIT_CANCELLED);
    assert(cancelled.probes == 2 && cancelled.sleeps == 2);

    FakeWait exited = {.now = 1000, .exit_at = 2};
    assert(fsa_web_wait_ready(fake_probe, &exited, fake_cancel, &exited, fake_exit, &exited, fake_sleep, &exited, fake_now, &exited, FSA_WEB_READY_TIMEOUT_MS, FSA_WEB_READY_INTERVAL_MS) == FSA_WEB_WAIT_EXITED);
    assert(exited.probes == 2 && exited.sleeps == 1);

    assert(offsetof(FSA_WebSnapshot,observedMs)==40);
    assert(offsetof(FSA_WebSnapshot,endpoint)==48);
    assert(sizeof(FSA_WebSnapshot)==2352);
    puts("PASS web route URLs, bounded readiness handshake (immediate/delayed/timeout/cancel/exit), pointer-free management snapshot ABI");
    return 0;
}

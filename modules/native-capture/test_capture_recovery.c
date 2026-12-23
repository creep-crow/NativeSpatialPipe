/* Synthetic 48 kHz / 480-frame recovery tests for Native-Capture.c:
 * 1. 10-block burst of -2 ring-full returns (keyed by packet ordinal) keeps
 *    worker alive, increments backpressureDrops to 10, and delivers all 10
 *    post-burst packets across both normal (full 3-retry) and early-deadline
 *    (4 ms cutoff) retry paths.
 * 2. Two concurrent producer threads calling nsp_capture_packet() record zero
 *    silent concurrent drops while queue capacity remains available.
 * 3. Vtable layout shift triggers locate_block() re-probe and resumes capture.
 * 4. Fatal -1 send error increments sendErrors and terminates drain() cleanly.
 */
#include "Native-Capture.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    uint8_t storage[0x200];
    uint8_t desc[0x80];
    uint8_t props[32];
    float pcm[480];
} SyntheticEndpoint;

static void init_layout(NspCaptureLayout *l) {
    memset(l, 0, sizeof(*l));
    l->version = NSP_LAYOUT_VERSION;
    l->vtableCount = 1;
    l->vtableRva[0] = 0x1000;
    l->blockSearchStart = 0;
    l->blockSearchEnd = 0x100;
    l->blockSearchStep = 8;
    l->maxBufferIndex = 1;
    l->flagOffset = 8;
    l->countOffset = 12;
    l->indexOffset = 16;
    l->descPtrOffset = 24;
    l->descPropSizeOffset = 0;
    l->descStrideOffset = 4;
    l->propsBase = 16;
    l->pcmBase = 32;
    l->propStride = 8;
    l->frameCountOffset = 4;
}

static void populate_endpoint(SyntheticEndpoint *ep, void *image_base, int32_t block_offset) {
    memset(ep, 0, sizeof(*ep));
    uint8_t *b = ep->storage + block_offset;
    *(uintptr_t *)b = (uintptr_t)image_base + 0x1000;
    b[8] = 1;  /* flag */
    *(uint32_t *)(b + 12) = 1; /* count = 1 object */
    *(uint32_t *)(b + 16) = 0; /* buffer index = 0 */
    *(uint8_t **)(b + 24) = ep->desc;

    *(uint32_t *)(ep->desc + 0) = 32;        /* prop size */
    *(uint32_t *)(ep->desc + 4) = 480 * 4;   /* stride = 480 frames * 4 bytes */
    *(uint8_t **)(ep->desc + 16) = ep->props;
    *(uint8_t **)(ep->desc + 32) = (uint8_t *)ep->pcm;

    *(uint32_t *)(ep->props + 0) = 1;   /* identity */
    *(uint32_t *)(ep->props + 4) = 480; /* 480 frames (10 ms @ 48 kHz) */
    *(uint32_t *)(ep->props + 8) = 2;   /* FL bed */
    for (int i = 0; i < 480; i++) ep->pcm[i] = 0.25f;
}

#define MAX_TRACKED_DROPS 10u

typedef enum {
    STUB_MODE_NORMAL = 0,
    STUB_MODE_BACKPRESSURE_BURST = 1,
    STUB_MODE_FATAL_ON_SECOND_CALL = 2
} StubMode;

typedef struct {
    volatile LONG calls;
    volatile LONG delivered;
    StubMode mode;
    uint32_t drop_burst_count;
    uint32_t delay_retry_ms;
    HANDLE first_call_gate;
    LARGE_INTEGER qpc_hz;
    uint32_t tracked_drop_count;
    uint64_t tracked_drop_ordinals[MAX_TRACKED_DROPS];
    uint32_t tracked_drop_attempts[MAX_TRACKED_DROPS];
    uint32_t drop_attempts_total;
} StubLink;

static int parse_header_u64(const char *header, uint32_t nh, const char *key, uint64_t *out) {
    const uint32_t key_len = (uint32_t)strlen(key);
    if (!header || !out || nh <= key_len) return 0;
    for (uint32_t i = 0; i + key_len < nh; i++) {
        if (memcmp(header + i, key, key_len) == 0) {
            uint32_t pos = i + key_len;
            if (pos >= nh || header[pos] < '0' || header[pos] > '9') return 0;
            uint64_t val = 0;
            while (pos < nh && header[pos] >= '0' && header[pos] <= '9') {
                val = val * 10ULL + (uint64_t)(header[pos] - '0');
                pos++;
            }
            *out = val;
            return 1;
        }
    }
    return 0;
}

static int parse_header_ordinal(const char *header, uint32_t nh, uint64_t *ordinal_out) {
    return parse_header_u64(header, nh, "\"ordinal\":", ordinal_out);
}

static void wait_at_least_ms(const LARGE_INTEGER *hz, uint32_t ms) {
    LARGE_INTEGER start, now;
    QueryPerformanceCounter(&start);
    uint64_t target_ticks = ((uint64_t)hz->QuadPart * (uint64_t)ms + 999ULL) / 1000ULL;
    Sleep(ms);
    for (;;) {
        QueryPerformanceCounter(&now);
        if ((uint64_t)(now.QuadPart - start.QuadPart) >= target_ticks) break;
        SwitchToThread();
    }
}

static void enqueue_packet_wait_slot(Capture *c, void *storage) {
    for (int i = 0; i < 5000; i++) {
        uint32_t w = (uint32_t)acquire(&c->write_seq);
        uint32_t r = (uint32_t)acquire(&c->read_seq);
        if (w - r < CAP) break;
        Sleep(1);
    }
    nsp_capture_packet(c, storage);
}

static void wait_for_drain(Capture *c, uint32_t expected_read_seq) {
    for (int i = 0; i < 5000; i++) {
        if ((uint32_t)acquire(&c->read_seq) >= expected_read_seq) return;
        Sleep(1);
    }
}

static int stub_send(void *ctx, const char *header, uint32_t nh, const void *data, uint32_t nd) {
    (void)data;
    (void)nd;
    StubLink *link = (StubLink *)ctx;
    LONG n = InterlockedIncrement(&link->calls);
    if (link->first_call_gate != NULL && n == 1) {
        WaitForSingleObject(link->first_call_gate, 5000);
    }
    if (link->mode == STUB_MODE_BACKPRESSURE_BURST) {
        uint64_t ordinal = 0;
        int parsed = parse_header_ordinal(header, nh, &ordinal);
        assert(parsed == 1);

        int should_drop = 0;
        uint32_t attempt_num = 0;
        for (uint32_t i = 0; i < link->tracked_drop_count; i++) {
            if (link->tracked_drop_ordinals[i] == ordinal) {
                attempt_num = ++link->tracked_drop_attempts[i];
                should_drop = 1;
                break;
            }
        }
        if (!should_drop && link->tracked_drop_count < link->drop_burst_count &&
            link->tracked_drop_count < MAX_TRACKED_DROPS) {
            uint32_t idx = link->tracked_drop_count++;
            link->tracked_drop_ordinals[idx] = ordinal;
            link->tracked_drop_attempts[idx] = 1;
            attempt_num = 1;
            should_drop = 1;
        }
        if (should_drop) {
            link->drop_attempts_total++;
            if (link->delay_retry_ms > 0 && attempt_num == 2) {
                wait_at_least_ms(&link->qpc_hz, link->delay_retry_ms);
            }
            return -2;
        }
    } else if (link->mode == STUB_MODE_FATAL_ON_SECOND_CALL) {
        if (n == 2) return -1;
    }
    InterlockedIncrement(&link->delivered);
    return 0;
}

static void test_backpressure_burst_normal_retry_recovery(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep;
    populate_endpoint(&ep, image_base, 0x20);

    HANDLE start_gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(start_gate != NULL);

    StubLink link;
    memset(&link, 0, sizeof(link));
    link.mode = STUB_MODE_BACKPRESSURE_BURST;
    link.drop_burst_count = 10;
    link.first_call_gate = start_gate;
    QueryPerformanceFrequency(&link.qpc_hz);

    Capture *c = nsp_capture_create(&layout, image_base, (void *)stub_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    /* Fill CAP slots while the worker is held on ordinal 0's initial send so
     * cur_w - r >= CAP - 1 exercises the SwitchToThread() normal 3-retry path. */
    for (int i = 0; i < CAP; i++) {
        nsp_capture_packet(c, ep.storage);
    }
    assert(SetEvent(start_gate) != 0);
    for (int i = CAP; i < 20; i++) {
        enqueue_packet_wait_slot(c, ep.storage);
    }
    wait_for_drain(c, 20);
    assert(nsp_capture_stop(c) == 0);
    CloseHandle(start_gate);

    char report[16384];
    int len = nsp_capture_report(c, report, sizeof(report));
    assert(len > 0);
    assert(c->dropped == 0);
    assert(c->send_errors == 0);
    assert(c->backpressure_drops == 10);
    assert(c->sent == 10);
    assert(link.delivered == 10);
    assert(strstr(report, "\"backpressureDrops\":10") != NULL);
    assert(link.tracked_drop_count == 10);

    uint32_t max_attempts = 0;
    for (uint32_t i = 0; i < link.tracked_drop_count; i++) {
        assert(link.tracked_drop_ordinals[i] == (uint64_t)i);
        assert(link.tracked_drop_attempts[i] >= 2 && link.tracked_drop_attempts[i] <= 4);
        if (link.tracked_drop_attempts[i] > max_attempts) {
            max_attempts = link.tracked_drop_attempts[i];
        }
    }
    /* At least the queue-full burst packets must complete all 3 extra retries (4 total attempts). */
    assert(max_attempts == 4);
    nsp_capture_destroy(c);
}

static void test_backpressure_burst_early_deadline_recovery(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep;
    populate_endpoint(&ep, image_base, 0x20);

    StubLink link;
    memset(&link, 0, sizeof(link));
    link.mode = STUB_MODE_BACKPRESSURE_BURST;
    link.drop_burst_count = 10;
    link.delay_retry_ms = 5; /* Exceeds the 4 ms retry deadline on the first retry. */
    QueryPerformanceFrequency(&link.qpc_hz);

    Capture *c = nsp_capture_create(&layout, image_base, (void *)stub_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    /* Send 10 packets that hit -2 backpressure and early 4 ms cutoff, then 10 post-burst packets. */
    for (int i = 0; i < 20; i++) {
        enqueue_packet_wait_slot(c, ep.storage);
    }
    wait_for_drain(c, 20);
    assert(nsp_capture_stop(c) == 0);

    char report[16384];
    int len = nsp_capture_report(c, report, sizeof(report));
    assert(len > 0);
    assert(c->dropped == 0);
    assert(c->send_errors == 0);
    assert(c->backpressure_drops == 10);
    assert(c->sent == 10);
    assert(link.delivered == 10);
    assert(strstr(report, "\"backpressureDrops\":10") != NULL);
    assert(link.tracked_drop_count == 10);
    assert(link.drop_attempts_total == 20);
    for (uint32_t i = 0; i < link.tracked_drop_count; i++) {
        assert(link.tracked_drop_ordinals[i] == (uint64_t)i);
        assert(link.tracked_drop_attempts[i] == 2);
    }
    nsp_capture_destroy(c);
}

typedef struct {
    Capture *c;
    SyntheticEndpoint *ep;
    int count;
} ProducerArgs;

static DWORD WINAPI producer_thread(void *arg) {
    ProducerArgs *a = (ProducerArgs *)arg;
    for (int i = 0; i < a->count; i++) {
        nsp_capture_packet(a->c, a->ep->storage);
        Sleep(1);
    }
    return 0;
}

static void test_concurrent_callbacks_and_vtable_reprobe(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep1, ep2;
    populate_endpoint(&ep1, image_base, 0x20);
    populate_endpoint(&ep2, image_base, 0x20);

    StubLink link;
    memset(&link, 0, sizeof(link));
    link.mode = STUB_MODE_NORMAL;
    Capture *c = nsp_capture_create(&layout, image_base, (void *)stub_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    /* Two concurrent producer threads firing into nsp_capture_packet. */
    ProducerArgs a1 = {c, &ep1, 20};
    ProducerArgs a2 = {c, &ep2, 20};
    HANDLE t1 = CreateThread(NULL, 0, producer_thread, &a1, 0, NULL);
    HANDLE t2 = CreateThread(NULL, 0, producer_thread, &a2, 0, NULL);
    assert(t1 != NULL && t2 != NULL);
    WaitForSingleObject(t1, 5000);
    WaitForSingleObject(t2, 5000);
    CloseHandle(t1);
    CloseHandle(t2);

    assert(c->concurrent == 0);
    assert(c->copies == 40);

    /* Now shift vtable layout from offset 0x20 to 0x60 and verify locate_block re-probe. */
    populate_endpoint(&ep1, image_base, 0x60);
    nsp_capture_packet(c, ep1.storage);
    nsp_capture_packet(c, ep1.storage);
    assert(c->vt_miss == 1);
    assert(c->blockOffset == 0x60);
    assert(c->copies == 42);

    assert(nsp_capture_stop(c) == 0);
    assert(c->send_errors == 0);
    assert(c->sent == 42);
    assert(link.delivered == 42);
    nsp_capture_destroy(c);
}

static void test_fatal_send_error_terminates_drain(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep;
    populate_endpoint(&ep, image_base, 0x20);

    StubLink link;
    memset(&link, 0, sizeof(link));
    link.mode = STUB_MODE_FATAL_ON_SECOND_CALL;
    Capture *c = nsp_capture_create(&layout, image_base, (void *)stub_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    for (int i = 0; i < 4; i++) {
        nsp_capture_packet(c, ep.storage);
        Sleep(2);
    }
    assert(nsp_capture_stop(c) == 0);
    assert(c->send_errors == 1);
    assert(c->sent == 1);
    nsp_capture_destroy(c);
}

typedef struct {
    volatile LONG delivered;
    HANDLE first_call_gate;
    uint64_t sequences[32];
    uint32_t seq_count;
} SequenceLink;

static int sequence_send(void *ctx, const char *header, uint32_t nh, const void *data, uint32_t nd) {
    (void)data;
    (void)nd;
    SequenceLink *link = (SequenceLink *)ctx;
    LONG n = InterlockedIncrement(&link->delivered);
    if (link->first_call_gate != NULL && n == 1) {
        WaitForSingleObject(link->first_call_gate, 5000);
    }
    uint64_t seq = 0;
    assert(parse_header_u64(header, nh, "\"sequence\":", &seq) == 1);
    if (link->seq_count < 32) {
        link->sequences[link->seq_count++] = seq;
    }
    return 0;
}

static void test_ring_overflow_and_budget_rejection_advance_sequence(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep;
    populate_endpoint(&ep, image_base, 0x20);

    /* 1. Fill all 16 ring slots, drop 5 on overflow, drain, capture 1 more -> sequence 21. */
    HANDLE gate = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(gate != NULL);
    SequenceLink link;
    memset(&link, 0, sizeof(link));
    link.first_call_gate = gate;

    Capture *c = nsp_capture_create(&layout, image_base, (void *)sequence_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);
    for (int i = 0; i < CAP; i++) {
        nsp_capture_packet(c, ep.storage);
    }
    for (int i = 0; i < 5; i++) {
        nsp_capture_packet(c, ep.storage);
    }
    assert(c->dropped == 5);
    assert(SetEvent(gate) != 0);
    wait_for_drain(c, 1);
    nsp_capture_packet(c, ep.storage);
    wait_for_drain(c, CAP + 1);
    assert(nsp_capture_stop(c) == 0);
    CloseHandle(gate);

    assert(c->sent == CAP + 1);
    assert(link.seq_count == CAP + 1);
    uint32_t gaps = 0;
    for (uint32_t i = 1; i < link.seq_count; i++) {
        if (link.sequences[i] != link.sequences[i - 1] + 1) gaps++;
    }
    assert(link.sequences[CAP - 1] == CAP - 1);
    assert(link.sequences[CAP] == CAP + 5);
    assert(gaps == 1);
    nsp_capture_destroy(c);

    /* 2. Budget rejection also advances per-source sequence. */
    memset(&link, 0, sizeof(link));
    uint64_t one_packet_bytes = 32 + 480 * 4;
    c = nsp_capture_create(&layout, image_base, (void *)sequence_send, &link, one_packet_bytes);
    assert(c != NULL);
    nsp_capture_packet(c, ep.storage); /* seq 0 accepted */
    nsp_capture_packet(c, ep.storage); /* seq 1 budget-rejected */
    assert(c->budget_rejected == 1);
    c->budget = one_packet_bytes * 4;
    nsp_capture_packet(c, ep.storage); /* seq 2 accepted */
    wait_for_drain(c, 2);
    assert(nsp_capture_stop(c) == 0);
    assert(link.seq_count == 2);
    assert(link.sequences[0] == 0);
    assert(link.sequences[1] == 2);
    nsp_capture_destroy(c);
}

static void test_invalid_descriptors_do_not_consume_source_slots(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};

    SyntheticEndpoint invalid_eps[SOURCE_LIMIT];
    for (uint32_t i = 0; i < SOURCE_LIMIT; i++) {
        populate_endpoint(&invalid_eps[i], image_base, 0x20);
        *(uint32_t *)(invalid_eps[i].props + 4) = 481; /* exceeds stride 480 * 4 */
    }
    SyntheticEndpoint valid_ep;
    populate_endpoint(&valid_ep, image_base, 0x20);

    SequenceLink link;
    memset(&link, 0, sizeof(link));
    Capture *c = nsp_capture_create(&layout, image_base, (void *)sequence_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    for (uint32_t i = 0; i < SOURCE_LIMIT; i++) {
        nsp_capture_packet(c, invalid_eps[i].storage);
    }
    assert(c->block_count == 0);
    assert(c->invalid == SOURCE_LIMIT);
    assert(c->copies == 0);

    nsp_capture_packet(c, valid_ep.storage);
    assert(c->block_count == 1);
    assert(c->invalid == SOURCE_LIMIT);
    assert(c->copies == 1);

    /* An invalid descriptor on an already-registered source must not advance its sequence. */
    *(uint32_t *)(valid_ep.props + 4) = 481;
    nsp_capture_packet(c, valid_ep.storage);
    assert(c->block_count == 1);
    assert(c->invalid == SOURCE_LIMIT + 1);
    assert(c->copies == 1);

    *(uint32_t *)(valid_ep.props + 4) = 480;
    nsp_capture_packet(c, valid_ep.storage);
    assert(c->copies == 2);

    wait_for_drain(c, 2);
    assert(nsp_capture_stop(c) == 0);
    assert(c->sent == 2);
    assert(link.seq_count == 2);
    assert(link.sequences[0] == 0);
    assert(link.sequences[1] == 1);
    nsp_capture_destroy(c);
}

int main(void) {
    test_backpressure_burst_normal_retry_recovery();
    test_backpressure_burst_early_deadline_recovery();
    test_concurrent_callbacks_and_vtable_reprobe();
    test_fatal_send_error_terminates_drain();
    test_ring_overflow_and_budget_rejection_advance_sequence();
    test_invalid_descriptors_do_not_consume_source_slots();
    printf("Native-Capture recovery tests passed.\n");
    return 0;
}

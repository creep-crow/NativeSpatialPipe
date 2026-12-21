/* Synthetic 48 kHz / 480-frame recovery tests for Native-Capture.c:
 * 1. 10-block burst of -2 ring-full returns into drain() keeps worker alive,
 *    increments backpressureDrops, and delivers all post-burst packets.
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

typedef struct {
    volatile LONG calls;
    volatile LONG delivered;
    int mode; /* 0 = normal, 1 = 10-block -2 burst, 2 = fatal -1 on call 2 */
    volatile LONG burst_remaining;
} StubLink;

static int stub_send(void *ctx, const char *header, uint32_t nh, const void *data, uint32_t nd) {
    (void)header;
    (void)nh;
    (void)data;
    (void)nd;
    StubLink *link = (StubLink *)ctx;
    LONG n = InterlockedIncrement(&link->calls);
    if (link->mode == 1) {
        /* Return -2 for all retry attempts of the first 10 packets (10 * 4 = 40 calls). */
        if (n <= 40) return -2;
    } else if (link->mode == 2) {
        if (n == 2) return -1;
    }
    InterlockedIncrement(&link->delivered);
    return 0;
}

static void test_backpressure_burst_recovery(void) {
    NspCaptureLayout layout;
    init_layout(&layout);
    uint8_t image_base[16] = {0};
    SyntheticEndpoint ep;
    populate_endpoint(&ep, image_base, 0x20);

    StubLink link = {0, 0, 1, 0};
    Capture *c = nsp_capture_create(&layout, image_base, (void *)stub_send, &link, 1024ULL * 1024 * 64);
    assert(c != NULL);

    /* Send 10 packets that hit -2 backpressure, then 10 post-burst packets. */
    for (int i = 0; i < 10; i++) {
        nsp_capture_packet(c, ep.storage);
        Sleep(5);
    }
    for (int i = 0; i < 10; i++) {
        nsp_capture_packet(c, ep.storage);
        Sleep(2);
    }
    assert(nsp_capture_stop(c) == 0);

    char report[16384];
    int len = nsp_capture_report(c, report, sizeof(report));
    assert(len > 0);
    assert(c->send_errors == 0);
    assert(c->backpressure_drops == 10);
    assert(c->sent == 10);
    assert(link.delivered == 10);
    assert(strstr(report, "\"backpressureDrops\":10") != NULL);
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

    StubLink link = {0, 0, 0, 0};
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

    StubLink link = {0, 0, 2, 0};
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

int main(void) {
    test_backpressure_burst_recovery();
    test_concurrent_callbacks_and_vtable_reprobe();
    test_fatal_send_error_terminates_drain();
    printf("Native-Capture recovery tests passed.\n");
    return 0;
}

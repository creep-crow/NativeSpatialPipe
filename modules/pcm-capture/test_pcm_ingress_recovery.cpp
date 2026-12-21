/* Synthetic 48 kHz / 480-frame recovery tests for pcm_ingress.cpp:
 * 1. Injecting -2 from stub submitLeased into PcmIngress::consume drops only the
 *    backpressured 480-frame blocks, increments backpressureDrops, keeps run()
 *    alive, and resumes clean 480-frame submission on the very next block.
 * 2. Injecting fatal -1 sets error = -1 and terminates PcmIngress::run cleanly.
 */
#include "pcm_ingress.cpp"
#include <cassert>
#include <cstring>
#include <iostream>

struct StubPipeline {
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> accepted{0};
    int mode = 0; /* 1 = 10-block -2 burst on calls 2..11, 2 = fatal -1 on call 2 */
};

static int stub_submit_leased(void *ctx, uint64_t seq, uint32_t channels,
                              const unsigned char *data, size_t size,
                              uint64_t capture_ns, uint64_t lease) {
    (void)seq;
    (void)data;
    (void)capture_ns;
    assert(channels == 2);
    assert(size == 2 * (32 + 480 * 4));
    assert(lease >= 1);
    auto *p = static_cast<StubPipeline *>(ctx);
    uint64_t n = p->calls.fetch_add(1, std::memory_order_relaxed);
    if (p->mode == 1 && n >= 2 && n < 12) return -2;
    if (p->mode == 2 && n == 2) return -1;
    p->accepted.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

static PcmDescriptor make_descriptor(uint64_t first_frame) {
    PcmDescriptor d{};
    d.size = sizeof(PcmDescriptor);
    d.sampleRate = 48000;
    d.channels = 2;
    d.channelMask = 3; /* FL | FR */
    d.frames = 480;
    d.streamId = 42;
    d.generation = 1;
    d.firstSourceFrame = first_frame;
    return d;
}

static void push_ring_block(PcmRing *ring, HANDLE event, uint32_t slot_index, uint64_t first_frame) {
    PcmSlot &slot = ring->blocks[slot_index % PCM_SLOTS];
    while (InterlockedCompareExchange(&slot.ready, 0, 0) != 0) {
        Sleep(1);
    }
    slot.descriptor = make_descriptor(first_frame);
    for (uint32_t i = 0; i < 480 * 2; i++) slot.pcm[i] = 0.25f;
    InterlockedExchange(&slot.ready, 1);
    SetEvent(event);
}

static void test_backpressure_burst_recovery() {
    auto *ring = new PcmRing{};
    ring->magic = PCM_MAGIC;
    ring->version = 2;
    ring->slots = PCM_SLOTS;
    ring->slotBytes = sizeof(PcmSlot);

    StubPipeline pipe;
    pipe.mode = 1;

    PcmIngress ingress;
    ingress.ring = ring;
    ingress.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ingress.pipeline = &pipe;
    ingress.submitLeased = stub_submit_leased;
    ingress.worker = std::thread([&ingress] { ingress.run(); });

    /* Push 16 blocks: 2 ok, 10 return -2, 4 post-burst ok. */
    for (uint32_t i = 0; i < 16; i++) {
        push_ring_block(ring, ingress.event, i, (uint64_t)i * 480);
    }
    /* Wait until all 16 packets are received and processed. */
    for (int wait = 0; wait < 500 && ingress.received.load() < 16; wait++) {
        Sleep(1);
    }
    assert(ingress.received.load() == 16);
    assert(ingress.backpressureDrops.load() == 10);
    assert(ingress.submitted.load() == 6);
    assert(ingress.frames.load() == 6 * 480);
    assert(ingress.error.load() == 0);
    assert(pipe.accepted.load() == 6);

    char stats[1024]{};
    nsp_pcm_ingress_stats(&ingress, stats, sizeof(stats));
    assert(std::strstr(stats, "\"backpressureDrops\":10") != nullptr);
    assert(std::strstr(stats, "\"error\":0") != nullptr);

    /* Cleanly stop worker before freeing ring. */
    SetEvent(ingress.stop);
    ingress.worker.join();
    ingress.ring = nullptr;
    delete ring;
}

static void test_fatal_submit_terminates_run() {
    auto *ring = new PcmRing{};
    ring->magic = PCM_MAGIC;
    ring->version = 2;
    ring->slots = PCM_SLOTS;
    ring->slotBytes = sizeof(PcmSlot);

    StubPipeline pipe;
    pipe.mode = 2;

    PcmIngress ingress;
    ingress.ring = ring;
    ingress.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ingress.pipeline = &pipe;
    ingress.submitLeased = stub_submit_leased;
    ingress.worker = std::thread([&ingress] { ingress.run(); });

    for (uint32_t i = 0; i < 4; i++) {
        push_ring_block(ring, ingress.event, i, (uint64_t)i * 480);
    }
    ingress.worker.join();
    assert(ingress.error.load() == -1);
    assert(ingress.submitted.load() == 2);
    assert(ingress.backpressureDrops.load() == 0);

    ingress.ring = nullptr;
    delete ring;
}

int main() {
    test_backpressure_burst_recovery();
    test_fatal_submit_terminates_run();
    std::cout << "PcmIngress recovery tests passed.\n";
    return 0;
}

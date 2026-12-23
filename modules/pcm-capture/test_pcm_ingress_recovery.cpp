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
    uint32_t expected_channels = 2;
    int mode = 0; /* 1 = 10-block -2 burst on calls 2..11, 2 = fatal -1 on call 2 */
};

static int stub_submit_leased(void *ctx, uint64_t seq, uint32_t channels,
                              const unsigned char *data, size_t size,
                              uint64_t capture_ns, uint64_t lease) {
    (void)seq;
    (void)data;
    (void)capture_ns;
    auto *p = static_cast<StubPipeline *>(ctx);
    assert(channels == p->expected_channels);
    assert(size == p->expected_channels * (32 + 480 * 4));
    assert(lease >= 1);
    uint64_t n = p->calls.fetch_add(1, std::memory_order_relaxed);
    if (p->mode == 1 && n >= 2 && n < 12) return -2;
    if (p->mode == 2 && n == 2) return -1;
    p->accepted.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

static PcmDescriptor make_descriptor(uint64_t first_frame, uint32_t sample_rate = 48000,
                                     uint32_t channels = 2, uint32_t mask = 3,
                                     uint32_t frames = 480) {
    PcmDescriptor d{};
    d.size = sizeof(PcmDescriptor);
    d.sampleRate = sample_rate;
    d.channels = channels;
    d.channelMask = mask;
    d.frames = frames;
    d.streamId = 42;
    d.generation = 1;
    d.firstSourceFrame = first_frame;
    return d;
}

static void push_ring_block(PcmRing *ring, HANDLE event, uint32_t slot_index, uint64_t first_frame,
                            uint32_t sample_rate = 48000, uint32_t channels = 2,
                            uint32_t mask = 3, uint32_t frames = 480) {
    PcmSlot &slot = ring->blocks[slot_index % PCM_SLOTS];
    while (InterlockedCompareExchange(&slot.ready, 0, 0) != 0) {
        Sleep(1);
    }
    slot.descriptor = make_descriptor(first_frame, sample_rate, channels, mask, frames);
    for (uint32_t i = 0; i < frames * channels; i++) slot.pcm[i] = 0.25f;
    InterlockedExchange(&slot.ready, 1);
    SetEvent(event);
}

static void test_backpressure_burst_recovery() {
    auto *ring = new PcmRing{};
    ring->magic = PCM_MAGIC;
    ring->version = PCM_RING_VERSION;
    ring->slots = PCM_SLOTS;
    ring->slotBytes = sizeof(PcmSlot);

    StubPipeline pipe;
    pipe.expected_channels = 2;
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
    ring->version = PCM_RING_VERSION;
    ring->slots = PCM_SLOTS;
    ring->slotBytes = sizeof(PcmSlot);

    StubPipeline pipe;
    pipe.expected_channels = 2;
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

static void test_folded_resampled_backpressure_and_fatal() {
    /* 14ch (0x2d6ff) at 44.1 kHz folds to 12ch 7.1.4 bed and resamples to 48 kHz. */
    {
        auto *ring = new PcmRing{};
        ring->magic = PCM_MAGIC;
        ring->version = PCM_RING_VERSION;
        ring->slots = PCM_SLOTS;
        ring->slotBytes = sizeof(PcmSlot);

        StubPipeline pipe;
        pipe.expected_channels = 12;
        pipe.mode = 1; /* 10-block -2 burst on calls 2..11 */

        PcmIngress ingress;
        ingress.ring = ring;
        ingress.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ingress.pipeline = &pipe;
        ingress.submitLeased = stub_submit_leased;
        ingress.worker = std::thread([&ingress] { ingress.run(); });

        /* 20 packets * 441 frames at 44.1 kHz ~= 19+ 480-frame output blocks at 48 kHz. */
        for (uint32_t i = 0; i < 20; i++) {
            push_ring_block(ring, ingress.event, i, (uint64_t)i * 441, 44100, 14, 0x2d6ffu, 441);
        }
        for (int wait = 0; wait < 1000 && ingress.received.load() < 20; wait++) {
            Sleep(1);
        }
        SetEvent(ingress.stop);
        ingress.worker.join();

        assert(ingress.received.load() == 20);
        assert(ingress.error.load() == 0);
        assert(ingress.backpressureDrops.load() == 10);
        assert(ingress.submitted.load() >= 6);
        assert(ingress.downmixedBlocks.load() == ingress.submitted.load());
        assert(pipe.accepted.load() == ingress.submitted.load());

        ingress.ring = nullptr;
        delete ring;
    }

    /* Fatal -1 on folded resampled path still sets error = -1 and terminates run(). */
    {
        auto *ring = new PcmRing{};
        ring->magic = PCM_MAGIC;
        ring->version = PCM_RING_VERSION;
        ring->slots = PCM_SLOTS;
        ring->slotBytes = sizeof(PcmSlot);

        StubPipeline pipe;
        pipe.expected_channels = 12;
        pipe.mode = 2; /* fatal -1 on call 2 */

        PcmIngress ingress;
        ingress.ring = ring;
        ingress.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ingress.pipeline = &pipe;
        ingress.submitLeased = stub_submit_leased;
        ingress.worker = std::thread([&ingress] { ingress.run(); });

        for (uint32_t i = 0; i < 6; i++) {
            push_ring_block(ring, ingress.event, i, (uint64_t)i * 441, 44100, 14, 0x2d6ffu, 441);
        }
        ingress.worker.join();
        assert(ingress.error.load() == -1);
        assert(ingress.submitted.load() == 2);
        assert(ingress.downmixedBlocks.load() == 2);
        assert(ingress.backpressureDrops.load() == 0);

        ingress.ring = nullptr;
        delete ring;
    }
}

struct SequenceRecordPipeline {
    uint64_t calls = 0;
    uint64_t drop_on_call = 1;
    std::vector<uint64_t> seqs;
    std::vector<uint32_t> idents;
};

static int record_submit_leased(void *ctx, uint64_t seq, uint32_t channels,
                                const unsigned char *data, size_t size,
                                uint64_t capture_ns, uint64_t lease) {
    (void)channels;
    (void)size;
    (void)capture_ns;
    (void)lease;
    auto *p = static_cast<SequenceRecordPipeline *>(ctx);
    uint64_t call = p->calls++;
    if (call == p->drop_on_call) return -2;
    uint32_t ident = 0;
    std::memcpy(&ident, data, sizeof(ident));
    p->seqs.push_back(seq);
    p->idents.push_back(ident);
    return 0;
}

static int record_submit_standalone(void *ctx, uint64_t seq, uint32_t channels,
                                    const unsigned char *data, size_t size) {
    return record_submit_leased(ctx, seq, channels, data, size, 0, 0);
}

static void test_drop_and_gap_propagation_leased_and_standalone() {
    std::vector<float> pcm(480 * 2, 0.25f);

    /* 1. Leased mode: 1 accepted, 1 -2 drop, 1 accepted, 1 upstream 960-frame gap -> 2 PcmUpmix discontinuities. */
    {
        SequenceRecordPipeline pipe;
        PcmIngress ingress;
        ingress.pipeline = &pipe;
        ingress.submitLeased = record_submit_leased;

        assert(ingress.consume(make_descriptor(0), pcm.data()));
        assert(ingress.consume(make_descriptor(480), pcm.data()));      /* -2 drop */
        assert(ingress.consume(make_descriptor(960), pcm.data()));      /* accepted after -2 */
        assert(ingress.consume(make_descriptor(960 + 480 + 960), pcm.data())); /* 960-frame gap */

        assert(ingress.submitted.load() == 3);
        assert(ingress.backpressureDrops.load() == 1);
        assert(ingress.gaps.load() == 2);
        assert(pipe.seqs.size() == 3);
        assert(pipe.seqs[0] == 0 && pipe.seqs[1] == 1 && pipe.seqs[2] == 2);
        assert(pipe.idents[0] == 0x001u && pipe.idents[1] == 0x101u && pipe.idents[2] == 0x201u);
    }

    /* 2. Standalone mode: same sequence triggers 2 Engine sequence discontinuities with accurate submitted count. */
    {
        SequenceRecordPipeline pipe;
        PcmIngress ingress;
        ingress.pipeline = &pipe;
        ingress.submit = record_submit_standalone;

        assert(ingress.consume(make_descriptor(0), pcm.data()));
        assert(ingress.consume(make_descriptor(480), pcm.data()));      /* -2 drop */
        assert(ingress.consume(make_descriptor(960), pcm.data()));      /* accepted after -2 */
        assert(ingress.consume(make_descriptor(960 + 480 + 960), pcm.data())); /* 960-frame gap */

        assert(ingress.submitted.load() == 3);
        assert(ingress.backpressureDrops.load() == 1);
        assert(ingress.gaps.load() == 2);
        assert(pipe.seqs.size() == 3);
        assert(pipe.seqs[0] == 0 && pipe.seqs[1] == 2 && pipe.seqs[2] == 4);
        assert(pipe.idents[0] == 0x001u && pipe.idents[1] == 0x101u && pipe.idents[2] == 0x201u);
    }
}

int main() {
    test_backpressure_burst_recovery();
    test_fatal_submit_terminates_run();
    test_folded_resampled_backpressure_and_fatal();
    test_drop_and_gap_propagation_leased_and_standalone();
    std::cout << "PcmIngress recovery tests passed.\n";
    return 0;
}

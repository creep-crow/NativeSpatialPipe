// Regression tests and 60-second steady-state benchmark for PCM scan gating and 256 MiB cap.
#include "pcm_scan_gate.h"
#include "pcm_source_pool.h"
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

static uint64_t simulate_region_scan(const std::vector<size_t>& regionSizes,
                                     size_t chunkBytes, uint64_t budgetBytes) {
    uint64_t scanned = 0;
    for (size_t regionSize : regionSizes) {
        if (scanned >= budgetBytes) break;
        if (regionSize > 32 * 1024 * 1024) continue;
        for (size_t offset = 0; offset < regionSize && scanned < budgetBytes; offset += chunkBytes) {
            const size_t n = pcm_scan_chunk_size(chunkBytes, regionSize - offset, budgetBytes, scanned);
            if (n == 0) break;
            assert(n <= chunkBytes);
            assert(n <= regionSize - offset);
            assert(scanned + n <= budgetBytes);
            scanned += n;
        }
    }
    return scanned;
}

static void test_exact_256mib_cap() {
    constexpr size_t MiB = 1024 * 1024;
    constexpr size_t KiB = 1024;

    // 10 regions of 32 MiB (320 MiB total): must stop at exactly 256 MiB.
    std::vector<size_t> tenThirtyTwo(10, 32 * MiB);
    assert(simulate_region_scan(tenThirtyTwo, 1 * MiB, PCM_SCAN_BUDGET_BYTES) == PCM_SCAN_BUDGET_BYTES);

    // 255 MiB + 512 KiB already scanned, then a 32 MiB region: final chunk must clamp to 512 KiB.
    std::vector<size_t> unaligned = {
        32 * MiB, 32 * MiB, 32 * MiB, 32 * MiB,
        32 * MiB, 32 * MiB, 32 * MiB, 31 * MiB + 512 * KiB,
        32 * MiB,
    };
    assert(simulate_region_scan(unaligned, 1 * MiB, PCM_SCAN_BUDGET_BYTES) == PCM_SCAN_BUDGET_BYTES);

    // Edge case: direct chunk size clamping at and beyond budget.
    assert(pcm_scan_chunk_size(1 * MiB, 32 * MiB, PCM_SCAN_BUDGET_BYTES, PCM_SCAN_BUDGET_BYTES - 12345) == 12345);
    assert(pcm_scan_chunk_size(1 * MiB, 4096, PCM_SCAN_BUDGET_BYTES, PCM_SCAN_BUDGET_BYTES - 12345) == 4096);
    assert(pcm_scan_chunk_size(1 * MiB, 32 * MiB, PCM_SCAN_BUDGET_BYTES, PCM_SCAN_BUDGET_BYTES) == 0);
    assert(pcm_scan_chunk_size(1 * MiB, 32 * MiB, PCM_SCAN_BUDGET_BYTES, PCM_SCAN_BUDGET_BYTES + 1) == 0);

    // Audiosrv 64 MiB serviceScanBudget clamp check.
    constexpr uint64_t serviceBudget = 64ULL * MiB;
    std::vector<size_t> serviceRegions = {30 * MiB, 30 * MiB, 10 * MiB};
    assert(simulate_region_scan(serviceRegions, 1 * MiB, serviceBudget) == serviceBudget);
}

static void test_steady_state_gating_and_backoff() {
    PcmScanGate gate;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;

    // Initial scan runs immediately.
    uint64_t now = 0;
    assert(gate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 1, true);
    assert(gate.currentBackoffMs == 4000);
    assert(gate.inSteadyBackoff);

    // Between fallback intervals, lightweight 25 ms ticks skip scans completely.
    const uint64_t scansBefore = gate.scansRun;
    for (uint64_t t = 25; t < 4000; t += 25) {
        assert(!gate.should_scan(t * ms, false, 1, 0, PCM_WAKE_NONE));
        assert(gate.wait_timeout_ms(t * ms, 1) <= 25);
    }
    assert(gate.scansRun == scansBefore);
    assert(gate.scansSkipped > 100);

    // Exponential backoff progression: 4s -> 8s -> 16s -> 32s -> 60s -> 60s.
    const uint32_t expectedBackoffs[] = {8000, 16000, 32000, 60000, 60000};
    now = 4000 * ms;
    for (uint32_t expected : expectedBackoffs) {
        assert(gate.should_scan(now, false, 1, 0, PCM_WAKE_NONE));
        gate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 0, true);
        assert(gate.currentBackoffMs == expected);
        now += static_cast<uint64_t>(expected) * ms;
    }
}

static void test_retirement_and_expiry_wakeups() {
    PcmScanGate gate;
    PcmSourcePool pool;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;

    PcmSourceKey key{};
    key.base = 0x1000;
    assert(pool.bind(0, key, 1000 * ms));

    // Put gate into deep steady backoff (60s).
    uint64_t now = 1000 * ms;
    assert(gate.should_scan(now, false, 1, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 1, true);
    gate.currentBackoffMs = 60000;
    gate.nextScanDueNs = now + 60000 * ms;

    // 1. Reader-driven retirement wakes immediately (0 ms wait) and resets backoff.
    now += 100 * ms;
    assert(gate.should_scan(now, false, 0, 0, PCM_WAKE_SLOT_RETIRED));
    assert(!gate.inSteadyBackoff);
    assert(gate.currentBackoffMs == gate.config.fastIntervalMs);
    gate.on_scan_completed(now, false, 1, false, PCM_WAKE_SLOT_RETIRED, 1, true);

    // 2. Stalled source expires via 25 ms lightweight check within 50 ms of PCM_SOURCE_IDLE_NS (500 ms).
    pool.slots[0].lastProgress = now;
    gate.currentBackoffMs = 60000;
    gate.nextScanDueNs = now + 60000 * ms;
    const uint64_t stallStart = now;
    uint64_t expiredAt = 0;
    for (uint32_t step = 0; step < 40; ++step) {
        const uint32_t waitMs = gate.wait_timeout_ms(now, 1);
        assert(waitMs <= 25);
        now += static_cast<uint64_t>(waitMs) * ms;
        const uint64_t before = pool.retirements;
        pool.expire(now);
        const uint32_t expiredCount = static_cast<uint32_t>(pool.retirements - before);
        const uint32_t activeSlots = pool.slots[0].active ? 1u : 0u;
        if (gate.should_scan(now, false, activeSlots, expiredCount, PCM_WAKE_NONE)) {
            assert(expiredCount == 1);
            assert(activeSlots == 0);
            expiredAt = now;
            break;
        }
    }
    assert(expiredAt >= stallStart + PCM_SOURCE_IDLE_NS);
    assert(expiredAt - (stallStart + PCM_SOURCE_IDLE_NS) <= 50 * ms);
}

static void test_multi_source_session_wakeup() {
    PcmScanGate gate;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;

    uint64_t now = 0;
    assert(gate.should_scan(now, true, 0, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 1, true);
    gate.currentBackoffMs = 60000;
    gate.nextScanDueNs = now + 60000 * ms;

    // New app starts -> IAudioSessionNotification wakes discovery immediately.
    now = 5000 * ms;
    assert(gate.should_scan(now, true, 1, 0, PCM_WAKE_SESSION_CREATED));
    // App hasn't produced its first PCM frame yet -> fast 500 ms follow-up probe.
    gate.on_scan_completed(now, true, 1, false, PCM_WAKE_SESSION_CREATED, 0, true);
    assert(gate.currentBackoffMs == 500);
    assert(gate.nextScanDueNs == now + 500 * ms);

    // Follow-up probe binds the new slot and returns to steady backoff.
    now += 500 * ms;
    assert(gate.should_scan(now, true, 1, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, true, 2, false, PCM_WAKE_NONE, 1, true);
    assert(gate.inSteadyBackoff);
    assert(gate.currentBackoffMs == 4000);
}

static void test_no_session_hooks_fallback() {
    PcmScanGate multiGate;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;
    uint64_t now = 0;
    assert(multiGate.should_scan(now, true, 0, 0, PCM_WAKE_NONE));
    multiGate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 1, false);
    assert(multiGate.currentBackoffMs == 1000);
    now += 1000 * ms;
    assert(multiGate.should_scan(now, true, 1, 0, PCM_WAKE_NONE));
    multiGate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 0, false);
    assert(multiGate.currentBackoffMs == 2000);
    now += 2000 * ms;
    assert(multiGate.should_scan(now, true, 1, 0, PCM_WAKE_NONE));
    multiGate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 0, false);
    assert(multiGate.currentBackoffMs == 2000);

    PcmScanGate singleGate;
    now = 0;
    assert(singleGate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
    singleGate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 1, false);
    assert(singleGate.currentBackoffMs == 2000);
    now += 2000 * ms;
    assert(singleGate.should_scan(now, false, 1, 0, PCM_WAKE_NONE));
    singleGate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 0, false);
    assert(singleGate.currentBackoffMs == 4000);
    now += 4000 * ms;
    assert(singleGate.should_scan(now, false, 1, 0, PCM_WAKE_NONE));
    singleGate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 0, false);
    assert(singleGate.currentBackoffMs == 4000);
}

static void test_vacant_single_source_resets_backoff() {
    PcmScanGate gate;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;
    uint64_t now = 0;
    assert(gate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 1, true);
    gate.currentBackoffMs = 32000;
    gate.nextScanDueNs = now + 32000 * ms;

    // Vacant slot while in steady backoff triggers immediate scan and resets backoff.
    now += 100 * ms;
    assert(gate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, false, 0, true, PCM_WAKE_NONE, 0, true);
    assert(!gate.inSteadyBackoff);
    assert(gate.currentBackoffMs == 50);

    now += 50 * ms;
    assert(gate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
    gate.on_scan_completed(now, false, 0, false, PCM_WAKE_NONE, 0, true);
    assert(gate.currentBackoffMs == 500);
}

static void benchmark_steady_60s() {
    constexpr size_t MiB = 1024 * 1024;
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;
    constexpr uint64_t durationMs = 60000;
    // Representative audiodg.exe address space: 9 committed 32 MiB regions (288 MiB).
    const std::vector<size_t> regions(9, 32 * MiB);

    // Baseline: unconditional 500 ms scan with unchecked inner chunk loop (256 MiB + 32 MiB overshoot possible,
    // use conservative 256 MiB/scan floor for baseline comparison).
    const uint64_t baselineScans = durationMs / 500;
    const uint64_t baselineBytes = baselineScans * PCM_SCAN_BUDGET_BYTES;
    const double baselineMiBPerSec = static_cast<double>(baselineBytes) / static_cast<double>(MiB) / 60.0;

    // Gated steady-state over 60 seconds starting from initial bind at t=0.
    PcmScanGate gate;
    uint64_t gatedBytes = 0;
    uint64_t now = 0;
    bool bound = false;
    while (now < durationMs * ms) {
        const uint32_t activeSlots = bound ? 1u : 0u;
        if (gate.should_scan(now, false, activeSlots, 0, PCM_WAKE_NONE)) {
            const uint64_t scanned = simulate_region_scan(regions, 1 * MiB, PCM_SCAN_BUDGET_BYTES);
            assert(scanned == PCM_SCAN_BUDGET_BYTES);
            gatedBytes += scanned;
            const uint64_t newAdmissions = bound ? 0u : 1u;
            bound = true;
            gate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, newAdmissions, true);
        }
        const uint32_t waitMs = gate.wait_timeout_ms(now, bound ? 1u : 0u);
        now += static_cast<uint64_t>(waitMs > 0 ? waitMs : 1) * ms;
    }

    const double gatedMiBPerSec = static_cast<double>(gatedBytes) / static_cast<double>(MiB) / 60.0;
    const double reductionPct = (1.0 - static_cast<double>(gatedBytes) / static_cast<double>(baselineBytes)) * 100.0;

    printf("PCM scan gate 60s steady-state benchmark:\n");
    printf("  Before: %llu scans, %.2f MiB/s (%llu MiB total)\n",
           static_cast<unsigned long long>(baselineScans), baselineMiBPerSec,
           static_cast<unsigned long long>(baselineBytes / MiB));
    printf("  After:  %llu scans, %.2f MiB/s (%llu MiB total, %llu lightweight ticks skipped)\n",
           static_cast<unsigned long long>(gate.scansRun), gatedMiBPerSec,
           static_cast<unsigned long long>(gatedBytes / MiB),
           static_cast<unsigned long long>(gate.scansSkipped));
    printf("  Reduction: %.2f%%\n", reductionPct);

    assert(reductionPct >= 95.0);
}

static void test_session_notification_init_and_fallback() {
    constexpr uint64_t ms = PcmScanGate::ns_per_ms;

    struct FakeEnumerator {
        bool failGetCount = false;
        int sessionCountValue = 2;
        uint32_t getCountCalls = 0;
        uint32_t releaseCalls = 0;
    };

    struct FakeSessionManager {
        bool failRegister = false;
        bool failGetEnumerator = false;
        bool returnNullEnumerator = false;
        FakeEnumerator enumerator{};
        uint32_t registerCalls = 0;
        uint32_t getEnumeratorCalls = 0;
        uint32_t unregisterCalls = 0;
        bool registered = false;
        bool armed = false;
        uint32_t wakeFlags = PCM_WAKE_NONE;

        bool enable() {
            return pcm_enable_session_notifications<FakeEnumerator*>(
                [&] {
                    ++registerCalls;
                    if (failRegister) return false;
                    registered = true;
                    return true;
                },
                [&](FakeEnumerator** out) {
                    ++getEnumeratorCalls;
                    if (failGetEnumerator) {
                        *out = nullptr;
                        return false;
                    }
                    *out = returnNullEnumerator ? nullptr : &enumerator;
                    return true;
                },
                [&](FakeEnumerator* e, int* count) {
                    ++e->getCountCalls;
                    if (e->failGetCount) return false;
                    *count = e->sessionCountValue;
                    if (registered) armed = true;
                    return true;
                },
                [&](FakeEnumerator* e) { ++e->releaseCalls; },
                [&] {
                    ++unregisterCalls;
                    registered = false;
                    armed = false;
                });
        }

        // Mirrors Windows Core Audio: OnSessionCreated is dropped until GetCount succeeds.
        void emit_session_created() {
            if (registered && armed) wakeFlags |= PCM_WAKE_SESSION_CREATED;
        }
    };

    // 1. Success path: Register -> GetSessionEnumerator -> GetCount -> Release arms notifications
    //    and allows long steady-state backoff while still waking immediately on new sessions.
    {
        FakeSessionManager mgr;
        const bool hooksAvailable = mgr.enable();
        assert(hooksAvailable);
        assert(mgr.registerCalls == 1);
        assert(mgr.getEnumeratorCalls == 1);
        assert(mgr.enumerator.getCountCalls == 1);
        assert(mgr.enumerator.releaseCalls == 1);
        assert(mgr.unregisterCalls == 0);
        assert(mgr.registered && mgr.armed);

        PcmScanGate gate;
        uint64_t now = 0;
        assert(gate.should_scan(now, true, 0, 0, PCM_WAKE_NONE));
        gate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 1, hooksAvailable);
        assert(gate.currentBackoffMs == 4000);
        gate.currentBackoffMs = 60000;
        gate.nextScanDueNs = now + 60000 * ms;

        mgr.emit_session_created();
        assert((mgr.wakeFlags & PCM_WAKE_SESSION_CREATED) != 0);
        now = 1000 * ms;
        assert(gate.should_scan(now, true, 1, 0, mgr.wakeFlags));
    }

    // 2. RegisterSessionNotification failure: does not enumerate or unregister; gate uses short fallback.
    {
        FakeSessionManager mgr;
        mgr.failRegister = true;
        const bool hooksAvailable = mgr.enable();
        assert(!hooksAvailable);
        assert(mgr.registerCalls == 1);
        assert(mgr.getEnumeratorCalls == 0);
        assert(mgr.enumerator.getCountCalls == 0);
        assert(mgr.enumerator.releaseCalls == 0);
        assert(mgr.unregisterCalls == 0);
        assert(!mgr.registered && !mgr.armed);

        PcmScanGate multiGate;
        assert(multiGate.should_scan(0, true, 0, 0, PCM_WAKE_NONE));
        multiGate.on_scan_completed(0, true, 1, false, PCM_WAKE_NONE, 1, hooksAvailable);
        assert(multiGate.currentBackoffMs == 1000);
    }

    // 3. GetSessionEnumerator failure: rolls back registration and falls back to short interval.
    {
        FakeSessionManager mgr;
        mgr.failGetEnumerator = true;
        const bool hooksAvailable = mgr.enable();
        assert(!hooksAvailable);
        assert(mgr.registerCalls == 1);
        assert(mgr.getEnumeratorCalls == 1);
        assert(mgr.enumerator.getCountCalls == 0);
        assert(mgr.enumerator.releaseCalls == 0);
        assert(mgr.unregisterCalls == 1);
        assert(!mgr.registered && !mgr.armed);

        mgr.emit_session_created();
        assert(mgr.wakeFlags == PCM_WAKE_NONE);

        PcmScanGate multiGate;
        uint64_t now = 0;
        assert(multiGate.should_scan(now, true, 0, 0, PCM_WAKE_NONE));
        multiGate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 1, hooksAvailable);
        assert(multiGate.currentBackoffMs == 1000);
        now += 1000 * ms;
        assert(multiGate.should_scan(now, true, 1, 0, PCM_WAKE_NONE));
        multiGate.on_scan_completed(now, true, 1, false, PCM_WAKE_NONE, 0, hooksAvailable);
        assert(multiGate.currentBackoffMs == 2000);
    }

    // 4. Null enumerator returned with S_OK: rolls back registration safely without dereferencing.
    {
        FakeSessionManager mgr;
        mgr.returnNullEnumerator = true;
        const bool hooksAvailable = mgr.enable();
        assert(!hooksAvailable);
        assert(mgr.registerCalls == 1);
        assert(mgr.getEnumeratorCalls == 1);
        assert(mgr.enumerator.getCountCalls == 0);
        assert(mgr.enumerator.releaseCalls == 0);
        assert(mgr.unregisterCalls == 1);
        assert(!mgr.registered && !mgr.armed);
    }

    // 5. GetCount failure: releases enumerator, rolls back registration, and uses short fallback.
    {
        FakeSessionManager mgr;
        mgr.enumerator.failGetCount = true;
        const bool hooksAvailable = mgr.enable();
        assert(!hooksAvailable);
        assert(mgr.registerCalls == 1);
        assert(mgr.getEnumeratorCalls == 1);
        assert(mgr.enumerator.getCountCalls == 1);
        assert(mgr.enumerator.releaseCalls == 1);
        assert(mgr.unregisterCalls == 1);
        assert(!mgr.registered && !mgr.armed);

        mgr.emit_session_created();
        assert(mgr.wakeFlags == PCM_WAKE_NONE);

        PcmScanGate singleGate;
        uint64_t now = 0;
        assert(singleGate.should_scan(now, false, 0, 0, PCM_WAKE_NONE));
        singleGate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 1, hooksAvailable);
        assert(singleGate.currentBackoffMs == 2000);
        now += 2000 * ms;
        assert(singleGate.should_scan(now, false, 1, 0, PCM_WAKE_NONE));
        singleGate.on_scan_completed(now, false, 1, false, PCM_WAKE_NONE, 0, hooksAvailable);
        assert(singleGate.currentBackoffMs == 4000);
    }
}

int main() {
    test_exact_256mib_cap();
    test_steady_state_gating_and_backoff();
    test_retirement_and_expiry_wakeups();
    test_multi_source_session_wakeup();
    test_no_session_hooks_fallback();
    test_vacant_single_source_resets_backoff();
    test_session_notification_init_and_fallback();
    benchmark_steady_60s();
    puts("PCM scan gate tests and 60s benchmark passed");
    return 0;
}

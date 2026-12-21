// Steady-state scan gating, exponential backoff, and exact scan budget clamping.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

constexpr uint64_t PCM_SCAN_BUDGET_BYTES = 256ULL * 1024ULL * 1024ULL;

constexpr uint32_t PCM_WAKE_NONE = 0;
constexpr uint32_t PCM_WAKE_SLOT_RETIRED = 1u << 0;
constexpr uint32_t PCM_WAKE_SLOT_EXPIRED = 1u << 1;
constexpr uint32_t PCM_WAKE_SESSION_CREATED = 1u << 2;

inline size_t pcm_scan_chunk_size(size_t bufferBytes, size_t regionRemaining,
                                  uint64_t budgetBytes, uint64_t scannedBytes) {
    if (scannedBytes >= budgetBytes || regionRemaining == 0 || bufferBytes == 0) return 0;
    const uint64_t budgetRemaining = budgetBytes - scannedBytes;
    const uint64_t regionCap = (std::min)(static_cast<uint64_t>(bufferBytes),
                                          static_cast<uint64_t>(regionRemaining));
    return static_cast<size_t>((std::min)(regionCap, budgetRemaining));
}

// Enable Windows Core Audio session creation notifications in the required order:
// 1) RegisterSessionNotification
// 2) GetSessionEnumerator
// 3) IAudioSessionEnumerator::GetCount (required before Windows delivers OnSessionCreated)
// Always releases the enumerator. Rolls back the registration if priming fails.
template <typename EnumeratorPtr, typename RegisterFn, typename GetEnumeratorFn,
          typename GetCountFn, typename ReleaseEnumeratorFn, typename UnregisterFn>
inline bool pcm_enable_session_notifications(RegisterFn&& registerNotification,
                                             GetEnumeratorFn&& getSessionEnumerator,
                                             GetCountFn&& getSessionCount,
                                             ReleaseEnumeratorFn&& releaseEnumerator,
                                             UnregisterFn&& unregisterNotification) {
    if (!registerNotification()) return false;
    EnumeratorPtr enumerator = nullptr;
    if (!getSessionEnumerator(&enumerator) || !enumerator) {
        unregisterNotification();
        return false;
    }
    int sessionCount = 0;
    const bool primed = getSessionCount(enumerator, &sessionCount);
    releaseEnumerator(enumerator);
    if (!primed) {
        unregisterNotification();
        return false;
    }
    return true;
}

struct PcmScanGateConfig {
    uint32_t expiryCheckIntervalMs = 25;
    uint32_t emptyFastIntervalMs = 50;
    uint32_t fastIntervalMs = 500;
    uint32_t steadyInitialMs = 4000;
    uint32_t steadyMaxMs = 60000;
    uint32_t noHooksSingleInitialMs = 2000;
    uint32_t noHooksSingleMaxMs = 4000;
    uint32_t noHooksMultiInitialMs = 1000;
    uint32_t noHooksMultiMaxMs = 2000;
};

struct PcmScanGate {
    PcmScanGateConfig config{};
    bool hasScanned = false;
    bool inSteadyBackoff = false;
    uint32_t currentBackoffMs = 0;
    uint64_t nextScanDueNs = 0;
    uint64_t scansRun = 0;
    uint64_t scansSkipped = 0;
    uint64_t wakeupScans = 0;

    static constexpr uint64_t ns_per_ms = 1000000ULL;

    void reset_to_fast() {
        inSteadyBackoff = false;
        currentBackoffMs = config.fastIntervalMs;
        nextScanDueNs = 0;
    }

    bool should_scan(uint64_t nowNs, bool multi, uint32_t activeSlots,
                     uint32_t expiredCount, uint32_t wakeFlags) {
        const uint32_t effectiveWake = wakeFlags | (expiredCount ? PCM_WAKE_SLOT_EXPIRED : PCM_WAKE_NONE);
        if (!hasScanned) return true;

        if (effectiveWake != PCM_WAKE_NONE) {
            reset_to_fast();
            ++wakeupScans;
            return true;
        }

        if (activeSlots == 0) {
            if (inSteadyBackoff) {
                reset_to_fast();
                return true;
            }
            if (nowNs >= nextScanDueNs) return true;
            ++scansSkipped;
            return false;
        }

        (void)multi;
        if (nowNs >= nextScanDueNs) return true;
        ++scansSkipped;
        return false;
    }

    void on_scan_completed(uint64_t nowNs, bool multi, uint32_t activeSlots,
                           bool allowedEmpty, uint32_t wakeFlags,
                           uint64_t newAdmissions, bool sessionHooksAvailable) {
        hasScanned = true;
        ++scansRun;

        if (activeSlots == 0) {
            inSteadyBackoff = false;
            currentBackoffMs = allowedEmpty ? config.emptyFastIntervalMs : config.fastIntervalMs;
            nextScanDueNs = nowNs + static_cast<uint64_t>(currentBackoffMs) * ns_per_ms;
            return;
        }

        // If a new session notification woke discovery before the app started
        // committing PCM frames, schedule one fast follow-up probe before backing off.
        if ((wakeFlags & PCM_WAKE_SESSION_CREATED) != 0 && newAdmissions == 0) {
            inSteadyBackoff = false;
            currentBackoffMs = config.fastIntervalMs;
            nextScanDueNs = nowNs + static_cast<uint64_t>(currentBackoffMs) * ns_per_ms;
            return;
        }

        const uint32_t initialMs = sessionHooksAvailable
            ? config.steadyInitialMs
            : (multi ? config.noHooksMultiInitialMs : config.noHooksSingleInitialMs);
        const uint32_t maxMs = sessionHooksAvailable
            ? config.steadyMaxMs
            : (multi ? config.noHooksMultiMaxMs : config.noHooksSingleMaxMs);

        if (!inSteadyBackoff || newAdmissions > 0) {
            inSteadyBackoff = true;
            currentBackoffMs = initialMs;
        } else {
            const uint64_t doubled = static_cast<uint64_t>(currentBackoffMs) * 2ULL;
            currentBackoffMs = static_cast<uint32_t>((std::min)(doubled, static_cast<uint64_t>(maxMs)));
        }
        nextScanDueNs = nowNs + static_cast<uint64_t>(currentBackoffMs) * ns_per_ms;
    }

    uint32_t wait_timeout_ms(uint64_t nowNs, uint32_t activeSlots) const {
        if (!hasScanned || nowNs >= nextScanDueNs) return 0;
        const uint64_t remainingNs = nextScanDueNs - nowNs;
        const uint64_t remainingMs = (remainingNs + ns_per_ms - 1) / ns_per_ms;
        if (activeSlots > 0) {
            return static_cast<uint32_t>((std::min)(remainingMs, static_cast<uint64_t>(config.expiryCheckIntervalMs)));
        }
        return static_cast<uint32_t>((std::min)(remainingMs, static_cast<uint64_t>(config.fastIntervalMs)));
    }
};

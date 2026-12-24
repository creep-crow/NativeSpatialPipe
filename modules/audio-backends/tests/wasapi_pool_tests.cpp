// SPDX-License-Identifier: Apache-2.0
// Repeatable mock-WASAPI C++20 verification harness covering all 5 acceptance criteria.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "wasapi_mock_platform.h"

// Global operator new overrides to prove zero heap allocations during active RT render periods.
void* operator new(std::size_t size) {
  if (wasapi_mock::g_inActiveRenderPeriod) {
    wasapi_mock::g_rtAllocCount.fetch_add(1, std::memory_order_relaxed);
  }
  void* ptr = std::malloc(size == 0 ? 1 : size);
  if (!ptr) throw std::bad_alloc();
  return ptr;
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }

extern "C" {
void* nsp_wasapi_open(const wchar_t* id);
void* nsp_wasapi_open_v2(const wchar_t* id, UINT32 exclusive, UINT32 periodFrames);
int nsp_wasapi_publish(void* context, UINT64 first, const float* pcm, UINT32 frames, UINT32 channels, UINT32 flags,
                       void* token, void (*release)(void*));
int nsp_wasapi_drain(void* context, UINT32 timeout);
void nsp_wasapi_stats(void* context, char* out, UINT32 capacity);
HRESULT nsp_wasapi_error(void* context);
UINT32 nsp_wasapi_state(void* context);
void nsp_wasapi_close(void* context);
UINT32 nsp_wasapi_abi_version();
HRESULT nsp_wasapi_last_open_error();
}

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSineFreqHz = 1000.0;
constexpr double kSineAmp = 0.5;
constexpr double kSourceRate = 48000.0;

struct TokenCounter {
  std::atomic<uint64_t> releases{0};
};

void releaseCallback(void* token) {
  static_cast<TokenCounter*>(token)->releases.fetch_add(1, std::memory_order_relaxed);
}

void fillSineBlock(std::vector<float>& buf, uint64_t startFrame, uint32_t frames) {
  buf.resize(static_cast<size_t>(frames) * 2);
  for (uint32_t i = 0; i < frames; ++i) {
    const double t = static_cast<double>(startFrame + i) / kSourceRate;
    const float s = static_cast<float>(kSineAmp * std::sin(2.0 * kPi * kSineFreqHz * t));
    buf[static_cast<size_t>(i) * 2] = s;
    buf[static_cast<size_t>(i) * 2 + 1] = s;
  }
}

uint64_t parseJsonUint64(const std::string& json, const std::string& key) {
  const std::string needle = "\"" + key + "\":";
  const auto pos = json.find(needle);
  if (pos == std::string::npos) throw std::runtime_error("Missing JSON key: " + key);
  return std::stoull(json.substr(pos + needle.size()));
}

double parseJsonDouble(const std::string& json, const std::string& key) {
  const std::string needle = "\"" + key + "\":";
  const auto pos = json.find(needle);
  if (pos == std::string::npos) throw std::runtime_error("Missing JSON key: " + key);
  return std::stod(json.substr(pos + needle.size()));
}

std::string getStatsJson(void* ctx) {
  char buf[2048]{};
  nsp_wasapi_stats(ctx, buf, sizeof(buf));
  return std::string(buf);
}

void expect(bool cond, const std::string& msg) {
  if (!cond) {
    std::cerr << "FAIL: " << msg << "\n";
    std::exit(1);
  }
}

// Criterion 1: Lock-free RT render verification (0 allocations, max work < 50% period under 10s stress).
void testLockFreeRtRender(uint32_t periodFrames) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = periodFrames;
  cfg.bufferFrames = periodFrames * 2;
  cfg.fastSimMode = false;
  cfg.capturePcm = false;

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, periodFrames);
  expect(ctx != nullptr, "open_v2 failed for period=" + std::to_string(periodFrames));

  TokenCounter tokens;
  std::atomic<bool> stopPub{false};
  std::thread publisher([&] {
    std::vector<float> block;
    uint64_t frame = 0;
    const auto startTime = std::chrono::steady_clock::now();
    while (!stopPub.load(std::memory_order_acquire)) {
      fillSineBlock(block, frame, periodFrames);
      const int rc = nsp_wasapi_publish(ctx, frame, block.data(), periodFrames, 2, 0, &tokens, releaseCallback);
      expect(rc == 0, "publish failed during RT stress: rc=" + std::to_string(rc));
      frame += periodFrames;
      const auto targetUs = static_cast<int64_t>(llround(static_cast<double>(frame) * 1e6 / kSourceRate));
      const auto targetTime = startTime + std::chrono::microseconds(targetUs);
      if (std::chrono::steady_clock::now() < targetTime) {
        std::this_thread::sleep_until(targetTime);
      }
    }
  });

  // Run for 10 seconds of wall-clock time under concurrent publisher stress.
  std::this_thread::sleep_for(std::chrono::seconds(10));
  stopPub.store(true, std::memory_order_release);
  publisher.join();

  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  const double maxWorkMs = static_cast<double>(cfg.maxWorkNs.load(std::memory_order_acquire)) / 1e6;
  const double halfPeriodMs = (static_cast<double>(periodFrames) * 1000.0 / 48000.0) * 0.5;
  const std::string stats = getStatsJson(ctx);
  const uint64_t overflow = parseJsonUint64(stats, "overflow");
  const uint64_t releaseCalls = cfg.releaseBufferCalls.load(std::memory_order_acquire);

  nsp_wasapi_close(ctx);

  std::cout << "[RT Stress period=" << periodFrames << "] calls=" << releaseCalls
            << " rtAllocs=" << rtAllocs << " maxWorkMs=" << maxWorkMs
            << " limitMs=" << halfPeriodMs << " overflow=" << overflow << "\n";
  expect(releaseCalls > 100, "Too few render callbacks in RT stress");
  expect(rtAllocs == 0, "Heap allocation occurred in active RT render loop");
  expect(maxWorkMs < halfPeriodMs, "Wake-to-ReleaseBuffer work exceeded 50% of period");
  expect(overflow == 0, "Unexpected overflow during RT stress");
}

// Criterion 2: 60 simulated seconds across 44.1/48 kHz, 128/480 frames, +/-100 ppm skew.
void testSampleRateAndClockSkew(uint32_t endpointRate, uint32_t periodFrames, double skewPpm) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = endpointRate;
  cfg.periodFrames = periodFrames;
  cfg.bufferFrames = periodFrames * 2;
  cfg.skewPpm = skewPpm;
  cfg.fastSimMode = true;
  cfg.capturePcm = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, periodFrames);
  expect(ctx != nullptr, "open_v2 failed for rate=" + std::to_string(endpointRate));

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;

  // Preroll 16 blocks (48 kHz) before starting simulated device periods.
  const uint32_t pubBlockFrames = periodFrames;
  for (int i = 0; i < 16; ++i) {
    fillSineBlock(block, srcFrame, pubBlockFrames);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), pubBlockFrames, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed");
    srcFrame += pubBlockFrames;
  }

  // Wait for initial render start (preroll write).
  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cfg.deviceStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire), "Device did not start after preroll");
  const uint64_t idleAtStart = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
  const auto prerollIdleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) == idleAtStart &&
         std::chrono::steady_clock::now() < prerollIdleDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const uint64_t simStartNs = cfg.simQpcNs.load(std::memory_order_acquire);
  const uint64_t totalPeriods = static_cast<uint64_t>(std::ceil(60.0 * endpointRate / periodFrames));
  double maxSteadyStatePhaseMs = 0.0;

  for (uint64_t p = 0; p < totalPeriods; ++p) {
    // Advance simulated device by 1 period.
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    cfg.grantSimPeriods(1);
    while (cfg.simPeriodsCompleted.load(std::memory_order_acquire) < p + 1) {
      std::this_thread::yield();
    }
    // Publish 48 kHz blocks paced to simulated QPC time (48000 frames / sim-sec) + preroll cushion.
    const uint64_t elapsedSimNs = cfg.simQpcNs.load(std::memory_order_acquire) - simStartNs;
    const uint64_t targetSrcFrames =
        static_cast<uint64_t>(static_cast<double>(elapsedSimNs) * kSourceRate / 1e9) + pubBlockFrames * 16ULL;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, pubBlockFrames);
      const int rc = nsp_wasapi_publish(ctx, srcFrame, block.data(), pubBlockFrames, 2, 0, &tokens, releaseCallback);
      expect(rc == 0, "publish failed during 60s clock skew sim: rc=" + std::to_string(rc));
      srcFrame += pubBlockFrames;
      published = true;
    }
    if (published) {
      const uint64_t idleAfterPub = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
      const uint64_t waitTarget = (std::max)(prevIdle + 1, idleAfterPub + 1);
      while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < waitTarget) {
        std::this_thread::yield();
      }
    }

    // Check steady-state phase error after 10 simulated seconds.
    if (elapsedSimNs > 10000000000ULL && (p % 50 == 0)) {
      const std::string stats = getStatsJson(ctx);
      const double phaseMs = std::fabs(parseJsonDouble(stats, "clockPhaseMs"));
      maxSteadyStatePhaseMs = (std::max)(maxSteadyStatePhaseMs, phaseMs);
    }
  }

  const std::string stats = getStatsJson(ctx);
  const uint64_t silenceFrames = parseJsonUint64(stats, "silenceFrames");
  const uint64_t overflow = parseJsonUint64(stats, "overflow");
  const double finalPpm = parseJsonDouble(stats, "clockPpm");
  const double finalPhaseMs = parseJsonDouble(stats, "clockPhaseMs");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);

  std::vector<float> captured;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured = cfg.capturedPcm;
  }

  nsp_wasapi_close(ctx);

  // Verify inter-sample step error stays within ideal 1 kHz sine derivative + 0.05.
  const double idealMaxDelta = kSineAmp * 2.0 * kPi * kSineFreqHz / static_cast<double>(endpointRate);
  double maxObservedStep = 0.0;
  const size_t totalFrames = captured.size() / 2;
  for (size_t i = 1; i < totalFrames; ++i) {
    const double dL = std::fabs(static_cast<double>(captured[i * 2]) - static_cast<double>(captured[(i - 1) * 2]));
    const double dR = std::fabs(static_cast<double>(captured[i * 2 + 1]) - static_cast<double>(captured[(i - 1) * 2 + 1]));
    maxObservedStep = (std::max)(maxObservedStep, (std::max)(dL, dR));
  }
  const double excessStep = maxObservedStep - idealMaxDelta;

  std::cout << "[60s Skew rate=" << endpointRate << " period=" << periodFrames << " skew=" << skewPpm
            << "ppm] frames=" << totalFrames << " silence=" << silenceFrames << " overflow=" << overflow
            << " finalPpm=" << finalPpm << " maxSteadyPhaseMs=" << maxSteadyStatePhaseMs
            << " finalPhaseMs=" << finalPhaseMs << " excessStep=" << excessStep
            << " rtAllocs=" << rtAllocs << "\n";

  expect(silenceFrames == 0, "Expected silenceFrames == 0 during 60s clock skew test");
  expect(overflow == 0, "Expected overflow == 0 during 60s clock skew test");
  expect(maxSteadyStatePhaseMs <= 2.0, "Steady-state ClockRateServo phase error exceeded +/-2.0 ms");
  expect(excessStep <= 0.05, "Inter-sample step exceeded ideal 1 kHz sine delta + 0.05");
  expect(rtAllocs == 0, "Expected zero RT allocations during 60s skew test");
}

// Criterion 3: Underrun smoothing test (10 ms pause triggers AudioGapRamp over 2 ms).
void testUnderrunSmoothing(uint32_t endpointRate) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = endpointRate;
  cfg.periodFrames = 128;
  cfg.bufferFrames = 256;
  cfg.fastSimMode = true;
  cfg.capturePcm = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 128);
  expect(ctx != nullptr, "open_v2 failed for underrun test");

  auto formatProgressStats = [&](const std::string& s) {
    return "receivedFrames=" + std::to_string(parseJsonUint64(s, "receivedFrames")) +
           " writtenFrames=" + std::to_string(parseJsonUint64(s, "writtenFrames")) +
           " silenceFrames=" + std::to_string(parseJsonUint64(s, "silenceFrames"));
  };

  auto stepOnePeriod = [&](std::chrono::steady_clock::time_point deadline) -> bool {
    const uint64_t prevRelease = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    cfg.grantSimPeriods(1);
    while (cfg.releaseBufferCalls.load(std::memory_order_acquire) <= prevRelease &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    return cfg.releaseBufferCalls.load(std::memory_order_acquire) > prevRelease;
  };

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t frame = 0;

  // Publish ~40 ms of continuous sine wave (15 * 128 = 1920 frames).
  for (int i = 0; i < 15; ++i) {
    fillSineBlock(block, frame, 128);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 128, 2, 0, &tokens, releaseCallback) == 0, "publish failed");
    frame += 128;
  }

  // Wait with a bounded deadline for preroll to start the device.
  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (!cfg.deviceStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire),
         "Timed out waiting for device start (rate=" + std::to_string(endpointRate) + "): " +
             formatProgressStats(getStatsJson(ctx)));

  // Advance simulated render periods until the initial buffer drains and at least 10 ms (>= 480 frames)
  // of real underrun silence has been rendered.
  constexpr uint64_t kMinUnderrunSilenceFrames = 480;
  const auto underrunDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  std::string stats = getStatsJson(ctx);
  while (parseJsonUint64(stats, "silenceFrames") < kMinUnderrunSilenceFrames &&
         std::chrono::steady_clock::now() < underrunDeadline) {
    if (!stepOnePeriod(underrunDeadline)) break;
    stats = getStatsJson(ctx);
  }
  const uint64_t underrunSilence = parseJsonUint64(stats, "silenceFrames");
  expect(underrunSilence >= kMinUnderrunSilenceFrames,
         "Timed out waiting for real underrun silenceFrames >= " + std::to_string(kMinUnderrunSilenceFrames) +
             " (rate=" + std::to_string(endpointRate) + "): " + formatProgressStats(stats));

  const uint64_t writtenBeforeResume = parseJsonUint64(stats, "writtenFrames");
  const uint64_t idleBeforeResume = cfg.resamplerIdleSeq.load(std::memory_order_acquire);

  // Resume publishing for another ~40 ms (15 * 128 = 1920 frames) so AudioGapRamp fades back in cleanly.
  for (int i = 0; i < 15; ++i) {
    fillSineBlock(block, frame, 128);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 128, 2, 0, &tokens, releaseCallback) == 0, "resume publish failed");
    frame += 128;
  }

  // Wait for the resampler worker to ingest the resumed blocks, then advance simulated render periods
  // until resumed frames have faded in and been rendered.
  const auto resumeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) == idleBeforeResume &&
         std::chrono::steady_clock::now() < resumeDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  constexpr uint64_t kMinResumedWrittenFrames = 1024;
  stats = getStatsJson(ctx);
  while (parseJsonUint64(stats, "writtenFrames") < writtenBeforeResume + kMinResumedWrittenFrames &&
         std::chrono::steady_clock::now() < resumeDeadline) {
    if (!stepOnePeriod(resumeDeadline)) break;
    stats = getStatsJson(ctx);
  }
  expect(parseJsonUint64(stats, "writtenFrames") >= writtenBeforeResume + kMinResumedWrittenFrames,
         "Timed out waiting for resumed playback after underrun (rate=" + std::to_string(endpointRate) + "): " +
             formatProgressStats(stats));

  const uint64_t silenceFrames = parseJsonUint64(stats, "silenceFrames");

  std::vector<float> captured;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured = cfg.capturedPcm;
  }
  nsp_wasapi_close(ctx);

  expect(silenceFrames > 0, "Expected real underrun silenceFrames > 0");

  // Check that there is no hard-zero 0.5 click anywhere in the captured PCM.
  const double idealMaxDelta = kSineAmp * 2.0 * kPi * kSineFreqHz / static_cast<double>(endpointRate);
  double maxFadeStep = 0.0;
  double maxExcessStep = 0.0;
  const size_t nFrames = captured.size() / 2;
  for (size_t i = 1; i < nFrames; ++i) {
    const double cur = captured[i * 2];
    const double prev = captured[(i - 1) * 2];
    const double step = std::fabs(cur - prev);
    // Skip i == 1 where the initial 1 kHz sine sample sin(0) == 0.0f transitions
    // directly to sin(2*pi*1000/48000) == 0.06526f under 48 kHz unity bypass.
    if (i > 1 && (cur == 0.0 || prev == 0.0)) {
      maxFadeStep = (std::max)(maxFadeStep, step);
    }
    maxExcessStep = (std::max)(maxExcessStep, step - idealMaxDelta);
  }

  std::cout << "[Underrun Smoothing rate=" << endpointRate << "] silenceFrames=" << silenceFrames
            << " maxFadeZeroStep=" << maxFadeStep << " maxExcessStep=" << maxExcessStep << "\n";
  expect(maxFadeStep < 0.05, "Hard-zero click detected at silence boundary");
  expect(maxExcessStep < 0.05, "Unsmoothed step jump detected during underrun fade");
}

// Criterion 4: Single-block drain test (128-frame and 480-frame).
void testSingleBlockDrain(uint32_t blockFrames) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = blockFrames;
  cfg.bufferFrames = blockFrames * 2;
  cfg.fastSimMode = false;
  cfg.capturePcm = true;

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, blockFrames);
  expect(ctx != nullptr, "open_v2 failed for single-block drain");

  TokenCounter tokens;
  std::vector<float> block;
  fillSineBlock(block, 0, blockFrames);
  expect(nsp_wasapi_publish(ctx, 0, block.data(), blockFrames, 2, 0, &tokens, releaseCallback) == 0,
         "single-block publish failed");

  const auto t0 = std::chrono::steady_clock::now();
  const int drainRc = nsp_wasapi_drain(ctx, 1000);
  const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();

  const std::string stats = getStatsJson(ctx);
  const uint64_t received = parseJsonUint64(stats, "receivedFrames");
  const uint64_t written = parseJsonUint64(stats, "writtenFrames");
  nsp_wasapi_close(ctx);

  std::cout << "[Single-Block Drain frames=" << blockFrames << "] rc=" << drainRc
            << " elapsedMs=" << elapsedMs << " received=" << received << " written=" << written << "\n";
  expect(drainRc == 0, "nsp_wasapi_drain failed on single-block stream");
  expect(elapsedMs < 250, "nsp_wasapi_drain took >= 250 ms");
  expect(received == blockFrames, "receivedFrames mismatch");
  expect(written == received, "writtenFrames != receivedFrames after single-block drain");
}

// Criterion 5: Device invalidation recovery test from GetCurrentPadding, GetBuffer, and ReleaseBuffer.
enum class FaultPoint { Padding, GetBuffer, ReleaseBuffer };

void testDeviceInvalidationRecovery(FaultPoint point, const char* label) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 128;
  cfg.bufferFrames = 256;
  cfg.fastSimMode = false;
  cfg.capturePcm = true;

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 128);
  expect(ctx != nullptr, "open_v2 failed for recovery test");

  TokenCounter tokens;
  std::atomic<bool> stopPub{false};
  std::thread publisher([&] {
    std::vector<float> block;
    uint64_t frame = 0;
    while (!stopPub.load(std::memory_order_acquire)) {
      fillSineBlock(block, frame, 128);
      const int rc = nsp_wasapi_publish(ctx, frame, block.data(), 128, 2, 0, &tokens, releaseCallback);
      if (rc != 0) break;
      frame += 128;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  });

  // Wait with a bounded deadline for steady playback to start before fault injection.
  const auto steadyDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
  while ((nsp_wasapi_state(ctx) != 1 || !cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 3) &&
         std::chrono::steady_clock::now() < steadyDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(nsp_wasapi_state(ctx) == 1 && cfg.deviceStarted.load(std::memory_order_acquire),
         "Expected running state before fault injection");

  const uint64_t opensBefore = cfg.openCount.load(std::memory_order_acquire);
  const auto injectTime = std::chrono::steady_clock::now();

  // Inject AUDCLNT_E_DEVICE_INVALIDATED at the requested COM call site.
  if (point == FaultPoint::Padding) {
    cfg.injectPaddingError.store(AUDCLNT_E_DEVICE_INVALIDATED, std::memory_order_release);
  } else if (point == FaultPoint::GetBuffer) {
    cfg.injectGetBufferError.store(AUDCLNT_E_DEVICE_INVALIDATED, std::memory_order_release);
  } else {
    cfg.injectReleaseBufferError.store(AUDCLNT_E_DEVICE_INVALIDATED, std::memory_order_release);
  }

  bool sawRecovering = false;
  bool recovered = false;
  int64_t recoveryMs = -1;
  const auto deadline = injectTime + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < deadline) {
    const UINT32 st = nsp_wasapi_state(ctx);
    expect(nsp_wasapi_error(ctx) >= 0, "nsp_wasapi_error reported fatal error during recoverable invalidation");
    if (st == 2) sawRecovering = true;
    if (st == 1 && cfg.openCount.load(std::memory_order_acquire) > opensBefore) {
      recovered = true;
      recoveryMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - injectTime)
                       .count();
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // Wait with a bounded deadline for resumed playback to render fade-in periods.
  const uint64_t releaseCallsAfterRecovery = cfg.releaseBufferCalls.load(std::memory_order_acquire);
  const auto fadeInDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < releaseCallsAfterRecovery + 3) &&
         std::chrono::steady_clock::now() < fadeInDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  stopPub.store(true, std::memory_order_release);
  publisher.join();

  const std::string stats = getStatsJson(ctx);
  const uint64_t recoveries = parseJsonUint64(stats, "recoveries");
  const HRESULT finalErr = nsp_wasapi_error(ctx);
  const UINT32 finalState = nsp_wasapi_state(ctx);

  std::vector<float> captured;
  std::vector<size_t> segStarts;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured = cfg.capturedPcm;
    segStarts = cfg.captureSegmentStarts;
  }
  nsp_wasapi_close(ctx);

  // Verify each endpoint segment has no unsmoothed step > 0.05 above ideal sine delta,
  // and that the recovered segment starts smoothly from zero (fade-in via reset AudioGapRamp).
  const double idealMaxDelta = kSineAmp * 2.0 * kPi * kSineFreqHz / 48000.0;
  double maxExcessStep = 0.0;
  double resumedInitialMag = 0.0;
  const size_t nFrames = captured.size() / 2;
  expect(segStarts.size() >= 2, "Expected at least 2 endpoint segments across recovery");
  for (size_t s = 0; s < segStarts.size(); ++s) {
    const size_t begin = segStarts[s];
    const size_t end = (s + 1 < segStarts.size()) ? segStarts[s + 1] : nFrames;
    if (begin >= end) continue;
    if (s >= 1) {
      resumedInitialMag = (std::max)(resumedInitialMag, std::fabs(static_cast<double>(captured[begin * 2])));
    }
    for (size_t i = begin + 1; i < end; ++i) {
      const double step = std::fabs(static_cast<double>(captured[i * 2]) - static_cast<double>(captured[(i - 1) * 2]));
      maxExcessStep = (std::max)(maxExcessStep, step - idealMaxDelta);
    }
  }

  std::cout << "[Recovery " << label << "] sawRecovering=" << sawRecovering << " recovered=" << recovered
            << " recoveryMs=" << recoveryMs << " recoveries=" << recoveries
            << " finalState=" << finalState << " resumedInitialMag=" << resumedInitialMag
            << " maxExcessStep=" << maxExcessStep << "\n";

  expect(sawRecovering, std::string("Did not observe recovering state for ") + label);
  expect(recovered, std::string("Did not recover within 500 ms for ") + label);
  expect(recoveryMs <= 500, "Recovery exceeded 500 ms");
  expect(recoveries >= 1, "recoveries counter did not increment");
  expect(finalErr == S_OK && finalState == 1, "Expected healthy running state after recovery");
  expect(resumedInitialMag <= 0.05, "Recovered segment did not start smoothly from zero via AudioGapRamp");
  expect(maxExcessStep <= 0.05, "Unsmoothed step > 0.05 detected across device recovery");
}

void testPeriodBoundsAndUnsupportedFormat() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();

  // Period < 128 rejected, 128 accepted.
  expect(nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 127) == nullptr, "periodFrames=127 should be rejected");
  expect(nsp_wasapi_last_open_error() == E_INVALIDARG, "Expected E_INVALIDARG for periodFrames=127");
  void* ok128 = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 128);
  expect(ok128 != nullptr, "periodFrames=128 should be accepted");
  nsp_wasapi_close(ok128);

  // 44.1 kHz accepted, 96 kHz rejected in shared mode.
  cfg.reset();
  cfg.sampleRate = 44100;
  void* ok441 = nsp_wasapi_open(L"{mock-endpoint}");
  expect(ok441 != nullptr, "44.1 kHz shared endpoint should be accepted");
  nsp_wasapi_close(ok441);

  cfg.reset();
  cfg.sampleRate = 96000;
  expect(nsp_wasapi_open(L"{mock-endpoint}") == nullptr, "96 kHz shared endpoint should be rejected");
  expect(nsp_wasapi_last_open_error() == AUDCLNT_E_UNSUPPORTED_FORMAT, "Expected AUDCLNT_E_UNSUPPORTED_FORMAT");
  std::cout << "[Bounds & Formats] PASS\n";
}

double measureDftBinDbfs(const std::vector<double>& signal, double freqHz, double sampleRate) {
  double re = 0.0;
  double im = 0.0;
  const double w = 2.0 * kPi * freqHz / sampleRate;
  for (size_t n = 0; n < signal.size(); ++n) {
    re += signal[n] * std::cos(w * static_cast<double>(n));
    im += signal[n] * std::sin(w * static_cast<double>(n));
  }
  const double mag = 2.0 * std::hypot(re, im) / static_cast<double>(signal.size());
  return 20.0 * std::log10((std::max)(mag, 1e-15));
}

std::string formatExclusiveStats(void* ctx, const wasapi_mock::MockConfig& cfg) {
  const std::string stats = getStatsJson(ctx);
  return "simPeriodsCompleted=" + std::to_string(cfg.simPeriodsCompleted.load(std::memory_order_acquire)) +
         " simPeriodBudget=" + std::to_string(cfg.simPeriodBudget.load(std::memory_order_acquire)) +
         " resamplerIdleSeq=" + std::to_string(cfg.resamplerIdleSeq.load(std::memory_order_acquire)) +
         " releaseBufferCalls=" + std::to_string(cfg.releaseBufferCalls.load(std::memory_order_acquire)) +
         " deviceStarted=" + std::to_string(cfg.deviceStarted.load(std::memory_order_acquire) ? 1 : 0) +
         " openCount=" + std::to_string(cfg.openCount.load(std::memory_order_acquire)) +
         " state=" + std::to_string(nsp_wasapi_state(ctx)) +
         " error=" + std::to_string(nsp_wasapi_error(ctx)) +
         " recoveries=" + std::to_string(parseJsonUint64(stats, "recoveries")) +
         " receivedFrames=" + std::to_string(parseJsonUint64(stats, "receivedFrames")) +
         " writtenFrames=" + std::to_string(parseJsonUint64(stats, "writtenFrames")) +
         " silenceFrames=" + std::to_string(parseJsonUint64(stats, "silenceFrames"));
}

// Exclusive 16-bit PCM: verify per-channel TPDF quantization on valid samples and exact-zero silence frames.
void testInt16TpdfAndSilence() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 480;
  cfg.exclusiveBits = 16;
  cfg.exclusiveFloat = false;
  cfg.fastSimMode = true;
  cfg.captureInt16 = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 1, 480);
  expect(ctx != nullptr, "open_v2 failed for 16-bit exclusive TPDF test");

  const std::string openStats = getStatsJson(ctx);
  expect(parseJsonUint64(openStats, "deviceBits") == 16, "Expected deviceBits == 16");
  expect(openStats.find("\"deviceFloat\":false") != std::string::npos, "Expected deviceFloat == false");

  TokenCounter tokens;
  const double amp80 = std::pow(10.0, -80.0 / 20.0);
  const double toneHz = 997.0;
  auto fillQuietTone = [&](std::vector<float>& buf, uint64_t startFrame, uint32_t frames) {
    buf.resize(static_cast<size_t>(frames) * 2);
    for (uint32_t i = 0; i < frames; ++i) {
      const double t = static_cast<double>(startFrame + i) / kSourceRate;
      const float s = static_cast<float>(amp80 * std::sin(2.0 * kPi * toneHz * t));
      buf[static_cast<size_t>(i) * 2] = s;
      buf[static_cast<size_t>(i) * 2 + 1] = s;
    }
  };

  std::vector<float> block;
  uint64_t srcFrame = 0;
  for (int i = 0; i < 8; ++i) {
    fillQuietTone(block, srcFrame, 480);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "16-bit preroll publish failed");
    srcFrame += 480;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cfg.deviceStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire),
         "16-bit exclusive device did not start: " + formatExclusiveStats(ctx, cfg));
  const uint64_t idleAtStart = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
  const auto prerollIdleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) == idleAtStart &&
         std::chrono::steady_clock::now() < prerollIdleDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) != idleAtStart,
         "Timed out waiting for exclusive preroll resampler idle: " + formatExclusiveStats(ctx, cfg));

  // Render 100 periods (48000 frames = 1.0 s) of continuous -80 dBFS 997 Hz stereo tone.
  for (uint64_t p = 0; p < 100; ++p) {
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    cfg.grantSimPeriods(1);
    const auto periodDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.simPeriodsCompleted.load(std::memory_order_acquire) < p + 1 &&
           std::chrono::steady_clock::now() < periodDeadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= p + 1,
           "Timed out waiting for exclusive steady sim period " + std::to_string(p + 1) + ": " +
               formatExclusiveStats(ctx, cfg));
    fillQuietTone(block, srcFrame, 480);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "16-bit tone publish failed");
    srcFrame += 480;
    const uint64_t idleAfterPub = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    const uint64_t waitTarget = (std::max)(prevIdle + 1, idleAfterPub + 1);
    const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < waitTarget &&
           std::chrono::steady_clock::now() < idleDeadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= waitTarget,
           "Timed out waiting for exclusive resampler idle >= " + std::to_string(waitTarget) +
               " at period " + std::to_string(p + 1) + ": " + formatExclusiveStats(ctx, cfg));
  }

  const uint64_t silenceBeforeUnderrun = parseJsonUint64(getStatsJson(ctx), "silenceFrames");

  // Stop publishing and advance 12 periods (waiting for resampler idle each period) so
  // renderRing empties, AudioGapRamp fades out, and subsequent periods render pure silence frames (at == 0).
  for (uint64_t p = 0; p < 12; ++p) {
    const uint64_t target = 100 + p + 1;
    const uint64_t idleBefore = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    cfg.grantSimPeriods(1);
    const auto periodDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.simPeriodsCompleted.load(std::memory_order_acquire) < target &&
           std::chrono::steady_clock::now() < periodDeadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= target,
           "Timed out waiting for exclusive underrun sim period " + std::to_string(target) + ": " +
               formatExclusiveStats(ctx, cfg));
    const auto idleDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) == idleBefore &&
           std::chrono::steady_clock::now() < idleDeadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) != idleBefore,
           "Timed out waiting for exclusive underrun resampler idle > " + std::to_string(idleBefore) +
               " at period " + std::to_string(target) + ": " + formatExclusiveStats(ctx, cfg));
  }
  // Ensure the final ReleaseBuffer has completed before reading capture state.
  const auto releaseDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (cfg.releaseBufferCalls.load(std::memory_order_acquire) < 113 &&
         std::chrono::steady_clock::now() < releaseDeadline) {
    std::this_thread::yield();
  }
  expect(cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 113,
         "Timed out waiting for exclusive ReleaseBuffer >= 113: " + formatExclusiveStats(ctx, cfg));

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t silenceAfterUnderrun = parseJsonUint64(finalStats, "silenceFrames");
  const uint64_t recoveries = parseJsonUint64(finalStats, "recoveries");
  std::vector<int16_t> captured16;
  std::vector<std::pair<size_t, size_t>> blocks16;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured16 = cfg.capturedInt16;
    blocks16 = cfg.captureInt16Blocks;
  }
  nsp_wasapi_close(ctx);

  expect(recoveries == 0, "Unexpected recovery during steady 16-bit exclusive playback");
  expect(silenceBeforeUnderrun == 0, "Expected 0 silence frames during steady 16-bit playback");
  expect(silenceAfterUnderrun > 480, "Expected silence frames after stopping 16-bit publisher");
  expect(captured16.size() / 2 >= 48000 + 480, "Insufficient captured 16-bit frames");

  // Skip the first 480 frames (preroll startup) and analyze 48000 steady-state frames.
  const size_t analysisStart = 480;
  const size_t analysisFrames = 48000;
  std::vector<double> chL(analysisFrames), chR(analysisFrames);
  size_t diffLR = 0;
  for (size_t i = 0; i < analysisFrames; ++i) {
    const int16_t l = captured16[(analysisStart + i) * 2];
    const int16_t r = captured16[(analysisStart + i) * 2 + 1];
    if (l != r) ++diffLR;
    chL[i] = static_cast<double>(l) / 32768.0;
    chR[i] = static_cast<double>(r) / 32768.0;
  }

  const double f1L = measureDftBinDbfs(chL, toneHz, kSourceRate);
  const double h3L = measureDftBinDbfs(chL, toneHz * 3.0, kSourceRate) - f1L;
  const double h5L = measureDftBinDbfs(chL, toneHz * 5.0, kSourceRate) - f1L;
  const double f1R = measureDftBinDbfs(chR, toneHz, kSourceRate);
  const double h3R = measureDftBinDbfs(chR, toneHz * 3.0, kSourceRate) - f1R;
  const double h5R = measureDftBinDbfs(chR, toneHz * 5.0, kSourceRate) - f1R;

  // Verify the final pure-silence block is strictly exact zero on every sample.
  expect(!blocks16.empty(), "Expected captured 16-bit blocks");
  const auto [lastStart, lastLen] = blocks16.back();
  expect(lastLen == 480, "Expected 480-frame silence block");
  size_t nonZeroInSilenceBlock = 0;
  for (size_t i = 0; i < lastLen * 2; ++i) {
    if (captured16[lastStart * 2 + i] != 0) ++nonZeroInSilenceBlock;
  }

  std::cout << "[Int16 TPDF & Silence] diffLR=" << diffLR << "/" << analysisFrames
            << " F1=(" << f1L << "," << f1R << ") H3=(" << h3L << "," << h3R
            << ") H5=(" << h5L << "," << h5R << ") nonZeroInSilence=" << nonZeroInSilenceBlock << "\n";

  expect(diffLR > analysisFrames / 10, "Expected decorrelated per-channel L/R TPDF dither");
  expect(std::fabs(f1L - (-80.0)) < 1.0 && std::fabs(f1R - (-80.0)) < 1.0,
         "16-bit TPDF -80 dBFS fundamental level mismatch");
  expect(h3L < -45.0 && h3R < -45.0, "16-bit TPDF H3 harmonic spur not suppressed");
  expect(h5L < -45.0 && h5R < -45.0, "16-bit TPDF H5 harmonic spur not suppressed");
  expect(nonZeroInSilenceBlock == 0, "Expected pure silence block to be strictly exact zero");
}

// Exclusive 16-bit PCM: verify quantization and silence boundary on the first partially-valid block after recovery.
void testInt16PostRecoveryPartialBlockBoundary(bool validZeroSignal) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 480;
  cfg.exclusiveBits = 16;
  cfg.exclusiveFloat = false;
  cfg.fastSimMode = false;
  cfg.captureInt16 = true;

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 1, 480);
  expect(ctx != nullptr, "open_v2 failed for 16-bit post-recovery boundary test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t frame = 0;
  for (int i = 0; i < 4; ++i) {
    fillSineBlock(block, frame, 480);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "pre-recovery publish failed");
    frame += 480;
  }

  // Wait for initial segment to start rendering.
  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cfg.deviceStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire),
         "16-bit device did not start before recovery: " + formatExclusiveStats(ctx, cfg));

  const uint64_t opensBefore = cfg.openCount.load(std::memory_order_acquire);
  cfg.injectGetBufferError.store(AUDCLNT_E_DEVICE_INVALIDATED, std::memory_order_release);

  // Wait for recovery to complete (reopened, state == running, waiting in preroll before Start()).
  const auto recDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  bool recovered = false;
  while (std::chrono::steady_clock::now() < recDeadline) {
    if (cfg.openCount.load(std::memory_order_acquire) > opensBefore &&
        nsp_wasapi_state(ctx) == 1 &&
        !cfg.deviceStarted.load(std::memory_order_acquire)) {
      recovered = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(recovered,
         "16-bit exclusive endpoint did not recover into preroll wait: " + formatExclusiveStats(ctx, cfg));

  // Publish a single partially-valid block (128 frames < 480-frame device period) and drain immediately.
  const uint32_t partialFrames = 128;
  if (validZeroSignal) {
    block.assign(static_cast<size_t>(partialFrames) * 2, 0.0f);
  } else {
    fillSineBlock(block, frame, partialFrames);
  }
  expect(nsp_wasapi_publish(ctx, frame, block.data(), partialFrames, 2, 0, &tokens, releaseCallback) == 0,
         "post-recovery partial publish failed");

  const int drainRc = nsp_wasapi_drain(ctx, 1000);
  const std::string stats = getStatsJson(ctx);
  const uint64_t recoveries = parseJsonUint64(stats, "recoveries");
  const HRESULT finalErr = nsp_wasapi_error(ctx);
  const UINT32 finalState = nsp_wasapi_state(ctx);

  std::vector<int16_t> captured16;
  std::vector<size_t> segStarts;
  std::vector<std::pair<size_t, size_t>> blocks16;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured16 = cfg.capturedInt16;
    segStarts = cfg.captureInt16SegmentStarts;
    blocks16 = cfg.captureInt16Blocks;
  }
  nsp_wasapi_close(ctx);

  expect(drainRc == 0, "post-recovery partial-block drain failed");
  expect(recoveries >= 1, "expected recoveries >= 1");
  expect(finalErr == S_OK && finalState == 1, "expected healthy running state after partial-block drain");
  expect(segStarts.size() >= 2, "expected at least 2 int16 segments across recovery");

  const size_t seg1Start = segStarts[1];
  // Find the first rendered 480-frame block of the recovered segment.
  size_t firstBlockStart = 0;
  size_t firstBlockLen = 0;
  for (const auto& [bStart, bLen] : blocks16) {
    if (bStart >= seg1Start) {
      firstBlockStart = bStart;
      firstBlockLen = bLen;
      break;
    }
  }
  expect(firstBlockLen == 480, "Expected 480-frame first block after recovery");

  if (validZeroSignal) {
    // Valid 0.0f frames [0, partialFrames) receive per-channel TPDF dither in {-1, 0, +1};
    // missing-frame zero-padding [partialFrames, 480) must be strictly exact zero.
    size_t nonZeroL = 0, nonZeroR = 0, diffLR = 0;
    for (size_t i = 0; i < partialFrames; ++i) {
      const int16_t l = captured16[(firstBlockStart + i) * 2];
      const int16_t r = captured16[(firstBlockStart + i) * 2 + 1];
      expect(l >= -1 && l <= 1 && r >= -1 && r <= 1, "Valid-zero TPDF sample exceeded +/-1 LSB");
      if (l != 0) ++nonZeroL;
      if (r != 0) ++nonZeroR;
      if (l != r) ++diffLR;
    }
    size_t nonZeroPadding = 0;
    for (size_t i = partialFrames; i < firstBlockLen; ++i) {
      const int16_t l = captured16[(firstBlockStart + i) * 2];
      const int16_t r = captured16[(firstBlockStart + i) * 2 + 1];
      if (l != 0 || r != 0) ++nonZeroPadding;
    }
    std::cout << "[Int16 Post-Recovery Partial Zero] nonZeroL=" << nonZeroL << " nonZeroR=" << nonZeroR
              << " diffLR=" << diffLR << " nonZeroPadding=" << nonZeroPadding << "\n";
    expect(nonZeroL > 0 && nonZeroR > 0, "Expected TPDF dither on valid post-recovery samples");
    expect(diffLR > 0, "Expected decorrelated per-channel L/R TPDF on valid post-recovery samples");
    expect(nonZeroPadding == 0, "Expected missing-frame padding after valid samples to be strictly exact zero");
  } else {
    // Valid tone frames [0, partialFrames) fade in smoothly from 0 via primed AudioGapRamp with per-channel TPDF;
    // missing frames [partialFrames, partialFrames + 96) fade out smoothly over 2 ms;
    // trailing silence [partialFrames + 96, 480) must be strictly exact zero.
    const double idealMaxDelta = kSineAmp * 2.0 * kPi * kSineFreqHz / kSourceRate;
    const double initialMag = std::fabs(static_cast<double>(captured16[firstBlockStart * 2])) / 32768.0;
    double maxExcessStep = 0.0;
    size_t diffLR = 0;
    for (size_t i = 0; i < partialFrames; ++i) {
      const int16_t l = captured16[(firstBlockStart + i) * 2];
      const int16_t r = captured16[(firstBlockStart + i) * 2 + 1];
      if (l != r) ++diffLR;
    }
    for (size_t i = 1; i < firstBlockLen; ++i) {
      const double curL = static_cast<double>(captured16[(firstBlockStart + i) * 2]) / 32768.0;
      const double prevL = static_cast<double>(captured16[(firstBlockStart + i - 1) * 2]) / 32768.0;
      const double step = std::fabs(curL - prevL);
      maxExcessStep = (std::max)(maxExcessStep, step - idealMaxDelta);
    }
    const size_t silenceStart = partialFrames + 96;  // 2 ms AudioGapRamp fade-out at 48 kHz = 96 frames.
    size_t nonZeroTrailingSilence = 0;
    for (size_t i = silenceStart; i < firstBlockLen; ++i) {
      const int16_t l = captured16[(firstBlockStart + i) * 2];
      const int16_t r = captured16[(firstBlockStart + i) * 2 + 1];
      if (l != 0 || r != 0) ++nonZeroTrailingSilence;
    }
    std::cout << "[Int16 Post-Recovery Partial Tone] initialMag=" << initialMag
              << " diffLR=" << diffLR << " maxExcessStep=" << maxExcessStep
              << " nonZeroTrailingSilence=" << nonZeroTrailingSilence << "\n";
    expect(initialMag <= 0.05, "Recovered 16-bit partial block did not fade in smoothly from zero");
    expect(diffLR > 0, "Expected per-channel TPDF quantization on recovered 16-bit tone block");
    expect(maxExcessStep <= 0.05, "Unsmoothed step > 0.05 detected in recovered 16-bit partial block");
    expect(nonZeroTrailingSilence == 0,
           "Expected trailing silence after fade-out in recovered 16-bit partial block to be strictly exact zero");
  }
}

// Exclusive mode: verify fastSimMode respects caller timeoutMs (no spurious 10 ms timeout)
// while explicit timeout injection (forceExclusiveTimeout) still triggers in-pool recovery.
void testExclusiveTimeoutInjectionRecovery() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 480;
  cfg.exclusiveBits = 16;
  cfg.exclusiveFloat = false;
  cfg.fastSimMode = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 1, 480);
  expect(ctx != nullptr, "open_v2 failed for exclusive timeout injection test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t frame = 0;
  for (int i = 0; i < 4; ++i) {
    fillSineBlock(block, frame, 480);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "exclusive timeout test preroll publish failed");
    frame += 480;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cfg.deviceStarted.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire),
         "Exclusive device did not start before timeout injection: " + formatExclusiveStats(ctx, cfg));

  // Sleep longer than the old hardcoded 10 ms fastSimMode wait (but well below exclusive 1000 ms timeout)
  // to confirm no spurious timeout recovery occurs.
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  expect(parseJsonUint64(getStatsJson(ctx), "recoveries") == 0 && cfg.deviceStarted.load(std::memory_order_acquire),
         "Unexpected spurious timeout recovery during exclusive 1000 ms wait: " + formatExclusiveStats(ctx, cfg));

  // Now explicitly inject a WAIT_TIMEOUT and verify in-pool recovery completes.
  const uint64_t opensBefore = cfg.openCount.load(std::memory_order_acquire);
  cfg.injectExclusiveTimeout();

  const auto recDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
  bool recovered = false;
  while (std::chrono::steady_clock::now() < recDeadline) {
    if (cfg.openCount.load(std::memory_order_acquire) > opensBefore && nsp_wasapi_state(ctx) == 1) {
      recovered = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(recovered, "Explicit exclusive timeout injection did not trigger recovery: " + formatExclusiveStats(ctx, cfg));

  const std::string stats = getStatsJson(ctx);
  const uint64_t recoveries = parseJsonUint64(stats, "recoveries");
  const HRESULT finalErr = nsp_wasapi_error(ctx);
  const UINT32 finalState = nsp_wasapi_state(ctx);
  nsp_wasapi_close(ctx);

  std::cout << "[Exclusive Timeout Injection] recoveries=" << recoveries << " finalState=" << finalState << "\n";
  expect(recoveries >= 1, "Expected recoveries >= 1 after explicit exclusive timeout injection");
  expect(finalErr == S_OK && finalState == 1, "Expected healthy running state after exclusive timeout recovery");
}

// Verify 48 kHz unity playback takes the zero-convolution unity bypass path (bit-exact
// impulse and Nyquist pass-through, unityBypassFrames > 0, sincResampledFrames == 0),
// and that non-unity 44.1 kHz playback engages HighQualitySinc.
void testUnityBypass48kHz() {
  {
    auto& cfg = wasapi_mock::config();
    cfg.reset();
    cfg.sampleRate = 48000;
    cfg.periodFrames = 480;
    cfg.bufferFrames = 960;
    cfg.skewPpm = 0.0;
    cfg.fastSimMode = true;
    cfg.capturePcm = true;
    cfg.simPeriodBudget.store(UINT64_MAX, std::memory_order_release);

    void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
    expect(ctx != nullptr, "open_v2 failed for unity bypass test");

    TokenCounter tokens;
    std::vector<float> block(480 * 2, 0.0f);
    // Frame 200: unit impulse (L=+1.0, R=-1.0). Sinc would smear peak to ~0.9657 with ringing.
    block[200 * 2] = 1.0f;
    block[200 * 2 + 1] = -1.0f;
    // Frames 300..399: Nyquist alternating +/-0.5. Sinc stopband would attenuate to ~0.
    for (uint32_t i = 300; i < 400; ++i) {
      const float v = (i & 1u) ? -0.5f : 0.5f;
      block[i * 2] = v;
      block[i * 2 + 1] = -v;
    }

    expect(nsp_wasapi_publish(ctx, 0, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "unity bypass publish 0 failed");
    expect(nsp_wasapi_publish(ctx, 480, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "unity bypass publish 1 failed");
    expect(nsp_wasapi_drain(ctx, 2000) == 0, "unity bypass drain failed");

    const std::string stats = getStatsJson(ctx);
    const uint64_t bypassFrames = parseJsonUint64(stats, "unityBypassFrames");
    const uint64_t sincFrames = parseJsonUint64(stats, "sincResampledFrames");

    std::vector<float> captured;
    {
      std::lock_guard<std::mutex> lock(cfg.captureMu);
      captured = cfg.capturedPcm;
    }
    nsp_wasapi_close(ctx);

    std::cout << "[WASAPI 48kHz Unity Bypass] bypassFrames=" << bypassFrames
              << " sincFrames=" << sincFrames << " capturedFrames=" << (captured.size() / 2) << "\n";
    expect(bypassFrames == 960, "Expected all 960 frames at 48 kHz unity to use unity bypass");
    expect(sincFrames == 0, "Expected zero sinc-resampled frames at 48 kHz unity");
    expect(captured.size() >= 960 * 2, "Expected at least 960 captured frames");
    // Bit-exact impulse and zero pre/post-ringing proves zero convolution occurred.
    expect(captured[199 * 2] == 0.0f && captured[199 * 2 + 1] == 0.0f, "Unexpected pre-ringing before impulse");
    expect(captured[200 * 2] == 1.0f && captured[200 * 2 + 1] == -1.0f, "Impulse was altered by convolution");
    expect(captured[201 * 2] == 0.0f && captured[201 * 2 + 1] == 0.0f, "Unexpected post-ringing after impulse");
    for (uint32_t i = 300; i < 400; ++i) {
      const float expected = (i & 1u) ? -0.5f : 0.5f;
      expect(captured[i * 2] == expected && captured[i * 2 + 1] == -expected,
             "Nyquist alternating pattern was altered by convolution");
    }
  }

  // Negative check: 44.1 kHz endpoint must NOT use unity bypass.
  {
    auto& cfg = wasapi_mock::config();
    cfg.reset();
    cfg.sampleRate = 44100;
    cfg.periodFrames = 480;
    cfg.bufferFrames = 960;
    cfg.fastSimMode = true;
    cfg.simPeriodBudget.store(UINT64_MAX, std::memory_order_release);

    void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
    expect(ctx != nullptr, "open_v2 failed for 44.1 kHz non-bypass check");

    TokenCounter tokens;
    std::vector<float> block;
    fillSineBlock(block, 0, 480);
    expect(nsp_wasapi_publish(ctx, 0, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "44.1 kHz publish failed");
    expect(nsp_wasapi_drain(ctx, 2000) == 0, "44.1 kHz drain failed");

    const std::string stats = getStatsJson(ctx);
    const uint64_t bypassFrames = parseJsonUint64(stats, "unityBypassFrames");
    const uint64_t sincFrames = parseJsonUint64(stats, "sincResampledFrames");
    nsp_wasapi_close(ctx);

    std::cout << "[WASAPI 44.1kHz Non-Bypass] bypassFrames=" << bypassFrames
              << " sincFrames=" << sincFrames << "\n";
    expect(bypassFrames == 0, "Expected zero unity-bypass frames at 44.1 kHz");
    expect(sincFrames > 0, "Expected sinc-resampled frames at 44.1 kHz");
  }
}

// Verify 48 kHz unity bypass preserves sinc lookahead during non-draining playback so that
// minimal-prefill continuous input transitions cleanly to HighQualitySinc on the first
// non-zero clock correction with zero underrun and smooth waveform continuity.
void testUnityBypassToSincTransitionMinimalPrefill(double skewPpm) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = skewPpm;
  cfg.fastSimMode = true;
  cfg.capturePcm = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for minimal-prefill bypass-to-sinc test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;

  auto waitResamplerCaughtUp = [&](const char* label) {
    const uint64_t publishedTarget = cfg.resamplerPublishedBlocks.load(std::memory_order_acquire);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleConsumedBlocks.load(std::memory_order_acquire) < publishedTarget &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleConsumedBlocks.load(std::memory_order_acquire) >= publishedTarget, label);
  };

  // Prefill only two 480-frame blocks (960 frames == bufferFrames == prerollFrames).
  // With lookahead preserved for subsequent sinc switching, the resampler must NOT exhaust
  // all 960 frames or prematurely start playback with zero lookahead.
  for (int i = 0; i < 2; ++i) {
    fillSineBlock(block, srcFrame, 480);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
           "minimal prefill publish failed");
    srcFrame += 480;
  }
  waitResamplerCaughtUp("Timed out waiting for resampler to consume initial 2-block prefill");
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  expect(!cfg.deviceStarted.load(std::memory_order_acquire),
         "Device started after 960 frames without retaining sinc lookahead margin");

  // Publish the minimal 3rd 480-frame block (1440 frames total >= 960 preroll + 144 lookahead)
  // so preroll completes while preserving sinc lookahead.
  fillSineBlock(block, srcFrame, 480);
  expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
         "3rd prefill block publish failed");
  srcFrame += 480;

  waitResamplerCaughtUp("Timed out waiting for resampler to consume 3rd prefill block");
  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::yield();
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start after minimal 3-block prefill");

  const std::string statsAtStart = getStatsJson(ctx);
  expect(parseJsonUint64(statsAtStart, "unityBypassFrames") > 0,
         "Expected unity bypass frames during initial 48 kHz playback");
  expect(parseJsonUint64(statsAtStart, "sincResampledFrames") == 0,
         "Expected zero sinc frames before clock skew observation");

  // Continue feeding one 480-frame block before each simulated period (paced to simulated QPC
  // time with the minimal 3-block prefill) for 250 periods (2.5 simulated seconds) under skew.
  const uint64_t simStartNs = cfg.simQpcNs.load(std::memory_order_acquire);
  constexpr uint64_t kMinimalPrefillFrames = 480ULL * 3ULL;
  constexpr uint64_t kPeriods = 250;

  for (uint64_t p = 0; p < kPeriods; ++p) {
    // Source audio arrives during the 10 ms period before the WASAPI period callback fires.
    const uint64_t nextElapsedSimNs =
        (cfg.simQpcNs.load(std::memory_order_acquire) - simStartNs) +
        static_cast<uint64_t>(std::llround(480.0 * 1e9 / kSourceRate));
    const uint64_t targetSrcFrames =
        static_cast<uint64_t>(static_cast<double>(nextElapsedSimNs) * kSourceRate / 1e9) + kMinimalPrefillFrames;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, 480);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), 480, 2, 0, &tokens, releaseCallback) == 0,
             "continuous publish failed during bypass-to-sinc test");
      srcFrame += 480;
      published = true;
    }
    if (published) {
      waitResamplerCaughtUp("Timed out waiting for resampler to consume published block in bypass-to-sinc test");
    }

    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    cfg.grantSimPeriods(1);
    const auto periodDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < p + 1 ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1) &&
           std::chrono::steady_clock::now() < periodDeadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= p + 1 &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1,
           "Timed out waiting for simulated period release in bypass-to-sinc test");
  }

  const std::string stats = getStatsJson(ctx);
  const uint64_t bypassFrames = parseJsonUint64(stats, "unityBypassFrames");
  const uint64_t sincFrames = parseJsonUint64(stats, "sincResampledFrames");
  const uint64_t silenceFrames = parseJsonUint64(stats, "silenceFrames");
  const uint64_t overflow = parseJsonUint64(stats, "overflow");
  const double finalPpm = parseJsonDouble(stats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);

  std::vector<float> captured;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured = cfg.capturedPcm;
  }
  nsp_wasapi_close(ctx);

  const double idealMaxDelta = kSineAmp * 2.0 * kPi * kSineFreqHz / kSourceRate;
  double maxObservedStep = 0.0;
  const size_t totalFrames = captured.size() / 2;
  for (size_t i = 1; i < totalFrames; ++i) {
    const double dL = std::fabs(static_cast<double>(captured[i * 2]) - static_cast<double>(captured[(i - 1) * 2]));
    const double dR = std::fabs(static_cast<double>(captured[i * 2 + 1]) - static_cast<double>(captured[(i - 1) * 2 + 1]));
    maxObservedStep = (std::max)(maxObservedStep, (std::max)(dL, dR));
  }
  const double excessStep = maxObservedStep - idealMaxDelta;

  std::cout << "[WASAPI Bypass->Sinc Minimal Prefill skew=" << skewPpm << "ppm] bypassFrames=" << bypassFrames
            << " sincFrames=" << sincFrames << " silence=" << silenceFrames << " overflow=" << overflow
            << " finalPpm=" << finalPpm << " excessStep=" << excessStep << " rtAllocs=" << rtAllocs << "\n";

  expect(bypassFrames > 0, "Expected unity bypass path to execute before clock skew engaged");
  expect(sincFrames > 0, "Expected HighQualitySinc path to execute once clock skew engaged");
  expect(silenceFrames == 0, "Expected zero underrun silence across unity bypass to sinc transition");
  expect(overflow == 0, "Expected zero overflow during minimal-prefill bypass-to-sinc test");
  expect(rtAllocs == 0, "Expected zero RT allocations during minimal-prefill bypass-to-sinc test");
  expect(excessStep <= 0.05, "Waveform discontinuity detected across unity bypass to sinc transition");
}

// Verify resamplerRun reserves SourceHistory headroom for both gap silence and incoming
// block frames so continuity gaps never overwrite unread queued audio.
void testGapSilenceHeadroomPreservesUnreadAudio() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = 0.0;
  cfg.fastSimMode = true;
  cfg.capturePcm = true;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for gap-silence headroom test");

  auto waitResamplerIdle = [&](uint64_t targetIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < targetIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= targetIdle,
           "Timed out waiting for resampler idle in gap-silence headroom test");
  };

  auto advanceOneSimPeriod = [&]() {
    const uint64_t nextPeriod = cfg.simPeriodsCompleted.load(std::memory_order_acquire) + 1;
    const uint64_t nextRelease = cfg.releaseBufferCalls.load(std::memory_order_acquire) + 1;
    cfg.grantSimPeriods(1);
    const auto periodDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < nextPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < nextRelease) &&
           std::chrono::steady_clock::now() < periodDeadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= nextPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= nextRelease,
           "Timed out waiting for simulated period render in gap-silence headroom test");
    // Wait two idle ticks after ReleaseBuffer so resamplerRun is guaranteed to have
    // processed SetEvent(inputReadyEvent) and refilled renderRing before the next period.
    const uint64_t idleAfterRelease = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    waitResamplerIdle(idleAfterRelease + 2);
  };

  auto preGapSample = [](uint64_t f) -> float {
    return 0.25f + 0.25f * static_cast<float>(f % 64ULL) / 64.0f;
  };

  TokenCounter tokens;
  std::vector<float> block;
  constexpr uint32_t kPreGapBlockFrames = 480;
  constexpr uint32_t kPreGapBlocks = 32;  // 15,360 frames total (~11,520 unread after 960 preroll + 2,880 targetFill).
  constexpr uint64_t kPreGapFrames = static_cast<uint64_t>(kPreGapBlockFrames) * kPreGapBlocks;
  constexpr uint32_t kGapFrames = 4096;
  constexpr uint32_t kPostGapFrames = 4096;
  constexpr uint64_t kExpectedTotalFrames = kPreGapFrames + kGapFrames + kPostGapFrames;

  uint64_t srcFrame = 0;
  for (uint32_t b = 0; b < 3; ++b) {
    block.resize(static_cast<size_t>(kPreGapBlockFrames) * 2);
    for (uint32_t i = 0; i < kPreGapBlockFrames; ++i) {
      const float v = preGapSample(srcFrame + i);
      block[static_cast<size_t>(i) * 2] = v;
      block[static_cast<size_t>(i) * 2 + 1] = -v;
    }
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPreGapBlockFrames, 2, 0, &tokens, releaseCallback) == 0,
           "gap headroom preroll publish failed");
    srcFrame += kPreGapBlockFrames;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire),
         "Device did not start during gap-silence headroom preroll");
  waitResamplerIdle(cfg.resamplerIdleSeq.load(std::memory_order_acquire) + 2);

  for (uint32_t b = 3; b < kPreGapBlocks; ++b) {
    block.resize(static_cast<size_t>(kPreGapBlockFrames) * 2);
    for (uint32_t i = 0; i < kPreGapBlockFrames; ++i) {
      const float v = preGapSample(srcFrame + i);
      block[static_cast<size_t>(i) * 2] = v;
      block[static_cast<size_t>(i) * 2 + 1] = -v;
    }
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPreGapBlockFrames, 2, 0, &tokens, releaseCallback) == 0,
           "gap headroom pre-gap publish failed");
    srcFrame += kPreGapBlockFrames;
  }

  // Wait for resamplerRun to ingest all 15,360 frames into SourceHistory and fill renderRing.
  waitResamplerIdle(cfg.resamplerIdleSeq.load(std::memory_order_acquire) + 2);

  // Publish a 4,096-frame block after a 4,096-frame continuity gap.
  block.resize(static_cast<size_t>(kPostGapFrames) * 2);
  for (uint32_t i = 0; i < kPostGapFrames; ++i) {
    block[static_cast<size_t>(i) * 2] = -0.25f;
    block[static_cast<size_t>(i) * 2 + 1] = 0.25f;
  }
  expect(nsp_wasapi_publish(ctx, kPreGapFrames + kGapFrames, block.data(), kPostGapFrames, 2, 0, &tokens,
                            releaseCallback) == 0,
         "gap headroom post-gap publish failed");

  // Allow resamplerRun to inspect the gapped block while unreadSrc is ~11,520.
  waitResamplerIdle(cfg.resamplerIdleSeq.load(std::memory_order_acquire) + 2);

  // Step simulated periods one-by-one so renderThread never outruns resamplerThread and
  // ClockRateServo stays strictly in 48 kHz unity bypass (ratio == 1.0) until drain.
  while (cfg.totalWrittenFrames.load(std::memory_order_acquire) + 2880ULL < kExpectedTotalFrames) {
    advanceOneSimPeriod();
  }

  // Drain deterministically: start nsp_wasapi_drain so resamplerRun flushes the final
  // lookahead tail into renderRing, then step the remaining device periods one-by-one.
  std::atomic<int> drainRc{-999};
  std::atomic<bool> drainDone{false};
  std::thread drainThread([&] {
    drainRc.store(nsp_wasapi_drain(ctx, 2000), std::memory_order_release);
    drainDone.store(true, std::memory_order_release);
  });

  const auto flushDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!drainDone.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < flushDeadline) {
    const std::string curStats = getStatsJson(ctx);
    const uint64_t produced =
        parseJsonUint64(curStats, "unityBypassFrames") + parseJsonUint64(curStats, "sincResampledFrames");
    if (produced >= kExpectedTotalFrames) break;
    std::this_thread::yield();
  }

  for (uint32_t drainStep = 0;
       drainStep < 32 && !drainDone.load(std::memory_order_acquire) &&
       cfg.totalWrittenFrames.load(std::memory_order_acquire) < kExpectedTotalFrames;
       ++drainStep) {
    const uint64_t nextPeriod = cfg.simPeriodsCompleted.load(std::memory_order_acquire) + 1;
    const uint64_t nextRelease = cfg.releaseBufferCalls.load(std::memory_order_acquire) + 1;
    cfg.grantSimPeriods(1);
    const auto stepDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!drainDone.load(std::memory_order_acquire) &&
           (cfg.simPeriodsCompleted.load(std::memory_order_acquire) < nextPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < nextRelease) &&
           std::chrono::steady_clock::now() < stepDeadline) {
      std::this_thread::yield();
    }
  }
  drainThread.join();

  const std::string stats = getStatsJson(ctx);
  const uint64_t overflow = parseJsonUint64(stats, "overflow");
  const uint64_t silenceFrames = parseJsonUint64(stats, "silenceFrames");
  const uint64_t bypassFrames = parseJsonUint64(stats, "unityBypassFrames");
  const uint64_t sincFrames = parseJsonUint64(stats, "sincResampledFrames");

  std::vector<float> captured;
  {
    std::lock_guard<std::mutex> lock(cfg.captureMu);
    captured = cfg.capturedPcm;
  }
  nsp_wasapi_close(ctx);

  const size_t expectedTotalFrames = static_cast<size_t>(kExpectedTotalFrames);
  expect(drainRc.load(std::memory_order_acquire) == 0, "nsp_wasapi_drain failed in gap-silence headroom test");
  expect(overflow == 0, "Unexpected overflow in gap-silence headroom test");
  expect(silenceFrames == 0, "Unexpected underrun silenceFrames in gap-silence headroom test");
  expect(bypassFrames == kExpectedTotalFrames,
         "Expected all frames in gap-silence headroom test to stay in unity bypass");
  expect(sincFrames == 0, "Unexpected HighQualitySinc resampling in gap-silence headroom test");
  expect(captured.size() / 2 >= expectedTotalFrames,
         "Insufficient captured frames in gap-silence headroom test");

  size_t corruptedPreGap = 0;
  int64_t firstDiffFrame = -1;
  float firstDiffExpected = 0.0f;
  float firstDiffActual = 0.0f;
  for (uint64_t f = 0; f < kPreGapFrames; ++f) {
    const float expL = preGapSample(f);
    const float expR = -expL;
    const float gotL = captured[static_cast<size_t>(f) * 2];
    const float gotR = captured[static_cast<size_t>(f) * 2 + 1];
    if (gotL != expL || gotR != expR) {
      if (firstDiffFrame < 0) {
        firstDiffFrame = static_cast<int64_t>(f);
        firstDiffExpected = expL;
        firstDiffActual = gotL;
      }
      ++corruptedPreGap;
    }
  }

  size_t nonZeroGap = 0;
  for (uint64_t f = kPreGapFrames; f < kPreGapFrames + kGapFrames; ++f) {
    if (captured[static_cast<size_t>(f) * 2] != 0.0f || captured[static_cast<size_t>(f) * 2 + 1] != 0.0f) {
      if (firstDiffFrame < 0) {
        firstDiffFrame = static_cast<int64_t>(f);
        firstDiffExpected = 0.0f;
        firstDiffActual = captured[static_cast<size_t>(f) * 2];
      }
      ++nonZeroGap;
    }
  }

  size_t corruptedPostGap = 0;
  for (uint64_t f = kPreGapFrames + kGapFrames; f < expectedTotalFrames; ++f) {
    if (captured[static_cast<size_t>(f) * 2] != -0.25f || captured[static_cast<size_t>(f) * 2 + 1] != 0.25f) {
      if (firstDiffFrame < 0) {
        firstDiffFrame = static_cast<int64_t>(f);
        firstDiffExpected = -0.25f;
        firstDiffActual = captured[static_cast<size_t>(f) * 2];
      }
      ++corruptedPostGap;
    }
  }

  std::cout << "[Gap Silence Headroom] capturedFrames=" << (captured.size() / 2)
            << " bypassFrames=" << bypassFrames << " sincFrames=" << sincFrames
            << " corruptedPreGap=" << corruptedPreGap << " nonZeroGap=" << nonZeroGap
            << " corruptedPostGap=" << corruptedPostGap;
  if (firstDiffFrame >= 0) {
    std::cout << " firstDiffFrame=" << firstDiffFrame << " expected=" << firstDiffExpected
              << " actual=" << firstDiffActual;
  }
  std::cout << "\n";

  expect(corruptedPreGap == 0, "Unread pre-gap frames were corrupted by gap silence write");
  expect(nonZeroGap == 0, "Continuity gap silence region contained non-zero samples");
  expect(corruptedPostGap == 0, "Post-gap frames were corrupted");
}


// Deterministic 30 s mock test (48 kHz, 0 ppm clock, single 50 ms stall at t = 1.00 s):
// verify ClockRateServo re-anchors via clockGapEpoch, clockPpm stays 0.00 +- 0.01 ppm,
// post-stall cascade silence is 0 frames, and 48 kHz unity bypass stays active (sincResampledFrames == 0).
void testFullUnderrun50msUnityBypass() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = 0.0;
  cfg.fastSimMode = true;
  cfg.capturePcm = false;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for 50 ms full underrun unity bypass test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;
  constexpr uint32_t kPeriod = 480;
  constexpr uint64_t kCushionBlocks = 4;

  auto getProducedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "unityBypassFrames") + parseJsonUint64(stats, "sincResampledFrames");
  };

  auto getConsumedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "writtenFrames") + parseJsonUint64(stats, "silenceFrames");
  };

  auto waitResamplerIdle = [&](uint64_t minIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < minIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= minIdle,
           "Timed out waiting for resampler idle in 50 ms full underrun test");
  };

  auto waitProducedAtLeast = [&](uint64_t minProduced, const char* errMsg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (getProducedFrames() < minProduced && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(getProducedFrames() >= minProduced, errMsg);
  };

  auto stepOnePeriod = [&](uint64_t targetPeriod) {
    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    const uint64_t prevConsumed = getConsumedFrames();
    cfg.grantSimPeriods(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < targetPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1 ||
            getConsumedFrames() < prevConsumed + kPeriod) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= targetPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1 &&
               getConsumedFrames() >= prevConsumed + kPeriod,
           "Timed out waiting for simulated period in 50 ms full underrun test");
  };

  for (uint64_t i = 0; i < kCushionBlocks; ++i) {
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed in 50 ms full underrun test");
    srcFrame += kPeriod;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start in 50 ms full underrun test");
  const uint64_t writtenAtStart = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
  waitProducedAtLeast(writtenAtStart + kPeriod,
                      "Timed out waiting for preroll cushion frames in 50 ms full underrun test");

  uint64_t completed = 0;

  // Run 1.00 s (100 periods of 10 ms) of steady 48 kHz unity playback.
  for (uint64_t p = 0; p < 100; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "pre-stall publish failed in 50 ms full underrun test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for pre-stall block to become available in 50 ms full underrun test");
  }

  const std::string statsBeforeStall = getStatsJson(ctx);
  expect(parseJsonUint64(statsBeforeStall, "silenceFrames") == 0, "Unexpected pre-stall silence");
  expect(parseJsonUint64(statsBeforeStall, "sincResampledFrames") == 0, "Unexpected pre-stall sinc frames");

  // Stall the producer until the buffer drains and renders at least 50 ms (2400 frames) of real underrun silence.
  constexpr uint64_t kMaxStallPeriods = 32;
  uint64_t stallPeriods = 0;
  while (parseJsonUint64(getStatsJson(ctx), "silenceFrames") < 2400 && stallPeriods < kMaxStallPeriods) {
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    stepOnePeriod(++completed);
    waitResamplerIdle(prevIdle + 1);
    ++stallPeriods;
  }
  const uint64_t stallSilence = parseJsonUint64(getStatsJson(ctx), "silenceFrames");
  expect(stallSilence >= 2400,
         "Expected at least 50 ms (2400 frames) of injected stall silence within " +
             std::to_string(kMaxStallPeriods) + " periods, got " + std::to_string(stallSilence));
  const uint64_t bypassAtStall = parseJsonUint64(getStatsJson(ctx), "unityBypassFrames");

  // Restore producer cushion and resume steady playback for the remainder of the 30 s run (3000 total periods).
  {
    const uint64_t producedBefore = getProducedFrames();
    for (uint64_t i = 0; i < kCushionBlocks; ++i) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "resume cushion publish failed in 50 ms full underrun test");
      srcFrame += kPeriod;
    }
    waitProducedAtLeast(producedBefore + kCushionBlocks * kPeriod,
                        "Timed out waiting for resume cushion blocks in 50 ms full underrun test");
  }

  constexpr uint64_t kTotalPeriods = 3000;
  while (completed < kTotalPeriods) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "post-stall publish failed in 50 ms full underrun test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for post-stall block to become available in 50 ms full underrun test");
  }

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t finalSilence = parseJsonUint64(finalStats, "silenceFrames");
  const uint64_t postStallSilence = finalSilence - stallSilence;
  const uint64_t bypassFrames = parseJsonUint64(finalStats, "unityBypassFrames");
  const uint64_t sincFrames = parseJsonUint64(finalStats, "sincResampledFrames");
  const uint64_t clockResets = parseJsonUint64(finalStats, "clockResets");
  const uint64_t overflow = parseJsonUint64(finalStats, "overflow");
  const double finalPpm = parseJsonDouble(finalStats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  nsp_wasapi_close(ctx);

  std::cout << "[WASAPI 30s 50ms Full Underrun] stallSilence=" << stallSilence
            << " postStallSilence=" << postStallSilence << " clockPpm=" << finalPpm
            << " clockResets=" << clockResets << " unityBypassFrames=" << bypassFrames
            << " sincResampledFrames=" << sincFrames << " overflow=" << overflow
            << " rtAllocs=" << rtAllocs << "\n";

  expect(stallSilence >= 2400, "Expected at least 50 ms (2400 frames) of injected stall silence");
  expect(postStallSilence == 0, "Expected zero post-stall cascade silence frames");
  expect(std::fabs(finalPpm) <= 0.01, "Expected clockPpm to remain within 0.00 +- 0.01 ppm after 50 ms stall");
  expect(sincFrames == 0, "Expected sincResampledFrames == 0 across 50 ms stall on 0 ppm 48 kHz endpoint");
  expect(bypassFrames > bypassAtStall + 1300000ULL,
         "Expected unityBypassFrames to continue advancing after 50 ms stall");
  expect(clockResets >= 1, "Expected clockServo.Resets() to increment on 50 ms underrun");
  expect(overflow == 0, "Expected zero overflow in 50 ms full underrun test");
  expect(rtAllocs == 0, "Expected zero RT allocations in 50 ms full underrun test");
}

// Deterministic partial-underrun mock test (0 < at < frames):
// verify clockServo.Resets() increments and clockPpm stays anchored at 0.00 +- 0.01 ppm.
void testPartialUnderrunServoReanchor() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = 0.0;
  cfg.fastSimMode = true;
  cfg.capturePcm = false;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for partial underrun test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;
  constexpr uint32_t kPeriod = 480;
  constexpr uint32_t kPartialFrames = 200;

  auto getProducedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "unityBypassFrames") + parseJsonUint64(stats, "sincResampledFrames");
  };

  auto getConsumedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "writtenFrames") + parseJsonUint64(stats, "silenceFrames");
  };

  auto waitResamplerIdle = [&](uint64_t minIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < minIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= minIdle,
           "Timed out waiting for resampler idle in partial underrun test");
  };

  auto waitProducedAtLeast = [&](uint64_t minProduced, const char* errMsg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (getProducedFrames() < minProduced && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(getProducedFrames() >= minProduced, errMsg);
  };

  auto stepOnePeriod = [&](uint64_t targetPeriod) {
    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    const uint64_t prevConsumed = getConsumedFrames();
    cfg.grantSimPeriods(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < targetPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1 ||
            getConsumedFrames() < prevConsumed + kPeriod) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= targetPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1 &&
               getConsumedFrames() >= prevConsumed + kPeriod,
           "Timed out waiting for simulated period in partial underrun test");
  };

  for (int i = 0; i < 4; ++i) {
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed in partial underrun test");
    srcFrame += kPeriod;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start in partial underrun test");
  const uint64_t writtenAtStart = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
  waitProducedAtLeast(writtenAtStart + kPeriod,
                      "Timed out waiting for preroll cushion frames in partial underrun test");

  uint64_t completed = 0;

  // Run 20 steady periods so ClockRateServo is anchored before the partial underrun.
  for (int p = 0; p < 20; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "steady publish failed in partial underrun test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for steady block to become available in partial underrun test");
  }

  const uint64_t resetsBefore = parseJsonUint64(getStatsJson(ctx), "clockResets");

  // Publish one partial block (200 frames < 480) so the queued frame count is non-aligned with kPeriod,
  // then drain period-by-period until the first underrun period occurs with 0 < at < frames.
  {
    const uint64_t producedBefore = getProducedFrames();
    fillSineBlock(block, srcFrame, kPartialFrames);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPartialFrames, 2, 0, &tokens, releaseCallback) == 0,
           "partial block publish failed in partial underrun test");
    srcFrame += kPartialFrames;
    waitProducedAtLeast(producedBefore + kPartialFrames,
                        "Timed out waiting for partial block to become available in partial underrun test");
  }

  bool sawPartialPeriod = false;
  for (int guard = 0; guard < 16; ++guard) {
    const std::string before = getStatsJson(ctx);
    const uint64_t writtenBefore = parseJsonUint64(before, "writtenFrames");
    const uint64_t silenceBefore = parseJsonUint64(before, "silenceFrames");
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    stepOnePeriod(++completed);
    waitResamplerIdle(prevIdle + 1);
    const std::string after = getStatsJson(ctx);
    const uint64_t writtenDelta = parseJsonUint64(after, "writtenFrames") - writtenBefore;
    const uint64_t silenceDelta = parseJsonUint64(after, "silenceFrames") - silenceBefore;
    if (silenceDelta > 0) {
      expect(writtenDelta > 0 && writtenDelta < kPeriod,
             "Expected partial underrun period with 0 < at < frames, got writtenDelta=" +
                 std::to_string(writtenDelta) + " silenceDelta=" + std::to_string(silenceDelta));
      expect(silenceDelta > 0 && silenceDelta < kPeriod,
             "Expected partial underrun silenceDelta in (0, period), got " + std::to_string(silenceDelta));
      sawPartialPeriod = true;
      break;
    }
  }
  expect(sawPartialPeriod, "Did not observe a partial underrun period (0 < at < frames)");

  const uint64_t silenceAtPartial = parseJsonUint64(getStatsJson(ctx), "silenceFrames");

  // Restore cushion and run 500 periods (5.0 s) of steady playback to verify no +2000 ppm slew.
  {
    const uint64_t producedBefore = getProducedFrames();
    for (int i = 0; i < 4; ++i) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "resume cushion publish failed in partial underrun test");
      srcFrame += kPeriod;
    }
    waitProducedAtLeast(producedBefore + 4ULL * kPeriod,
                        "Timed out waiting for resume cushion blocks in partial underrun test");
  }

  for (int p = 0; p < 500; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "post-partial publish failed in partial underrun test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for post-partial block to become available in partial underrun test");
  }

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t resetsAfter = parseJsonUint64(finalStats, "clockResets");
  const uint64_t postPartialSilence = parseJsonUint64(finalStats, "silenceFrames") - silenceAtPartial;
  const uint64_t sincFrames = parseJsonUint64(finalStats, "sincResampledFrames");
  const double finalPpm = parseJsonDouble(finalStats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  nsp_wasapi_close(ctx);

  std::cout << "[WASAPI Partial Underrun] silenceAtPartial=" << silenceAtPartial
            << " postPartialSilence=" << postPartialSilence << " resets=" << resetsBefore << "->" << resetsAfter
            << " clockPpm=" << finalPpm << " sincFrames=" << sincFrames << " rtAllocs=" << rtAllocs << "\n";

  expect(resetsAfter > resetsBefore, "Expected clockServo.Resets() to increment on partial underrun");
  expect(std::fabs(finalPpm) <= 0.01, "Expected clockPpm to remain within 0.00 +- 0.01 ppm after partial underrun");
  expect(postPartialSilence == 0, "Expected zero post-partial cascade silence frames");
  expect(sincFrames == 0, "Expected sincResampledFrames == 0 across partial underrun on 0 ppm 48 kHz endpoint");
  expect(rtAllocs == 0, "Expected zero RT allocations in partial underrun test");
}

// Deterministic skewed-clock underrun recovery test (+50 ppm / -50 ppm with a 50 ms stall):
// verify learned clockPpm is preserved and converges back to true skew within 5 s with zero post-stall silence.
void testSkewedClockUnderrunRecovery(double skewPpm) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = skewPpm;
  cfg.fastSimMode = true;
  cfg.capturePcm = false;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for skewed-clock underrun recovery test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;
  constexpr uint32_t kPeriod = 480;
  constexpr uint64_t kCushionFrames = kPeriod * 8ULL;
  const double expectedClockPpm = -skewPpm;

  auto getProducedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "unityBypassFrames") + parseJsonUint64(stats, "sincResampledFrames");
  };

  auto getConsumedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "writtenFrames") + parseJsonUint64(stats, "silenceFrames");
  };

  auto waitResamplerIdle = [&](uint64_t minIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < minIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= minIdle,
           "Timed out waiting for resampler idle in skewed-clock underrun test");
  };

  auto waitProducedAtLeast = [&](uint64_t minProduced, const char* errMsg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (getProducedFrames() < minProduced && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(getProducedFrames() >= minProduced, errMsg);
  };

  auto stepOnePeriod = [&](uint64_t targetPeriod) {
    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    const uint64_t prevConsumed = getConsumedFrames();
    cfg.grantSimPeriods(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < targetPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1 ||
            getConsumedFrames() < prevConsumed + kPeriod) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= targetPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1 &&
               getConsumedFrames() >= prevConsumed + kPeriod,
           "Timed out waiting for simulated period in skewed-clock underrun test");
  };

  for (uint64_t i = 0; i < 8; ++i) {
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed in skewed-clock underrun test");
    srcFrame += kPeriod;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start in skewed-clock underrun test");
  const uint64_t writtenAtStart = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
  waitProducedAtLeast(writtenAtStart + kPeriod * 4ULL,
                      "Timed out waiting for preroll cushion frames in skewed-clock underrun test");

  const uint64_t simStartNs = cfg.simQpcNs.load(std::memory_order_acquire);
  uint64_t completed = 0;

  // Phase 1: Converge to true clock skew over 10 simulated seconds (1000 periods).
  for (uint64_t p = 0; p < 1000; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    const uint64_t elapsedSimNs = cfg.simQpcNs.load(std::memory_order_acquire) - simStartNs;
    const uint64_t targetSrcFrames =
        static_cast<uint64_t>(static_cast<double>(elapsedSimNs) * kSourceRate / 1e9) + kCushionFrames;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "phase 1 publish failed in skewed-clock underrun test");
      srcFrame += kPeriod;
      published = true;
    }
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    const uint64_t minProduced =
        published ? (std::max)(producedBefore + kPeriod - 8ULL, writtenNow + kPeriod * 4ULL)
                  : (writtenNow + kPeriod * 4ULL);
    waitProducedAtLeast(minProduced, "Timed out waiting for phase 1 frames in skewed-clock underrun test");
  }

  const std::string statsBeforeStall = getStatsJson(ctx);
  const double ppmBeforeStall = parseJsonDouble(statsBeforeStall, "clockPpm");
  expect(parseJsonUint64(statsBeforeStall, "silenceFrames") == 0,
         "Unexpected pre-stall silence in skewed-clock underrun test");
  expect(std::fabs(ppmBeforeStall - expectedClockPpm) <= 2.0,
         "Expected servo to converge before stall in skewed-clock test, got ppm=" + std::to_string(ppmBeforeStall));

  // Phase 2: Stall producer until at least 50 ms (2400 frames) of underrun silence have been rendered.
  constexpr uint64_t kMaxStallPeriods = 32;
  uint64_t stallPeriods = 0;
  while (parseJsonUint64(getStatsJson(ctx), "silenceFrames") < 2400 && stallPeriods < kMaxStallPeriods) {
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    stepOnePeriod(++completed);
    waitResamplerIdle(prevIdle + 1);
    ++stallPeriods;
  }
  const uint64_t stallSilence = parseJsonUint64(getStatsJson(ctx), "silenceFrames");
  expect(stallSilence >= 2400,
         "Expected at least 50 ms (2400 frames) of injected stall silence within " +
             std::to_string(kMaxStallPeriods) + " periods in skewed-clock test, got " +
             std::to_string(stallSilence));

  // Phase 3: Restore cushion (re-anchoring producer pacing to current simulated QPC) and run 5.0 s (500 periods).
  const uint64_t resumeSimNs = cfg.simQpcNs.load(std::memory_order_acquire);
  const uint64_t resumeSrcBase = srcFrame;
  {
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    for (uint64_t i = 0; i < 8; ++i) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "resume cushion publish failed in skewed-clock underrun test");
      srcFrame += kPeriod;
    }
    waitProducedAtLeast(writtenNow + kPeriod * 4ULL,
                        "Timed out waiting for resume cushion frames in skewed-clock underrun test");
  }

  for (uint64_t p = 0; p < 500; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed);
    const uint64_t elapsedResumeNs = cfg.simQpcNs.load(std::memory_order_acquire) - resumeSimNs;
    const uint64_t targetSrcFrames =
        resumeSrcBase + static_cast<uint64_t>(static_cast<double>(elapsedResumeNs) * kSourceRate / 1e9) +
        kCushionFrames;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "phase 3 publish failed in skewed-clock underrun test");
      srcFrame += kPeriod;
      published = true;
    }
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    const uint64_t minProduced =
        published ? (std::max)(producedBefore + kPeriod - 8ULL, writtenNow + kPeriod * 4ULL)
                  : (writtenNow + kPeriod * 4ULL);
    waitProducedAtLeast(minProduced, "Timed out waiting for phase 3 frames in skewed-clock underrun test");
  }

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t postStallSilence = parseJsonUint64(finalStats, "silenceFrames") - stallSilence;
  const uint64_t clockResets = parseJsonUint64(finalStats, "clockResets");
  const uint64_t overflow = parseJsonUint64(finalStats, "overflow");
  const double finalPpm = parseJsonDouble(finalStats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  nsp_wasapi_close(ctx);

  std::cout << "[WASAPI Skewed Underrun skew=" << skewPpm << "ppm] ppmBefore=" << ppmBeforeStall
            << " finalPpm=" << finalPpm << " expectedPpm=" << expectedClockPpm
            << " stallSilence=" << stallSilence << " postStallSilence=" << postStallSilence
            << " clockResets=" << clockResets << " overflow=" << overflow << " rtAllocs=" << rtAllocs << "\n";

  expect(clockResets >= 1, "Expected clockServo.Resets() >= 1 after 50 ms stall on skewed clock");
  expect(std::fabs(finalPpm - expectedClockPpm) <= 3.0,
         "Expected clockPpm to converge back to true skew within 5 s, got " + std::to_string(finalPpm));
  expect(postStallSilence == 0, "Expected zero post-stall cascade silence on skewed clock");
  expect(overflow == 0, "Expected zero overflow in skewed-clock underrun recovery test");
  expect(rtAllocs == 0, "Expected zero RT allocations in skewed-clock underrun recovery test");
}

// Deterministic drain-resume partial-tail test (0 ppm):
// A short (< 250 ms) nsp_wasapi_drain() ending on a partial-period tail (128 frames in a 480-frame period)
// followed by immediate resume must re-anchor both the render-thread clock origin and ClockRateServo,
// keep clockPpm within 0.00 +- 0.01 ppm, keep silenceFrames == 0, and incur zero post-resume underruns.
void testDrainResumePartialTailZeroSkew() {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = 0.0;
  cfg.fastSimMode = true;
  cfg.capturePcm = false;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for drain-resume zero-skew test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;
  constexpr uint32_t kPeriod = 480;
  constexpr uint32_t kTailFrames = 128;

  auto getProducedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "unityBypassFrames") + parseJsonUint64(stats, "sincResampledFrames");
  };

  auto getConsumedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "writtenFrames") + parseJsonUint64(stats, "silenceFrames");
  };

  auto waitResamplerIdle = [&](uint64_t minIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < minIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= minIdle,
           "Timed out waiting for resampler idle in drain-resume zero-skew test");
  };

  auto waitProducedAtLeast = [&](uint64_t minProduced, const char* errMsg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (getProducedFrames() < minProduced && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(getProducedFrames() >= minProduced, errMsg);
  };

  auto stepOnePeriod = [&](uint64_t targetPeriod, bool requireFullConsumed) {
    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    const uint64_t prevConsumed = getConsumedFrames();
    cfg.grantSimPeriods(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < targetPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1 ||
            (requireFullConsumed && getConsumedFrames() < prevConsumed + kPeriod)) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= targetPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1 &&
               (!requireFullConsumed || getConsumedFrames() >= prevConsumed + kPeriod),
           "Timed out waiting for simulated period in drain-resume zero-skew test");
  };

  for (int i = 0; i < 4; ++i) {
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed in drain-resume zero-skew test");
    srcFrame += kPeriod;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start in drain-resume zero-skew test");
  const uint64_t writtenAtStart = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
  waitProducedAtLeast(writtenAtStart + kPeriod,
                      "Timed out waiting for preroll cushion frames in drain-resume zero-skew test");

  uint64_t completed = 0;

  // Run 20 steady periods so ClockRateServo is anchored before the drain.
  for (int p = 0; p < 20; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed, true);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "steady publish failed in drain-resume zero-skew test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for steady block in drain-resume zero-skew test");
  }

  const uint64_t resetsBefore = parseJsonUint64(getStatsJson(ctx), "clockResets");

  // Publish a 128-frame partial tail so the drain ends on a partial-period boundary.
  {
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    fillSineBlock(block, srcFrame, kTailFrames);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kTailFrames, 2, 0, &tokens, releaseCallback) == 0,
           "partial tail publish failed in drain-resume zero-skew test");
    srcFrame += kTailFrames;
    waitResamplerIdle(prevIdle + 1);
  }

  // Execute a short (< 250 ms simulated) drain on a helper thread while stepping simulated periods.
  const uint64_t producedBeforeDrain = getProducedFrames();
  const uint64_t drainStartSimNs = cfg.simQpcNs.load(std::memory_order_acquire);
  std::atomic<bool> drainDone{false};
  int drainRc = -99;
  std::thread drainThread([&] {
    drainRc = nsp_wasapi_drain(ctx, 2000);
    drainDone.store(true, std::memory_order_release);
  });

  // Wait for draining=true to flush the held-back resampler lookahead frames before stepping periods.
  waitProducedAtLeast(producedBeforeDrain + 1,
                      "Timed out waiting for nsp_wasapi_drain to flush resampler lookahead");

  uint64_t drainPeriods = 0;
  for (; drainPeriods < 20 && !drainDone.load(std::memory_order_acquire); ++drainPeriods) {
    stepOnePeriod(++completed, false);
    const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (!drainDone.load(std::memory_order_acquire) &&
           parseJsonUint64(getStatsJson(ctx), "writtenFrames") >= srcFrame &&
           std::chrono::steady_clock::now() < settleDeadline) {
      std::this_thread::yield();
    }
  }
  drainThread.join();

  const uint64_t drainSimMs = (cfg.simQpcNs.load(std::memory_order_acquire) - drainStartSimNs) / 1000000ULL;
  const std::string statsAfterDrain = getStatsJson(ctx);
  expect(drainRc == 0, "nsp_wasapi_drain failed in drain-resume zero-skew test");
  expect(drainSimMs < 250, "Expected short (< 250 ms) simulated drain, got " + std::to_string(drainSimMs) + " ms");
  expect(parseJsonUint64(statsAfterDrain, "writtenFrames") == srcFrame,
         "Expected all published frames written after drain");
  expect(parseJsonUint64(statsAfterDrain, "silenceFrames") == 0,
         "Expected planned drain silence to remain excluded from silenceFrames");

  // Immediately resume with cushion + 500 steady periods (5.0 s).
  {
    const uint64_t producedBefore = getProducedFrames();
    for (int i = 0; i < 4; ++i) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "resume cushion publish failed in drain-resume zero-skew test");
      srcFrame += kPeriod;
    }
    waitProducedAtLeast(producedBefore + 3ULL * kPeriod,
                        "Timed out waiting for resume cushion blocks in drain-resume zero-skew test");
  }

  for (int p = 0; p < 500; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed, true);
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "post-drain publish failed in drain-resume zero-skew test");
    srcFrame += kPeriod;
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    waitProducedAtLeast((std::max)(producedBefore + kPeriod, writtenNow + kPeriod),
                        "Timed out waiting for post-drain block in drain-resume zero-skew test");
  }

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t resetsAfter = parseJsonUint64(finalStats, "clockResets");
  const uint64_t finalSilence = parseJsonUint64(finalStats, "silenceFrames");
  const uint64_t sincFrames = parseJsonUint64(finalStats, "sincResampledFrames");
  const double finalPpm = parseJsonDouble(finalStats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  nsp_wasapi_close(ctx);

  std::cout << "[WASAPI Drain-Resume 0ppm] drainSimMs=" << drainSimMs << " drainPeriods=" << drainPeriods
            << " resets=" << resetsBefore << "->" << resetsAfter << " clockPpm=" << finalPpm
            << " silenceFrames=" << finalSilence << " sincFrames=" << sincFrames << " rtAllocs=" << rtAllocs << "\n";

  expect(resetsAfter > resetsBefore, "Expected clockServo.Resets() to increment on drain-resume");
  expect(std::fabs(finalPpm) <= 0.01, "Expected clockPpm within 0.00 +- 0.01 ppm after drain-resume");
  expect(finalSilence == 0, "Expected silenceFrames == 0 across drain and post-resume playback");
  expect(sincFrames == 0, "Expected sincResampledFrames == 0 across drain-resume on 0 ppm 48 kHz endpoint");
  expect(rtAllocs == 0, "Expected zero RT allocations in drain-resume zero-skew test");
}

// Deterministic skewed-clock drain-resume test (+50 ppm):
// Verify a short (< 250 ms) partial-tail drain followed by immediate resume preserves learned clockPpm
// without a +2000 ppm spike or post-resume underruns.
void testDrainResumePartialTailSkewed(double skewPpm) {
  auto& cfg = wasapi_mock::config();
  cfg.reset();
  cfg.sampleRate = 48000;
  cfg.periodFrames = 480;
  cfg.bufferFrames = 960;
  cfg.skewPpm = skewPpm;
  cfg.fastSimMode = true;
  cfg.capturePcm = false;
  cfg.simPeriodBudget.store(0, std::memory_order_release);

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 480);
  expect(ctx != nullptr, "open_v2 failed for skewed drain-resume test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t srcFrame = 0;
  constexpr uint32_t kPeriod = 480;
  constexpr uint32_t kTailFrames = 128;
  constexpr uint64_t kCushionFrames = kPeriod * 8ULL;
  const double expectedClockPpm = -skewPpm;

  auto getProducedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "unityBypassFrames") + parseJsonUint64(stats, "sincResampledFrames");
  };

  auto getConsumedFrames = [&]() -> uint64_t {
    const std::string stats = getStatsJson(ctx);
    return parseJsonUint64(stats, "writtenFrames") + parseJsonUint64(stats, "silenceFrames");
  };

  auto waitResamplerIdle = [&](uint64_t minIdle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (cfg.resamplerIdleSeq.load(std::memory_order_acquire) < minIdle &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.resamplerIdleSeq.load(std::memory_order_acquire) >= minIdle,
           "Timed out waiting for resampler idle in skewed drain-resume test");
  };

  auto waitProducedAtLeast = [&](uint64_t minProduced, const char* errMsg) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (getProducedFrames() < minProduced && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(getProducedFrames() >= minProduced, errMsg);
  };

  auto stepOnePeriod = [&](uint64_t targetPeriod, bool requireFullConsumed) {
    const uint64_t prevReleases = cfg.releaseBufferCalls.load(std::memory_order_acquire);
    const uint64_t prevConsumed = getConsumedFrames();
    cfg.grantSimPeriods(1);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((cfg.simPeriodsCompleted.load(std::memory_order_acquire) < targetPeriod ||
            cfg.releaseBufferCalls.load(std::memory_order_acquire) < prevReleases + 1 ||
            (requireFullConsumed && getConsumedFrames() < prevConsumed + kPeriod)) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    expect(cfg.simPeriodsCompleted.load(std::memory_order_acquire) >= targetPeriod &&
               cfg.releaseBufferCalls.load(std::memory_order_acquire) >= prevReleases + 1 &&
               (!requireFullConsumed || getConsumedFrames() >= prevConsumed + kPeriod),
           "Timed out waiting for simulated period in skewed drain-resume test");
  };

  for (uint64_t i = 0; i < 8; ++i) {
    fillSineBlock(block, srcFrame, kPeriod);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
           "preroll publish failed in skewed drain-resume test");
    srcFrame += kPeriod;
  }

  const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while ((!cfg.deviceStarted.load(std::memory_order_acquire) ||
          cfg.releaseBufferCalls.load(std::memory_order_acquire) < 1) &&
         std::chrono::steady_clock::now() < startDeadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(cfg.deviceStarted.load(std::memory_order_acquire) &&
             cfg.releaseBufferCalls.load(std::memory_order_acquire) >= 1,
         "Device did not start in skewed drain-resume test");
  const uint64_t writtenAtStart = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
  waitProducedAtLeast(writtenAtStart + kPeriod * 4ULL,
                      "Timed out waiting for preroll cushion frames in skewed drain-resume test");

  const uint64_t simStartNs = cfg.simQpcNs.load(std::memory_order_acquire);
  uint64_t completed = 0;

  // Phase 1: Converge to true clock skew over 10 simulated seconds (1000 periods).
  for (uint64_t p = 0; p < 1000; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed, true);
    const uint64_t elapsedSimNs = cfg.simQpcNs.load(std::memory_order_acquire) - simStartNs;
    const uint64_t targetSrcFrames =
        static_cast<uint64_t>(static_cast<double>(elapsedSimNs) * kSourceRate / 1e9) + kCushionFrames;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "phase 1 publish failed in skewed drain-resume test");
      srcFrame += kPeriod;
      published = true;
    }
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    const uint64_t minProduced =
        published ? (std::max)(producedBefore + kPeriod - 8ULL, writtenNow + kPeriod * 4ULL)
                  : (writtenNow + kPeriod * 4ULL);
    waitProducedAtLeast(minProduced, "Timed out waiting for phase 1 frames in skewed drain-resume test");
  }

  const std::string statsBeforeDrain = getStatsJson(ctx);
  const double ppmBeforeDrain = parseJsonDouble(statsBeforeDrain, "clockPpm");
  const uint64_t resetsBefore = parseJsonUint64(statsBeforeDrain, "clockResets");
  expect(parseJsonUint64(statsBeforeDrain, "silenceFrames") == 0,
         "Unexpected pre-drain silence in skewed drain-resume test");
  expect(std::fabs(ppmBeforeDrain - expectedClockPpm) <= 2.0,
         "Expected servo to converge before drain in skewed test, got ppm=" + std::to_string(ppmBeforeDrain));

  // Phase 2: Publish a 128-frame partial tail and execute a short (< 250 ms) drain.
  {
    const uint64_t prevIdle = cfg.resamplerIdleSeq.load(std::memory_order_acquire);
    fillSineBlock(block, srcFrame, kTailFrames);
    expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kTailFrames, 2, 0, &tokens, releaseCallback) == 0,
           "partial tail publish failed in skewed drain-resume test");
    srcFrame += kTailFrames;
    waitResamplerIdle(prevIdle + 1);
  }

  const uint64_t producedBeforeDrain = getProducedFrames();
  const uint64_t drainStartSimNs = cfg.simQpcNs.load(std::memory_order_acquire);
  std::atomic<bool> drainDone{false};
  int drainRc = -99;
  std::thread drainThread([&] {
    drainRc = nsp_wasapi_drain(ctx, 2000);
    drainDone.store(true, std::memory_order_release);
  });

  waitProducedAtLeast(producedBeforeDrain + 1,
                      "Timed out waiting for nsp_wasapi_drain to flush lookahead in skewed drain-resume test");

  uint64_t drainPeriods = 0;
  for (; drainPeriods < 24 && !drainDone.load(std::memory_order_acquire); ++drainPeriods) {
    stepOnePeriod(++completed, false);
    const auto settleDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (!drainDone.load(std::memory_order_acquire) &&
           parseJsonUint64(getStatsJson(ctx), "writtenFrames") >= getProducedFrames() &&
           std::chrono::steady_clock::now() < settleDeadline) {
      std::this_thread::yield();
    }
  }
  drainThread.join();

  const uint64_t drainSimMs = (cfg.simQpcNs.load(std::memory_order_acquire) - drainStartSimNs) / 1000000ULL;
  expect(drainRc == 0, "nsp_wasapi_drain failed in skewed drain-resume test");
  expect(drainSimMs < 250, "Expected short (< 250 ms) simulated drain in skewed test, got " + std::to_string(drainSimMs) + " ms");
  expect(parseJsonUint64(getStatsJson(ctx), "silenceFrames") == 0,
         "Expected silenceFrames == 0 after skewed partial-tail drain");

  // Phase 3: Immediately resume and run 5.0 s (500 periods), tracking peak |clockPpm|.
  const uint64_t resumeSimNs = cfg.simQpcNs.load(std::memory_order_acquire);
  const uint64_t resumeSrcBase = srcFrame;
  {
    const uint64_t writtenNow = parseJsonUint64(getStatsJson(ctx), "writtenFrames");
    for (uint64_t i = 0; i < 8; ++i) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "resume cushion publish failed in skewed drain-resume test");
      srcFrame += kPeriod;
    }
    waitProducedAtLeast(writtenNow + kPeriod * 4ULL,
                        "Timed out waiting for resume cushion frames in skewed drain-resume test");
  }

  double maxAbsPpm = 0.0;
  for (uint64_t p = 0; p < 500; ++p) {
    const uint64_t producedBefore = getProducedFrames();
    stepOnePeriod(++completed, true);
    const uint64_t elapsedResumeNs = cfg.simQpcNs.load(std::memory_order_acquire) - resumeSimNs;
    const uint64_t targetSrcFrames =
        resumeSrcBase + static_cast<uint64_t>(static_cast<double>(elapsedResumeNs) * kSourceRate / 1e9) +
        kCushionFrames;
    bool published = false;
    while (srcFrame < targetSrcFrames) {
      fillSineBlock(block, srcFrame, kPeriod);
      expect(nsp_wasapi_publish(ctx, srcFrame, block.data(), kPeriod, 2, 0, &tokens, releaseCallback) == 0,
             "phase 3 publish failed in skewed drain-resume test");
      srcFrame += kPeriod;
      published = true;
    }
    const std::string statsNow = getStatsJson(ctx);
    maxAbsPpm = (std::max)(maxAbsPpm, std::fabs(parseJsonDouble(statsNow, "clockPpm")));
    const uint64_t writtenNow = parseJsonUint64(statsNow, "writtenFrames");
    const uint64_t minProduced =
        published ? (std::max)(producedBefore + kPeriod - 8ULL, writtenNow + kPeriod * 4ULL)
                  : (writtenNow + kPeriod * 4ULL);
    waitProducedAtLeast(minProduced, "Timed out waiting for phase 3 frames in skewed drain-resume test");
  }

  const std::string finalStats = getStatsJson(ctx);
  const uint64_t resetsAfter = parseJsonUint64(finalStats, "clockResets");
  const uint64_t finalSilence = parseJsonUint64(finalStats, "silenceFrames");
  const uint64_t overflow = parseJsonUint64(finalStats, "overflow");
  const double finalPpm = parseJsonDouble(finalStats, "clockPpm");
  const uint64_t rtAllocs = wasapi_mock::g_rtAllocCount.load(std::memory_order_acquire);
  nsp_wasapi_close(ctx);

  std::cout << "[WASAPI Drain-Resume skew=" << skewPpm << "ppm] drainSimMs=" << drainSimMs
            << " ppmBefore=" << ppmBeforeDrain << " finalPpm=" << finalPpm << " maxAbsPpm=" << maxAbsPpm
            << " resets=" << resetsBefore << "->" << resetsAfter << " silenceFrames=" << finalSilence
            << " overflow=" << overflow << " rtAllocs=" << rtAllocs << "\n";

  expect(resetsAfter > resetsBefore, "Expected clockServo.Resets() to increment on skewed drain-resume");
  expect(maxAbsPpm < 100.0, "Expected no +2000 ppm spike after skewed drain-resume, got maxAbsPpm=" + std::to_string(maxAbsPpm));
  expect(std::fabs(finalPpm - expectedClockPpm) <= 3.0,
         "Expected learned clockPpm preserved across drain-resume, got " + std::to_string(finalPpm));
  expect(finalSilence == 0, "Expected zero silenceFrames across skewed drain-resume");
  expect(overflow == 0, "Expected zero overflow in skewed drain-resume test");
  expect(rtAllocs == 0, "Expected zero RT allocations in skewed drain-resume test");
}

}  // namespace

int main() {
  expect(nsp_wasapi_abi_version() == 1, "ABI version must remain 1");
  testPeriodBoundsAndUnsupportedFormat();
  testGapSilenceHeadroomPreservesUnreadAudio();
  testUnityBypass48kHz();
  testUnityBypassToSincTransitionMinimalPrefill(100.0);
  testUnityBypassToSincTransitionMinimalPrefill(-100.0);
  testFullUnderrun50msUnityBypass();
  testPartialUnderrunServoReanchor();
  testSkewedClockUnderrunRecovery(50.0);
  testSkewedClockUnderrunRecovery(-50.0);
  testDrainResumePartialTailZeroSkew();
  testDrainResumePartialTailSkewed(50.0);
  testSingleBlockDrain(128);
  testSingleBlockDrain(480);
  testUnderrunSmoothing(48000);
  testUnderrunSmoothing(44100);
  testDeviceInvalidationRecovery(FaultPoint::Padding, "GetCurrentPadding");
  testDeviceInvalidationRecovery(FaultPoint::GetBuffer, "GetBuffer");
  testDeviceInvalidationRecovery(FaultPoint::ReleaseBuffer, "ReleaseBuffer");
  testInt16TpdfAndSilence();
  testInt16PostRecoveryPartialBlockBoundary(true);
  testInt16PostRecoveryPartialBlockBoundary(false);
  testExclusiveTimeoutInjectionRecovery();

  // 60 simulated seconds across 44.1/48 kHz, 128/480 periods, +100/-100 ppm skew.
  for (uint32_t rate : {44100u, 48000u}) {
    for (uint32_t period : {128u, 480u}) {
      for (double skew : {100.0, -100.0}) {
        testSampleRateAndClockSkew(rate, period, skew);
      }
    }
  }

  // 10-second real-time lock-free RT render stress at 128-frame and 480-frame periods.
  testLockFreeRtRender(128);
  testLockFreeRtRender(480);

  std::cout << "ALL WASAPI POOL ACCEPTANCE TESTS PASSED\n";
  return 0;
}

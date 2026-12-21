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
  cfg.fastSimMode = false;
  cfg.capturePcm = true;

  void* ctx = nsp_wasapi_open_v2(L"{mock-endpoint}", 0, 128);
  expect(ctx != nullptr, "open_v2 failed for underrun test");

  TokenCounter tokens;
  std::vector<float> block;
  uint64_t frame = 0;

  // Publish ~40 ms of continuous sine wave (15 * 128 = 1920 frames).
  for (int i = 0; i < 15; ++i) {
    fillSineBlock(block, frame, 128);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 128, 2, 0, &tokens, releaseCallback) == 0, "publish failed");
    frame += 128;
  }

  // Wait until render starts and drains the buffer + experiences at least 10 ms of real underrun.
  std::this_thread::sleep_for(std::chrono::milliseconds(80));

  // Resume publishing for another ~40 ms so AudioGapRamp fades back in cleanly.
  for (int i = 0; i < 15; ++i) {
    fillSineBlock(block, frame, 128);
    expect(nsp_wasapi_publish(ctx, frame, block.data(), 128, 2, 0, &tokens, releaseCallback) == 0, "resume publish failed");
    frame += 128;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const std::string stats = getStatsJson(ctx);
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
    if (cur == 0.0 || prev == 0.0) {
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

  // Let steady playback run first.
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  expect(nsp_wasapi_state(ctx) == 1, "Expected running state before fault injection");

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

  // Let resumed playback run briefly to capture fade-in frames.
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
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

}  // namespace

int main() {
  expect(nsp_wasapi_abi_version() == 1, "ABI version must remain 1");
  testPeriodBoundsAndUnsupportedFormat();
  testSingleBlockDrain(128);
  testSingleBlockDrain(480);
  testUnderrunSmoothing(48000);
  testUnderrunSmoothing(44100);
  testDeviceInvalidationRecovery(FaultPoint::Padding, "GetCurrentPadding");
  testDeviceInvalidationRecovery(FaultPoint::GetBuffer, "GetBuffer");
  testDeviceInvalidationRecovery(FaultPoint::ReleaseBuffer, "ReleaseBuffer");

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

// SPDX-License-Identifier: Apache-2.0
// Bounded stereo shared/exclusive sink for Rust output-pool leases.
#ifdef NSP_WASAPI_MOCK_TEST
#include "wasapi_mock_platform.h"
#define NSP_WASAPI_EXPORT
#else
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <avrt.h>
#define NSP_WASAPI_EXPORT __declspec(dllexport)
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <thread>
#include "audio_gap_ramp.h"
#include "clock_sync.h"
#include "sinc_resampler.h"
#include "tpdf_dither.h"
#ifdef NSP_WASAPI_TRACE
#include "wasapi_trace.h"
#endif

namespace {
constexpr UINT32 kSourceSampleRate = 48000;
constexpr UINT32 kMaxBlockFrames = 4096;
constexpr UINT32 kMinPeriodFrames = 128;
constexpr UINT32 kMaxPeriodFrames = 1920;
constexpr size_t kInputRingSlots = 64;
constexpr size_t kInputRingMask = kInputRingSlots - 1;
constexpr size_t kSrcHistoryFrames = 16384;
constexpr size_t kSrcHistoryMask = kSrcHistoryFrames - 1;
constexpr size_t kRenderRingFrames = 16384;
constexpr size_t kRenderRingMask = kRenderRingFrames - 1;
constexpr unsigned kMaxRecoveryAttempts = 8;

enum class PoolState : UINT32 {
  starting = 0,
  running = 1,
  recovering = 2,
  faulted = 3,
  stopped = 4,
};

const char* stateName(UINT32 state) noexcept {
  switch (static_cast<PoolState>(state)) {
    case PoolState::starting: return "starting";
    case PoolState::running: return "running";
    case PoolState::recovering: return "recovering";
    case PoolState::faulted: return "faulted";
    case PoolState::stopped: return "stopped";
    default: return "faulted";
  }
}

bool isRecoverableError(HRESULT hr) noexcept {
  return hr == AUDCLNT_E_DEVICE_INVALIDATED ||
         hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
         hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
         hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

UINT64 queryQpcNs() noexcept {
  LARGE_INTEGER freq{}, counter{};
  if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
  if (!QueryPerformanceCounter(&counter) || counter.QuadPart <= 0) return 0;
  const uint64_t ticks = static_cast<uint64_t>(counter.QuadPart);
  const uint64_t hz = static_cast<uint64_t>(freq.QuadPart);
  const uint64_t sec = ticks / hz;
  const uint64_t rem = ticks % hz;
  return sec * 1000000000ULL + (rem * 1000000000ULL) / hz;
}

struct InputBlock {
  std::array<float, kMaxBlockFrames * 2> pcm{};
  UINT32 frames = 0;
  UINT64 first = 0;
};

// Bounded lock-free SPSC ring of 48 kHz stereo input blocks (publisher -> resampler worker).
struct InputBlockRing {
  std::array<InputBlock, kInputRingSlots> slots{};
  alignas(64) std::atomic<uint64_t> head{0};
  alignas(64) std::atomic<uint64_t> tail{0};

  uint64_t available() const noexcept {
    const uint64_t h = head.load(std::memory_order_acquire);
    const uint64_t t = tail.load(std::memory_order_acquire);
    return h >= t ? h - t : 0;
  }

  bool push(UINT64 first, const float* pcm, UINT32 frames) noexcept {
    const uint64_t h = head.load(std::memory_order_relaxed);
    const uint64_t t = tail.load(std::memory_order_acquire);
    if (h - t >= kInputRingSlots) return false;
    auto& slot = slots[h & kInputRingMask];
    std::memcpy(slot.pcm.data(), pcm, static_cast<size_t>(frames) * 2 * sizeof(float));
    slot.frames = frames;
    slot.first = first;
    head.store(h + 1, std::memory_order_release);
    return true;
  }

  const InputBlock* peek() const noexcept {
    const uint64_t t = tail.load(std::memory_order_relaxed);
    const uint64_t h = head.load(std::memory_order_acquire);
    if (t == h) return nullptr;
    return &slots[t & kInputRingMask];
  }

  void consume() noexcept {
    const uint64_t t = tail.load(std::memory_order_relaxed);
    tail.store(t + 1, std::memory_order_release);
  }
};

// Bounded lock-free SPSC stereo PCM ring (resampler worker -> MMCSS Pro Audio render thread).
// Zero locks, zero dynamic allocations.
struct RenderPcmRing {
  std::array<float, kRenderRingFrames * 2> pcm{};
  std::array<double, kRenderRingFrames> srcPos{};
  alignas(64) std::atomic<uint64_t> writePos{0};
  alignas(64) std::atomic<uint64_t> readPos{0};

  uint64_t available() const noexcept {
    const uint64_t w = writePos.load(std::memory_order_acquire);
    const uint64_t r = readPos.load(std::memory_order_acquire);
    return w >= r ? w - r : 0;
  }

  uint64_t freeSpace() const noexcept {
    const uint64_t avail = available();
    return avail < kRenderRingFrames ? kRenderRingFrames - avail : 0;
  }

  bool push(float left, float right, double sourcePosition) noexcept {
    const uint64_t w = writePos.load(std::memory_order_relaxed);
    const uint64_t r = readPos.load(std::memory_order_acquire);
    if (w - r >= kRenderRingFrames) return false;
    const size_t idx = static_cast<size_t>(w & kRenderRingMask);
    pcm[idx * 2] = left;
    pcm[idx * 2 + 1] = right;
    srcPos[idx] = sourcePosition;
    writePos.store(w + 1, std::memory_order_release);
    return true;
  }

  bool pop(float& left, float& right, double& sourcePosition) noexcept {
    const uint64_t r = readPos.load(std::memory_order_relaxed);
    const uint64_t w = writePos.load(std::memory_order_acquire);
    if (r == w) return false;
    const size_t idx = static_cast<size_t>(r & kRenderRingMask);
    left = pcm[idx * 2];
    right = pcm[idx * 2 + 1];
    sourcePosition = srcPos[idx];
    readPos.store(r + 1, std::memory_order_release);
    return true;
  }

  // Called only by consumer thread when resetting outside the active render loop.
  void clearConsumer() noexcept {
    const uint64_t w = writePos.load(std::memory_order_acquire);
    readPos.store(w, std::memory_order_release);
  }
};

// Pre-allocated circular source history owned exclusively by the resampler worker thread.
struct SourceHistory {
  std::array<float, kSrcHistoryFrames * 2> data{};
  uint64_t base = 0;
  uint64_t end = 0;

  void reset() noexcept {
    base = 0;
    end = 0;
  }

  void appendFrames(const float* interleaved, uint32_t frames) noexcept {
    for (uint32_t i = 0; i < frames; ++i) {
      const size_t idx = static_cast<size_t>(end & kSrcHistoryMask);
      data[idx * 2] = interleaved[i * 2];
      data[idx * 2 + 1] = interleaved[i * 2 + 1];
      ++end;
    }
    if (end - base > kSrcHistoryFrames) {
      base = end - kSrcHistoryFrames;
    }
  }

  void appendSilence(uint32_t frames) noexcept {
    for (uint32_t i = 0; i < frames; ++i) {
      const size_t idx = static_cast<size_t>(end & kSrcHistoryMask);
      data[idx * 2] = 0.f;
      data[idx * 2 + 1] = 0.f;
      ++end;
    }
    if (end - base > kSrcHistoryFrames) {
      base = end - kSrcHistoryFrames;
    }
  }

  const float* frame(int64_t f) const noexcept {
    if (f < 0) return nullptr;
    const uint64_t uf = static_cast<uint64_t>(f);
    if (uf < base || uf >= end) return nullptr;
    return &data[static_cast<size_t>(uf & kSrcHistoryMask) * 2];
  }
};

struct EndpointHandles {
  IMMDeviceEnumerator* enumerator = nullptr;
  IMMDevice* device = nullptr;
  IAudioClient* client = nullptr;
  IAudioRenderClient* render = nullptr;
  IAudioClock* clock = nullptr;
  UINT64 clockFreq = 0;
  UINT32 capacity = 0;
  UINT32 sampleRate = kSourceSampleRate;
  UINT32 bits = 32;
  UINT32 validBits = 32;
  bool isFloat = true;
  REFERENCE_TIME devicePeriod = 0;
  REFERENCE_TIME streamLatency = 0;

  void releaseAll(bool started) noexcept {
    if (started && client) client->Stop();
    if (clock) { clock->Release(); clock = nullptr; }
    if (render) { render->Release(); render = nullptr; }
    if (client) { client->Release(); client = nullptr; }
    if (device) { device->Release(); device = nullptr; }
    if (enumerator) { enumerator->Release(); enumerator = nullptr; }
    clockFreq = 0;
    capacity = 0;
  }
};
}  // namespace

using Release = void (*)(void*);

struct WasapiPool {
  std::wstring endpoint;
  bool exclusive = false;
  UINT32 requestedPeriodFrames = 480;

  std::atomic<UINT32> deviceFrames{0};
  std::atomic<UINT32> deviceBits{32};
  std::atomic<UINT32> validBits{32};
  std::atomic<bool> deviceFloat{true};
  std::atomic<UINT32> endpointSampleRate{kSourceSampleRate};
  std::atomic<REFERENCE_TIME> devicePeriod{0};
  std::atomic<REFERENCE_TIME> streamLatency{0};

  // Per-channel TPDF dither state owned exclusively by the RT render thread (zero RT allocations).
  std::array<std::uint64_t, 2> ditherState{spatial::TpdfChannelSeed(0), spatial::TpdfChannelSeed(1)};
  spatial::AudioGapRamp gapRamp{};

  // Lock-free SPSC rings (zero mutexes).
  InputBlockRing inputRing{};
  RenderPcmRing renderRing{};

  // Owned exclusively by resampler worker thread.
  SourceHistory srcHistory{};
  spatial::ClockRateServo clockServo{};
  double srcCursor = 0.0;
  uint64_t expectedFirst = 0;
  bool hasFirstAnchor = false;
  uint64_t seenClockSeq = 0;
  uint64_t seenClockGapEpoch = 0;
  uint64_t resampledInputFramesCount = 0;
  std::atomic<uint64_t> resampledUpToInputFrames{0};
  std::atomic<uint64_t> committedRenderReadPos{0};
  std::atomic<uint64_t> continuityGaps{0};

  // Lock-free seqlock for clock observations (render thread -> resampler worker).
  alignas(64) std::atomic<uint64_t> clockSeq{0};
  std::atomic<uint64_t> clockNs{0};
  std::atomic<double> clockConsumed{0.0};
  std::atomic<uint64_t> clockGapEpoch{0};
  std::atomic<double> activeStep{1.0};

  // Cached servo stats for JSON reporting.
  std::atomic<double> reportedClockPpm{0.0};
  std::atomic<double> reportedClockPhaseMs{0.0};
  std::atomic<uint64_t> reportedClockResets{0};
  std::atomic<uint64_t> unityBypassFrames{0};
  std::atomic<uint64_t> sincResampledFrames{0};

  // Synchronization events (no std::mutex / std::condition_variable).
  HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE initEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE inputReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE inputSpaceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE renderReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  HANDLE drainEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  std::thread renderThread;
  std::thread resamplerThread;

  std::atomic<bool> draining{false};
  std::atomic<uint64_t> resetRequested{0};
  std::atomic<uint64_t> resetAck{0};

  std::atomic<UINT32> state{static_cast<UINT32>(PoolState::starting)};
  std::atomic<HRESULT> error{S_OK};
  std::atomic<HRESULT> lastRecoverableError{S_OK};
  std::atomic<UINT64> recoveries{0};
  std::atomic<UINT64> received{0}, released{0}, written{0}, silence{0}, blocks{0}, overflow{0}, highWater{0};
  std::atomic<UINT32> phase{0}, stallPhase{0};

#ifdef NSP_WASAPI_TRACE
  wasapi_trace::Trace trace;
#endif

  // Only the host control thread uses these. The device writer never calls COM for volume.
  IAudioEndpointVolume* volume = nullptr;
  bool volumeInitialized = false, volumeCom = false;
  float volumeMaxDb = 0;

  explicit WasapiPool(const wchar_t* id, bool x = false, UINT32 period = 480)
      : endpoint(id), exclusive(x), requestedPeriodFrames(period) {
#ifdef NSP_WASAPI_TRACE
    trace.open();
#endif
  }

  ~WasapiPool() {
    if (stop) SetEvent(stop);
    if (inputReadyEvent) SetEvent(inputReadyEvent);
    if (inputSpaceEvent) SetEvent(inputSpaceEvent);
    if (renderReadyEvent) SetEvent(renderReadyEvent);
    if (drainEvent) SetEvent(drainEvent);
    if (resamplerThread.joinable()) resamplerThread.join();
    if (renderThread.joinable()) renderThread.join();
    if (drainEvent) CloseHandle(drainEvent);
    if (renderReadyEvent) CloseHandle(renderReadyEvent);
    if (inputSpaceEvent) CloseHandle(inputSpaceEvent);
    if (inputReadyEvent) CloseHandle(inputReadyEvent);
    if (initEvent) CloseHandle(initEvent);
    if (stop) CloseHandle(stop);
    if (volume) volume->Release();
    if (volumeCom) CoUninitialize();
  }

  bool handlesValid() const noexcept {
    return stop && initEvent && inputReadyEvent && inputSpaceEvent && renderReadyEvent && drainEvent;
  }

  bool isFaulted() const noexcept {
    return state.load(std::memory_order_acquire) == static_cast<UINT32>(PoolState::faulted) ||
           FAILED(error.load(std::memory_order_acquire));
  }

  void clearDraining() noexcept {
    if (draining.exchange(false, std::memory_order_acq_rel)) {
      clockGapEpoch.fetch_add(1, std::memory_order_release);
    }
  }

  double hardwareVolumeDb() {
    const double unavailable = std::numeric_limits<double>::quiet_NaN();
    if (!volumeInitialized) {
      volumeInitialized = true;
      const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      volumeCom = SUCCEEDED(co);
      if (!volumeCom && co != RPC_E_CHANGED_MODE) return unavailable;
      IMMDeviceEnumerator* e = nullptr;
      IMMDevice* d = nullptr;
      IAudioEndpointVolume* candidate = nullptr;
      DWORD mask = 0;
      float minimum = 0, step = 0;
      HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e));
      if (SUCCEEDED(hr)) hr = e->GetDevice(endpoint.c_str(), &d);
      if (SUCCEEDED(hr)) hr = d->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&candidate);
      if (SUCCEEDED(hr)) hr = candidate->QueryHardwareSupport(&mask);
      if (SUCCEEDED(hr) && (mask & ENDPOINT_HARDWARE_SUPPORT_VOLUME) &&
          SUCCEEDED(candidate->GetVolumeRange(&minimum, &volumeMaxDb, &step))) {
        volume = candidate;
      } else if (candidate) {
        candidate->Release();
      }
      if (d) d->Release();
      if (e) e->Release();
    }
    float level = 0;
    if (!volume || FAILED(volume->GetMasterVolumeLevel(&level)) || !std::isfinite(level)) return unavailable;
    return (std::min)(0., double(level) - volumeMaxDb);
  }

  HRESULT openEndpoint(EndpointHandles& ep, HANDLE event) {
    ep.releaseAll(false);
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&ep.enumerator));
    if (SUCCEEDED(hr)) hr = ep.enumerator->GetDevice(endpoint.c_str(), &ep.device);
    if (SUCCEEDED(hr)) hr = ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ep.client);

    WAVEFORMATEXTENSIBLE selected{};
    if (SUCCEEDED(hr) && exclusive) {
      REFERENCE_TIME minimum = 0;
      hr = ep.client->GetDevicePeriod(&ep.devicePeriod, &minimum);
      if (SUCCEEDED(hr)) {
        hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        const UINT32 bits[] = {32, 32, 32, 24, 16};
        const UINT32 valid[] = {32, 24, 32, 24, 16};
        for (UINT32 i = 0; i < 5; i++) {
          WAVEFORMATEXTENSIBLE candidate{};
          auto& fmt = candidate.Format;
          fmt.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
          fmt.nChannels = 2;
          fmt.nSamplesPerSec = kSourceSampleRate;
          fmt.wBitsPerSample = (WORD)bits[i];
          fmt.nBlockAlign = (WORD)(2 * bits[i] / 8);
          fmt.nAvgBytesPerSec = kSourceSampleRate * fmt.nBlockAlign;
          fmt.cbSize = 22;
          candidate.Samples.wValidBitsPerSample = (WORD)valid[i];
          candidate.dwChannelMask = 3;
          candidate.SubFormat = {(DWORD)(i == 0 ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM),
                                 0, 0x10, {0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71}};
          if (ep.client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &fmt, nullptr) == S_OK) {
            selected = candidate;
            ep.bits = bits[i];
            ep.validBits = valid[i];
            ep.isFloat = (i == 0);
            ep.sampleRate = kSourceSampleRate;
            hr = S_OK;
            break;
          }
        }
      }
      if (SUCCEEDED(hr)) {
        REFERENCE_TIME period = (std::max)(minimum, (REFERENCE_TIME)llround(requestedPeriodFrames * 10000000.0 / kSourceSampleRate));
        hr = ep.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &selected.Format, nullptr);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
          UINT32 aligned = 0;
          hr = ep.client->GetBufferSize(&aligned);
          if (SUCCEEDED(hr)) {
            period = (REFERENCE_TIME)llround(aligned * 10000000.0 / kSourceSampleRate);
            ep.client->Release();
            ep.client = nullptr;
            hr = ep.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ep.client);
            if (SUCCEEDED(hr)) {
              hr = ep.client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period, &selected.Format, nullptr);
            }
          }
        }
        ep.devicePeriod = period;
      }
    }

    WAVEFORMATEX* f = nullptr;
    if (SUCCEEDED(hr) && !exclusive) hr = ep.client->GetMixFormat(&f);
    if (SUCCEEDED(hr) && !exclusive) {
      const bool floating = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                            (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                             reinterpret_cast<WAVEFORMATEXTENSIBLE*>(f)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT);
      const bool supportedRate = (f->nSamplesPerSec == 44100 || f->nSamplesPerSec == 48000);
      if (f->nChannels != 2 || !supportedRate || f->wBitsPerSample != 32 || !floating) {
        hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
      } else {
        ep.sampleRate = f->nSamplesPerSec;
        ep.bits = 32;
        ep.validBits = 32;
        ep.isFloat = true;
      }
    }
    if (SUCCEEDED(hr) && !exclusive) {
      hr = ep.client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0, f, nullptr);
    }
    if (f) CoTaskMemFree(f);
    if (SUCCEEDED(hr)) hr = ep.client->SetEventHandle(event);
    if (SUCCEEDED(hr)) hr = ep.client->GetBufferSize(&ep.capacity);
    if (SUCCEEDED(hr)) {
      if (ep.capacity == 0 || ep.capacity > kMaxBlockFrames) {
        hr = AUDCLNT_E_BUFFER_SIZE_ERROR;
      } else {
        ep.client->GetStreamLatency(&ep.streamLatency);
      }
    }
    if (SUCCEEDED(hr)) hr = ep.client->GetService(IID_PPV_ARGS(&ep.render));
    if (SUCCEEDED(hr)) {
      HRESULT clockHr = ep.client->GetService(IID_PPV_ARGS(&ep.clock));
      if (SUCCEEDED(clockHr) && ep.clock) {
        if (FAILED(ep.clock->GetFrequency(&ep.clockFreq)) || ep.clockFreq == 0) {
          ep.clock->Release();
          ep.clock = nullptr;
          ep.clockFreq = 0;
        }
      }
    }
    if (SUCCEEDED(hr)) {
      deviceFrames.store(ep.capacity, std::memory_order_release);
      deviceBits.store(ep.bits, std::memory_order_release);
      validBits.store(ep.validBits, std::memory_order_release);
      deviceFloat.store(ep.isFloat, std::memory_order_release);
      endpointSampleRate.store(ep.sampleRate, std::memory_order_release);
      devicePeriod.store(ep.devicePeriod, std::memory_order_release);
      streamLatency.store(ep.streamLatency, std::memory_order_release);
    } else {
      ep.releaseAll(false);
    }
    return hr;
  }

  void resamplerRun() {
    while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
      // Handle recovery reset requests from render thread (outside active RT loop).
      const uint64_t req = resetRequested.load(std::memory_order_acquire);
      if (req != resetAck.load(std::memory_order_relaxed)) {
        clockServo.Reset();
        seenClockSeq = clockSeq.load(std::memory_order_acquire);
        seenClockGapEpoch = clockGapEpoch.load(std::memory_order_acquire);
        reportedClockPpm.store(0.0, std::memory_order_relaxed);
        reportedClockPhaseMs.store(0.0, std::memory_order_relaxed);
        reportedClockResets.store(clockServo.Resets(), std::memory_order_relaxed);
        srcHistory.reset();
        srcCursor = 0.0;
        resetAck.store(req, std::memory_order_release);
      }

      // 1. Drain available 48 kHz input blocks from lock-free InputBlockRing into SourceHistory.
      bool ingested = false;
      while (const InputBlock* blk = inputRing.peek()) {
        // Leave headroom in circular source history for sinc filter lookback,
        // including any gap silence that will be appended before this block.
        const uint64_t unreadSrc = (srcHistory.end > static_cast<uint64_t>(srcCursor))
                                       ? (srcHistory.end - static_cast<uint64_t>(srcCursor))
                                       : 0;
        uint64_t pendingGapFrames = 0;
        if (hasFirstAnchor && blk->first > expectedFirst) {
          const uint64_t gap = blk->first - expectedFirst;
          if (gap <= kMaxBlockFrames) {
            pendingGapFrames = gap;
          }
        }
        if (unreadSrc + pendingGapFrames + blk->frames + 512 >= kSrcHistoryFrames) break;

        if (!hasFirstAnchor) {
          expectedFirst = blk->first;
          hasFirstAnchor = true;
        } else if (blk->first > expectedFirst) {
          const uint64_t gap = blk->first - expectedFirst;
          continuityGaps.fetch_add(1, std::memory_order_relaxed);
          if (gap <= kMaxBlockFrames) {
            srcHistory.appendSilence(static_cast<uint32_t>(gap));
          } else {
            // Large jump: realign continuity anchor without unbounded padding.
            expectedFirst = blk->first;
          }
        } else if (blk->first < expectedFirst) {
          if (blk->first == 0) {
            // Stream restarted from frame 0.
            expectedFirst = 0;
          } else {
            const uint64_t overlap = expectedFirst - blk->first;
            if (overlap >= blk->frames) {
              resampledInputFramesCount += blk->frames;
              inputRing.consume();
#ifdef NSP_WASAPI_MOCK_TEST
              wasapi_mock::notifyInputConsumed();
#endif
              SetEvent(inputSpaceEvent);
              ingested = true;
              continue;
            }
            const uint32_t skip = static_cast<uint32_t>(overlap);
            const uint32_t keep = blk->frames - skip;
            srcHistory.appendFrames(blk->pcm.data() + static_cast<size_t>(skip) * 2, keep);
            expectedFirst = blk->first + blk->frames;
            resampledInputFramesCount += blk->frames;
            inputRing.consume();
#ifdef NSP_WASAPI_MOCK_TEST
            wasapi_mock::notifyInputConsumed();
#endif
            SetEvent(inputSpaceEvent);
            ingested = true;
            continue;
          }
        }

        srcHistory.appendFrames(blk->pcm.data(), blk->frames);
        expectedFirst = blk->first + blk->frames;
        resampledInputFramesCount += blk->frames;
        inputRing.consume();
#ifdef NSP_WASAPI_MOCK_TEST
        wasapi_mock::notifyInputConsumed();
#endif
        SetEvent(inputSpaceEvent);
        ingested = true;
      }

      // 2. Read latest lock-free clock observation from render thread and update ClockRateServo.
      const uint64_t gapEpoch = clockGapEpoch.load(std::memory_order_acquire);
      if (gapEpoch != seenClockGapEpoch) {
        clockServo.MarkDiscontinuity();
        seenClockGapEpoch = gapEpoch;
        seenClockSeq = clockSeq.load(std::memory_order_acquire);
        reportedClockPpm.store(clockServo.Ppm(), std::memory_order_relaxed);
        reportedClockPhaseMs.store(clockServo.PhaseMs(), std::memory_order_relaxed);
        reportedClockResets.store(clockServo.Resets(), std::memory_order_relaxed);
      } else {
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
          const uint64_t seq = clockSeq.load(std::memory_order_acquire);
          if (seq & 1ULL) continue;
          const uint64_t ns = clockNs.load(std::memory_order_relaxed);
          const double consumed = clockConsumed.load(std::memory_order_relaxed);
          if (seq != clockSeq.load(std::memory_order_acquire)) continue;
          const uint64_t latestGapEpoch = clockGapEpoch.load(std::memory_order_acquire);
          if (latestGapEpoch != gapEpoch) {
            clockServo.MarkDiscontinuity();
            seenClockGapEpoch = latestGapEpoch;
            seenClockSeq = clockSeq.load(std::memory_order_acquire);
            reportedClockPpm.store(clockServo.Ppm(), std::memory_order_relaxed);
            reportedClockPhaseMs.store(clockServo.PhaseMs(), std::memory_order_relaxed);
            reportedClockResets.store(clockServo.Resets(), std::memory_order_relaxed);
            break;
          }
          if (seq != seenClockSeq && ns > 0) {
            clockServo.Observe(ns, consumed);
            seenClockSeq = seq;
            reportedClockPpm.store(clockServo.Ppm(), std::memory_order_relaxed);
            reportedClockPhaseMs.store(clockServo.PhaseMs(), std::memory_order_relaxed);
            reportedClockResets.store(clockServo.Resets(), std::memory_order_relaxed);
          }
          break;
        }
      }

      const UINT32 curState = state.load(std::memory_order_acquire);
      if (curState == static_cast<UINT32>(PoolState::recovering)) {
        // While recovering, discard stale pre-recovery history so publisher stays unblocked
        // and no stale pre-recovery audio bleeds into the first post-recovery block.
        srcHistory.reset();
        srcCursor = 0.0;
        if (inputRing.available() == 0) {
          resampledUpToInputFrames.store(resampledInputFramesCount, std::memory_order_release);
        }
        HANDLE waits[]{stop, inputReadyEvent};
        WaitForMultipleObjects(2, waits, FALSE, 5);
        continue;
      }
      if (curState == static_cast<UINT32>(PoolState::faulted) ||
          curState == static_cast<UINT32>(PoolState::stopped)) {
        break;
      }

      // 3. Resample 48 kHz -> endpointSampleRate with HighQualitySinc + ClockRateServo.
      const UINT32 outRate = endpointSampleRate.load(std::memory_order_acquire);
      const double step = (static_cast<double>(kSourceSampleRate) / static_cast<double>(outRate)) * clockServo.Ratio();
      activeStep.store(step, std::memory_order_relaxed);

      const bool isDraining = draining.load(std::memory_order_acquire) && inputRing.available() == 0;
      const unsigned radius = spatial::HighQualitySinc::Radius(step);
      const UINT32 cap = deviceFrames.load(std::memory_order_acquire);
      const uint64_t targetFill = std::clamp<uint64_t>(
          static_cast<uint64_t>((std::max)(cap, requestedPeriodFrames)) * 3ULL,
          1024ULL,
          8192ULL);

      bool produced = false;
      std::array<float, 2> outFrame{};
      while (renderRing.available() < targetFill || isDraining) {
        if (renderRing.freeSpace() == 0) break;
        if (srcCursor >= static_cast<double>(srcHistory.end)) break;
        const bool unityBypass =
            (outRate == kSourceSampleRate) && (step == 1.0) && (std::floor(srcCursor) == srcCursor);
        // Reserve sinc lookahead for the full ClockRateServo positive range (ratio <= 1.002)
        // so switching from 48 kHz unity bypass to HighQualitySinc on the first non-zero clock
        // correction never starves the active period during non-draining playback.
        const unsigned requiredLookahead =
            unityBypass ? spatial::HighQualitySinc::Radius(1.002) : radius;
        if (!isDraining &&
            srcCursor + static_cast<double>(requiredLookahead) >= static_cast<double>(srcHistory.end)) {
          break;
        }

        if (unityBypass) {
          if (const float* srcFrame = srcHistory.frame(static_cast<std::int64_t>(srcCursor))) {
            outFrame[0] = srcFrame[0];
            outFrame[1] = srcFrame[1];
          } else {
            outFrame[0] = 0.f;
            outFrame[1] = 0.f;
          }
        } else {
          spatial::HighQualitySinc::SampleRing(
              srcCursor,
              step,
              2,
              srcHistory.data.data(),
              kSrcHistoryFrames,
              static_cast<std::int64_t>(srcHistory.base),
              static_cast<std::int64_t>(srcHistory.end),
              std::span<float>(outFrame.data(), 2));
        }

        const double nextCursor = srcCursor + step;
        if (!renderRing.push(outFrame[0], outFrame[1], nextCursor)) break;
        if (unityBypass) {
          unityBypassFrames.fetch_add(1, std::memory_order_relaxed);
        } else {
          sincResampledFrames.fetch_add(1, std::memory_order_relaxed);
        }
        srcCursor = nextCursor;
        produced = true;
      }

      if (produced) {
        SetEvent(renderReadyEvent);
      }

      if (inputRing.available() == 0 && srcCursor >= static_cast<double>(srcHistory.end)) {
        resampledUpToInputFrames.store(resampledInputFramesCount, std::memory_order_release);
        if (isDraining) {
          SetEvent(renderReadyEvent);
          if (renderRing.available() == 0) {
            SetEvent(drainEvent);
          }
        }
      }

      if (!ingested && !produced) {
#ifdef NSP_WASAPI_MOCK_TEST
        wasapi_mock::notifyResamplerIdle();
#endif
        HANDLE waits[]{stop, inputReadyEvent};
        WaitForMultipleObjects(2, waits, FALSE, 2);
      }
    }
  }

  void run() {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HRESULT hr = co;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE mmcss = nullptr;
    EndpointHandles ep{};
    bool initialOpenSignaled = false;
    bool recoveredAtLeastOnce = false;
    bool endpointOpen = false;

    if (SUCCEEDED(hr) && !event) hr = HRESULT_FROM_WIN32(GetLastError());
    if (SUCCEEDED(hr)) {
      DWORD task = 0;
      mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
      if (!mmcss) hr = E_FAIL;
    }
#ifdef NSP_WASAPI_TRACE
    trace.mark(wasapi_trace::scheduling, 3, mmcss != nullptr, 0);
    UINT64 deviceCursor = 0;
#endif

    // Outer lifecycle loop: open -> active RT render loop -> teardown / bounded recovery.
    while (SUCCEEDED(hr) && WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
      if (!endpointOpen) {
        hr = openEndpoint(ep, event);
        endpointOpen = SUCCEEDED(hr);
      }
      if (!initialOpenSignaled) {
        error.store(hr, std::memory_order_release);
        state.store(SUCCEEDED(hr) ? static_cast<UINT32>(PoolState::running)
                                  : static_cast<UINT32>(PoolState::faulted),
                    std::memory_order_release);
        initialOpenSignaled = true;
        SetEvent(initEvent);
        if (FAILED(hr)) break;
      } else if (FAILED(hr)) {
        break;
      }

      // Reset gap ramp for the endpoint sample rate.
      // After a device recovery, prime it into the "was silent" state so the first
      // resumed frame fades in smoothly over 2 ms with zero step discontinuity.
      gapRamp.Reset(static_cast<double>(ep.sampleRate));
      if (recoveredAtLeastOnce) {
        float zeroFrame[2]{0.f, 0.f};
        gapRamp.Process(std::span<float>(zeroFrame, 2), true);
        gapRamp.Process(std::span<float>(zeroFrame, 2), false);
      }

      state.store(static_cast<UINT32>(PoolState::running), std::memory_order_release);
      error.store(S_OK, std::memory_order_release);

      bool started = false;
      bool clockAnchored = false;
      uint64_t seenRenderGapEpoch = clockGapEpoch.load(std::memory_order_acquire);
      UINT64 devPosOrigin = 0;
      uint64_t totalDeviceFramesWritten = 0;
      uint64_t writtenFramesAtAnchor = 0;
      double lastConsumedSrc = 0.0;
      const UINT32 capacity = ep.capacity;
      const UINT32 prerollFrames = (std::min)(capacity, requestedPeriodFrames * 2U);

      // Active MMCSS "Pro Audio" render loop:
      // ZERO std::mutex, ZERO condition variables, ZERO heap allocations, ZERO COM enumeration.
      while (SUCCEEDED(hr) && WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
        phase.store(1, std::memory_order_relaxed);
        if (!started) {
          const uint64_t avail = renderRing.available();
          const bool resamplerDone =
              inputRing.available() == 0 &&
              resampledUpToInputFrames.load(std::memory_order_acquire) >= received.load(std::memory_order_acquire);
          const bool drainNow = draining.load(std::memory_order_acquire) && resamplerDone && avail > 0;
          if (avail < prerollFrames && !drainNow) {
            HANDLE waits[]{stop, renderReadyEvent};
            WaitForMultipleObjects(2, waits, FALSE, 20);
            continue;
          }
        }
        if (started) {
          phase.store(2, std::memory_order_relaxed);
          HANDLE waits[]{stop, event};
          const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, exclusive ? 1000 : 5);
          if (wait == WAIT_OBJECT_0) break;
          if (exclusive && wait == WAIT_TIMEOUT) {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
          }
          if (wait != WAIT_OBJECT_0 + 1 && wait != WAIT_TIMEOUT) {
            hr = E_FAIL;
            break;
          }
        }

        phase.store(3, std::memory_order_relaxed);
        UINT32 padding = 0;
        if (!exclusive) {
          hr = ep.client->GetCurrentPadding(&padding);
          if (FAILED(hr)) break;
        }
        const UINT32 frames = capacity > padding ? capacity - padding : 0;
        if (!frames) continue;

#ifdef NSP_WASAPI_TRACE
        trace.mark(wasapi_trace::device_request, deviceCursor, frames, 0);
#endif
        phase.store(4, std::memory_order_relaxed);
        BYTE* bytes = nullptr;
        hr = ep.render->GetBuffer(frames, &bytes);
        if (FAILED(hr)) break;

        auto* floatOutput = ep.isFloat ? reinterpret_cast<float*>(bytes) : nullptr;
        UINT32 at = 0;
        phase.store(5, std::memory_order_relaxed);
        const bool isDrainingNow = draining.load(std::memory_order_acquire);

        for (UINT32 i = 0; i < frames; ++i) {
          float frame[2]{0.f, 0.f};
          double poppedSrc = lastConsumedSrc;
          const bool have = renderRing.pop(frame[0], frame[1], poppedSrc);
          if (have) {
            ++at;
            lastConsumedSrc = poppedSrc;
          }
          gapRamp.Process(std::span<float>(frame, 2), have);
          if (ep.isFloat) {
            floatOutput[i * 2] = frame[0];
            floatOutput[i * 2 + 1] = frame[1];
          } else {
            for (UINT32 c = 0; c < 2; ++c) {
              const UINT32 idx = i * 2 + c;
              const float sample = std::isfinite(frame[c]) ? std::clamp(frame[c], -1.f, 1.f) : 0.f;
              if (ep.bits == 16) {
                const bool activeSample = have || (sample != 0.f);
                const int16_t value = activeSample ? spatial::QuantizeInt16Tpdf(sample, ditherState[c]) : 0;
                std::memcpy(bytes + idx * 2, &value, 2);
              } else if (ep.validBits == 24) {
                int32_t value = (int32_t)llround((double)sample * 8388607.);
                if (ep.bits == 32) {
                  value = (int32_t)((int64_t)value * 256);
                  std::memcpy(bytes + idx * 4, &value, 4);
                } else {
                  uint32_t bits = (uint32_t)value;
                  bytes[idx * 3] = (BYTE)bits;
                  bytes[idx * 3 + 1] = (BYTE)(bits >> 8);
                  bytes[idx * 3 + 2] = (BYTE)(bits >> 16);
                }
              } else {
                int32_t value = (int32_t)llround((double)sample * 2147483647.);
                std::memcpy(bytes + idx * 4, &value, 4);
              }
            }
          }
        }

        if (at < frames) {
          if (!isDrainingNow) {
            silence.fetch_add(frames - at, std::memory_order_relaxed);
          }
          seenRenderGapEpoch = clockGapEpoch.fetch_add(1, std::memory_order_release) + 1;
          clockAnchored = false;
        }

        phase.store(6, std::memory_order_relaxed);
        hr = ep.render->ReleaseBuffer(frames, 0);
        if (FAILED(hr)) break;

#ifdef NSP_WASAPI_TRACE
        trace.mark(wasapi_trace::device_write, deviceCursor, written.load(std::memory_order_relaxed), at);
        deviceCursor += frames;
#endif
        written.fetch_add(at, std::memory_order_release);
        committedRenderReadPos.store(renderRing.readPos.load(std::memory_order_relaxed), std::memory_order_release);
        totalDeviceFramesWritten += frames;

        if (!started) {
          hr = ep.client->Start();
          if (FAILED(hr)) break;
          started = true;
        }

        const uint64_t curRenderGapEpoch = clockGapEpoch.load(std::memory_order_acquire);
        if (curRenderGapEpoch != seenRenderGapEpoch) {
          seenRenderGapEpoch = curRenderGapEpoch;
          clockAnchored = false;
        }

        // Sample IAudioClock::GetPosition + QPC and publish to resampler worker via lock-free seqlock.
        if (started && at == frames && !isDrainingNow) {
          UINT64 devPos = 0, qpcPos = 0;
          uint64_t sampleNs = 0;
          double dacSource = lastConsumedSrc;
          const double curStep = activeStep.load(std::memory_order_relaxed);

          if (ep.clock && ep.clockFreq > 0 && SUCCEEDED(ep.clock->GetPosition(&devPos, &qpcPos))) {
            sampleNs = qpcPos > 0 ? qpcPos * 100ULL : queryQpcNs();
            if (!clockAnchored) {
              devPosOrigin = devPos;
              const uint64_t currentBuffered =
                  exclusive ? static_cast<uint64_t>(frames) : static_cast<uint64_t>(padding) + frames;
              writtenFramesAtAnchor =
                  totalDeviceFramesWritten >= currentBuffered ? (totalDeviceFramesWritten - currentBuffered) : 0;
              clockAnchored = true;
            }
            const uint64_t deltaDev = devPos >= devPosOrigin ? (devPos - devPosOrigin) : 0;
            const double devPlayedFrames =
                static_cast<double>(deltaDev) * static_cast<double>(ep.sampleRate) / static_cast<double>(ep.clockFreq);
            const uint64_t deltaWritten =
                totalDeviceFramesWritten >= writtenFramesAtAnchor ? (totalDeviceFramesWritten - writtenFramesAtAnchor)
                                                                  : 0;
            const double inFlight = std::clamp(
                static_cast<double>(deltaWritten) - devPlayedFrames,
                0.0,
                static_cast<double>(capacity) * 2.0);
            dacSource = lastConsumedSrc - inFlight * curStep;
          } else {
            sampleNs = queryQpcNs();
          }

          if (sampleNs > 0) {
            clockSeq.fetch_add(1, std::memory_order_acq_rel);
            clockNs.store(sampleNs, std::memory_order_relaxed);
            clockConsumed.store(dacSource, std::memory_order_relaxed);
            clockSeq.fetch_add(1, std::memory_order_release);
          }
        }

        // Wake resampler worker when render ring has room; wake drain if emptied.
        SetEvent(inputReadyEvent);
        if (isDrainingNow && renderRing.available() == 0) {
          SetEvent(drainEvent);
        }
      }

      // Active render loop exited: stop and release all COM interfaces before any recovery.
      ep.releaseAll(started);
      endpointOpen = false;

      if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
        state.store(static_cast<UINT32>(PoolState::stopped), std::memory_order_release);
        break;
      }

      if (FAILED(hr) && isRecoverableError(hr)) {
        state.store(static_cast<UINT32>(PoolState::recovering), std::memory_order_release);
        lastRecoverableError.store(hr, std::memory_order_relaxed);
        error.store(S_OK, std::memory_order_release);

        // Request resampler worker to reset ClockRateServo and discard stale history.
        const uint64_t req = resetRequested.fetch_add(1, std::memory_order_acq_rel) + 1;
        SetEvent(inputReadyEvent);
        for (unsigned waitIter = 0; waitIter < 50 && resetAck.load(std::memory_order_acquire) != req; ++waitIter) {
          if (WaitForSingleObject(stop, 1) == WAIT_OBJECT_0) break;
        }
        renderRing.clearConsumer();
        committedRenderReadPos.store(renderRing.readPos.load(std::memory_order_relaxed), std::memory_order_release);

        // Bounded backoff recovery loop.
        static constexpr DWORD kBackoffMs[kMaxRecoveryAttempts] = {25, 50, 100, 150, 200, 250, 250, 250};
        HRESULT recoverHr = hr;
        bool recovered = false;
        for (unsigned attempt = 0; attempt < kMaxRecoveryAttempts; ++attempt) {
          if (WaitForSingleObject(stop, kBackoffMs[attempt]) == WAIT_OBJECT_0) {
            state.store(static_cast<UINT32>(PoolState::stopped), std::memory_order_release);
            recovered = false;
            recoverHr = S_OK;
            break;
          }
          recoverHr = openEndpoint(ep, event);
          if (SUCCEEDED(recoverHr)) {
            endpointOpen = true;
            recovered = true;
            break;
          }
        }

        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
          state.store(static_cast<UINT32>(PoolState::stopped), std::memory_order_release);
          break;
        }

        if (recovered) {
          recoveredAtLeastOnce = true;
          recoveries.fetch_add(1, std::memory_order_relaxed);
          hr = S_OK;
          continue;
        }

        // Recovery attempts exhausted -> terminal faulted state.
        error.store(recoverHr, std::memory_order_release);
        state.store(static_cast<UINT32>(PoolState::faulted), std::memory_order_release);
        SetEvent(drainEvent);
        SetEvent(inputSpaceEvent);
        break;
      }

      // Non-recoverable error -> terminal faulted state.
      error.store(hr, std::memory_order_release);
      state.store(static_cast<UINT32>(PoolState::faulted), std::memory_order_release);
      SetEvent(drainEvent);
      SetEvent(inputSpaceEvent);
      break;
    }

    if (!initialOpenSignaled) {
      error.store(hr, std::memory_order_release);
      state.store(static_cast<UINT32>(PoolState::faulted), std::memory_order_release);
      SetEvent(initEvent);
    }
    ep.releaseAll(false);
    if (event) CloseHandle(event);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    if (SUCCEEDED(co)) CoUninitialize();
  }
};

static std::atomic<HRESULT> lastOpenError{S_OK};

extern "C" NSP_WASAPI_EXPORT void* nsp_wasapi_open_v2(const wchar_t* id, UINT32 exclusive, UINT32 periodFrames) {
  if (!id || !*id || exclusive > 1 || periodFrames < kMinPeriodFrames || periodFrames > kMaxPeriodFrames) {
    lastOpenError.store(E_INVALIDARG, std::memory_order_release);
    return nullptr;
  }
  auto* p = new WasapiPool(id, exclusive != 0, periodFrames);
  if (!p->handlesValid()) {
    lastOpenError.store(HRESULT_FROM_WIN32(GetLastError()), std::memory_order_release);
    delete p;
    return nullptr;
  }
  p->renderThread = std::thread([p] { p->run(); });
  const DWORD wait = WaitForSingleObject(p->initEvent, 5000);
  if (wait != WAIT_OBJECT_0 || FAILED(p->error.load(std::memory_order_acquire))) {
    lastOpenError.store(wait == WAIT_OBJECT_0 ? p->error.load(std::memory_order_acquire)
                                              : HRESULT_FROM_WIN32(ERROR_TIMEOUT),
                        std::memory_order_release);
    delete p;
    return nullptr;
  }
  p->resamplerThread = std::thread([p] { p->resamplerRun(); });
  lastOpenError.store(S_OK, std::memory_order_release);
  return p;
}

extern "C" NSP_WASAPI_EXPORT void* nsp_wasapi_open(const wchar_t* id) {
  return nsp_wasapi_open_v2(id, 0, 480);
}

extern "C" NSP_WASAPI_EXPORT double nsp_wasapi_hardware_volume_db(void* context) {
  return context ? static_cast<WasapiPool*>(context)->hardwareVolumeDb()
                 : std::numeric_limits<double>::quiet_NaN();
}

extern "C" NSP_WASAPI_EXPORT HRESULT nsp_wasapi_last_open_error() {
  return lastOpenError.load(std::memory_order_acquire);
}

extern "C" NSP_WASAPI_EXPORT int nsp_wasapi_process(void*, UINT32 op, float*, UINT32 capacity, UINT32 channels, UINT32* frames) {
  if (!frames || channels != 2) return -1;
  *frames = op == 0 ? capacity : 0;
  return 0;
}

extern "C" NSP_WASAPI_EXPORT int nsp_wasapi_publish(void* context, UINT64 first, const float* pcm, UINT32 frames, UINT32 channels, UINT32, void* token, Release release) {
  auto* p = static_cast<WasapiPool*>(context);
  if (!p || !pcm || !release || !token || channels != 2 || !frames || frames > kMaxBlockFrames || p->isFaulted()) {
    return -1;
  }
  // Reject nonfinite/over-range output rather than silently clip or alter DSP.
  for (UINT32 i = 0; i < frames * 2; i++) {
    if (!std::isfinite(pcm[i]) || std::fabs(pcm[i]) > 1.f) return -2;
  }

  p->clearDraining();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
  while (!p->inputRing.push(first, pcm, frames)) {
    if (p->isFaulted() || WaitForSingleObject(p->stop, 0) == WAIT_OBJECT_0) return -1;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      p->stallPhase.store(p->phase.load(std::memory_order_relaxed), std::memory_order_relaxed);
      p->overflow.fetch_add(1, std::memory_order_relaxed);
      return -3;
    }
    const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const DWORD waitMs = static_cast<DWORD>(std::clamp<long long>(remMs, 1, 10));
    HANDLE waits[]{p->stop, p->inputSpaceEvent};
    WaitForMultipleObjects(2, waits, FALSE, waitMs);
  }

  const uint64_t depth = p->inputRing.available();
  uint64_t prevHigh = p->highWater.load(std::memory_order_relaxed);
  while (depth > prevHigh && !p->highWater.compare_exchange_weak(prevHigh, depth, std::memory_order_relaxed)) {
  }
  p->received.fetch_add(frames, std::memory_order_release);
  p->blocks.fetch_add(1, std::memory_order_relaxed);
#ifdef NSP_WASAPI_MOCK_TEST
  wasapi_mock::notifyInputPublished();
#endif
#ifdef NSP_WASAPI_TRACE
  p->trace.mark(wasapi_trace::sink_publish, first, frames,
                p->received.load(std::memory_order_relaxed) - p->written.load(std::memory_order_relaxed));
#endif
  SetEvent(p->inputReadyEvent);
  release(token);
  p->released.fetch_add(1, std::memory_order_relaxed);
  return 0;
}

#ifdef NSP_WASAPI_TRACE
extern "C" NSP_WASAPI_EXPORT void nsp_wasapi_trace_mark(void* context, UINT32 kind, UINT64 sequence, UINT64 a, UINT64 b) {
  static_cast<WasapiPool*>(context)->trace.mark(kind, sequence, a, b);
}
#endif

extern "C" NSP_WASAPI_EXPORT UINT32 nsp_wasapi_state(void* context) {
  return context ? static_cast<WasapiPool*>(context)->state.load(std::memory_order_acquire)
                 : static_cast<UINT32>(PoolState::faulted);
}

extern "C" NSP_WASAPI_EXPORT void nsp_wasapi_stats(void* context, char* out, UINT32 capacity) {
  if (!context || !out || !capacity) return;
  auto* p = static_cast<WasapiPool*>(context);
  snprintf(
      out,
      capacity,
      "{\"mode\":\"%s\",\"state\":\"%s\",\"endpointSampleRate\":%u,\"deviceBits\":%u,\"validBits\":%u,"
      "\"deviceFloat\":%s,\"deviceBufferFrames\":%u,\"devicePeriodMs\":%.6f,\"reportedStreamLatencyMs\":%.6f,"
      "\"receivedFrames\":%llu,\"writtenFrames\":%llu,\"releasedBlocks\":%llu,\"blocks\":%llu,"
      "\"silenceFrames\":%llu,\"overflow\":%llu,\"queueHighWater\":%llu,\"nativeCopiesBeforeWasapi\":1,"
      "\"recoveries\":%llu,\"clockPpm\":%.3f,\"clockPhaseMs\":%.4f,\"clockResets\":%llu,\"unityBypassFrames\":%llu,\"sincResampledFrames\":%llu,\"phase\":%u,\"stallPhase\":%u,\"hr\":%ld}",
      p->exclusive ? "exclusive" : "shared",
      stateName(p->state.load(std::memory_order_acquire)),
      p->endpointSampleRate.load(std::memory_order_acquire),
      p->deviceBits.load(std::memory_order_relaxed),
      p->validBits.load(std::memory_order_relaxed),
      p->deviceFloat.load(std::memory_order_relaxed) ? "true" : "false",
      p->deviceFrames.load(std::memory_order_relaxed),
      p->devicePeriod.load(std::memory_order_relaxed) / 10000.,
      p->streamLatency.load(std::memory_order_relaxed) / 10000.,
      (unsigned long long)p->received.load(std::memory_order_acquire),
      (unsigned long long)p->written.load(std::memory_order_acquire),
      (unsigned long long)p->released.load(std::memory_order_relaxed),
      (unsigned long long)p->blocks.load(std::memory_order_relaxed),
      (unsigned long long)p->silence.load(std::memory_order_relaxed),
      (unsigned long long)p->overflow.load(std::memory_order_relaxed),
      (unsigned long long)p->highWater.load(std::memory_order_relaxed),
      (unsigned long long)p->recoveries.load(std::memory_order_relaxed),
      p->reportedClockPpm.load(std::memory_order_relaxed),
      p->reportedClockPhaseMs.load(std::memory_order_relaxed),
      (unsigned long long)p->reportedClockResets.load(std::memory_order_relaxed),
      (unsigned long long)p->unityBypassFrames.load(std::memory_order_relaxed),
      (unsigned long long)p->sincResampledFrames.load(std::memory_order_relaxed),
      p->phase.load(std::memory_order_relaxed),
      p->stallPhase.load(std::memory_order_relaxed),
      (long)p->error.load(std::memory_order_acquire));
}

extern "C" NSP_WASAPI_EXPORT void nsp_wasapi_close(void* context) {
  delete static_cast<WasapiPool*>(context);
}

extern "C" NSP_WASAPI_EXPORT UINT32 nsp_wasapi_abi_version() {
  return 1;
}

extern "C" NSP_WASAPI_EXPORT HRESULT nsp_wasapi_error(void* context) {
  return context ? static_cast<WasapiPool*>(context)->error.load(std::memory_order_acquire) : E_POINTER;
}

extern "C" NSP_WASAPI_EXPORT int nsp_wasapi_drain(void* context, UINT32 timeout) {
  if (!context || !timeout) return -1;
  auto* p = static_cast<WasapiPool*>(context);
  const uint64_t targetInputFrames = p->received.load(std::memory_order_acquire);
  p->draining.store(true, std::memory_order_release);
  SetEvent(p->inputReadyEvent);
  SetEvent(p->renderReadyEvent);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  while (true) {
    if (p->isFaulted()) {
      p->clearDraining();
      return -3;
    }
    const bool allResampled =
        p->inputRing.available() == 0 &&
        p->resampledUpToInputFrames.load(std::memory_order_acquire) >= targetInputFrames;
    const bool allRendered =
        p->committedRenderReadPos.load(std::memory_order_acquire) >=
        p->renderRing.writePos.load(std::memory_order_acquire);
    if (allResampled && allRendered) break;

    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      p->clearDraining();
      return -2;
    }
    const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    const DWORD waitMs = static_cast<DWORD>(std::clamp<long long>(remMs, 1, 10));
    SetEvent(p->inputReadyEvent);
    SetEvent(p->renderReadyEvent);
    HANDLE waits[]{p->stop, p->drainEvent};
    WaitForMultipleObjects(2, waits, FALSE, waitMs);
  }

  const bool failed = p->isFaulted();
  p->clearDraining();
  if (!failed && p->exclusive) {
    const UINT32 cap = p->deviceFrames.load(std::memory_order_relaxed);
    const UINT32 rate = p->endpointSampleRate.load(std::memory_order_relaxed);
    if (cap > 0 && rate > 0) {
      Sleep((DWORD)ceil(cap * 2000.0 / rate));
    }
  }
  return failed ? -3 : 0;
}

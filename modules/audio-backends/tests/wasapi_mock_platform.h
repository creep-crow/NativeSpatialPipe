// SPDX-License-Identifier: Apache-2.0
// Mock Windows/COM/WASAPI platform layer for deterministic C++20 testing of wasapi_pool.cpp.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using HRESULT = int32_t;
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using DWORD = uint32_t;
using WORD = uint16_t;
using BYTE = uint8_t;
using BOOL = int;
using REFERENCE_TIME = int64_t;
using HANDLE = void*;

struct LARGE_INTEGER {
  int64_t QuadPart;
};

struct GUID {
  uint32_t Data1;
  uint16_t Data2;
  uint16_t Data3;
  uint8_t Data4[8];
};

constexpr BOOL TRUE = 1;
constexpr BOOL FALSE = 0;

constexpr HRESULT S_OK = 0;
constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005u);
constexpr HRESULT E_INVALIDARG = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT E_POINTER = static_cast<HRESULT>(0x80004003u);
constexpr HRESULT RPC_E_CHANGED_MODE = static_cast<HRESULT>(0x80010106u);
constexpr HRESULT AUDCLNT_E_UNSUPPORTED_FORMAT = static_cast<HRESULT>(0x88890008u);
constexpr HRESULT AUDCLNT_E_BUFFER_SIZE_ERROR = static_cast<HRESULT>(0x88890016u);
constexpr HRESULT AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED = static_cast<HRESULT>(0x88890019u);
constexpr HRESULT AUDCLNT_E_DEVICE_INVALIDATED = static_cast<HRESULT>(0x88890004u);
constexpr HRESULT AUDCLNT_E_RESOURCES_INVALIDATED = static_cast<HRESULT>(0x88890026u);
constexpr HRESULT AUDCLNT_E_SERVICE_NOT_RUNNING = static_cast<HRESULT>(0x88890010u);

constexpr DWORD ERROR_TIMEOUT = 1460;
constexpr DWORD WAIT_OBJECT_0 = 0;
constexpr DWORD WAIT_TIMEOUT = 258;
constexpr DWORD WAIT_FAILED = 0xFFFFFFFFu;
constexpr DWORD COINIT_MULTITHREADED = 0;
constexpr DWORD CLSCTX_ALL = 0x17;
constexpr DWORD AUDCLNT_SHAREMODE_SHARED = 0;
constexpr DWORD AUDCLNT_SHAREMODE_EXCLUSIVE = 1;
constexpr DWORD AUDCLNT_STREAMFLAGS_EVENTCALLBACK = 0x00040000u;
constexpr DWORD ENDPOINT_HARDWARE_SUPPORT_VOLUME = 1;

constexpr WORD WAVE_FORMAT_PCM = 1;
constexpr WORD WAVE_FORMAT_IEEE_FLOAT = 3;
constexpr WORD WAVE_FORMAT_EXTENSIBLE = 0xFFFE;

inline bool SUCCEEDED(HRESULT hr) noexcept { return hr >= 0; }
inline bool FAILED(HRESULT hr) noexcept { return hr < 0; }
inline HRESULT HRESULT_FROM_WIN32(DWORD x) noexcept {
  return x == 0 ? S_OK : static_cast<HRESULT>((x & 0x0000FFFFu) | (7u << 16) | 0x80000000u);
}
inline DWORD GetLastError() noexcept { return 0; }

struct WAVEFORMATEX {
  WORD wFormatTag;
  WORD nChannels;
  DWORD nSamplesPerSec;
  DWORD nAvgBytesPerSec;
  WORD nBlockAlign;
  WORD wBitsPerSample;
  WORD cbSize;
};

struct WAVEFORMATEXTENSIBLE {
  WAVEFORMATEX Format;
  union {
    WORD wValidBitsPerSample;
    WORD wSamplesPerBlock;
    WORD wReserved;
  } Samples;
  DWORD dwChannelMask;
  GUID SubFormat;
};

struct IUnknown {
  virtual ~IUnknown() = default;
  virtual uint32_t Release() {
    delete this;
    return 0;
  }
};

struct IAudioEndpointVolume : IUnknown {
  virtual HRESULT QueryHardwareSupport(DWORD* mask) = 0;
  virtual HRESULT GetVolumeRange(float* minDb, float* maxDb, float* stepDb) = 0;
  virtual HRESULT GetMasterVolumeLevel(float* levelDb) = 0;
};

struct IAudioClock : IUnknown {
  virtual HRESULT GetFrequency(UINT64* freq) = 0;
  virtual HRESULT GetPosition(UINT64* pos, UINT64* qpcPos) = 0;
};

struct IAudioRenderClient : IUnknown {
  virtual HRESULT GetBuffer(UINT32 numFramesRequested, BYTE** ppData) = 0;
  virtual HRESULT ReleaseBuffer(UINT32 numFramesWritten, DWORD dwFlags) = 0;
};

struct IAudioClient : IUnknown {
  virtual HRESULT GetDevicePeriod(REFERENCE_TIME* defPeriod, REFERENCE_TIME* minPeriod) = 0;
  virtual HRESULT IsFormatSupported(DWORD shareMode, const WAVEFORMATEX* fmt, WAVEFORMATEX** closest) = 0;
  virtual HRESULT GetMixFormat(WAVEFORMATEX** ppFormat) = 0;
  virtual HRESULT Initialize(DWORD shareMode, DWORD flags, REFERENCE_TIME bufDur, REFERENCE_TIME periodicity,
                             const WAVEFORMATEX* fmt, const GUID* sessionGuid) = 0;
  virtual HRESULT SetEventHandle(HANDLE eventHandle) = 0;
  virtual HRESULT GetBufferSize(UINT32* pNumBufferFrames) = 0;
  virtual HRESULT GetStreamLatency(REFERENCE_TIME* pLatency) = 0;
  virtual HRESULT GetService(int iid, void** ppv) = 0;
  virtual HRESULT GetCurrentPadding(UINT32* pNumPaddingFrames) = 0;
  virtual HRESULT Start() = 0;
  virtual HRESULT Stop() = 0;
};

struct IMMDevice : IUnknown {
  virtual HRESULT Activate(int iid, DWORD clsCtx, void* params, void** ppv) = 0;
};

struct IMMDeviceEnumerator : IUnknown {
  virtual HRESULT GetDevice(const wchar_t* id, IMMDevice** ppDevice) = 0;
};

struct MMDeviceEnumerator {};

enum MockIid : int {
  kIidEnumerator = 1,
  kIidAudioClient = 2,
  kIidRenderClient = 3,
  kIidAudioClock = 4,
  kIidEndpointVolume = 5,
};

template <typename T>
struct MockIidOf;
template <> struct MockIidOf<MMDeviceEnumerator> { static constexpr int value = kIidEnumerator; };
template <> struct MockIidOf<IMMDeviceEnumerator> { static constexpr int value = kIidEnumerator; };
template <> struct MockIidOf<IAudioClient> { static constexpr int value = kIidAudioClient; };
template <> struct MockIidOf<IAudioRenderClient> { static constexpr int value = kIidRenderClient; };
template <> struct MockIidOf<IAudioClock> { static constexpr int value = kIidAudioClock; };
template <> struct MockIidOf<IAudioEndpointVolume> { static constexpr int value = kIidEndpointVolume; };

#define __uuidof(T) MockIidOf<T>::value
template <typename T>
inline int mockIidForPtr(T**) noexcept {
  return MockIidOf<T>::value;
}
#define IID_PPV_ARGS(ppType) mockIidForPtr(ppType), reinterpret_cast<void**>(ppType)

namespace wasapi_mock {

struct MockEvent {
  std::mutex mu;
  std::condition_variable cv;
  bool manualReset = false;
  bool signaled = false;
  bool isDeviceEvent = false;
};

inline thread_local bool g_inActiveRenderPeriod = false;
inline thread_local uint64_t g_periodWakeSteadyNs = 0;
inline std::atomic<uint64_t> g_rtAllocCount{0};

inline uint64_t steadyNowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

struct MockConfig {
  UINT32 sampleRate = 48000;
  UINT32 periodFrames = 480;
  UINT32 bufferFrames = 960;
  UINT32 exclusiveBits = 32;
  bool exclusiveFloat = true;
  double skewPpm = 0.0;
  bool fastSimMode = false;
  bool capturePcm = false;
  bool captureInt16 = false;
  std::atomic<HRESULT> injectPaddingError{S_OK};
  std::atomic<HRESULT> injectGetBufferError{S_OK};
  std::atomic<HRESULT> injectReleaseBufferError{S_OK};
  std::atomic<int> failNextOpens{0};
  std::atomic<bool> forceExclusiveTimeout{false};

  // Runtime telemetry and capture.
  std::atomic<uint64_t> openCount{0};
  std::atomic<uint64_t> startCount{0};
  std::atomic<uint64_t> stopCount{0};
  std::atomic<uint64_t> releaseBufferCalls{0};
  std::atomic<uint64_t> maxWorkNs{0};
  std::atomic<uint64_t> simQpcNs{1000000000ULL};
  std::atomic<uint64_t> devPlayedFrames{0};
  std::atomic<uint64_t> totalWrittenFrames{0};
  std::atomic<bool> deviceStarted{false};
  std::atomic<bool> allowNextSimPeriod{true};
  std::atomic<uint64_t> simPeriodsCompleted{0};
  std::atomic<uint64_t> simPeriodBudget{UINT64_MAX};
  std::atomic<uint64_t> resamplerIdleSeq{0};
  std::atomic<uint64_t> resamplerPublishedBlocks{0};
  std::atomic<uint64_t> resamplerConsumedBlocks{0};
  std::atomic<uint64_t> resamplerIdleConsumedBlocks{0};

  std::mutex simMu;
  std::condition_variable simCv;

  std::mutex captureMu;
  std::vector<float> capturedPcm;
  std::vector<size_t> captureSegmentStarts;
  std::vector<int16_t> capturedInt16;
  std::vector<size_t> captureInt16SegmentStarts;
  std::vector<std::pair<size_t, size_t>> captureInt16Blocks;

  void reset() {
    sampleRate = 48000;
    periodFrames = 480;
    bufferFrames = 960;
    exclusiveBits = 32;
    exclusiveFloat = true;
    skewPpm = 0.0;
    fastSimMode = false;
    capturePcm = false;
    captureInt16 = false;
    injectPaddingError.store(S_OK);
    injectGetBufferError.store(S_OK);
    injectReleaseBufferError.store(S_OK);
    failNextOpens.store(0);
    forceExclusiveTimeout.store(false);
    openCount.store(0);
    startCount.store(0);
    stopCount.store(0);
    releaseBufferCalls.store(0);
    maxWorkNs.store(0);
    simQpcNs.store(1000000000ULL);
    devPlayedFrames.store(0);
    totalWrittenFrames.store(0);
    deviceStarted.store(false);
    allowNextSimPeriod.store(true);
    simPeriodsCompleted.store(0);
    simPeriodBudget.store(UINT64_MAX);
    resamplerIdleSeq.store(0);
    resamplerPublishedBlocks.store(0);
    resamplerConsumedBlocks.store(0);
    resamplerIdleConsumedBlocks.store(0);
    g_rtAllocCount.store(0);
    std::lock_guard<std::mutex> lock(captureMu);
    capturedPcm.clear();
    captureSegmentStarts.clear();
    capturedInt16.clear();
    captureInt16SegmentStarts.clear();
    captureInt16Blocks.clear();
  }

  void grantSimPeriods(uint64_t count) {
    {
      std::lock_guard<std::mutex> lock(simMu);
      simPeriodBudget.fetch_add(count, std::memory_order_release);
    }
    simCv.notify_all();
  }

  void injectExclusiveTimeout() {
    {
      std::lock_guard<std::mutex> lock(simMu);
      forceExclusiveTimeout.store(true, std::memory_order_release);
    }
    simCv.notify_all();
  }
};

inline MockConfig& config() {
  static MockConfig instance;
  return instance;
}

inline void notifyInputPublished() {
  auto& cfg = config();
  if (cfg.fastSimMode) {
    cfg.resamplerPublishedBlocks.fetch_add(1, std::memory_order_release);
  }
}

inline void notifyInputConsumed() {
  auto& cfg = config();
  if (cfg.fastSimMode) {
    cfg.resamplerConsumedBlocks.fetch_add(1, std::memory_order_release);
  }
}

inline void notifyResamplerIdle() {
  auto& cfg = config();
  if (cfg.fastSimMode) {
    cfg.resamplerIdleConsumedBlocks.store(
        cfg.resamplerConsumedBlocks.load(std::memory_order_relaxed),
        std::memory_order_release);
    cfg.resamplerIdleSeq.fetch_add(1, std::memory_order_release);
  }
}

struct MockAudioClock : IAudioClock {
  UINT32 rate = 48000;
  explicit MockAudioClock(UINT32 r) : rate(r) {}
  HRESULT GetFrequency(UINT64* freq) override {
    if (!freq) return E_POINTER;
    *freq = rate;
    return S_OK;
  }
  HRESULT GetPosition(UINT64* pos, UINT64* qpcPos) override {
    if (!pos || !qpcPos) return E_POINTER;
    auto& cfg = config();
    *pos = cfg.devPlayedFrames.load(std::memory_order_acquire);
    const uint64_t ns = cfg.fastSimMode ? cfg.simQpcNs.load(std::memory_order_acquire) : steadyNowNs();
    *qpcPos = ns / 100ULL;
    return S_OK;
  }
};

struct MockAudioRenderClient : IAudioRenderClient {
  UINT32 bufferFrames = 960;
  UINT32 lastRequested = 0;
  std::vector<float> scratch;

  explicit MockAudioRenderClient(UINT32 cap) : bufferFrames(cap), scratch(static_cast<size_t>(cap) * 2, 0.f) {}

  HRESULT GetBuffer(UINT32 numFramesRequested, BYTE** ppData) override {
    auto& cfg = config();
    HRESULT injected = cfg.injectGetBufferError.exchange(S_OK);
    if (FAILED(injected)) {
      g_inActiveRenderPeriod = false;
      return injected;
    }
    if (!ppData || numFramesRequested > bufferFrames) return E_INVALIDARG;
    lastRequested = numFramesRequested;
    *ppData = reinterpret_cast<BYTE*>(scratch.data());
    return S_OK;
  }

  HRESULT ReleaseBuffer(UINT32 numFramesWritten, DWORD) override {
    auto& cfg = config();
    const bool wasInPeriod = g_inActiveRenderPeriod;
    g_inActiveRenderPeriod = false;
    if (wasInPeriod && g_periodWakeSteadyNs > 0) {
      const uint64_t workNs = steadyNowNs() - g_periodWakeSteadyNs;
      uint64_t prevMax = cfg.maxWorkNs.load(std::memory_order_relaxed);
      while (workNs > prevMax && !cfg.maxWorkNs.compare_exchange_weak(prevMax, workNs, std::memory_order_relaxed)) {
      }
    }
    HRESULT injected = cfg.injectReleaseBufferError.exchange(S_OK);
    if (FAILED(injected)) return injected;
    cfg.releaseBufferCalls.fetch_add(1, std::memory_order_release);
    cfg.totalWrittenFrames.fetch_add(numFramesWritten, std::memory_order_release);
    if (cfg.capturePcm && numFramesWritten > 0) {
      std::lock_guard<std::mutex> lock(cfg.captureMu);
      cfg.capturedPcm.insert(cfg.capturedPcm.end(), scratch.data(), scratch.data() + static_cast<size_t>(numFramesWritten) * 2);
    }
    if (cfg.captureInt16 && numFramesWritten > 0) {
      std::lock_guard<std::mutex> lock(cfg.captureMu);
      const size_t startFrame = cfg.capturedInt16.size() / 2;
      const auto* pcm16 = reinterpret_cast<const int16_t*>(scratch.data());
      cfg.capturedInt16.insert(cfg.capturedInt16.end(), pcm16, pcm16 + static_cast<size_t>(numFramesWritten) * 2);
      cfg.captureInt16Blocks.emplace_back(startFrame, static_cast<size_t>(numFramesWritten));
    }
    return S_OK;
  }
};

struct MockAudioClient : IAudioClient {
  UINT32 rate = 48000;
  UINT32 capacity = 960;
  UINT32 periodFrames = 480;
  bool exclusiveMode = false;
  MockEvent* event = nullptr;
  bool started = false;

  HRESULT GetDevicePeriod(REFERENCE_TIME* defPeriod, REFERENCE_TIME* minPeriod) override {
    const REFERENCE_TIME p = static_cast<REFERENCE_TIME>(llround(config().periodFrames * 10000000.0 / config().sampleRate));
    if (defPeriod) *defPeriod = p;
    if (minPeriod) *minPeriod = static_cast<REFERENCE_TIME>(llround(128 * 10000000.0 / 48000.0));
    return S_OK;
  }

  HRESULT IsFormatSupported(DWORD, const WAVEFORMATEX* fmt, WAVEFORMATEX**) override {
    if (!fmt || fmt->nChannels != 2) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    const auto& cfg = config();
    if (fmt->wBitsPerSample != cfg.exclusiveBits) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
      const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
      const DWORD wantSub = cfg.exclusiveFloat ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
      if (ext->SubFormat.Data1 != wantSub) return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    return S_OK;
  }

  HRESULT GetMixFormat(WAVEFORMATEX** ppFormat) override {
    if (!ppFormat) return E_POINTER;
    auto* fmt = static_cast<WAVEFORMATEX*>(std::calloc(1, sizeof(WAVEFORMATEX)));
    fmt->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    fmt->nChannels = 2;
    fmt->nSamplesPerSec = config().sampleRate;
    fmt->wBitsPerSample = 32;
    fmt->nBlockAlign = 8;
    fmt->nAvgBytesPerSec = fmt->nSamplesPerSec * 8;
    fmt->cbSize = 0;
    *ppFormat = fmt;
    return S_OK;
  }

  HRESULT Initialize(DWORD shareMode, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX* fmt, const GUID*) override {
    if (!fmt) return E_INVALIDARG;
    exclusiveMode = (shareMode == AUDCLNT_SHAREMODE_EXCLUSIVE);
    rate = fmt->nSamplesPerSec;
    periodFrames = config().periodFrames;
    capacity = exclusiveMode ? periodFrames : config().bufferFrames;
    if (config().capturePcm || config().captureInt16) {
      std::lock_guard<std::mutex> lock(config().captureMu);
      if (config().capturePcm) {
        config().captureSegmentStarts.push_back(config().capturedPcm.size() / 2);
      }
      if (config().captureInt16) {
        config().captureInt16SegmentStarts.push_back(config().capturedInt16.size() / 2);
      }
    }
    return S_OK;
  }

  HRESULT SetEventHandle(HANDLE eventHandle) override {
    event = static_cast<MockEvent*>(eventHandle);
    if (event) event->isDeviceEvent = true;
    return S_OK;
  }

  HRESULT GetBufferSize(UINT32* pNumBufferFrames) override {
    if (!pNumBufferFrames) return E_POINTER;
    *pNumBufferFrames = capacity;
    return S_OK;
  }

  HRESULT GetStreamLatency(REFERENCE_TIME* pLatency) override {
    if (pLatency) *pLatency = static_cast<REFERENCE_TIME>(llround(capacity * 10000000.0 / rate));
    return S_OK;
  }

  HRESULT GetService(int iid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == kIidRenderClient) {
      *ppv = new MockAudioRenderClient(capacity);
      return S_OK;
    }
    if (iid == kIidAudioClock) {
      *ppv = new MockAudioClock(rate);
      return S_OK;
    }
    return E_FAIL;
  }

  HRESULT GetCurrentPadding(UINT32* pNumPaddingFrames) override {
    auto& cfg = config();
    HRESULT injected = cfg.injectPaddingError.exchange(S_OK);
    if (FAILED(injected)) {
      g_inActiveRenderPeriod = false;
      return injected;
    }
    if (!pNumPaddingFrames) return E_POINTER;
    if (!started) {
      *pNumPaddingFrames = 0;
    } else {
      const uint64_t written = cfg.totalWrittenFrames.load(std::memory_order_acquire);
      const uint64_t played = cfg.devPlayedFrames.load(std::memory_order_acquire);
      const uint64_t inBuf = written > played ? (written - played) : 0;
      *pNumPaddingFrames = static_cast<UINT32>((std::min<uint64_t>)(inBuf, capacity));
    }
    return S_OK;
  }

  HRESULT Start() override {
    started = true;
    config().deviceStarted.store(true, std::memory_order_release);
    config().startCount.fetch_add(1, std::memory_order_relaxed);
    return S_OK;
  }

  HRESULT Stop() override {
    started = false;
    config().deviceStarted.store(false, std::memory_order_release);
    config().stopCount.fetch_add(1, std::memory_order_relaxed);
    return S_OK;
  }
};

struct MockDevice : IMMDevice {
  HRESULT Activate(int iid, DWORD, void*, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (iid == kIidAudioClient) {
      auto& cfg = config();
      int failLeft = cfg.failNextOpens.load(std::memory_order_acquire);
      if (failLeft > 0) {
        cfg.failNextOpens.fetch_sub(1, std::memory_order_acq_rel);
        return AUDCLNT_E_DEVICE_INVALIDATED;
      }
      cfg.openCount.fetch_add(1, std::memory_order_relaxed);
      *ppv = new MockAudioClient();
      return S_OK;
    }
    return E_FAIL;
  }
};

struct MockEnumerator : IMMDeviceEnumerator {
  HRESULT GetDevice(const wchar_t* id, IMMDevice** ppDevice) override {
    if (!id || !*id || !ppDevice) return E_INVALIDARG;
    *ppDevice = new MockDevice();
    return S_OK;
  }
};

}  // namespace wasapi_mock

inline HANDLE CreateEventW(void*, BOOL manualReset, BOOL initialState, const wchar_t*) {
  auto* ev = new wasapi_mock::MockEvent();
  ev->manualReset = (manualReset != 0);
  ev->signaled = (initialState != 0);
  return ev;
}

inline BOOL SetEvent(HANDLE h) {
  if (!h) return FALSE;
  auto* ev = static_cast<wasapi_mock::MockEvent*>(h);
  {
    std::lock_guard<std::mutex> lock(ev->mu);
    ev->signaled = true;
  }
  ev->cv.notify_all();
  auto& cfg = wasapi_mock::config();
  if (ev->manualReset && cfg.fastSimMode) {
    {
      std::lock_guard<std::mutex> simLock(cfg.simMu);
    }
    cfg.simCv.notify_all();
  }
  return TRUE;
}

inline BOOL CloseHandle(HANDLE h) {
  if (!h) return FALSE;
  delete static_cast<wasapi_mock::MockEvent*>(h);
  return TRUE;
}

inline DWORD WaitForSingleObject(HANDLE h, DWORD timeoutMs) {
  if (!h) return WAIT_FAILED;
  auto* ev = static_cast<wasapi_mock::MockEvent*>(h);
  std::unique_lock<std::mutex> lock(ev->mu);
  if (ev->signaled) {
    if (!ev->manualReset) ev->signaled = false;
    return WAIT_OBJECT_0;
  }
  if (timeoutMs == 0) return WAIT_TIMEOUT;
  const bool ok = ev->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return ev->signaled; });
  if (!ok) return WAIT_TIMEOUT;
  if (!ev->manualReset) ev->signaled = false;
  return WAIT_OBJECT_0;
}

inline DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL, DWORD timeoutMs) {
  if (count == 0 || !handles) return WAIT_FAILED;
  auto* stopEv = static_cast<wasapi_mock::MockEvent*>(handles[0]);
  auto* otherEv = count > 1 ? static_cast<wasapi_mock::MockEvent*>(handles[1]) : nullptr;

  // Special handling for the WASAPI device period event.
  if (otherEv && otherEv->isDeviceEvent) {
    auto& cfg = wasapi_mock::config();
    if (WaitForSingleObject(handles[0], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0;
    if (cfg.forceExclusiveTimeout.exchange(false, std::memory_order_acq_rel)) return WAIT_TIMEOUT;

    const double effectiveRate = static_cast<double>(cfg.sampleRate) * (1.0 + cfg.skewPpm * 1e-6);
    const double periodNsDouble = static_cast<double>(cfg.periodFrames) * 1e9 / effectiveRate;
    const uint64_t periodNs = static_cast<uint64_t>(llround(periodNsDouble));

    if (cfg.fastSimMode) {
      std::unique_lock<std::mutex> lock(cfg.simMu);
      auto waitPred = [&] {
        return WaitForSingleObject(handles[0], 0) == WAIT_OBJECT_0 ||
               cfg.forceExclusiveTimeout.load(std::memory_order_acquire) ||
               cfg.simPeriodsCompleted.load(std::memory_order_acquire) <
                   cfg.simPeriodBudget.load(std::memory_order_acquire);
      };
      if (timeoutMs == 0xFFFFFFFFu) {
        cfg.simCv.wait(lock, waitPred);
      } else {
        cfg.simCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), waitPred);
      }
      if (WaitForSingleObject(handles[0], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0;
      if (cfg.forceExclusiveTimeout.exchange(false, std::memory_order_acq_rel)) return WAIT_TIMEOUT;
      if (cfg.simPeriodsCompleted.load(std::memory_order_acquire) >=
          cfg.simPeriodBudget.load(std::memory_order_acquire)) {
        return WAIT_TIMEOUT;
      }
      cfg.simQpcNs.fetch_add(periodNs, std::memory_order_release);
      cfg.devPlayedFrames.fetch_add(cfg.periodFrames, std::memory_order_release);
      cfg.simPeriodsCompleted.fetch_add(1, std::memory_order_release);
      lock.unlock();
      cfg.simCv.notify_all();
    } else {
      const auto sleepUs = std::chrono::microseconds(std::max<uint64_t>(100, periodNs / 1000ULL));
      {
        std::unique_lock<std::mutex> lock(stopEv->mu);
        if (stopEv->cv.wait_for(lock, sleepUs, [&] { return stopEv->signaled; })) {
          return WAIT_OBJECT_0;
        }
      }
      cfg.devPlayedFrames.fetch_add(cfg.periodFrames, std::memory_order_release);
    }
    wasapi_mock::g_periodWakeSteadyNs = wasapi_mock::steadyNowNs();
    wasapi_mock::g_inActiveRenderPeriod = true;
    return WAIT_OBJECT_0 + 1;
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (true) {
    if (WaitForSingleObject(handles[0], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0;
    if (otherEv && WaitForSingleObject(handles[1], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0 + 1;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return WAIT_TIMEOUT;
    const auto slice = (std::min)(std::chrono::milliseconds(1),
                                  std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
    std::unique_lock<std::mutex> lock(otherEv ? otherEv->mu : stopEv->mu);
    auto* waitEv = otherEv ? otherEv : stopEv;
    waitEv->cv.wait_for(lock, slice.count() > 0 ? slice : std::chrono::microseconds(200),
                        [&] { return waitEv->signaled; });
  }
}

inline void Sleep(DWORD ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

inline HRESULT CoInitializeEx(void*, DWORD) { return S_OK; }
inline void CoUninitialize() {}
inline HRESULT CoCreateInstance(int iid, void*, DWORD, int, void** ppv) {
  if (iid == kIidEnumerator && ppv) {
    *ppv = new wasapi_mock::MockEnumerator();
    return S_OK;
  }
  return E_FAIL;
}
inline void CoTaskMemFree(void* p) { std::free(p); }

inline HANDLE AvSetMmThreadCharacteristicsW(const wchar_t*, DWORD* taskIndex) {
  if (taskIndex) *taskIndex = 1;
  return reinterpret_cast<HANDLE>(0x1234);
}
inline BOOL AvRevertMmThreadCharacteristics(HANDLE) { return TRUE; }

inline BOOL QueryPerformanceFrequency(LARGE_INTEGER* freq) {
  if (!freq) return FALSE;
  freq->QuadPart = 1000000000LL;
  return TRUE;
}
inline BOOL QueryPerformanceCounter(LARGE_INTEGER* counter) {
  if (!counter) return FALSE;
  auto& cfg = wasapi_mock::config();
  counter->QuadPart = static_cast<int64_t>(
      cfg.fastSimMode ? cfg.simQpcNs.load(std::memory_order_acquire) : wasapi_mock::steadyNowNs());
  return TRUE;
}

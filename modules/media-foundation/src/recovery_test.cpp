// SPDX-License-Identifier: GPL-3.0-or-later
// Automated synthetic tests for async preview drain, +/-100 ppm bounded
// micro-slip, underrun late-frame hold, and AUDCLNT_E_DEVICE_INVALIDATED
// worker recovery.
#include "transform.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace {

constexpr UINT32 kRate = 48000;
constexpr UINT32 kFrameSamples = 480;
constexpr UINT32 kChannels = 4; // L, R, LFE bed + 1 dynamic object

struct SyntheticFrameData {
  std::vector<int32_t> pcm;
  std::vector<uint8_t> labels;
  std::vector<NspObject> objects;
  std::vector<NspEvent> events;
  NspFrameLoudness loudness{1.f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
  UINT64 start = 0;
  INT64 pts = 0;
  NspFrame view{};
};

static std::unique_ptr<SyntheticFrameData>
makeSyntheticFrame(UINT64 frameIndex, INT64 pts100ns,
                   UINT32 dynamicObjectId = 100u) {
  auto data = std::make_unique<SyntheticFrameData>();
  data->start = frameIndex * kFrameSamples;
  data->pts = pts100ns;
  data->pcm.resize(size_t(kFrameSamples) * kChannels);
  data->labels = {0, 1, 3, 24}; // FL, FR, LFE, Dynamic Object
  data->objects = {{dynamicObjectId, 3u}};
  NspEvent ev{};
  ev.id = dynamicObjectId;
  ev.flags = 1u;
  ev.sample_pos = data->start;
  ev.pos[0] = 0.25 * std::sin(double(frameIndex) * 0.1);
  ev.pos[1] = 0.75;
  ev.pos[2] = 0.1;
  ev.gain_db = 0.f;
  ev.ramp = kFrameSamples;
  data->events = {ev};

  constexpr double twoPi = 6.28318530717958647692;
  for (UINT32 n = 0; n < kFrameSamples; n++) {
    UINT64 s = data->start + n;
    double sineL = std::sin(twoPi * 440.0 * double(s) / double(kRate));
    double sineR = std::sin(twoPi * 880.0 * double(s) / double(kRate));
    double impulse = (n == 0) ? 0.5 : 0.0;
    double obj = std::sin(twoPi * 1000.0 * double(s) / double(kRate));
    data->pcm[size_t(n) * kChannels + 0] = int32_t(sineL * 2000000.0);
    data->pcm[size_t(n) * kChannels + 1] = int32_t(sineR * 2000000.0);
    data->pcm[size_t(n) * kChannels + 2] = int32_t(impulse * 2000000.0);
    data->pcm[size_t(n) * kChannels + 3] = int32_t(obj * 2000000.0);
  }
  data->view = {data->pcm.data(),
                data->labels.data(),
                data->objects.data(),
                data->events.data(),
                pts100ns,
                kRate,
                kFrameSamples,
                kChannels,
                UINT32(data->objects.size()),
                UINT32(data->events.size()),
                0u};
  return data;
}

struct MockDecoderContext {
  std::deque<std::unique_ptr<SyntheticFrameData>> frames;
  UINT64 nextIndex = 0;
  UINT32 nextObjectId = 100u;
  std::atomic<UINT64> released{0};
  int32_t nextPushResult = 0;
  UINT32 resetCount = 0;
};

static NspDecoder *mockCreate(uint32_t) {
  return reinterpret_cast<NspDecoder *>(new MockDecoderContext());
}
static void mockDestroy(NspDecoder *dec) {
  delete reinterpret_cast<MockDecoderContext *>(dec);
}
static int32_t mockReset(NspDecoder *dec) {
  auto *ctx = reinterpret_cast<MockDecoderContext *>(dec);
  ctx->frames.clear();
  ctx->nextIndex = 0;
  ctx->resetCount++;
  return 0;
}
static int32_t mockPush(NspDecoder *dec, const uint8_t *, size_t, int64_t pts) {
  auto *ctx = reinterpret_cast<MockDecoderContext *>(dec);
  if (ctx->nextPushResult != 0) {
    int32_t res = ctx->nextPushResult;
    ctx->nextPushResult = 0;
    if (res == -3) {
      ctx->frames.clear();
      ctx->nextIndex = 0;
    }
    return res;
  }
  ctx->frames.push_back(
      makeSyntheticFrame(ctx->nextIndex++, pts, ctx->nextObjectId));
  return 0;
}
static int32_t mockFront(NspDecoder *dec, NspFrame *out) {
  auto *ctx = reinterpret_cast<MockDecoderContext *>(dec);
  if (ctx->frames.empty())
    return 0;
  *out = ctx->frames.front()->view;
  return 1;
}
static int32_t mockPop(NspDecoder *dec) {
  auto *ctx = reinterpret_cast<MockDecoderContext *>(dec);
  if (ctx->frames.empty())
    return -1;
  ctx->frames.pop_front();
  return 0;
}
static NspOwnedFrame *mockTake(NspDecoder *dec) {
  auto *ctx = reinterpret_cast<MockDecoderContext *>(dec);
  if (ctx->frames.empty())
    return nullptr;
  auto *raw = ctx->frames.front().release();
  ctx->frames.pop_front();
  return reinterpret_cast<NspOwnedFrame *>(raw);
}
static void mockReleaseFrame(NspOwnedFrame *owned) {
  delete reinterpret_cast<SyntheticFrameData *>(owned);
}
static int32_t mockViewFrame(const NspOwnedFrame *owned, NspFrame *out) {
  if (!owned || !out)
    return -1;
  *out = reinterpret_cast<const SyntheticFrameData *>(owned)->view;
  return 0;
}
static uint64_t mockFrameStart(const NspOwnedFrame *owned) {
  return reinterpret_cast<const SyntheticFrameData *>(owned)->start;
}
static int32_t mockFrameLoudness(const NspOwnedFrame *owned,
                                 NspFrameLoudness *out) {
  if (!owned || !out)
    return -1;
  *out = reinterpret_cast<const SyntheticFrameData *>(owned)->loudness;
  return 1;
}

static void wireMockDecoder(Decoder &d, MockDecoderContext *ctx) {
  d.context = reinterpret_cast<NspDecoder *>(ctx);
  d.create = mockCreate;
  d.destroy = mockDestroy;
  d.reset = mockReset;
  d.push = mockPush;
  d.front = mockFront;
  d.pop = mockPop;
  d.take = mockTake;
  d.releaseFrame = mockReleaseFrame;
  d.viewFrame = mockViewFrame;
  d.frameStart = mockFrameStart;
  d.frameLoudness = mockFrameLoudness;
}

// --- Mock COM Objects for SpatialSubmitter::run() ---

struct MockClock final : IMFPresentationClock {
  std::atomic<LONG> refs{1};
  std::atomic<MFCLOCK_STATE> state{MFCLOCK_STATE_RUNNING};
  std::atomic<LONGLONG> time100ns{0};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == __uuidof(IMFClock) ||
        iid == __uuidof(IMFPresentationClock)) {
      *out = static_cast<IMFPresentationClock *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetClockCharacteristics(DWORD *c) override {
    *c = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetCorrelatedTime(DWORD, LONGLONG *t,
                                              MFTIME *s) override {
    *t = time100ns.load();
    *s = *t;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetContinuityKey(DWORD *k) override {
    *k = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetState(DWORD, MFCLOCK_STATE *s) override {
    *s = state.load();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetProperties(MFCLOCK_PROPERTIES *p) override {
    memset(p, 0, sizeof(*p));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetTimeSource(IMFPresentationTimeSource *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTimeSource(IMFPresentationTimeSource **) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetTime(MFTIME *t) override {
    *t = time100ns.load();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE AddClockStateSink(IMFClockStateSink *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RemoveClockStateSink(IMFClockStateSink *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Start(LONGLONG t) override {
    time100ns.store(t);
    state.store(MFCLOCK_STATE_RUNNING);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Stop() override {
    state.store(MFCLOCK_STATE_STOPPED);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Pause() override {
    state.store(MFCLOCK_STATE_PAUSED);
    return S_OK;
  }
};

struct MockAudioObject;
struct MockRenderStream;

struct MockAudioHarness {
  std::atomic<UINT32> activations{0};
  std::atomic<UINT32> defaultEndpointCalls{0};
  std::atomic<UINT32> cyclesCompleted{0};
  std::atomic<int32_t> liveObjects{0};
  std::atomic<UINT32> objectsCreated{0};
  std::atomic<UINT32> objectsReleased{0};
  std::atomic<UINT32> endOfStreamCalls{0};
  std::atomic<UINT64> nonzeroBuffersAtEnd{0};
  std::atomic<UINT64> nonzeroBuffersAtInvalidatedEnd{0};
  std::atomic<bool> failGetDeviceOnce{false};
  std::atomic<bool> injectInvalidateOnBegin{false};
  std::atomic<bool> injectInvalidateOnEnd{false};
  std::atomic<bool> injectInvalidateOnSetPosition{false};
  std::atomic<bool> injectInvalidateOnReset{false};
  std::atomic<UINT32> periodFrames{kFrameSamples};
  std::atomic<UINT32> staticMask{AudioObjectType_FrontLeft |
                                 AudioObjectType_FrontRight |
                                 AudioObjectType_LowFrequency};
  std::function<void()> onSetPosition;
  std::mutex eventLock;
  std::mutex objectLock;
  std::vector<MockAudioObject *> liveObjectList;
  struct CapturedObject {
    AudioObjectType type = AudioObjectType_None;
    std::vector<float> samples;
    std::array<float, 3> position{0.f, 0.f, 0.f};
    bool positionSet = false;
  };
  std::vector<CapturedObject> lastCycleObjects;
  HANDLE audioEvent = nullptr;
  HANDLE cycleDoneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  ~MockAudioHarness() {
    if (cycleDoneEvent)
      CloseHandle(cycleDoneEvent);
  }
  void setAudioEvent(HANDLE ev) {
    std::lock_guard g(eventLock);
    audioEvent = ev;
  }
  void triggerCycle() {
    HANDLE ev = nullptr;
    {
      std::lock_guard g(eventLock);
      ev = audioEvent;
    }
    if (ev)
      SetEvent(ev);
  }
  void registerObject(MockAudioObject *obj) {
    std::lock_guard g(objectLock);
    liveObjectList.push_back(obj);
    liveObjects.fetch_add(1);
    objectsCreated.fetch_add(1);
  }
  void unregisterObject(MockAudioObject *obj) {
    std::lock_guard g(objectLock);
    auto it = std::find(liveObjectList.begin(), liveObjectList.end(), obj);
    assert(it != liveObjectList.end());
    liveObjectList.erase(it);
    liveObjects.fetch_sub(1);
    objectsReleased.fetch_add(1);
  }
};

struct MockAudioObject final : ISpatialAudioObject {
  std::atomic<LONG> refs{1};
  AudioObjectType type = AudioObjectType_None;
  MockAudioHarness *harness = nullptr;
  MockRenderStream *ownerStream = nullptr;
  std::vector<float> buf;
  std::array<float, 3> lastPosition{0.f, 0.f, 0.f};
  bool positionSet = false;
  MockAudioObject(AudioObjectType t, MockAudioHarness *h, MockRenderStream *s)
      : type(t), harness(h), ownerStream(s), buf(4096, 0.f) {
    if (harness)
      harness->registerObject(this);
  }
  ~MockAudioObject() {
    if (harness)
      harness->unregisterObject(this);
  }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == __uuidof(ISpatialAudioObjectBase) ||
        iid == __uuidof(ISpatialAudioObject)) {
      *out = static_cast<ISpatialAudioObject *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    assert(n >= 0);
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetBuffer(BYTE **b, UINT32 *len) override {
    *b = reinterpret_cast<BYTE *>(buf.data());
    *len = UINT32(buf.size() * sizeof(float));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetEndOfStream(UINT32) override {
    if (harness)
      harness->endOfStreamCalls.fetch_add(1);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE IsActive(BOOL *a) override {
    *a = TRUE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetAudioObjectType(AudioObjectType *t) override {
    *t = type;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetPosition(float x, float y, float z) override {
    lastPosition = {x, y, z};
    positionSet = true;
    if (harness && harness->onSetPosition)
      harness->onSetPosition();
    if (harness && harness->injectInvalidateOnSetPosition.exchange(false))
      return AUDCLNT_E_DEVICE_INVALIDATED;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetVolume(float) override { return S_OK; }
};

struct MockRenderStream final : ISpatialAudioObjectRenderStream {
  std::atomic<LONG> refs{1};
  MockAudioHarness *harness = nullptr;
  explicit MockRenderStream(MockAudioHarness *h) : harness(h) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown ||
        iid == __uuidof(ISpatialAudioObjectRenderStreamBase) ||
        iid == __uuidof(ISpatialAudioObjectRenderStream)) {
      *out = static_cast<ISpatialAudioObjectRenderStream *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetAvailableDynamicObjectCount(UINT32 *c) override {
    *c = 128;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetService(REFIID, void **) override {
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE Start() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Stop() override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Reset() override {
    if (harness->injectInvalidateOnReset.exchange(false))
      return AUDCLNT_E_DEVICE_INVALIDATED;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE BeginUpdatingAudioObjects(UINT32 *avail,
                                                      UINT32 *frames) override {
    if (harness->injectInvalidateOnBegin.exchange(false))
      return AUDCLNT_E_DEVICE_INVALIDATED;
    *avail = 128;
    *frames = harness->periodFrames.load();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EndUpdatingAudioObjects() override {
    UINT64 nonzeroBuffers = 0;
    std::vector<MockAudioHarness::CapturedObject> captured;
    {
      std::lock_guard g(harness->objectLock);
      UINT32 frames = harness->periodFrames.load();
      for (auto *obj : harness->liveObjectList) {
        if (obj->ownerStream != this)
          continue;
        bool hasNonzero = false;
        for (UINT32 i = 0; i < frames && i < obj->buf.size(); i++) {
          if (obj->buf[i] != 0.f) {
            hasNonzero = true;
            break;
          }
        }
        if (hasNonzero)
          nonzeroBuffers++;
        MockAudioHarness::CapturedObject snap;
        snap.type = obj->type;
        UINT32 copyCount = std::min<UINT32>(frames, UINT32(obj->buf.size()));
        snap.samples.assign(obj->buf.begin(), obj->buf.begin() + copyCount);
        snap.position = obj->lastPosition;
        snap.positionSet = obj->positionSet;
        captured.push_back(std::move(snap));
      }
    }
    if (harness->injectInvalidateOnEnd.exchange(false)) {
      harness->nonzeroBuffersAtInvalidatedEnd.fetch_add(nonzeroBuffers);
      return AUDCLNT_E_DEVICE_INVALIDATED;
    }
    {
      std::lock_guard g(harness->objectLock);
      harness->lastCycleObjects = std::move(captured);
    }
    harness->nonzeroBuffersAtEnd.fetch_add(nonzeroBuffers);
    harness->cyclesCompleted.fetch_add(1);
    SetEvent(harness->cycleDoneEvent);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ActivateSpatialAudioObject(
      AudioObjectType type, ISpatialAudioObject **out) override {
    *out = new MockAudioObject(type, harness, this);
    return S_OK;
  }
};

struct MockSpatialClient final : ISpatialAudioClient {
  std::atomic<LONG> refs{1};
  MockAudioHarness *harness = nullptr;
  explicit MockSpatialClient(MockAudioHarness *h) : harness(h) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == __uuidof(ISpatialAudioClient)) {
      *out = static_cast<ISpatialAudioClient *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE GetStaticObjectPosition(AudioObjectType, float *x,
                                                    float *y,
                                                    float *z) override {
    *x = *y = *z = 0;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  GetNativeStaticObjectTypeMask(AudioObjectType *m) override {
    *m = AudioObjectType(harness->staticMask.load());
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetMaxDynamicObjectCount(UINT32 *v) override {
    *v = 128;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  GetSupportedAudioObjectFormatEnumerator(IAudioFormatEnumerator **) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetMaxFrameCount(const WAVEFORMATEX *,
                                             UINT32 *c) override {
    *c = 4096;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  IsAudioObjectFormatSupported(const WAVEFORMATEX *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  IsSpatialAudioStreamAvailable(REFIID, const PROPVARIANT *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ActivateSpatialAudioStream(
      const PROPVARIANT *params, REFIID, void **out) override {
    auto *p = reinterpret_cast<const SpatialAudioObjectRenderStreamActivationParams *>(
        params->blob.pBlobData);
    harness->setAudioEvent(p->EventHandle);
    harness->activations.fetch_add(1);
    *out = new MockRenderStream(harness);
    return S_OK;
  }
};

struct MockMMDevice final : IMMDevice {
  std::atomic<LONG> refs{1};
  MockAudioHarness *harness = nullptr;
  explicit MockMMDevice(MockAudioHarness *h) : harness(h) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == __uuidof(IMMDevice)) {
      *out = static_cast<IMMDevice *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE Activate(REFIID, DWORD, PROPVARIANT *,
                                     void **out) override {
    *out = new MockSpatialClient(harness);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore **) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetId(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetState(DWORD *s) override {
    *s = 1;
    return S_OK;
  }
};

struct MockDeviceEnumerator final : IMMDeviceEnumerator {
  std::atomic<LONG> refs{1};
  MockAudioHarness *harness = nullptr;
  explicit MockDeviceEnumerator(MockAudioHarness *h) : harness(h) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
    if (!out)
      return E_POINTER;
    *out = nullptr;
    if (iid == IID_IUnknown || iid == __uuidof(IMMDeviceEnumerator)) {
      *out = static_cast<IMMDeviceEnumerator *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    LONG n = --refs;
    if (!n)
      delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow, DWORD,
                                               IMMDeviceCollection **) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role,
                                                    IMMDevice **out) override {
    assert(flow == eRender && role == eConsole);
    harness->defaultEndpointCalls.fetch_add(1);
    *out = new MockMMDevice(harness);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR, IMMDevice **out) override {
    if (harness->failGetDeviceOnce.exchange(false))
      return E_FAIL;
    *out = new MockMMDevice(harness);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  RegisterEndpointNotificationCallback(IMMNotificationClient *) override {
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  UnregisterEndpointNotificationCallback(IMMNotificationClient *) override {
    return S_OK;
  }
};

static std::chrono::milliseconds waitForRecovery(
    const MockAudioHarness &harness, const SpatialSubmitter &submit,
    UINT32 expectedActivations, UINT64 expectedRecoveries,
    std::chrono::steady_clock::time_point start,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(500)) {
  while (harness.activations.load() < expectedActivations ||
         submit.deviceRecoveries.load(std::memory_order_acquire) <
             expectedRecoveries) {
    assert(submit.error.load() == S_OK);
    assert(std::chrono::steady_clock::now() - start < timeout);
    Sleep(1);
  }
  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  assert(elapsed < timeout);
  return elapsed;
}

// --- Test 1: Async preview (spatial == nullptr) drain test ---
static void testAsyncPreviewDrain() {
  TransformBase mft;
  mft.preview = true;
  mft.spatialEnabled = false;
  mft.asynchronous = true;
  mft.bits = 32;
  mft.async = std::make_unique<AsyncMftState>();
  assert(SUCCEEDED(mft.async->init([&] {
    std::lock_guard guard(mft.mutex);
    mft.pumpLocked();
  })));
  assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
  assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(mft.decoder, decCtx);

  assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0)));

  constexpr UINT32 totalBuffers = 100;
  UINT32 needInputEvents = 0;
  UINT32 haveOutputEvents = 0;
  UINT64 decodedSamples = 0;
  bool drainComplete = false;

  auto nextEvent = [&](DWORD timeoutMs, MediaEventType &kind,
                       HRESULT &status) -> bool {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeoutMs);
    for (;;) {
      IMFMediaEvent *ev = nullptr;
      HRESULT hr = mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
      if (SUCCEEDED(hr)) {
        ev->GetType(&kind);
        ev->GetStatus(&status);
        ev->Release();
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      Sleep(1);
    }
  };

  for (UINT32 i = 0; i < totalBuffers; i++) {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(200, kind, status));
    assert(SUCCEEDED(status) && kind == METransformNeedInput);
    needInputEvents++;

    IMFSample *inSample = nullptr;
    IMFMediaBuffer *inBuf = nullptr;
    assert(SUCCEEDED(MFCreateSample(&inSample)));
    assert(SUCCEEDED(MFCreateMemoryBuffer(16, &inBuf)));
    BYTE *p = nullptr;
    assert(SUCCEEDED(inBuf->Lock(&p, nullptr, nullptr)));
    memset(p, 0x11, 16);
    inBuf->Unlock();
    inBuf->SetCurrentLength(16);
    inSample->AddBuffer(inBuf);
    inBuf->Release();
    inSample->SetSampleTime(LONGLONG(i) * kFrameSamples * 10000000LL / kRate);
    assert(SUCCEEDED(mft.consume(0, inSample, 0)));
    inSample->Release();

    assert(nextEvent(200, kind, status));
    assert(SUCCEEDED(status) && kind == METransformHaveOutput);
    haveOutputEvents++;

    MFT_OUTPUT_DATA_BUFFER out{};
    DWORD outStatus = 0;
    assert(SUCCEEDED(mft.produce(0, 1, &out, &outStatus)));
    assert(out.pSample != nullptr);
    IMFMediaBuffer *outBuf = nullptr;
    assert(SUCCEEDED(out.pSample->ConvertToContiguousBuffer(&outBuf)));
    DWORD len = 0;
    BYTE *outBytes = nullptr;
    assert(SUCCEEDED(outBuf->Lock(&outBytes, nullptr, &len)));
    assert(len == kFrameSamples * 2 * 4);
    outBuf->Unlock();
    outBuf->Release();
    out.pSample->Release();
    decodedSamples += len / 8;
  }

  // Consume the trailing METransformNeedInput emitted after the 100th output.
  {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(200, kind, status));
    assert(SUCCEEDED(status) && kind == METransformNeedInput);
  }

  auto drainStart = std::chrono::steady_clock::now();
  assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0)));
  assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_COMMAND_DRAIN, 0)));
  {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(200, kind, status));
    assert(SUCCEEDED(status) && kind == METransformDrainComplete);
    drainComplete = true;
  }
  auto drainMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - drainStart)
                     .count();
  assert(drainComplete && drainMs <= 200);
  assert(needInputEvents == totalBuffers);
  assert(haveOutputEvents == totalBuffers);
  assert(decodedSamples == UINT64(totalBuffers) * kFrameSamples);
  assert(SUCCEEDED(mft.shutdownMft()));
  printf("{\"test\":\"asyncPreviewDrain\",\"passed\":true,\"inputs\":%u,"
         "\"outputs\":%u,\"decodedSamples\":%llu,\"drainMs\":%lld}\n",
         needInputEvents, haveOutputEvents, (unsigned long long)decodedSamples,
         (long long)drainMs);
}

// --- Test 2: +/-100 ppm Clock Drift over 300s (30,000 cycles) ---
static void testClockDrift(double ppm) {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  auto signal = std::make_shared<ProgressSignal>();
  auto submit = std::make_unique<SpatialSubmitter>(decoder, signal);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  constexpr UINT32 totalCycles = 30000; // 300 seconds at 10 ms/cycle
  UINT64 enqueuedFrames = 0;

  auto pushOneFrame = [&]() {
    LONGLONG pts = LONGLONG(enqueuedFrames * kFrameSamples) * 10000000LL / kRate;
    assert(mockPush(decoder.context, nullptr, 0, pts) == 0);
    NspFrame view{};
    assert(mockFront(decoder.context, &view) == 1);
    while (!submit->capacity(kFrameSamples)) {
      signal->armed.store(true, std::memory_order_seq_cst);
      if (submit->capacity(kFrameSamples)) {
        signal->armed.store(false, std::memory_order_relaxed);
        break;
      }
      assert(WaitForSingleObject(signal->event, 500) == WAIT_OBJECT_0);
    }
    assert(submit->enqueue(view) == S_OK);
    enqueuedFrames++;
  };

  // Pre-fill a small buffer of frames so the worker never underruns.
  for (int i = 0; i < 8; i++)
    pushOneFrame();

  double rateScale = 1.0 + ppm * 1e-6;
  for (UINT32 cycle = 0; cycle < totalCycles; cycle++) {
    while (submit->queuedSamples.load(std::memory_order_acquire) <
           kFrameSamples * 8)
      pushOneFrame();
    LONGLONG simTime100ns =
        LONGLONG(std::llround(double(cycle) * 100000.0 * rateScale));
    clock->time100ns.store(simTime100ns);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  }

  submit->stop();
  UINT64 hardResyncs = submit->hardResyncs.load();
  UINT64 maxStep = submit->maxCycleCursorStep.load();
  UINT64 minStep = submit->minCycleCursorStep.load();
  UINT64 maxDrift = submit->maxAbsDrift.load();
  UINT64 lateDrops = submit->lateFramesDropped.load();
  UINT64 slips = submit->slipSteps.load();
  UINT64 submittedSamples = submit->submitted.load();

  clock->Release();
  decoder.close();

  assert(hardResyncs == 0);
  assert(maxStep <= 481 && minStep >= 479);
  assert(maxDrift <= 240);
  assert(lateDrops == 0);
  assert(slips > 0);
  assert(submittedSamples == UINT64(totalCycles) * kFrameSamples);

  printf("{\"test\":\"clockDrift\",\"ppm\":%.1f,\"passed\":true,"
         "\"cycles\":%u,\"submittedSamples\":%llu,\"hardResyncs\":%llu,"
         "\"minStep\":%llu,\"maxStep\":%llu,\"maxAbsDrift\":%llu,"
         "\"slipSteps\":%llu,\"lateFramesDropped\":%llu}\n",
         ppm, totalCycles, (unsigned long long)submittedSamples,
         (unsigned long long)hardResyncs, (unsigned long long)minStep,
         (unsigned long long)maxStep, (unsigned long long)maxDrift,
         (unsigned long long)slips, (unsigned long long)lateDrops);
}

// --- Test 3: Underrun late-frame hold test (2 empty cycles = 960 samples) ---
static void testUnderrunLateFrameHold() {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  auto submit = std::make_unique<SpatialSubmitter>(decoder);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));

  auto enqueueFrame = [&](UINT64 idx) {
    LONGLONG pts = LONGLONG(idx * kFrameSamples) * 10000000LL / kRate;
    assert(mockPush(decoder.context, nullptr, 0, pts) == 0);
    NspFrame view{};
    assert(mockFront(decoder.context, &view) == 1);
    assert(submit->enqueue(view) == S_OK);
  };

  // Cycle 0: deliver Frame 0
  enqueueFrame(0);
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  // Cycle 1 & Cycle 2: 2 consecutive empty cycles (960 samples / 20 ms)
  clock->time100ns.store(100000); // 10 ms
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  clock->time100ns.store(200000); // 20 ms
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  // Cycle 3: delayed Frame 1 arrives
  enqueueFrame(1);
  clock->time100ns.store(300000); // 30 ms
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  // Cycle 4: deliver Frame 2 so Frame 1 retires cleanly
  enqueueFrame(2);
  clock->time100ns.store(400000); // 40 ms
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  // Cycle 5: retire Frame 2
  clock->time100ns.store(500000); // 50 ms
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

  submit->stop();
  UINT64 consumed = submit->consumedSamples.load();
  UINT64 lateDrops = submit->lateFramesDropped.load();
  UINT64 nonzero = submit->nonzero.load();

  clock->Release();
  decoder.close();

  // All 3 submitted frames (3 * 480 = 1440 samples) must be consumed with 0 late drops.
  assert(consumed == 3 * kFrameSamples);
  assert(lateDrops == 0);
  assert(nonzero > 0);

  printf("{\"test\":\"underrunLateFrameHold\",\"passed\":true,"
         "\"consumedSamples\":%llu,\"lateFramesDropped\":%llu,"
         "\"nonzeroValues\":%llu}\n",
         (unsigned long long)consumed, (unsigned long long)lateDrops,
         (unsigned long long)nonzero);
}

// --- Test 4: AUDCLNT_E_DEVICE_INVALIDATED recovery test ---
static void testDeviceInvalidationRecovery() {
  TransformBase mft;
  mft.preview = false;
  mft.spatialEnabled = true;
  mft.asynchronous = true;
  mft.async = std::make_unique<AsyncMftState>();
  assert(SUCCEEDED(mft.async->init([&] {
    std::lock_guard guard(mft.mutex);
    mft.pumpLocked();
  })));
  assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
  assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(mft.decoder, decCtx);

  MockAudioHarness harness;
  mft.spatial = std::make_unique<SpatialSubmitter>(mft.decoder, mft.async->progress);
  mft.spatial->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(mft.spatial->bind(clock, L"mock-endpoint", 0)));
  assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0)));

  auto enqueueOne = [&](UINT64 idx) {
    LONGLONG pts = LONGLONG(idx * kFrameSamples) * 10000000LL / kRate;
    assert(mockPush(mft.decoder.context, nullptr, 0, pts) == 0);
    NspFrame view{};
    assert(mockFront(mft.decoder.context, &view) == 1);
    assert(mft.spatial->enqueue(view) == S_OK);
  };

  for (UINT64 i = 0; i < 6; i++)
    enqueueOne(i);

  // Normal cycle 0
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  while (mft.spatial->submitted.load() < kFrameSamples)
    Sleep(1);
  UINT64 beforeBeginFault = mft.spatial->submitted.load();
  assert(beforeBeginFault == kFrameSamples);

  // Fault 1: AUDCLNT_E_DEVICE_INVALIDATED from BeginUpdatingAudioObjects()
  // Also fail GetDevice() once to exercise fallback to default eRender console endpoint.
  harness.failGetDeviceOnce.store(true);
  harness.injectInvalidateOnBegin.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(100000);
  harness.triggerCycle();

  auto beginRecoverMs =
      waitForRecovery(harness, *mft.spatial, 2, 1, t0).count();
  assert(beginRecoverMs < 500);
  assert(harness.activations.load() == 2);
  assert(harness.defaultEndpointCalls.load() >= 1);
  assert(mft.spatial->error.load() == S_OK);
  assert(mft.spatial->deviceRecoveries.load() == 1);

  // Resume playback after fault 1
  clock->time100ns.store(200000);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  while (mft.spatial->submitted.load() <= beforeBeginFault)
    Sleep(1);
  UINT64 afterBeginFault = mft.spatial->submitted.load();
  assert(afterBeginFault > beforeBeginFault);

  // Fault 2: AUDCLNT_E_DEVICE_INVALIDATED from EndUpdatingAudioObjects()
  harness.injectInvalidateOnEnd.store(true);
  auto t1 = std::chrono::steady_clock::now();
  clock->time100ns.store(300000);
  harness.triggerCycle();

  auto endRecoverMs =
      waitForRecovery(harness, *mft.spatial, 3, 2, t1).count();
  assert(endRecoverMs < 500);
  assert(harness.activations.load() == 3);
  assert(mft.spatial->error.load() == S_OK);
  assert(mft.spatial->deviceRecoveries.load() == 2);

  // Resume playback after fault 2
  clock->time100ns.store(400000);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  while (mft.spatial->submitted.load() <= afterBeginFault)
    Sleep(1);
  UINT64 afterEndFault = mft.spatial->submitted.load();
  assert(afterEndFault > afterBeginFault);

  // Verify MFT emitted 0 MEError events
  UINT32 meErrors = 0;
  for (;;) {
    IMFMediaEvent *ev = nullptr;
    if (FAILED(mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev)))
      break;
    MediaEventType kind = MEUnknown;
    ev->GetType(&kind);
    if (kind == MEError)
      meErrors++;
    ev->Release();
  }
  assert(meErrors == 0);
  assert(mft.spatial->deviceRecoveries.load() == 2);

  assert(SUCCEEDED(mft.shutdownMft()));
  clock->Release();

  printf("{\"test\":\"deviceInvalidationRecovery\",\"passed\":true,"
         "\"beginRecoverMs\":%lld,\"endRecoverMs\":%lld,"
         "\"activations\":%u,\"defaultEndpointFallbacks\":%u,"
         "\"submittedSamples\":%llu,\"meErrors\":%u}\n",
         (long long)beginRecoverMs, (long long)endRecoverMs,
         harness.activations.load(), harness.defaultEndpointCalls.load(),
         (unsigned long long)afterEndFault, meErrors);
}

// --- Test 5: Retired dynamic slot is not released again on invalidation ---
static void testRetiredSlotNotDoubleReleasedOnInvalidation() {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  auto submit = std::make_unique<SpatialSubmitter>(decoder);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  auto enqueueWithObject = [&](UINT64 idx, UINT32 objId) {
    decCtx->nextObjectId = objId;
    LONGLONG pts = LONGLONG(idx * kFrameSamples) * 10000000LL / kRate;
    assert(mockPush(decoder.context, nullptr, 0, pts) == 0);
    NspFrame view{};
    assert(mockFront(decoder.context, &view) == 1);
    assert(submit->enqueue(view) == S_OK);
  };

  // Cycle 0: dynamic object 1001 renders (3 static beds + 1 dynamic = 4 objs).
  enqueueWithObject(0, 1001u);
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.liveObjects.load() == 4);
  assert(harness.endOfStreamCalls.load() == 0);

  // Cycle 1: switch to dynamic object 1002 and invalidate on EndUpdating.
  // Object 1001 is retired by mix.retireInactive(retireSlot) before EndUpdating,
  // then recoverDevice() tears down remaining active objects without double-releasing 1001.
  enqueueWithObject(1, 1002u);
  harness.injectInvalidateOnEnd.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(100000);
  harness.triggerCycle();

  waitForRecovery(harness, *submit, 2, 1, t0);
  assert(harness.activations.load() == 2);
  assert(harness.endOfStreamCalls.load() == 1);
  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == 5);
  assert(harness.objectsReleased.load() == 5);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 1);

  // Cycle 2: resume cleanly on the rebuilt stream.
  enqueueWithObject(2, 1002u);
  clock->time100ns.store(200000);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.liveObjects.load() == 4);

  submit->stop();
  clock->Release();
  decoder.close();

  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  printf("{\"test\":\"retiredSlotNotDoubleReleasedOnInvalidation\","
         "\"passed\":true,\"endOfStreamCalls\":%u,\"objectsCreated\":%u,"
         "\"objectsReleased\":%u,\"recoveries\":%llu}\n",
         harness.endOfStreamCalls.load(), harness.objectsCreated.load(),
         harness.objectsReleased.load(),
         (unsigned long long)submit->deviceRecoveries.load());
}

// --- Test 6: Cross-generation invalidation does not submit old buffers ---
static void testCrossGenerationInvalidationNoOldBufferSubmit() {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  auto submit = std::make_unique<SpatialSubmitter>(decoder);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  auto enqueueWithObject = [&](UINT64 idx, UINT32 objId) {
    decCtx->nextObjectId = objId;
    LONGLONG pts = LONGLONG(idx * kFrameSamples) * 10000000LL / kRate;
    assert(mockPush(decoder.context, nullptr, 0, pts) == 0);
    NspFrame view{};
    assert(mockFront(decoder.context, &view) == 1);
    assert(submit->enqueue(view) == S_OK);
  };

  // Generation 0: enqueue 3 frames and complete cycle 0.
  enqueueWithObject(0, 2001u);
  enqueueWithObject(1, 2001u);
  enqueueWithObject(2, 2001u);
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.nonzeroBuffersAtEnd.load() > 0);

  // Cycle 1: during SetPosition, trigger flush() (generation 0 -> 1) and
  // return AUDCLNT_E_DEVICE_INVALIDATED. Both SetPosition and EndUpdating
  // invalidate; EndUpdating must receive all-zero buffers (no stale gen-0 PCM).
  std::atomic<bool> flushedOnce{false};
  harness.onSetPosition = [&]() {
    if (!flushedOnce.exchange(true))
      submit->flush();
  };
  harness.injectInvalidateOnSetPosition.store(true);
  harness.injectInvalidateOnEnd.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(100000);
  harness.triggerCycle();

  waitForRecovery(harness, *submit, 2, 1, t0);
  harness.onSetPosition = nullptr;
  assert(harness.activations.load() == 2);
  assert(flushedOnce.load());
  assert(harness.nonzeroBuffersAtInvalidatedEnd.load() == 0);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 1);

  // Generation 1: reset decoder timeline and enqueue gen-1 frame.
  mockReset(decoder.context);
  enqueueWithObject(0, 2002u);
  UINT64 nonzeroBeforeGen1 = harness.nonzeroBuffersAtEnd.load();
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.nonzeroBuffersAtEnd.load() > nonzeroBeforeGen1);

  // Generation 1 -> 2 transition with AUDCLNT_E_DEVICE_INVALIDATED on Reset().
  harness.injectInvalidateOnReset.store(true);
  submit->flush();
  mockReset(decoder.context);
  enqueueWithObject(0, 2003u);
  auto t1 = std::chrono::steady_clock::now();
  waitForRecovery(harness, *submit, 3, 2, t1);
  assert(harness.activations.load() == 3);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 2);

  // Verify generation 2 renders cleanly on the newly recovered stream.
  UINT64 nonzeroBeforeGen2 = harness.nonzeroBuffersAtEnd.load();
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.nonzeroBuffersAtEnd.load() > nonzeroBeforeGen2);
  assert(harness.nonzeroBuffersAtInvalidatedEnd.load() == 0);

  submit->stop();
  clock->Release();
  decoder.close();

  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  printf("{\"test\":\"crossGenerationInvalidationNoOldBufferSubmit\","
         "\"passed\":true,\"nonzeroBuffersAtInvalidatedEnd\":%llu,"
         "\"activations\":%u,\"recoveries\":%llu}\n",
         (unsigned long long)harness.nonzeroBuffersAtInvalidatedEnd.load(),
         harness.activations.load(),
         (unsigned long long)submit->deviceRecoveries.load());
}

// --- Test 7: Device recovery preserves OAMD poses and DRC ramps ---
static void testDeviceRecoveryPreservesOamdAndDrc() {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  harness.periodFrames.store(240);
  auto submit = std::make_unique<SpatialSubmitter>(
      decoder, std::shared_ptr<ProgressSignal>{}, true);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  // Frame 0 (480 samples, 2 channels): FL bed muted (-128 dB) and dynamic
  // object 101 at -6 dB, ADM (1.0, 1.0, 0.5) -> Windows (1.0, 0.5, -1.0),
  // with a 480-sample DRC ramp from 1.0 to 0.5.
  auto frame0 = std::make_unique<SyntheticFrameData>();
  frame0->start = 0;
  frame0->pts = 0;
  frame0->pcm.assign(size_t(kFrameSamples) * 2, 8388608);
  frame0->labels = {0, 24};
  frame0->objects = {{101u, 1u}};
  NspEvent bedMute{};
  bedMute.id = NSP_BED_EVENT_ID_FLAG | 0u;
  bedMute.flags = 0u;
  bedMute.sample_pos = 0;
  bedMute.gain_db = -128.f;
  bedMute.ramp = 0;
  NspEvent objPose{};
  objPose.id = 101u;
  objPose.flags = 1u;
  objPose.sample_pos = 0;
  objPose.pos[0] = 1.0;
  objPose.pos[1] = 1.0;
  objPose.pos[2] = 0.5;
  objPose.gain_db = -6.f;
  objPose.ramp = 0;
  frame0->events = {bedMute, objPose};
  frame0->loudness = {0.5f, kFrameSamples, NSP_DIALOGUE_LEVEL_NONE, 0};
  frame0->view = {frame0->pcm.data(),
                  frame0->labels.data(),
                  frame0->objects.data(),
                  frame0->events.data(),
                  0,
                  kRate,
                  kFrameSamples,
                  2u,
                  UINT32(frame0->objects.size()),
                  UINT32(frame0->events.size()),
                  0u};
  NspFrame view0 = frame0->view;
  decCtx->frames.push_back(std::move(frame0));
  assert(submit->enqueue(view0) == S_OK);

  // Cycle 0: render samples 0..239 of Frame 0.
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.liveObjects.load() == 2);

  // Trigger mid-frame device invalidation at sample 240 (5 ms).
  harness.injectInvalidateOnBegin.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(50000);
  harness.triggerCycle();
  waitForRecovery(harness, *submit, 2, 1, t0);
  assert(harness.activations.load() == 2);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 1);

  // Cycle 2: render remaining samples 240..479 of Frame 0 on the new stream.
  clock->time100ns.store(50000);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(submit->error.load() == S_OK);

  std::vector<MockAudioHarness::CapturedObject> snap;
  {
    std::lock_guard g(harness.objectLock);
    snap = harness.lastCycleObjects;
  }
  assert(snap.size() == 2);
  bool sawMutedBed = false, sawObject = false;
  const double expectedObjGain = std::pow(10.0, -6.0 / 20.0);
  for (const auto &obj : snap) {
    assert(obj.samples.size() == 240);
    if (obj.type == AudioObjectType_FrontLeft) {
      sawMutedBed = true;
      for (float v : obj.samples)
        assert(v == 0.f);
    } else if (obj.type == AudioObjectType_Dynamic) {
      sawObject = true;
      assert(obj.positionSet);
      assert(obj.position == (std::array<float, 3>{1.0f, 0.5f, -1.0f}));
      for (UINT32 i = 0; i < 240; i++) {
        double drc =
            1.0 + (0.5 - 1.0) * (double(240 + i) / double(kFrameSamples));
        float expected = float(expectedObjGain * drc);
        assert(std::fabs(obj.samples[i] - expected) < 1e-5f);
      }
    }
  }
  assert(sawMutedBed && sawObject);

  submit->stop();
  clock->Release();
  decoder.close();
  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  printf("{\"test\":\"deviceRecoveryPreservesOamdAndDrc\",\"passed\":true,"
         "\"recoveries\":%llu}\n",
         (unsigned long long)submit->deviceRecoveries.load());
}

// --- Test 8: TrueHD unknown-label recovery with changed endpoint mask ---
static void testDeviceRecoveryTrueHdUnknownLabelAndChangedMask() {
  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  harness.staticMask.store(AudioObjectType_FrontLeft |
                           AudioObjectType_FrontRight |
                           AudioObjectType_LowFrequency);
  auto submit = std::make_unique<SpatialSubmitter>(decoder);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  // Frame 0: full layout declaration (FL muted -128 dB, FR, LFE, object 301 at
  // -6 dB and ADM (1.0, 1.0, 0.5)).
  auto frame0 = std::make_unique<SyntheticFrameData>();
  frame0->start = 0;
  frame0->pts = 0;
  frame0->pcm.assign(size_t(kFrameSamples) * 4, 8388608);
  frame0->labels = {0, 1, 3, 24};
  frame0->objects = {{301u, 3u}};
  NspEvent bedMute{};
  bedMute.id = NSP_BED_EVENT_ID_FLAG | 0u;
  bedMute.flags = 0u;
  bedMute.sample_pos = 0;
  bedMute.gain_db = -128.f;
  bedMute.ramp = 0;
  NspEvent objPose{};
  objPose.id = 301u;
  objPose.flags = 1u;
  objPose.sample_pos = 0;
  objPose.pos[0] = 1.0;
  objPose.pos[1] = 1.0;
  objPose.pos[2] = 0.5;
  objPose.gain_db = -6.f;
  objPose.ramp = 0;
  frame0->events = {bedMute, objPose};
  frame0->view = {frame0->pcm.data(),
                  frame0->labels.data(),
                  frame0->objects.data(),
                  frame0->events.data(),
                  0,
                  kRate,
                  kFrameSamples,
                  4u,
                  UINT32(frame0->objects.size()),
                  UINT32(frame0->events.size()),
                  0u};
  NspFrame view0 = frame0->view;
  decCtx->frames.push_back(std::move(frame0));
  assert(submit->enqueue(view0) == S_OK);

  // Frame 1: TrueHD continuation frame with Unknown (255) labels and NO
  // lookahead frame after it.
  auto frame1 = std::make_unique<SyntheticFrameData>();
  frame1->start = kFrameSamples;
  frame1->pts = 100000;
  frame1->pcm.assign(size_t(kFrameSamples) * 4, 8388608);
  frame1->labels = {255, 255, 255, 255};
  frame1->view = {frame1->pcm.data(),
                  frame1->labels.data(),
                  nullptr,
                  nullptr,
                  100000,
                  kRate,
                  kFrameSamples,
                  4u,
                  0u,
                  0u,
                  0u};
  NspFrame view1 = frame1->view;
  decCtx->frames.push_back(std::move(frame1));
  assert(submit->enqueue(view1) == S_OK);

  // Cycle 0: render Frame 0 on the initial 2.1 static mask endpoint.
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.liveObjects.load() == 4);

  // Switch fallback endpoint to stereo-only static mask (LFE becomes dynamic)
  // and invalidate on BeginUpdatingAudioObjects before Frame 1.
  harness.staticMask.store(AudioObjectType_FrontLeft |
                           AudioObjectType_FrontRight);
  harness.injectInvalidateOnBegin.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(100000);
  harness.triggerCycle();
  waitForRecovery(harness, *submit, 2, 1, t0);
  assert(harness.activations.load() == 2);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 1);

  // Cycle 2: Frame 1 (Unknown 255 labels, empty lookahead) must prepare and
  // render on the new stereo-mask endpoint without MF_E_INVALIDMEDIATYPE.
  clock->time100ns.store(100000);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(submit->error.load() == S_OK);

  std::vector<MockAudioHarness::CapturedObject> snap;
  {
    std::lock_guard g(harness.objectLock);
    snap = harness.lastCycleObjects;
  }
  assert(snap.size() == 4);
  UINT32 staticCount = 0, dynamicCount = 0;
  bool sawMutedFl = false, sawPositionedObj = false, sawDynamicLfe = false;
  const float expectedObjGain = float(std::pow(10.0, -6.0 / 20.0));
  for (const auto &obj : snap) {
    assert(obj.samples.size() == kFrameSamples);
    if (obj.type == AudioObjectType_Dynamic) {
      dynamicCount++;
      if (obj.positionSet &&
          obj.position == (std::array<float, 3>{1.0f, 0.5f, -1.0f})) {
        sawPositionedObj = true;
        assert(std::fabs(obj.samples[0] - expectedObjGain) < 1e-5f);
      } else if (obj.positionSet &&
                 obj.position == (std::array<float, 3>{0.0f, 0.0f, 0.0f})) {
        sawDynamicLfe = true;
        assert(std::fabs(obj.samples[0] - 1.0f) < 1e-5f);
      }
    } else {
      staticCount++;
      if (obj.type == AudioObjectType_FrontLeft) {
        sawMutedFl = true;
        for (float v : obj.samples)
          assert(v == 0.f);
      }
    }
  }
  assert(staticCount == 2 && dynamicCount == 2);
  assert(sawMutedFl && sawPositionedObj && sawDynamicLfe);

  submit->stop();
  clock->Release();
  decoder.close();
  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  printf("{\"test\":\"deviceRecoveryTrueHdUnknownLabelAndChangedMask\","
         "\"passed\":true,\"staticCount\":%u,\"dynamicCount\":%u,"
         "\"recoveries\":%llu}\n",
         staticCount, dynamicCount,
         (unsigned long long)submit->deviceRecoveries.load());
}

// --- Test 9: Clock jump during device recovery drops B and preserves DRC + layout ---
static void testDeviceRecoveryClockJumpDroppedFrameDrcAndLayout() {
  constexpr UINT32 kAuSamples = 40;
  auto samplesTo100ns = [](UINT64 samples) -> LONGLONG {
    return LONGLONG((samples * 10000000ULL + kRate - 1) / kRate);
  };

  Decoder decoder;
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(decoder, decCtx);

  MockAudioHarness harness;
  harness.periodFrames.store(kAuSamples);
  harness.staticMask.store(AudioObjectType_FrontLeft |
                           AudioObjectType_FrontRight);
  auto submit = std::make_unique<SpatialSubmitter>(
      decoder, std::shared_ptr<ProgressSignal>{}, true);
  submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };

  auto *clock = new MockClock();
  assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  // Frame A (samples 0..39): 2ch [FL, Obj 101], DRC gain 1.0.
  auto frameA = std::make_unique<SyntheticFrameData>();
  frameA->start = 0;
  frameA->pts = 0;
  frameA->pcm.assign(size_t(kAuSamples) * 2, 8388608);
  frameA->labels = {0, 24};
  frameA->objects = {{101u, 1u}};
  frameA->loudness = {1.0f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
  frameA->view = {frameA->pcm.data(),
                  frameA->labels.data(),
                  frameA->objects.data(),
                  nullptr,
                  frameA->pts,
                  kRate,
                  kAuSamples,
                  2u,
                  UINT32(frameA->objects.size()),
                  0u,
                  0u};
  NspFrame viewA = frameA->view;
  decCtx->frames.push_back(std::move(frameA));
  assert(submit->enqueue(viewA) == S_OK);

  // Frame B (samples 40..79): skipped as late after device recovery.
  // Declares changed 3ch layout [FL, FR, Obj 202], OAMD pose for Obj 202,
  // and a 40-sample DRC ramp to 0.25.
  auto frameB = std::make_unique<SyntheticFrameData>();
  frameB->start = kAuSamples;
  frameB->pts = samplesTo100ns(kAuSamples);
  frameB->pcm.assign(size_t(kAuSamples) * 3, 8388608);
  frameB->labels = {0, 1, 24};
  frameB->objects = {{202u, 2u}};
  NspEvent objPoseB{};
  objPoseB.id = 202u;
  objPoseB.flags = 1u;
  objPoseB.sample_pos = kAuSamples;
  objPoseB.pos[0] = 1.0;
  objPoseB.pos[1] = 1.0;
  objPoseB.pos[2] = 0.5;
  objPoseB.gain_db = -6.f;
  objPoseB.ramp = 0;
  frameB->events = {objPoseB};
  frameB->loudness = {0.25f, kAuSamples, NSP_DIALOGUE_LEVEL_NONE, 0};
  frameB->view = {frameB->pcm.data(),
                  frameB->labels.data(),
                  frameB->objects.data(),
                  frameB->events.data(),
                  frameB->pts,
                  kRate,
                  kAuSamples,
                  3u,
                  UINT32(frameB->objects.size()),
                  UINT32(frameB->events.size()),
                  0u};
  NspFrame viewB = frameB->view;
  decCtx->frames.push_back(std::move(frameB));
  assert(submit->enqueue(viewB) == S_OK);

  // Frame C (samples 80..119): Unknown (255) labels with no lookahead,
  // 40-sample DRC ramp back to 1.0.
  auto frameC = std::make_unique<SyntheticFrameData>();
  frameC->start = kAuSamples * 2;
  frameC->pts = samplesTo100ns(kAuSamples * 2);
  frameC->pcm.assign(size_t(kAuSamples) * 3, 8388608);
  frameC->labels = {255, 255, 255};
  frameC->loudness = {1.0f, kAuSamples, NSP_DIALOGUE_LEVEL_NONE, 0};
  frameC->view = {frameC->pcm.data(),
                  frameC->labels.data(),
                  nullptr,
                  nullptr,
                  frameC->pts,
                  kRate,
                  kAuSamples,
                  3u,
                  0u,
                  0u,
                  0u};
  NspFrame viewC = frameC->view;
  decCtx->frames.push_back(std::move(frameC));
  assert(submit->enqueue(viewC) == S_OK);

  // Cycle 0: render Frame A at gain 1.0.
  clock->time100ns.store(0);
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(harness.liveObjects.load() == 2);

  // Trigger device invalidation before Frame B and wait for recovery.
  harness.injectInvalidateOnBegin.store(true);
  auto t0 = std::chrono::steady_clock::now();
  clock->time100ns.store(samplesTo100ns(kAuSamples));
  harness.triggerCycle();
  waitForRecovery(harness, *submit, 2, 1, t0);
  assert(harness.activations.load() == 2);
  assert(submit->error.load() == S_OK);
  assert(submit->deviceRecoveries.load() == 1);
  assert(harness.liveObjects.load() == 0);

  // Simulate clock advancing past Frame B during the 20 ms recovery backoff:
  // sample cursor resamples at sample 80, dropping Frame B and rendering C.
  clock->time100ns.store(samplesTo100ns(kAuSamples * 2));
  harness.triggerCycle();
  assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  assert(submit->error.load() == S_OK);
  assert(submit->lateFramesDropped.load() == 1);

  std::vector<MockAudioHarness::CapturedObject> snap;
  {
    std::lock_guard g(harness.objectLock);
    snap = harness.lastCycleObjects;
  }
  assert(snap.size() == 3);
  bool sawFl = false, sawFr = false, sawObj202 = false;
  const double expectedObjGain = std::pow(10.0, -6.0 / 20.0);
  for (const auto &obj : snap) {
    assert(obj.samples.size() == kAuSamples);
    if (obj.type == AudioObjectType_FrontLeft) {
      sawFl = true;
      for (UINT32 i = 0; i < kAuSamples; i++) {
        double drc = 0.25 + (1.0 - 0.25) * (double(i) / double(kAuSamples));
        assert(std::fabs(obj.samples[i] - float(drc)) < 1e-5f);
      }
    } else if (obj.type == AudioObjectType_FrontRight) {
      sawFr = true;
      for (UINT32 i = 0; i < kAuSamples; i++) {
        double drc = 0.25 + (1.0 - 0.25) * (double(i) / double(kAuSamples));
        assert(std::fabs(obj.samples[i] - float(drc)) < 1e-5f);
      }
    } else if (obj.type == AudioObjectType_Dynamic) {
      sawObj202 = true;
      assert(obj.positionSet);
      assert(obj.position == (std::array<float, 3>{1.0f, 0.5f, -1.0f}));
      for (UINT32 i = 0; i < kAuSamples; i++) {
        double drc = 0.25 + (1.0 - 0.25) * (double(i) / double(kAuSamples));
        float expected = float(expectedObjGain * drc);
        assert(std::fabs(obj.samples[i] - expected) < 1e-5f);
      }
    }
  }
  assert(sawFl && sawFr && sawObj202);

  submit->stop();
  clock->Release();
  decoder.close();
  assert(harness.liveObjects.load() == 0);
  assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  printf("{\"test\":\"deviceRecoveryClockJumpDroppedFrameDrcAndLayout\","
         "\"passed\":true,\"lateFramesDropped\":%llu,\"recoveries\":%llu}\n",
         (unsigned long long)submit->lateFramesDropped.load(),
         (unsigned long long)submit->deviceRecoveries.load());
}

// --- Test 10: Fully skipped & partially rendered NEW_SEGMENT openers across
// device recovery ---
static void testDeviceRecoveryNewSegmentOpenerSkippedAndPartiallyRendered() {
  constexpr UINT32 kAuSamples = 40;
  auto samplesTo100ns = [](UINT64 samples) -> LONGLONG {
    return LONGLONG((samples * 10000000ULL + kRate - 1) / kRate);
  };
  auto makeStereoPcm = [](UINT32 n) {
    std::vector<int32_t> pcm(size_t(n) * 2);
    for (UINT32 i = 0; i < n; i++) {
      pcm[size_t(i) * 2 + 0] = 2097152; // 0.25f
      pcm[size_t(i) * 2 + 1] = 4194304; // 0.50f
    }
    return pcm;
  };

  // Part A: Fully skipped NEW_SEGMENT [255, 255] opener across device recovery
  // + clock jump must arm pendingSegmentBoundary, preserve DRC ramp, and
  // resolve [FL, FR] via queued declaration lookahead on the next [255, 255].
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(
        decoder, std::shared_ptr<ProgressSignal>{}, true);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
    assert(harness.activations.load() == 1);

    // Frame 0 (0..39): [FL, muted Object #10], DRC 1.0.
    auto f0 = std::make_unique<SyntheticFrameData>();
    f0->start = 0;
    f0->pts = 0;
    f0->pcm = makeStereoPcm(kAuSamples);
    f0->labels = {0, 24};
    f0->objects = {{10u, 1u}};
    NspEvent muteObj{};
    muteObj.id = 10u;
    muteObj.flags = 1u;
    muteObj.sample_pos = 0;
    muteObj.pos[0] = 0.5;
    muteObj.pos[1] = 1.0;
    muteObj.pos[2] = 0.0;
    muteObj.gain_db = -128.f;
    muteObj.ramp = 0;
    f0->events = {muteObj};
    f0->loudness = {1.0f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
    f0->view = {f0->pcm.data(),
                f0->labels.data(),
                f0->objects.data(),
                f0->events.data(),
                f0->pts,
                kRate,
                kAuSamples,
                2u,
                UINT32(f0->objects.size()),
                UINT32(f0->events.size()),
                0u};
    NspFrame v0 = f0->view;
    decCtx->frames.push_back(std::move(f0));
    assert(submit->enqueue(v0) == S_OK);

    // Frame 1 (40..79): NEW_SEGMENT [255, 255] opener with DRC ramp to 0.5,
    // fully skipped during device recovery backoff.
    auto f1 = std::make_unique<SyntheticFrameData>();
    f1->start = kAuSamples;
    f1->pts = samplesTo100ns(kAuSamples);
    f1->pcm = makeStereoPcm(kAuSamples);
    f1->labels = {255, 255};
    f1->loudness = {0.5f, kAuSamples, NSP_DIALOGUE_LEVEL_NONE, 0};
    f1->view = {f1->pcm.data(),
                f1->labels.data(),
                nullptr,
                nullptr,
                f1->pts,
                kRate,
                kAuSamples,
                2u,
                0u,
                0u,
                NSP_FRAME_FLAG_NEW_SEGMENT};
    NspFrame v1 = f1->view;
    decCtx->frames.push_back(std::move(f1));
    assert(submit->enqueue(v1) == S_OK);

    // Frame 2 (80..119): playable [255, 255] with DRC ramp back to 1.0.
    auto f2 = std::make_unique<SyntheticFrameData>();
    f2->start = kAuSamples * 2;
    f2->pts = samplesTo100ns(kAuSamples * 2);
    f2->pcm = makeStereoPcm(kAuSamples);
    f2->labels = {255, 255};
    f2->loudness = {1.0f, kAuSamples, NSP_DIALOGUE_LEVEL_NONE, 0};
    f2->view = {f2->pcm.data(), f2->labels.data(), nullptr, nullptr, f2->pts,
                kRate,          kAuSamples,        2u,      0u,      0u,
                0u};
    NspFrame v2 = f2->view;
    decCtx->frames.push_back(std::move(f2));
    assert(submit->enqueue(v2) == S_OK);

    // Frame 3 (120..159): queued complete [FL, FR] declaration for lookahead.
    auto f3 = std::make_unique<SyntheticFrameData>();
    f3->start = kAuSamples * 3;
    f3->pts = samplesTo100ns(kAuSamples * 3);
    f3->pcm = makeStereoPcm(kAuSamples);
    f3->labels = {0, 1};
    f3->loudness = {1.0f, 0, NSP_DIALOGUE_LEVEL_NONE, 0};
    f3->view = {f3->pcm.data(), f3->labels.data(), nullptr, nullptr, f3->pts,
                kRate,          kAuSamples,        2u,      0u,      0u,
                0u};
    NspFrame v3 = f3->view;
    decCtx->frames.push_back(std::move(f3));
    assert(submit->enqueue(v3) == S_OK);

    // Cycle 0: render Frame 0 ([FL, muted Object #10]).
    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(harness.liveObjects.load() == 2);

    // Invalidate before Frame 1 and wait for recovery.
    harness.injectInvalidateOnBegin.store(true);
    auto t0 = std::chrono::steady_clock::now();
    clock->time100ns.store(samplesTo100ns(kAuSamples));
    harness.triggerCycle();
    waitForRecovery(harness, *submit, 2, 1, t0);
    assert(harness.activations.load() == 2);
    assert(submit->error.load() == S_OK);
    assert(submit->deviceRecoveries.load() == 1);

    // Clock jumps past Frame 1 (sample 80): Frame 1 is skipped as late,
    // Frame 2 resolves [FL, FR] via Frame 3 lookahead with DRC starting at 0.5.
    clock->time100ns.store(samplesTo100ns(kAuSamples * 2));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(submit->error.load() == S_OK);
    assert(submit->lateFramesDropped.load() == 1);

    std::vector<MockAudioHarness::CapturedObject> snap;
    {
      std::lock_guard g(harness.objectLock);
      snap = harness.lastCycleObjects;
    }
    assert(snap.size() == 2);
    bool sawFl = false, sawFr = false;
    for (const auto &obj : snap) {
      assert(obj.samples.size() == kAuSamples);
      if (obj.type == AudioObjectType_FrontLeft) {
        sawFl = true;
        for (UINT32 i = 0; i < kAuSamples; i++) {
          double drc = 0.5 + (1.0 - 0.5) * (double(i) / double(kAuSamples));
          assert(std::fabs(obj.samples[i] - float(0.25 * drc)) < 1e-5f);
        }
      } else if (obj.type == AudioObjectType_FrontRight) {
        sawFr = true;
        for (UINT32 i = 0; i < kAuSamples; i++) {
          double drc = 0.5 + (1.0 - 0.5) * (double(i) / double(kAuSamples));
          assert(std::fabs(obj.samples[i] - float(0.50 * drc)) < 1e-5f);
        }
      }
    }
    assert(sawFl && sawFr);

    submit->stop();
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
    assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  }

  // Part B: Partially rendered NEW_SEGMENT [255, 255] opener across device
  // recovery + clock jump past its remainder must NOT re-arm
  // pendingSegmentBoundary or increment lateFramesDropped, so the next
  // [255, 255] frame with empty lookahead rebuilds [FL, FR] cleanly.
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples / 2); // 20 samples per cycle
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(
        decoder, std::shared_ptr<ProgressSignal>{}, false);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));
    assert(harness.activations.load() == 1);

    // Frame 0 (0..39): [FL, muted Object #10].
    auto f0 = std::make_unique<SyntheticFrameData>();
    f0->start = 0;
    f0->pts = 0;
    f0->pcm = makeStereoPcm(kAuSamples);
    f0->labels = {0, 24};
    f0->objects = {{10u, 1u}};
    NspEvent muteObj{};
    muteObj.id = 10u;
    muteObj.flags = 1u;
    muteObj.sample_pos = 0;
    muteObj.pos[0] = 0.5;
    muteObj.pos[1] = 1.0;
    muteObj.pos[2] = 0.0;
    muteObj.gain_db = -128.f;
    muteObj.ramp = 0;
    f0->events = {muteObj};
    f0->view = {f0->pcm.data(),
                f0->labels.data(),
                f0->objects.data(),
                f0->events.data(),
                f0->pts,
                kRate,
                kAuSamples,
                2u,
                UINT32(f0->objects.size()),
                UINT32(f0->events.size()),
                0u};
    NspFrame v0 = f0->view;
    decCtx->frames.push_back(std::move(f0));
    assert(submit->enqueue(v0) == S_OK);

    // Frame 1 (40..79): NEW_SEGMENT [255, 255] opener.
    auto f1 = std::make_unique<SyntheticFrameData>();
    f1->start = kAuSamples;
    f1->pts = samplesTo100ns(kAuSamples);
    f1->pcm = makeStereoPcm(kAuSamples);
    f1->labels = {255, 255};
    f1->view = {f1->pcm.data(),
                f1->labels.data(),
                nullptr,
                nullptr,
                f1->pts,
                kRate,
                kAuSamples,
                2u,
                0u,
                0u,
                NSP_FRAME_FLAG_NEW_SEGMENT};
    NspFrame v1 = f1->view;
    decCtx->frames.push_back(std::move(f1));
    assert(submit->enqueue(v1) == S_OK);

    // Frame 2 (80..119): [255, 255] continuation rendered immediately after
    // Frame 1's remainder is skipped across device recovery.
    auto f2 = std::make_unique<SyntheticFrameData>();
    f2->start = kAuSamples * 2;
    f2->pts = samplesTo100ns(kAuSamples * 2);
    f2->pcm = makeStereoPcm(kAuSamples);
    f2->labels = {255, 255};
    f2->view = {f2->pcm.data(), f2->labels.data(), nullptr, nullptr, f2->pts,
                kRate,          kAuSamples,        2u,      0u,      0u,
                0u};
    NspFrame v2 = f2->view;
    decCtx->frames.push_back(std::move(f2));
    assert(submit->enqueue(v2) == S_OK);

    // Frame 3 (120..159): complete [FL, FR] declaration used for Frame 1
    // lookahead in Cycle 2.
    auto f3 = std::make_unique<SyntheticFrameData>();
    f3->start = kAuSamples * 3;
    f3->pts = samplesTo100ns(kAuSamples * 3);
    f3->pcm = makeStereoPcm(kAuSamples);
    f3->labels = {0, 1};
    f3->view = {f3->pcm.data(), f3->labels.data(), nullptr, nullptr, f3->pts,
                kRate,          kAuSamples,        2u,      0u,      0u,
                0u};
    NspFrame v3 = f3->view;
    decCtx->frames.push_back(std::move(f3));
    assert(submit->enqueue(v3) == S_OK);

    // Cycles 0..1: render Frame 0 (0..19, 20..39).
    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    clock->time100ns.store(samplesTo100ns(kAuSamples / 2));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

    // Cycle 2: partially render Frame 1 (40..59 -> activeRendered becomes true,
    // lookahead resolves [FL, FR] from Frame 3).
    clock->time100ns.store(samplesTo100ns(kAuSamples));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);

    // Invalidate mid-Frame 1 before samples 60..79.
    harness.injectInvalidateOnBegin.store(true);
    auto t0 = std::chrono::steady_clock::now();
    clock->time100ns.store(samplesTo100ns(kAuSamples + kAuSamples / 2));
    harness.triggerCycle();
    waitForRecovery(harness, *submit, 2, 1, t0);
    assert(harness.activations.load() == 2);
    assert(submit->error.load() == S_OK);
    assert(submit->deviceRecoveries.load() == 1);

    // Clock jumps to sample 80 (past Frame 1 remainder 60..79):
    // Frame 1 retires with activeRendered=true (lateFramesDropped stays 0 and
    // pendingSegmentBoundary is not re-armed); Frame 2 ([255, 255]) rebuilds
    // [FL, FR] cleanly.
    clock->time100ns.store(samplesTo100ns(kAuSamples * 2));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(submit->error.load() == S_OK);
    assert(submit->lateFramesDropped.load() == 0);

    std::vector<MockAudioHarness::CapturedObject> snap;
    {
      std::lock_guard g(harness.objectLock);
      snap = harness.lastCycleObjects;
    }
    assert(snap.size() == 2);
    bool sawFl = false, sawFr = false;
    for (const auto &obj : snap) {
      assert(obj.samples.size() == kAuSamples / 2);
      if (obj.type == AudioObjectType_FrontLeft) {
        sawFl = true;
        for (float v : obj.samples)
          assert(std::fabs(v - 0.25f) < 1e-5f);
      } else if (obj.type == AudioObjectType_FrontRight) {
        sawFr = true;
        for (float v : obj.samples)
          assert(std::fabs(v - 0.50f) < 1e-5f);
      }
    }
    assert(sawFl && sawFr);

    submit->stop();
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
    assert(harness.objectsCreated.load() == harness.objectsReleased.load());
  }

  puts("{\"test\":\"deviceRecoveryNewSegmentOpenerSkippedAndPartiallyRendered\""
       ",\"passed\":true}");
}

// --- Test 11: Deferred OAMD label wait, bounds, queue-full, flush, and
// recovery ---
static void testDeferredOamdLabelWaitAndBounds() {
  constexpr UINT32 kAuSamples = 40;
  constexpr UINT32 kPeriod = 480;
  auto samplesTo100ns = [](UINT64 samples) -> LONGLONG {
    return LONGLONG((samples * 10000000ULL + kRate - 1) / kRate);
  };
  auto makeStereoPcm = [](UINT32 n, int32_t ch0, int32_t ch1) {
    std::vector<int32_t> pcm(size_t(n) * 2);
    for (UINT32 i = 0; i < n; i++) {
      pcm[size_t(i) * 2 + 0] = ch0;
      pcm[size_t(i) * 2 + 1] = ch1;
    }
    return pcm;
  };
  auto pushFrame = [&](MockDecoderContext *decCtx, SpatialSubmitter &submit,
                       UINT64 start, UINT32 samples,
                       const std::vector<uint8_t> &labels,
                       const std::vector<NspObject> &objs, UINT32 flags,
                       int32_t ch0 = 2097152, int32_t ch1 = 4194304) {
    auto f = std::make_unique<SyntheticFrameData>();
    f->start = start;
    f->pts = samplesTo100ns(start);
    f->pcm = makeStereoPcm(samples, ch0, ch1);
    f->labels = labels;
    f->objects = objs;
    f->view = {f->pcm.data(),
               f->labels.data(),
               f->objects.empty() ? nullptr : f->objects.data(),
               nullptr,
               f->pts,
               kRate,
               samples,
               2u,
               UINT32(f->objects.size()),
               0u,
               flags};
    NspFrame view = f->view;
    decCtx->frames.push_back(std::move(f));
    return submit.enqueue(view);
  };

  // Part A: Startup unlabeled frame waits silently without exiting worker or
  // dropping frame 0, then renders once declaring OAMD frame arrives.
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(decoder);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));

    assert(pushFrame(decCtx, *submit, 0, kAuSamples, {255, 255}, {}, 0u) ==
           S_OK);

    // Run 3 cycles while waiting: worker stays alive, outputs silence, holds
    // cursor at frame 0.
    for (UINT32 c = 0; c < 3; c++) {
      clock->time100ns.store(samplesTo100ns(UINT64(c) * kAuSamples));
      harness.triggerCycle();
      assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
      assert(submit->error.load() == S_OK);
      assert(harness.nonzeroBuffersAtEnd.load() == 0);
      assert(submit->nonzero.load() == 0);
    }

    // Queue declaring frame 1 ([FL, FR]); next cycle renders frame 0 cleanly.
    assert(pushFrame(decCtx, *submit, kAuSamples, kAuSamples, {0, 1}, {},
                     0u) == S_OK);
    clock->time100ns.store(samplesTo100ns(3 * kAuSamples));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(harness.nonzeroBuffersAtEnd.load() > 0);

    submit->stop();
    assert(submit->error.load() == S_OK);
    assert(submit->nonzero.load() == UINT64(kAuSamples) * 2);
    assert(submit->lateFramesDropped.load() == 0);
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
  }

  // Part B: Mid-stream substream change (NEW_SEGMENT + Unknown labels) waits
  // silently, holds cursor at boundary, then renders updated layout once OAMD
  // arrives.
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(decoder);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));

    assert(pushFrame(decCtx, *submit, 0, kAuSamples, {0, 24}, {{10u, 1u}},
                     0u) == S_OK);
    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(submit->error.load() == S_OK);
    UINT64 nonzeroBuffersBefore = harness.nonzeroBuffersAtEnd.load();
    assert(nonzeroBuffersBefore > 0);
    auto waitNonzero = [&](UINT64 minVal) {
      auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (submit->nonzero.load() < minVal) {
        assert(std::chrono::steady_clock::now() < deadline);
        Sleep(1);
      }
    };
    waitNonzero(1);
    UINT64 nonzeroBefore = submit->nonzero.load();

    // Enqueue NEW_SEGMENT unlabeled frame 1 without declaring frame yet.
    assert(pushFrame(decCtx, *submit, kAuSamples, kAuSamples, {255, 255}, {},
                     NSP_FRAME_FLAG_NEW_SEGMENT) == S_OK);
    for (UINT32 c = 0; c < 3; c++) {
      clock->time100ns.store(samplesTo100ns(UINT64(c + 1) * kAuSamples));
      harness.triggerCycle();
      assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
      assert(submit->error.load() == S_OK);
      assert(harness.nonzeroBuffersAtEnd.load() == nonzeroBuffersBefore);
      assert(submit->nonzero.load() == nonzeroBefore);
    }

    // Enqueue declaring [FL, FR] frame 2 -> frame 1 renders with new layout.
    assert(pushFrame(decCtx, *submit, kAuSamples * 2, kAuSamples, {0, 1}, {},
                     0u) == S_OK);
    clock->time100ns.store(samplesTo100ns(4 * kAuSamples));
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(harness.nonzeroBuffersAtEnd.load() > nonzeroBuffersBefore);

    submit->stop();
    assert(submit->error.load() == S_OK);
    assert(submit->nonzero.load() > nonzeroBefore);
    assert(submit->lateFramesDropped.load() == 0);
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
  }

  // Part C: Wait bound expiration sets error = MF_E_INVALIDMEDIATYPE and emits
  // MEError via TransformBase::pumpLocked. Exercise repeatedly to cover
  // asynchronous progress-signal wakeup and QueueEvent/GetEvent handoff.
  constexpr UINT32 kPartCIterations = 16;
  for (UINT32 iter = 0; iter < kPartCIterations; iter++) {
    TransformBase mft;
    mft.spatialEnabled = true;
    mft.asynchronous = true;
    mft.async = std::make_unique<AsyncMftState>();
    assert(SUCCEEDED(mft.async->init([&] {
      std::lock_guard guard(mft.mutex);
      mft.pumpLocked();
    })));
    assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
    assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(mft.decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kPeriod);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    mft.spatial = std::make_unique<SpatialSubmitter>(mft.decoder,
                                                     mft.async->progress);
    mft.spatial->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(mft.spatial->bind(clock, L"mock-endpoint", 0)));
    assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0)));
    assert(pushFrame(decCtx, *mft.spatial, 0, kAuSamples, {255, 255}, {},
                     0u) == S_OK);

    const UINT32 maxCycles =
        UINT32((SpatialSubmitter::kLabelWaitMaxSamples + kPeriod - 1) /
               kPeriod);
    for (UINT32 c = 0; c < maxCycles; c++) {
      clock->time100ns.store(samplesTo100ns(UINT64(c) * kPeriod));
      harness.triggerCycle();
      assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    }

    auto errorStart = std::chrono::steady_clock::now();
    auto errorDeadline = errorStart + std::chrono::seconds(2);
    while (mft.spatial->error.load() == S_OK) {
      assert(std::chrono::steady_clock::now() < errorDeadline);
      Sleep(1);
    }
    auto errorWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - errorStart)
                           .count();
    assert(mft.spatial->error.load() == MF_E_INVALIDMEDIATYPE);

    // Verify TransformBase::pumpLocked emits MEError with
    // MF_E_INVALIDMEDIATYPE using its own bounded wait for async delivery.
    auto eventStart = std::chrono::steady_clock::now();
    auto eventDeadline = eventStart + std::chrono::seconds(5);
    bool sawError = false;
    UINT32 drainedEvents = 0;
    MediaEventType lastEventKind = MEUnknown;
    HRESULT lastEventStatus = S_OK;
    HRESULT lastGetEventHr = S_OK;
    while (!sawError && std::chrono::steady_clock::now() < eventDeadline) {
      IMFMediaEvent *ev = nullptr;
      HRESULT getHr = mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
      lastGetEventHr = getHr;
      if (SUCCEEDED(getHr)) {
        MediaEventType kind = MEUnknown;
        HRESULT status = S_OK;
        assert(SUCCEEDED(ev->GetType(&kind)));
        assert(SUCCEEDED(ev->GetStatus(&status)));
        ev->Release();
        drainedEvents++;
        lastEventKind = kind;
        lastEventStatus = status;
        if (kind == MEError) {
          assert(status == MF_E_INVALIDMEDIATYPE);
          sawError = true;
        }
      } else if (getHr == MF_E_NO_EVENTS_AVAILABLE) {
        Sleep(1);
      } else {
        break;
      }
    }
    if (!sawError) {
      auto eventWaitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - eventStart)
                             .count();
      bool errorSent = false;
      {
        std::lock_guard guard(mft.mutex);
        errorSent = mft.async->errorSent;
      }
      fprintf(stderr,
              "deferredOamdLabelWaitAndBounds Part C missing MEError "
              "(iter=%u errorWaitMs=%lld eventWaitMs=%lld spatialError=0x%08lx "
              "progressSignals=%llu progressSignalFailures=%llu "
              "pumpCount=%llu lastWait=%lu errorEventAttempts=%llu "
              "lastErrorEventHr=0x%08lx errorSent=%d drainedEvents=%u "
              "lastEventKind=%lu lastEventStatus=0x%08lx "
              "lastGetEventHr=0x%08lx)\n",
              iter, (long long)errorWaitMs, (long long)eventWaitMs,
              (unsigned long)mft.spatial->error.load(),
              (unsigned long long)mft.async->progress->signals.load(),
              (unsigned long long)mft.async->progress->signalFailures.load(),
              (unsigned long long)mft.async->pumpCount.load(),
              (unsigned long)mft.async->lastWaitResult.load(),
              (unsigned long long)mft.async->errorEventAttempts.load(),
              (unsigned long)mft.async->lastErrorEventResult.load(),
              errorSent ? 1 : 0, drainedEvents, (unsigned long)lastEventKind,
              (unsigned long)lastEventStatus, (unsigned long)lastGetEventHr);
    }
    assert(sawError);
    {
      std::lock_guard guard(mft.mutex);
      assert(mft.async->errorSent);
      assert(mft.async->progress->signals.load() >= 1);
      assert(mft.async->progress->signalFailures.load() == 0);
      assert(mft.async->errorEventAttempts.load() >= 1);
      assert(SUCCEEDED(mft.async->lastErrorEventResult.load()));
    }

    assert(SUCCEEDED(mft.shutdownMft()));
    clock->Release();
    assert(harness.liveObjects.load() == 0);
  }

  // Part C2: Failed QueueEvent during pumpLocked() must not latch errorSent.
  {
    TransformBase mft;
    mft.spatialEnabled = true;
    mft.asynchronous = true;
    mft.async = std::make_unique<AsyncMftState>();
    assert(SUCCEEDED(mft.async->init([&] {
      std::lock_guard guard(mft.mutex);
      mft.pumpLocked();
    })));
    assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
    assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(mft.decoder, decCtx);
    mft.spatial = std::make_unique<SpatialSubmitter>(mft.decoder,
                                                     mft.async->progress);
    mft.spatial->error.store(MF_E_INVALIDMEDIATYPE);

    // Shut down the event queue so QueueEvent fails with MF_E_SHUTDOWN.
    assert(SUCCEEDED(mft.async->events->Shutdown()));
    {
      std::lock_guard guard(mft.mutex);
      mft.pumpLocked();
      assert(!mft.async->errorSent);
    }
    assert(mft.async->errorEventAttempts.load() == 1);
    assert(FAILED(mft.async->lastErrorEventResult.load()));

    // Replacing with a live event queue allows retry and latches errorSent.
    mft.async->events->Release();
    mft.async->events = nullptr;
    assert(SUCCEEDED(MFCreateEventQueue(&mft.async->events)));
    {
      std::lock_guard guard(mft.mutex);
      mft.pumpLocked();
      assert(mft.async->errorSent);
    }
    assert(mft.async->errorEventAttempts.load() == 2);
    assert(SUCCEEDED(mft.async->lastErrorEventResult.load()));

    IMFMediaEvent *ev = nullptr;
    assert(SUCCEEDED(mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev)));
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(SUCCEEDED(ev->GetType(&kind)));
    assert(SUCCEEDED(ev->GetStatus(&status)));
    ev->Release();
    assert(kind == MEError);
    assert(status == MF_E_INVALIDMEDIATYPE);
    assert(SUCCEEDED(mft.shutdownMft()));
  }

  // Part C3: Pausing the pump thread after QueueEvent makes MEError visible
  // but before AsyncMftState::event() records the attempt must not race with
  // success-path diagnostic assertions synchronized on mft.mutex.
  {
    struct DelayingEventQueue final : IMFMediaEventQueue {
      std::atomic<LONG> refs{1};
      IMFMediaEventQueue *inner = nullptr;
      HANDLE queuedEvent = nullptr;
      HANDLE releaseEvent = nullptr;
      std::atomic<bool> pausedOnce{false};
      DelayingEventQueue(IMFMediaEventQueue *q, HANDLE queued, HANDLE release)
          : inner(q), queuedEvent(queued), releaseEvent(release) {}
      ~DelayingEventQueue() {
        if (inner)
          inner->Release();
      }
      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,
                                               void **out) override {
        if (!out)
          return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IMFMediaEventQueue)) {
          *out = static_cast<IMFMediaEventQueue *>(this);
          AddRef();
          return S_OK;
        }
        return E_NOINTERFACE;
      }
      ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
      ULONG STDMETHODCALLTYPE Release() override {
        LONG n = --refs;
        if (!n)
          delete this;
        return n;
      }
      HRESULT STDMETHODCALLTYPE GetEvent(DWORD dwFlags,
                                         IMFMediaEvent **ppEvent) override {
        return inner->GetEvent(dwFlags, ppEvent);
      }
      HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback *pCallback,
                                              IUnknown *punkState) override {
        return inner->BeginGetEvent(pCallback, punkState);
      }
      HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult *pResult,
                                            IMFMediaEvent **ppEvent) override {
        return inner->EndGetEvent(pResult, ppEvent);
      }
      HRESULT STDMETHODCALLTYPE QueueEvent(IMFMediaEvent *pEvent) override {
        HRESULT hr = inner->QueueEvent(pEvent);
        if (SUCCEEDED(hr) && !pausedOnce.exchange(true)) {
          SetEvent(queuedEvent);
          WaitForSingleObject(releaseEvent, 2000);
        }
        return hr;
      }
      HRESULT STDMETHODCALLTYPE QueueEventParamVar(
          MediaEventType met, REFGUID guidExtendedType, HRESULT hrStatus,
          const PROPVARIANT *pvValue) override {
        return inner->QueueEventParamVar(met, guidExtendedType, hrStatus,
                                         pvValue);
      }
      HRESULT STDMETHODCALLTYPE QueueEventParamUnk(MediaEventType met,
                                                   REFGUID guidExtendedType,
                                                   HRESULT hrStatus,
                                                   IUnknown *pUnk) override {
        return inner->QueueEventParamUnk(met, guidExtendedType, hrStatus, pUnk);
      }
      HRESULT STDMETHODCALLTYPE Shutdown() override {
        return inner->Shutdown();
      }
    };

    HANDLE queuedEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE releaseEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    assert(queuedEvent && releaseEvent);

    TransformBase mft;
    mft.spatialEnabled = true;
    mft.asynchronous = true;
    mft.async = std::make_unique<AsyncMftState>();
    assert(SUCCEEDED(mft.async->init([&] {
      std::lock_guard guard(mft.mutex);
      mft.pumpLocked();
    })));
    mft.async->events =
        new DelayingEventQueue(mft.async->events, queuedEvent, releaseEvent);
    assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
    assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(mft.decoder, decCtx);
    mft.spatial = std::make_unique<SpatialSubmitter>(mft.decoder,
                                                     mft.async->progress);
    mft.spatial->error.store(MF_E_INVALIDMEDIATYPE);
    assert(SUCCEEDED(mft.async->start()));
    assert(mft.async->progress->signal());

    // Wait until MEError is queued while the pump thread is still paused
    // before notification->Release() and record(hr).
    assert(WaitForSingleObject(queuedEvent, 2000) == WAIT_OBJECT_0);
    IMFMediaEvent *ev = nullptr;
    assert(SUCCEEDED(mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev)));
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(SUCCEEDED(ev->GetType(&kind)));
    assert(SUCCEEDED(ev->GetStatus(&status)));
    ev->Release();
    assert(kind == MEError);
    assert(status == MF_E_INVALIDMEDIATYPE);
    assert(mft.async->errorEventAttempts.load() == 0);

    // Unblock the producer while the consumer synchronizes on mft.mutex.
    std::thread releaser([&] {
      Sleep(15);
      SetEvent(releaseEvent);
    });
    {
      std::lock_guard guard(mft.mutex);
      assert(mft.async->errorSent);
      assert(mft.async->progress->signals.load() >= 1);
      assert(mft.async->progress->signalFailures.load() == 0);
      assert(mft.async->errorEventAttempts.load() == 1);
      assert(SUCCEEDED(mft.async->lastErrorEventResult.load()));
    }
    releaser.join();
    assert(SUCCEEDED(mft.shutdownMft()));
    CloseHandle(queuedEvent);
    CloseHandle(releaseEvent);
  }

  // Part D: Queue full (maxSamples = 96000) without declaring frame fails
  // immediately with MF_E_INVALIDMEDIATYPE.
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(decoder);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));

    constexpr UINT32 kChunk = 1600; // 60 * 1600 = 96000 == maxSamples
    for (UINT32 i = 0; i < SpatialSubmitter::maxSamples / kChunk; i++) {
      assert(pushFrame(decCtx, *submit, UINT64(i) * kChunk, kChunk, {255, 255},
                       {}, 0u) == S_OK);
    }
    assert(!submit->capacity(kChunk));

    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (submit->error.load() == S_OK) {
      assert(std::chrono::steady_clock::now() < deadline);
      Sleep(1);
    }
    assert(submit->error.load() == MF_E_INVALIDMEDIATYPE);

    submit->stop();
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
  }

  // Part E: flush() while waiting on NeedMoreData clears pending wait state
  // cleanly without leaking Held frames or corrupting SpatialMixer routes.
  {
    Decoder decoder;
    auto *decCtx = new MockDecoderContext();
    wireMockDecoder(decoder, decCtx);

    MockAudioHarness harness;
    harness.periodFrames.store(kAuSamples);
    harness.staticMask.store(AudioObjectType_FrontLeft |
                             AudioObjectType_FrontRight);
    auto submit = std::make_unique<SpatialSubmitter>(decoder);
    submit->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
      *out = new MockDeviceEnumerator(&harness);
      return S_OK;
    };

    auto *clock = new MockClock();
    assert(SUCCEEDED(submit->bind(clock, L"mock-endpoint", 0)));

    assert(pushFrame(decCtx, *submit, 0, kAuSamples, {255, 255}, {}, 0u) ==
           S_OK);
    assert(pushFrame(decCtx, *submit, kAuSamples, kAuSamples, {255, 255}, {},
                     0u) == S_OK);
    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(submit->error.load() == S_OK);

    submit->flush();
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (submit->credits.load(std::memory_order_seq_cst) !=
           SpatialSubmitter::maxFrames) {
      assert(std::chrono::steady_clock::now() < deadline);
      Sleep(1);
    }
    assert(submit->queuedSamples.load(std::memory_order_seq_cst) == 0);
    assert(submit->error.load() == S_OK);

    // Enqueue a valid post-flush frame and verify clean rendering.
    assert(pushFrame(decCtx, *submit, 0, kAuSamples, {0, 1}, {}, 0u) == S_OK);
    clock->time100ns.store(0);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
    assert(harness.nonzeroBuffersAtEnd.load() > 0);

    submit->stop();
    assert(submit->error.load() == S_OK);
    assert(submit->nonzero.load() == UINT64(kAuSamples) * 2);
    clock->Release();
    decoder.close();
    assert(harness.liveObjects.load() == 0);
  }

  puts("{\"test\":\"deferredOamdLabelWaitAndBounds\",\"passed\":true}");
}

static void testDecodeErrorFlushesSpatialAndSetsDiscontinuity() {
  TransformBase mft;
  mft.preview = false;
  mft.spatialEnabled = true;
  mft.asynchronous = true;
  mft.bits = 32;
  mft.async = std::make_unique<AsyncMftState>();
  assert(SUCCEEDED(mft.async->init([&] {
    std::lock_guard guard(mft.mutex);
    mft.pumpLocked();
  })));
  assert(SUCCEEDED(MFCreateMediaType(&mft.input)));
  assert(SUCCEEDED(MFCreateMediaType(&mft.output)));
  auto *decCtx = new MockDecoderContext();
  wireMockDecoder(mft.decoder, decCtx);

  MockAudioHarness harness;
  harness.periodFrames.store(kFrameSamples);
  auto *clock = new MockClock();
  mft.spatial =
      std::make_unique<SpatialSubmitter>(mft.decoder, mft.async->progress);
  mft.spatial->createEnumerator = [&](IMMDeviceEnumerator **out) -> HRESULT {
    *out = new MockDeviceEnumerator(&harness);
    return S_OK;
  };
  assert(SUCCEEDED(mft.spatial->bind(clock, L"mock-endpoint", 0)));
  assert(harness.activations.load() == 1);

  assert(SUCCEEDED(mft.handleMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0)));

  auto nextEvent = [&](DWORD timeoutMs, MediaEventType &kind,
                       HRESULT &status) -> bool {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeoutMs);
    for (;;) {
      IMFMediaEvent *ev = nullptr;
      HRESULT hr = mft.async->events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
      if (SUCCEEDED(hr)) {
        ev->GetType(&kind);
        ev->GetStatus(&status);
        ev->Release();
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      Sleep(1);
    }
  };

  auto makeInputSample = [](LONGLONG pts) -> IMFSample * {
    IMFSample *inSample = nullptr;
    IMFMediaBuffer *inBuf = nullptr;
    assert(SUCCEEDED(MFCreateSample(&inSample)));
    assert(SUCCEEDED(MFCreateMemoryBuffer(16, &inBuf)));
    BYTE *p = nullptr;
    assert(SUCCEEDED(inBuf->Lock(&p, nullptr, nullptr)));
    memset(p, 0x22, 16);
    inBuf->Unlock();
    inBuf->SetCurrentLength(16);
    inSample->AddBuffer(inBuf);
    inBuf->Release();
    inSample->SetSampleTime(pts);
    return inSample;
  };

  // Phase 1: Stream valid frames so SpatialSubmitter advances its cursor well
  // past sample 0 (5 * 480 = 2400 samples).
  constexpr UINT32 kPreErrorFrames = 5;
  for (UINT32 i = 0; i < kPreErrorFrames; i++) {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(2000, kind, status));
    assert(SUCCEEDED(status) && kind == METransformNeedInput);

    LONGLONG pts = LONGLONG(i) * kFrameSamples * 10000000LL / kRate;
    IMFSample *inSample = makeInputSample(pts);
    assert(SUCCEEDED(mft.consume(0, inSample, 0)));
    inSample->Release();

    assert(nextEvent(2000, kind, status));
    assert(SUCCEEDED(status) && kind == METransformHaveOutput);

    MFT_OUTPUT_DATA_BUFFER out{};
    DWORD outStatus = 0;
    assert(SUCCEEDED(mft.produce(0, 1, &out, &outStatus)));
    assert(out.pSample != nullptr);
    UINT32 disc = 0;
    HRESULT discHr =
        out.pSample->GetUINT32(MFSampleExtension_Discontinuity, &disc);
    if (i == 0) {
      assert(SUCCEEDED(discHr) && disc == TRUE);
    } else {
      assert(FAILED(discHr) || disc == FALSE);
    }
    out.pSample->Release();

    clock->time100ns.store(pts);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  }
  assert(mft.spatial->lateFramesDropped.load() == 0);
  assert(mft.spatial->nonzero.load() > 0);
  assert(mft.spatial->error.load() == S_OK);

  // Consume the METransformNeedInput emitted after the last pre-error output.
  {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(2000, kind, status));
    assert(SUCCEEDED(status) && kind == METransformNeedInput);
  }

  // Phase 2: Inject a -3 decode error. TransformBase::consume must return
  // MF_E_INVALID_STREAM_DATA, flush SpatialSubmitter, clear poses, set
  // discontinuity, and leave async->needInput == true.
  mft.poses[0] = {0.75, 0.25};
  decCtx->nextPushResult = -3;
  {
    LONGLONG errPts =
        LONGLONG(kPreErrorFrames) * kFrameSamples * 10000000LL / kRate;
    IMFSample *badSample = makeInputSample(errPts);
    assert(mft.consume(0, badSample, 0) == MF_E_INVALID_STREAM_DATA);
    badSample->Release();
  }
  assert(mft.discontinuity);
  assert(mft.poses[0].pan == 0.0 && mft.poses[0].gain == 1.0);
  assert(mft.async->needInput);
  assert(decCtx->resetCount == 0);

  // Phase 3: Feed post-reset frames starting at decoder sample 0 with
  // continuing presentation clock timestamps. Verify first output carries
  // MFSampleExtension_Discontinuity and SpatialSubmitter drops zero late
  // frames.
  UINT64 nonzeroBeforePostReset = mft.spatial->nonzero.load();
  constexpr UINT32 kPostResetFrames = 3;
  for (UINT32 i = 0; i < kPostResetFrames; i++) {
    if (i > 0) {
      MediaEventType kind = MEUnknown;
      HRESULT status = S_OK;
      assert(nextEvent(2000, kind, status));
      assert(SUCCEEDED(status) && kind == METransformNeedInput);
    }
    LONGLONG pts = LONGLONG(kPreErrorFrames + 1 + i) * kFrameSamples *
                   10000000LL / kRate;
    IMFSample *inSample = makeInputSample(pts);
    assert(SUCCEEDED(mft.consume(0, inSample, 0)));
    inSample->Release();

    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(2000, kind, status));
    assert(SUCCEEDED(status) && kind == METransformHaveOutput);

    MFT_OUTPUT_DATA_BUFFER out{};
    DWORD outStatus = 0;
    assert(SUCCEEDED(mft.produce(0, 1, &out, &outStatus)));
    assert(out.pSample != nullptr);
    UINT32 disc = 0;
    HRESULT discHr =
        out.pSample->GetUINT32(MFSampleExtension_Discontinuity, &disc);
    if (i == 0) {
      assert(SUCCEEDED(discHr) && disc == TRUE);
    } else {
      assert(FAILED(discHr) || disc == FALSE);
    }
    out.pSample->Release();

    clock->time100ns.store(pts);
    harness.triggerCycle();
    assert(WaitForSingleObject(harness.cycleDoneEvent, 2000) == WAIT_OBJECT_0);
  }
  assert(mft.spatial->lateFramesDropped.load() == 0);
  assert(mft.spatial->nonzero.load() > nonzeroBeforePostReset);
  assert(mft.spatial->error.load() == S_OK);

  // Phase 4: Verify -4 (panic guard) additionally invokes decoder.reset()
  // before flushing SpatialSubmitter.
  {
    MediaEventType kind = MEUnknown;
    HRESULT status = S_OK;
    assert(nextEvent(2000, kind, status));
    assert(SUCCEEDED(status) && kind == METransformNeedInput);
  }
  decCtx->nextPushResult = -4;
  {
    LONGLONG errPts = LONGLONG(kPreErrorFrames + 1 + kPostResetFrames) *
                      kFrameSamples * 10000000LL / kRate;
    IMFSample *panicSample = makeInputSample(errPts);
    assert(mft.consume(0, panicSample, 0) == MF_E_INVALID_STREAM_DATA);
    panicSample->Release();
  }
  assert(decCtx->resetCount == 1);
  assert(decCtx->nextIndex == 0);
  assert(mft.discontinuity);
  assert(mft.async->needInput);

  assert(SUCCEEDED(mft.shutdownMft()));
  clock->Release();
  assert(harness.liveObjects.load() == 0);
  puts("{\"test\":\"decodeErrorFlushesSpatialAndSetsDiscontinuity\",\"passed\":true}");
}

} // namespace

int main() {
  assert(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
  assert(SUCCEEDED(MFStartup(MF_VERSION)));
  testAsyncPreviewDrain();
  testClockDrift(+100.0);
  testClockDrift(-100.0);
  testUnderrunLateFrameHold();
  testDeviceInvalidationRecovery();
  testRetiredSlotNotDoubleReleasedOnInvalidation();
  testCrossGenerationInvalidationNoOldBufferSubmit();
  testDeviceRecoveryPreservesOamdAndDrc();
  testDeviceRecoveryTrueHdUnknownLabelAndChangedMask();
  testDeviceRecoveryClockJumpDroppedFrameDrcAndLayout();
  testDeviceRecoveryNewSegmentOpenerSkippedAndPartiallyRendered();
  testDeferredOamdLabelWaitAndBounds();
  testDecodeErrorFlushesSpatialAndSetsDiscontinuity();
  MFShutdown();
  CoUninitialize();
  puts("{\"allRecoveryTestsPassed\":true}");
  return 0;
}

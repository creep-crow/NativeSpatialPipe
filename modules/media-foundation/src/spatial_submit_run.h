// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
inline void SpatialSubmitter::run() {
  static constexpr INT64 kDriftDeadband = 192;
  static constexpr INT64 kHardResyncThreshold = 4800;
  static constexpr UINT32 kSlipCrossfadeSamples = 16;
  static constexpr UINT64 kUnderrunHoldMax = 960;
  HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED), hr = co;
  IMFPresentationClock *clock = nullptr;
  IMFRateControl *rateControl = nullptr;
  IMMDeviceEnumerator *enumerator = nullptr;
  IMMDevice *device = nullptr;
  ISpatialAudioClient *client = nullptr;
  ISpatialAudioObjectRenderStream *stream = nullptr;
  HANDLE audioEvent = nullptr, mmcss = nullptr;
  UINT32 mask = 0, maxDynamic = 0;
  bool streamRunning = false, haveOrigin = false, haveCursor = false,
       activeRendered = false, awaitingLabels = false;
  LONGLONG origin = 0;
  INT64 cursor = 0;
  UINT64 epoch = 0, underrunHeld = 0, labelWaitSamples = 0;
  WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 1, 48000, 192000, 4, 32, 0};
  auto &mix = *mixer;
  auto releaseSlots = [&] {
    for (UINT32 i = 0; i < mix.slotCount; i++)
      if (mix.slots[i].inUse && mix.slots[i].native) {
        static_cast<ISpatialAudioObject *>(mix.slots[i].native)->Release();
        mix.slots[i].native = nullptr;
      }
  };
  auto releaseAudioObjects = [&] {
    releaseSlots();
    if (stream) {
      stream->Release();
      stream = nullptr;
    }
    if (client) {
      client->Release();
      client = nullptr;
    }
    if (device) {
      device->Release();
      device = nullptr;
    }
    streamRunning = false;
  };
  auto activateDevice = [&](bool useDefaultEndpoint) -> HRESULT {
    releaseAudioObjects();
    HRESULT ahr =
        useDefaultEndpoint
            ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)
            : enumerator->GetDevice(endpoint.c_str(), &device);
    if (SUCCEEDED(ahr))
      ahr = device->Activate(__uuidof(ISpatialAudioClient),
                             CLSCTX_INPROC_SERVER, nullptr, (void **)&client);
    if (SUCCEEDED(ahr)) {
      AudioObjectType types{};
      ahr = client->GetNativeStaticObjectTypeMask(&types);
      mask = types;
    }
    if (SUCCEEDED(ahr))
      ahr = client->GetMaxDynamicObjectCount(&maxDynamic);
    if (SUCCEEDED(ahr))
      ahr = client->IsAudioObjectFormatSupported(&format);
    if (SUCCEEDED(ahr)) {
      SpatialAudioObjectRenderStreamActivationParams params{};
      PROPVARIANT pv{};
      params.ObjectFormat = &format;
      params.StaticObjectTypeMask = (AudioObjectType)mask;
      params.MinDynamicObjectCount = 0;
      params.MaxDynamicObjectCount = std::min(128u, maxDynamic);
      params.Category = AudioCategory_Media;
      params.EventHandle = audioEvent;
      pv.vt = VT_BLOB;
      pv.blob.cbSize = sizeof(params);
      pv.blob.pBlobData = (BYTE *)&params;
      ahr = client->ActivateSpatialAudioStream(
          &pv, __uuidof(ISpatialAudioObjectRenderStream), (void **)&stream);
    }
    if (FAILED(ahr))
      releaseAudioObjects();
    return ahr;
  };
  auto activateStream = [&](bool allowDefaultFallback) -> HRESULT {
    HRESULT ahr = activateDevice(false);
    if (FAILED(ahr) && allowDefaultFallback)
      ahr = activateDevice(true);
    return ahr;
  };
  auto recoverDevice = [&]() -> HRESULT {
    static constexpr DWORD backoffs[5] = {20, 40, 80, 160, 200};
    releaseAudioObjects();
    mix.resetForDeviceRecovery();
    haveCursor = false;
    underrunHeld = 0;
    labelWaitSamples = 0;
    awaitingLabels = false;
    HRESULT rhr = AUDCLNT_E_DEVICE_INVALIDATED;
    for (int attempt = 0; attempt < 5; attempt++) {
      if (stopping ||
          WaitForSingleObject(stopEvent, backoffs[attempt]) == WAIT_OBJECT_0 ||
          stopping)
        return S_OK;
      rhr = activateStream(true);
      if (SUCCEEDED(rhr)) {
        if (audioEvent)
          ResetEvent(audioEvent);
        deviceRecoveries.fetch_add(1, std::memory_order_release);
        return S_OK;
      }
    }
    return rhr;
  };
  if (SUCCEEDED(hr)) {
    IStream *transfer = marshaledClock;
    marshaledClock = nullptr;
    hr = CoGetInterfaceAndReleaseStream(
        transfer, __uuidof(IMFPresentationClock), (void **)&clock);
  }
  if (SUCCEEDED(hr))
    clock->QueryInterface(IID_PPV_ARGS(&rateControl));
  if (SUCCEEDED(hr)) {
    hr = createEnumerator
             ? createEnumerator(&enumerator)
             : CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&enumerator));
  }
  if (SUCCEEDED(hr)) {
    audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!audioEvent)
      hr = HRESULT_FROM_WIN32(GetLastError());
  }
  if (SUCCEEDED(hr))
    hr = activateStream(false);
  if (SUCCEEDED(hr)) {
    DWORD task = 0;
    mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (!mmcss)
      hr = HRESULT_FROM_WIN32(GetLastError());
  }
  {
    std::lock_guard guard(startupLock);
    error = hr;
    initialized = true;
  }
  ready.notify_all();
  while (SUCCEEDED(hr) && !stopping) {
    bool recycle = false;
    UINT64 requested = generation.load(std::memory_order_acquire);
    if (requested != epoch) {
      bool invalidated = false;
      if (streamRunning) {
        hr = stream->Stop();
        streamRunning = false;
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          invalidated = true;
          hr = S_OK;
        }
      }
      releaseSlots();
      if (SUCCEEDED(hr) && !invalidated) {
        hr = stream->Reset();
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          invalidated = true;
          hr = S_OK;
        }
      }
      if (SUCCEEDED(hr)) {
        mix = SpatialMixer{};
        mix.drcEnabled = applyDrc;
        haveOrigin = haveCursor = false;
        underrunHeld = 0;
        labelWaitSamples = 0;
        awaitingLabels = false;
        activeRendered = false;
        epoch = requested;
        if (haveActive && active.generation < epoch) {
          if (!retireActive()) {
            hr = E_UNEXPECTED;
          } else {
            recycle = true;
          }
        }
        Held front;
        while (SUCCEEDED(hr) && !haveActive && queue.peek(front) &&
               front.generation < epoch) {
          queue.pop(active);
          haveActive = true;
          if (!retireActive()) {
            hr = E_UNEXPECTED;
            break;
          }
          recycle = true;
        }
        if (recycle) {
          SetEvent(recycleEvent);
          notifyCapacity();
        }
      }
      if (SUCCEEDED(hr) && invalidated) {
        hr = recoverDevice();
        if (SUCCEEDED(hr))
          continue;
      }
      if (FAILED(hr))
        break;
    }
    MFCLOCK_STATE state = MFCLOCK_STATE_INVALID;
    hr = clock->GetState(0, &state);
    if (FAILED(hr))
      break;
    if (rateControl) {
      BOOL thin = FALSE;
      float rate = 1;
      hr = rateControl->GetRate(&thin, &rate);
      if (FAILED(hr))
        break;
      if (rate == 0)
        state = MFCLOCK_STATE_PAUSED;
      else if (thin || fabs(rate - 1) > 1e-6) {
        hr = MF_E_UNSUPPORTED_RATE;
        break;
      }
    }
    if (state != MFCLOCK_STATE_RUNNING) {
      if (streamRunning) {
        hr = stream->Stop();
        streamRunning = false;
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
          hr = recoverDevice();
          if (FAILED(hr))
            break;
          continue;
        }
        if (FAILED(hr))
          break;
      }
      haveCursor = false;
      underrunHeld = 0;
      HANDLE waits[]{stopEvent, controlEvent};
      if (WaitForMultipleObjects(2, waits, FALSE, 5) == WAIT_OBJECT_0)
        break;
      continue;
    }
    if (!streamRunning) {
      hr = stream->Start();
      if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
        hr = recoverDevice();
        if (SUCCEEDED(hr))
          continue;
        break;
      }
      if (FAILED(hr))
        break;
      streamRunning = true;
    }
    HANDLE waits[]{stopEvent, controlEvent, audioEvent};
    DWORD waited = WaitForMultipleObjects(3, waits, FALSE, 100);
    if (waited == WAIT_OBJECT_0)
      break;
    if (waited == WAIT_OBJECT_0 + 1 || waited == WAIT_TIMEOUT)
      continue;
    if (waited != WAIT_OBJECT_0 + 2) {
      hr = HRESULT_FROM_WIN32(GetLastError());
      break;
    }
    if (FAILED(hr = clock->GetState(0, &state)))
      break;
    if (state != MFCLOCK_STATE_RUNNING)
      continue;
    LONGLONG now = 0;
    if (FAILED(hr = clock->GetTime(&now)))
      break;
    if (!haveActive) {
      Held front;
      if (queue.peek(front) && front.generation == epoch) {
        queue.pop(active);
        haveActive = true;
        activeRendered = false;
      }
    }
    if (!haveOrigin && haveActive) {
      origin = active.view.pts - (LONGLONG)(active.start * 10000000 / 48000);
      haveOrigin = true;
    }
    INT64 slip = 0;
    bool hardResync = false;
    bool hadCursor = haveCursor;
    INT64 prevCursor = cursor;
    if (haveOrigin) {
      INT64 at = (now - clockOffset - origin) * 48000 / 10000000;
      if (!haveCursor) {
        cursor = at;
        haveCursor = true;
      } else if (!awaitingLabels) {
        INT64 drift = at - cursor;
        UINT64 absDrift = UINT64(llabs(drift));
        if (absDrift > maxAbsDrift.load(std::memory_order_relaxed))
          maxAbsDrift.store(absDrift, std::memory_order_relaxed);
        if (llabs(drift) > kHardResyncThreshold) {
          cursor = at;
          hardResync = true;
          underrunHeld = 0;
          hardResyncs.fetch_add(1, std::memory_order_relaxed);
        } else if (llabs(drift) > kDriftDeadband) {
          slip = drift > 0 ? 1 : -1;
        }
      }
    }
    UINT32 available = 0, n = 0;
    hr = stream->BeginUpdatingAudioObjects(&available, &n);
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
      hr = recoverDevice();
      if (SUCCEEDED(hr))
        continue;
      break;
    }
    if (FAILED(hr))
      break;
    if (n > 4096)
      hr = E_UNEXPECTED;
    mix.beginCycle();
    UINT64 blockNonzero = 0, blockConsumed = 0, blockPositions = 0;
    auto prepareBuffer = [&](Slot &s) -> bool {
      if (s.buffer)
        return true;
      auto *object = static_cast<ISpatialAudioObject *>(s.native);
      if (!object) {
        hr = stream->ActivateSpatialAudioObject((AudioObjectType)s.type,
                                                &object);
        if (FAILED(hr))
          return false;
        s.native = object;
      }
      BYTE *buffer = nullptr;
      hr = object->GetBuffer(&buffer, &s.bytes);
      if (FAILED(hr) || s.bytes < n * 4) {
        if (SUCCEEDED(hr))
          hr = E_UNEXPECTED;
        return false;
      }
      s.buffer = (float *)buffer;
      memset(buffer, 0, n * 4);
      return true;
    };
    auto retireSlot = [&](Slot &s) {
      if (s.native) {
        auto *object = static_cast<ISpatialAudioObject *>(s.native);
        HRESULT eos = object->SetEndOfStream(0);
        if (SUCCEEDED(hr) && FAILED(eos))
          hr = eos;
        object->Release();
        s.native = nullptr;
      }
    };
    for (UINT32 i = 0; i < mix.slotCount && SUCCEEDED(hr); i++)
      if (mix.slots[i].inUse)
        prepareBuffer(mix.slots[i]);
    bool extraSampleMode = false;
    size_t scannedFrames = 0;
    UINT64 scannedSamples = 0;
    auto future = [&](size_t i, NspFrame &out) {
      Held next;
      if (!queue.peek(next, i) || next.generation != epoch)
        return false;
      out = next.view;
      scannedFrames = i + 1;
      scannedSamples += next.view.samples;
      return true;
    };
    auto resolve = [&](UINT8 label, UINT32 objectId) -> Slot * {
      if (label != 24 && !isKnownBedLabel(label))
        return nullptr;
      UINT32 type = staticType(label);
      bool dynamic = label == 24 || !(type & mask);
      UINT32 id = label == 24 ? objectId : 0x80000000u + label;
      UINT64 key = dynamic ? (1ull << 32) | id : type;
      auto *s =
          mix.slot(key, dynamic, dynamic ? AudioObjectType_Dynamic : type);
      if (!s || !prepareBuffer(*s))
        return nullptr;
      if (extraSampleMode && s->buffer != &s->slipSample) {
        s->savedBuffer = s->buffer;
        s->slipSample = 0.f;
        s->buffer = &s->slipSample;
      }
      return s;
    };
    auto renderRange = [&](INT64 startSample, UINT32 targetCount,
                           UINT32 outputBase, bool &ranDry,
                           bool &needMoreData) -> UINT32 {
      UINT32 rendered = 0;
      while (rendered < targetCount && SUCCEEDED(hr)) {
        INT64 sample = startSample + rendered;
        if (sample < 0) {
          rendered +=
              UINT32(std::min<UINT64>(targetCount - rendered, UINT64(-sample)));
          continue;
        }
        if (!haveActive) {
          Held front;
          if (!queue.peek(front) || front.generation > epoch) {
            ranDry = true;
            break;
          }
          queue.pop(active);
          haveActive = true;
          activeRendered = false;
        }
        if (active.generation < epoch) {
          if (!retireActive()) {
            hr = E_UNEXPECTED;
            break;
          }
          recycle = true;
          continue;
        }
        auto &f = active.view;
        if (active.start + f.samples <= UINT64(sample)) {
          if (!mix.skipFrame(f, active.start, active.event, &active.loudness,
                             activeRendered, active.drcEvents,
                             active.drcEventCount)) {
            hr = MF_E_INVALID_STREAM_DATA;
            break;
          }
          if (!activeRendered)
            lateFramesDropped.fetch_add(1, std::memory_order_relaxed);
          blockConsumed += f.samples;
          if (!retireActive()) {
            hr = E_UNEXPECTED;
            break;
          }
          recycle = true;
          continue;
        }
        if (UINT64(sample) < active.start) {
          rendered += UINT32(
              std::min<UINT64>(targetCount - rendered, active.start - sample));
          continue;
        }
        scannedFrames = 0;
        scannedSamples = 0;
        auto prepared =
            mix.prepare(f, active.start, future, resolve,
                        SpatialSubmitter::fixedPosition, retireSlot);
        if (prepared == SpatialMixer::PrepareResult::NeedMoreData) {
          needMoreData = true;
          if (!extraSampleMode) {
            UINT64 waitedThisCycle =
                (targetCount > rendered) ? UINT64(targetCount - rendered) : 1ULL;
            labelWaitSamples += waitedThisCycle;
            awaitingLabels = true;
            UINT64 totalBufferedSamples =
                UINT64(active.view.samples) + scannedSamples;
            size_t totalBufferedFrames = 1 + scannedFrames;
            bool queueFull =
                totalBufferedFrames >= maxFrames ||
                totalBufferedSamples >= maxSamples ||
                totalBufferedSamples + active.view.samples > maxSamples;
            if (generation.load(std::memory_order_acquire) == epoch &&
                SUCCEEDED(hr) &&
                (queueFull || labelWaitSamples >= kLabelWaitMaxSamples))
              hr = MF_E_INVALIDMEDIATYPE;
          }
          break;
        }
        if (prepared != SpatialMixer::PrepareResult::Ready) {
          if (generation.load(std::memory_order_acquire) == epoch &&
              SUCCEEDED(hr))
            hr = MF_E_INVALIDMEDIATYPE;
          break;
        }
        labelWaitSamples = 0;
        awaitingLabels = false;
        UINT32 offset = UINT32(UINT64(sample) - active.start),
               count = std::min(targetCount - rendered, f.samples - offset);
        if (!mix.render(f, active.start, active.event, offset, count,
                        outputBase + rendered, blockNonzero, &active.loudness,
                        active.drcEvents, active.drcEventCount)) {
          hr = MF_E_INVALID_STREAM_DATA;
          break;
        }
        if (count > 0)
          activeRendered = true;
        rendered += count;
      }
      return rendered;
    };
    UINT32 k = 0;
    bool underrun = false, needMoreData = false;
    if (haveCursor)
      k = renderRange(cursor, n, 0, underrun, needMoreData);
    INT64 appliedSlip = 0;
    if (SUCCEEDED(hr) && haveCursor && n >= 2) {
      if (hardResync) {
        UINT32 ramp = std::min<UINT32>(kSlipCrossfadeSamples, n / 2);
        for (UINT32 i = 0; i < mix.slotCount; i++) {
          auto &s = mix.slots[i];
          if (!s.inUse || !s.buffer)
            continue;
          for (UINT32 j = 0; j < ramp; j++)
            s.buffer[j] = s.lastSample * (1.f - float(j + 1) / float(ramp));
          for (UINT32 j = 0; j < ramp; j++)
            s.buffer[ramp + j] *= float(j + 1) / float(ramp);
        }
      } else if (!underrun && !needMoreData && k == n && slip == 1) {
        extraSampleMode = true;
        for (UINT32 i = 0; i < mix.slotCount; i++) {
          auto &s = mix.slots[i];
          if (!s.inUse)
            continue;
          s.savedBuffer = s.buffer;
          s.slipSample = 0.f;
          if (s.buffer)
            s.buffer = &s.slipSample;
        }
        bool slipDry = false, slipNeedMoreData = false;
        bool extraDone =
            (renderRange(cursor + n, 1, 0, slipDry, slipNeedMoreData) == 1);
        for (UINT32 i = 0; i < mix.slotCount; i++) {
          auto &s = mix.slots[i];
          if (!s.inUse)
            continue;
          if (s.savedBuffer) {
            s.buffer = s.savedBuffer;
            s.savedBuffer = nullptr;
          }
        }
        extraSampleMode = false;
        if (SUCCEEDED(hr) && extraDone) {
          UINT32 fadeLen = std::min<UINT32>(kSlipCrossfadeSamples, n);
          for (UINT32 i = 0; i < mix.slotCount; i++) {
            auto &s = mix.slots[i];
            if (!s.inUse || !s.buffer)
              continue;
            for (UINT32 j = 0; j < fadeLen; j++) {
              float w = float(j + 1) / float(fadeLen + 1);
              float b = (j + 1 < fadeLen) ? s.buffer[n - fadeLen + j + 1]
                                          : s.slipSample;
              s.buffer[n - fadeLen + j] =
                  s.buffer[n - fadeLen + j] * (1.f - w) + b * w;
            }
          }
          appliedSlip = 1;
        }
      } else if (!underrun && !needMoreData && k == n && slip == -1) {
        UINT32 fadeLen = std::min<UINT32>(kSlipCrossfadeSamples, n - 1);
        for (UINT32 i = 0; i < mix.slotCount; i++) {
          auto &s = mix.slots[i];
          if (!s.inUse || !s.buffer)
            continue;
          for (UINT32 j = fadeLen; j-- > 0;) {
            float w = float(j + 1) / float(fadeLen + 1);
            s.buffer[n - fadeLen + j] =
                s.buffer[n - fadeLen + j] * (1.f - w) +
                s.buffer[n - fadeLen + j - 1] * w;
          }
        }
        appliedSlip = -1;
      }
    }
    mix.finishCycle();
    bool superseded = generation.load(std::memory_order_acquire) != epoch;
    if (SUCCEEDED(hr) && !superseded)
      mix.retireInactive(retireSlot);
    if (superseded || FAILED(hr)) {
      for (UINT32 i = 0; i < mix.slotCount; i++) {
        auto &s = mix.slots[i];
        if (!s.inUse)
          continue;
        if (superseded && SUCCEEDED(hr) && !s.buffer)
          prepareBuffer(s);
        if (s.buffer) {
          memset(s.buffer, 0, n * 4);
          s.lastSample = 0.f;
        }
      }
    } else {
      for (UINT32 i = 0; i < mix.slotCount && SUCCEEDED(hr); i++) {
        auto &s = mix.slots[i];
        if (!s.inUse)
          continue;
        if (!s.buffer && !prepareBuffer(s))
          break;
        if (n > 0)
          s.lastSample = s.buffer[n - 1];
        auto *object = static_cast<ISpatialAudioObject *>(s.native);
        if (s.positioned) {
          hr = object->SetPosition(s.position[0], s.position[1], s.position[2]);
          blockPositions++;
        }
        if (SUCCEEDED(hr))
          hr = object->SetVolume(1.f);
      }
      superseded = generation.load(std::memory_order_acquire) != epoch;
      if (superseded || FAILED(hr)) {
        for (UINT32 i = 0; i < mix.slotCount; i++) {
          auto &s = mix.slots[i];
          if (s.inUse && s.buffer) {
            memset(s.buffer, 0, n * 4);
            s.lastSample = 0.f;
          }
        }
      }
    }
    HRESULT ended = stream->EndUpdatingAudioObjects();
    if (SUCCEEDED(hr))
      hr = ended;
    if (recycle) {
      SetEvent(recycleEvent);
      notifyCapacity();
    }
    if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
      hr = recoverDevice();
      if (SUCCEEDED(hr))
        continue;
      break;
    }
    if (SUCCEEDED(hr)) {
      submitted.fetch_add(n, std::memory_order_relaxed);
      nonzero.fetch_add(superseded ? 0 : blockNonzero,
                        std::memory_order_relaxed);
      consumedSamples.fetch_add(blockConsumed, std::memory_order_relaxed);
      positionUpdates.fetch_add(blockPositions, std::memory_order_relaxed);
      if (haveCursor) {
        INT64 step = 0;
        if (needMoreData) {
          underrunHeld = 0;
          step = INT64(k);
        } else if (underrun && k < n) {
          UINT64 holdable =
              std::min<UINT64>(n - k, kUnderrunHoldMax - underrunHeld);
          underrunHeld += holdable;
          step = INT64(n - holdable);
        } else {
          underrunHeld = 0;
          step = INT64(n) + appliedSlip;
          if (appliedSlip != 0)
            slipSteps.fetch_add(1, std::memory_order_relaxed);
        }
        cursor += step;
        if (hadCursor && !hardResync) {
          UINT64 totalStep = UINT64(llabs(cursor - prevCursor));
          if (totalStep > maxCycleCursorStep.load(std::memory_order_relaxed))
            maxCycleCursorStep.store(totalStep, std::memory_order_relaxed);
          if (totalStep < minCycleCursorStep.load(std::memory_order_relaxed))
            minCycleCursorStep.store(totalStep, std::memory_order_relaxed);
        }
      }
    }
  }
  // Consumer teardown also transfers ownership to the recycler. Stop() joins
  // this worker before directly releasing any invariant-failure remainder.
  bool moved = false;
  for (;;) {
    if (!haveActive) {
      if (!queue.pop(active))
        break;
      haveActive = true;
    }
    if (!retireActive())
      break;
    moved = true;
  }
  if (moved)
    SetEvent(recycleEvent);
  error = hr;
  if (progress)
    progress->signal();
  if (streamRunning && stream)
    stream->Stop();
  releaseAudioObjects();
  if (enumerator)
    enumerator->Release();
  if (rateControl)
    rateControl->Release();
  if (clock)
    clock->Release();
  if (audioEvent)
    CloseHandle(audioEvent);
  if (mmcss)
    AvRevertMmThreadCharacteristics(mmcss);
  if (SUCCEEDED(co))
    CoUninitialize();
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "progress_signal.h"
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mutex>
#include <thread>
// Event delivery is independent of the audio thread; decoded PCM stays owned by
// Rust.
struct AsyncMftState {
  IMFMediaEventQueue *events = nullptr;
  std::thread worker;
  std::shared_ptr<ProgressSignal> progress = std::make_shared<ProgressSignal>();
  std::atomic<bool> stopping{false}, shutdown{false}, completed{false};
  std::atomic<uint64_t> pumpCount{0}, errorEventAttempts{0};
  std::atomic<DWORD> lastWaitResult{WAIT_OBJECT_0};
  std::atomic<HRESULT> lastEventResult{S_OK}, lastErrorEventResult{S_OK};
  std::mutex stopLock;
  bool streaming = false, needInput = false, haveOutput = false,
       drainSent = false, errorSent = false;
  std::deque<UINT64> markers;
  HRESULT init(std::function<void()> pump) {
    if (!progress->event)
      return HRESULT_FROM_WIN32(GetLastError());
    HRESULT hr = MFCreateEventQueue(&events);
    if (FAILED(hr))
      return hr;
    pumpCallback = std::move(pump);
    return S_OK;
  }
  std::function<void()> pumpCallback;
  HRESULT start() {
    std::lock_guard guard(stopLock);
    if (!events || !pumpCallback)
      return E_UNEXPECTED;
    if (stopping || shutdown)
      return MF_E_SHUTDOWN;
    if (worker.joinable())
      return S_OK;
    try {
      worker = std::thread([this] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (!stopping) {
          DWORD wait = WaitForSingleObject(progress->event, INFINITE);
          lastWaitResult.store(wait, std::memory_order_relaxed);
          if (wait != WAIT_OBJECT_0)
            break;
          if (!stopping) {
            pumpCount.fetch_add(1, std::memory_order_relaxed);
            pumpCallback();
          }
        }
        if (SUCCEEDED(co))
          CoUninitialize();
      });
    } catch (...) {
      return E_FAIL;
    }
    return S_OK;
  }
  void stop() {
    std::lock_guard guard(stopLock);
    stopping = true;
    progress->signal();
    if (worker.joinable())
      worker.join();
    if (events)
      events->Shutdown();
  }
  ~AsyncMftState() {
    stop();
    if (events)
      events->Release();
  }
  HRESULT event(MediaEventType kind, HRESULT status = S_OK) {
    auto record = [&](HRESULT hr) {
      lastEventResult.store(hr, std::memory_order_relaxed);
      if (kind == MEError) {
        errorEventAttempts.fetch_add(1, std::memory_order_relaxed);
        lastErrorEventResult.store(hr, std::memory_order_relaxed);
      }
      return hr;
    };
    if (!events)
      return record(E_OUTOFMEMORY);
    IMFMediaEvent *notification = nullptr;
    HRESULT hr =
        MFCreateMediaEvent(kind, GUID_NULL, status, nullptr, &notification);
    if (FAILED(hr))
      return record(hr);
    if (kind == METransformNeedInput || kind == METransformDrainComplete)
      hr = notification->SetUINT32(MF_EVENT_MFT_INPUT_STREAM_ID, 0);
    if (SUCCEEDED(hr))
      hr = events->QueueEvent(notification);
    notification->Release();
    return record(hr);
  }
};

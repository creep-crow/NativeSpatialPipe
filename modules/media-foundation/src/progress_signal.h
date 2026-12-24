// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <cstdint>
#include <windows.h>

struct ProgressSignal {
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::atomic<bool> armed{false};
  std::atomic<uint64_t> signals{0}, signalFailures{0};
  ~ProgressSignal() {
    if (event)
      CloseHandle(event);
  }
  bool signal() {
    if (!event) {
      signalFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    signals.fetch_add(1, std::memory_order_relaxed);
    if (!SetEvent(event)) {
      signalFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    return true;
  }
  void notifyCapacity() {
    if (armed.exchange(false, std::memory_order_seq_cst))
      signal();
  }
};

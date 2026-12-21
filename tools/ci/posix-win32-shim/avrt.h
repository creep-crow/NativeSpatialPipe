#pragma once
/* Minimal AVRT shim strictly for running native C/C++ unit tests on Linux. */
#include "windows.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AVRT_PRIORITY_NORMAL 0
static inline HANDLE AvSetMmThreadCharacteristicsW(LPCWSTR name, DWORD *task_index) {
    (void)name;
    if (task_index) *task_index = 1;
    return (HANDLE)1;
}
static inline BOOL AvSetMmThreadPriority(HANDLE task, int priority) {
    (void)task;
    (void)priority;
    return TRUE;
}
static inline BOOL AvRevertMmThreadCharacteristics(HANDLE task) {
    (void)task;
    return TRUE;
}

#ifdef __cplusplus
}
#endif

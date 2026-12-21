#pragma once
/* Minimal POSIX-to-Win32 shim strictly for running native C/C++ unit tests on Linux. */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int BOOL;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint64_t ULONGLONG;
typedef void *HANDLE;
typedef const wchar_t *LPCWSTR;

#define TRUE 1
#define FALSE 0
#define WINAPI
#define __declspec(x)
#define HEAP_ZERO_MEMORY 0x00000008
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define FILE_MAP_READ 0x0004u
#define FILE_MAP_WRITE 0x0002u
#define SYNCHRONIZE 0x00100000u
#define EXCEPTION_EXECUTE_HANDLER 1
#define __try if (1)
#define __except(x) else

typedef union {
    struct {
        DWORD LowPart;
        LONG HighPart;
    };
    int64_t QuadPart;
} LARGE_INTEGER;

typedef union {
    struct {
        DWORD LowPart;
        DWORD HighPart;
    };
    uint64_t QuadPart;
} ULARGE_INTEGER;

typedef struct {
    DWORD dwLowDateTime;
    DWORD dwHighDateTime;
} FILETIME;

typedef struct {
    int magic;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int manual_reset;
    int signaled;
} PosixEvent;

typedef struct {
    int magic;
    pthread_t thread;
} PosixThread;

typedef DWORD (*LPTHREAD_START_ROUTINE)(void *);

static inline void *GetProcessHeap(void) { return (void *)1; }
static inline void *HeapAlloc(void *h, DWORD flags, size_t bytes) {
    (void)h;
    return (flags & HEAP_ZERO_MEMORY) ? calloc(1, bytes) : malloc(bytes);
}
static inline BOOL HeapFree(void *h, DWORD flags, void *p) {
    (void)h;
    (void)flags;
    free(p);
    return TRUE;
}

static inline LONG InterlockedCompareExchange(volatile LONG *dest, LONG exch, LONG comp) {
    LONG expected = comp;
    __atomic_compare_exchange_n(dest, &expected, exch, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}
static inline LONG InterlockedExchange(volatile LONG *dest, LONG val) {
    return __atomic_exchange_n(dest, val, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedIncrement(volatile LONG *dest) {
    return __atomic_add_fetch(dest, 1, __ATOMIC_SEQ_CST);
}
static inline LONG64 InterlockedIncrement64(volatile LONG64 *dest) {
    return __atomic_add_fetch(dest, 1, __ATOMIC_SEQ_CST);
}
static inline LONG64 InterlockedCompareExchange64(volatile LONG64 *dest, LONG64 exch, LONG64 comp) {
    LONG64 expected = comp;
    __atomic_compare_exchange_n(dest, &expected, exch, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

static inline void YieldProcessor(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause");
#else
    sched_yield();
#endif
}
static inline BOOL SwitchToThread(void) {
    sched_yield();
    return TRUE;
}
static inline void Sleep(DWORD ms) { usleep((useconds_t)ms * 1000u); }

static inline BOOL QueryPerformanceFrequency(LARGE_INTEGER *hz) {
    hz->QuadPart = 1000000000LL;
    return TRUE;
}
static inline BOOL QueryPerformanceCounter(LARGE_INTEGER *q) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    q->QuadPart = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    return TRUE;
}
static inline void GetSystemTimeAsFileTime(FILETIME *ft) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t t = ((uint64_t)ts.tv_sec * 10000000ULL) + ((uint64_t)ts.tv_nsec / 100ULL) +
                 116444736000000000ULL;
    ft->dwLowDateTime = (DWORD)(t & 0xffffffffULL);
    ft->dwHighDateTime = (DWORD)(t >> 32);
}
static inline DWORD GetCurrentThreadId(void) { return (DWORD)(uintptr_t)pthread_self(); }
static inline HANDLE GetCurrentThread(void) { return (HANDLE)(uintptr_t)pthread_self(); }
static inline BOOL GetThreadTimes(HANDLE t, FILETIME *c, FILETIME *e, FILETIME *k, FILETIME *u) {
    (void)t;
    memset(c, 0, sizeof(*c));
    memset(e, 0, sizeof(*e));
    memset(k, 0, sizeof(*k));
    memset(u, 0, sizeof(*u));
    return TRUE;
}
static inline BOOL QueryThreadCycleTime(HANDLE t, ULONGLONG *cycles) {
    (void)t;
    *cycles = 0;
    return TRUE;
}
static inline DWORD GetLastError(void) { return 0; }

static inline HANDLE CreateEventW(void *sa, BOOL manual_reset, BOOL initial, LPCWSTR name) {
    (void)sa;
    (void)name;
    PosixEvent *ev = (PosixEvent *)calloc(1, sizeof(PosixEvent));
    if (!ev) return NULL;
    pthread_mutex_init(&ev->mu, NULL);
    pthread_cond_init(&ev->cv, NULL);
    ev->manual_reset = manual_reset ? 1 : 0;
    ev->signaled = initial ? 1 : 0;
    ev->magic = 0x45564e54;
    return (HANDLE)ev;
}
static inline BOOL SetEvent(HANDLE h) {
    if (!h) return FALSE;
    PosixEvent *ev = (PosixEvent *)h;
    pthread_mutex_lock(&ev->mu);
    ev->signaled = 1;
    pthread_cond_broadcast(&ev->cv);
    pthread_mutex_unlock(&ev->mu);
    return TRUE;
}

typedef struct {
    LPTHREAD_START_ROUTINE fn;
    void *arg;
} PosixThreadStart;

static inline void *posix_thread_trampoline(void *p) {
    PosixThreadStart *st = (PosixThreadStart *)p;
    LPTHREAD_START_ROUTINE fn = st->fn;
    void *arg = st->arg;
    free(st);
    fn(arg);
    return NULL;
}

static inline HANDLE CreateThread(void *sa, size_t stack, LPTHREAD_START_ROUTINE fn, void *arg,
                                  DWORD flags, DWORD *tid) {
    (void)sa;
    (void)stack;
    (void)flags;
    PosixThread *th = (PosixThread *)calloc(1, sizeof(PosixThread));
    PosixThreadStart *st = (PosixThreadStart *)malloc(sizeof(PosixThreadStart));
    if (!th || !st) {
        free(th);
        free(st);
        return NULL;
    }
    th->magic = 0x54485244;
    st->fn = fn;
    st->arg = arg;
    if (pthread_create(&th->thread, NULL, posix_thread_trampoline, st) != 0) {
        free(th);
        free(st);
        return NULL;
    }
    if (tid) *tid = (DWORD)(uintptr_t)th->thread;
    return (HANDLE)th;
}

static inline DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
    if (!h) return 0xffffffffu;
    int magic = *(int *)h;
    if (magic == 0x54485244) {
        PosixThread *th = (PosixThread *)h;
        pthread_join(th->thread, NULL);
        th->magic = 0x5448444e;
        return WAIT_OBJECT_0;
    }
    if (magic == 0x5448444e) return WAIT_OBJECT_0;
    PosixEvent *ev = (PosixEvent *)h;
    pthread_mutex_lock(&ev->mu);
    if (!ev->signaled && ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000;
        ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        while (!ev->signaled) {
            int r = pthread_cond_timedwait(&ev->cv, &ev->mu, &ts);
            if (r != 0) break;
        }
    }
    DWORD res = ev->signaled ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    if (ev->signaled && !ev->manual_reset) ev->signaled = 0;
    pthread_mutex_unlock(&ev->mu);
    return res;
}

static inline DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL wait_all,
                                           DWORD ms) {
    (void)wait_all;
    if (count == 0 || !handles) return WAIT_TIMEOUT;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        for (DWORD i = 0; i < count; i++) {
            if (WaitForSingleObject(handles[i], 0) == WAIT_OBJECT_0) return WAIT_OBJECT_0 + i;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t elapsed_ms = (uint64_t)(now.tv_sec - start.tv_sec) * 1000ULL +
                              (uint64_t)(now.tv_nsec - start.tv_nsec) / 1000000ULL;
        if (elapsed_ms >= ms) return WAIT_TIMEOUT;
        usleep(500);
    }
}

static inline BOOL CloseHandle(HANDLE h) {
    if (!h) return TRUE;
    int magic = *(int *)h;
    if (magic == 0x45564e54) {
        PosixEvent *ev = (PosixEvent *)h;
        pthread_mutex_destroy(&ev->mu);
        pthread_cond_destroy(&ev->cv);
        free(ev);
    } else if (magic == 0x54485244 || magic == 0x5448444e) {
        free(h);
    }
    return TRUE;
}

static inline HANDLE OpenFileMappingW(DWORD a, BOOL b, LPCWSTR c) {
    (void)a;
    (void)b;
    (void)c;
    return NULL;
}
static inline HANDLE OpenEventW(DWORD a, BOOL b, LPCWSTR c) {
    (void)a;
    (void)b;
    (void)c;
    return NULL;
}
static inline void *MapViewOfFile(HANDLE a, DWORD b, DWORD c, DWORD d, size_t e) {
    (void)a;
    (void)b;
    (void)c;
    (void)d;
    (void)e;
    return NULL;
}
static inline BOOL UnmapViewOfFile(const void *a) {
    (void)a;
    return TRUE;
}

#ifdef __cplusplus
}
#endif

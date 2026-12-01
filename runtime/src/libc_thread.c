/* bionic pthread stand-ins on top of Win32. */
#include "rt.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ---- mutexes: guest pthread_mutex_t (40 bytes) holds a pointer to a host CRITICAL_SECTION.
 * Statically initialised guest mutexes are all-zero (or small type bits): created lazily. */

static CRITICAL_SECTION *mutex_get(uint64_t gm) {
    CRITICAL_SECTION *volatile *slot = PTR(gm);
    CRITICAL_SECTION *cs = *slot;
    if ((uintptr_t)cs > 0x10000) return cs;
    CRITICAL_SECTION *fresh = malloc(sizeof *fresh);
    InitializeCriticalSection(fresh);
    CRITICAL_SECTION *prev = InterlockedCompareExchangePointer((PVOID volatile *)slot, fresh, cs);
    if (prev != cs) { DeleteCriticalSection(fresh); free(fresh); return prev; }
    return fresh;
}

IMPORT(pthread_mutex_init) { memset(PTR(ARG(0)), 0, 40); mutex_get(ARG(0)); RET(0); }
IMPORT(pthread_mutex_destroy) {
    CRITICAL_SECTION **slot = PTR(ARG(0));
    if ((uintptr_t)*slot > 0x10000) { DeleteCriticalSection(*slot); free(*slot); }
    *slot = NULL;
    RET(0);
}
IMPORT(pthread_mutex_lock) { EnterCriticalSection(mutex_get(ARG(0))); RET(0); }
IMPORT(pthread_mutex_trylock) { RET(TryEnterCriticalSection(mutex_get(ARG(0))) ? 0 : EBUSY); }
IMPORT(pthread_mutex_unlock) { LeaveCriticalSection(mutex_get(ARG(0))); RET(0); }
IMPORT(pthread_mutexattr_init) { *(int64_t *)PTR(ARG(0)) = 0; RET(0); }
IMPORT(pthread_mutexattr_destroy) { RET(0); }
IMPORT(pthread_mutexattr_settype) { *(int64_t *)PTR(ARG(0)) = (int64_t)ARG(1); RET(0); }

/* ---- condition variables: an all-zero CONDITION_VARIABLE is valid, so use guest memory directly */

IMPORT(pthread_cond_init) { memset(PTR(ARG(0)), 0, 48); RET(0); }
IMPORT(pthread_cond_destroy) { RET(0); }
IMPORT(pthread_cond_signal) { WakeConditionVariable(PTR(ARG(0))); RET(0); }
IMPORT(pthread_cond_broadcast) { WakeAllConditionVariable(PTR(ARG(0))); RET(0); }
IMPORT(pthread_cond_wait) {
    SleepConditionVariableCS(PTR(ARG(0)), mutex_get(ARG(1)), INFINITE);
    RET(0);
}
IMPORT(pthread_cond_timedwait) {
    const int64_t *ts = PTR(ARG(2));   /* absolute CLOCK_REALTIME */
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    int64_t now_ms = (int64_t)((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10000) - 11644473600000ll;
    int64_t until = ts[0] * 1000 + ts[1] / 1000000;
    DWORD ms = until > now_ms ? (DWORD)(until - now_ms) : 0;
    BOOL ok = SleepConditionVariableCS(PTR(ARG(0)), mutex_get(ARG(1)), ms);
    RET(ok ? 0 : (GetLastError() == ERROR_TIMEOUT ? 110 /* ETIMEDOUT on Linux */ : EINVAL));
}

/* ---- thread-specific data */

IMPORT(pthread_key_create) {
    DWORD k = TlsAlloc();
    if (k == TLS_OUT_OF_INDEXES) { RET(EAGAIN); return; }
    if (ARG(1)) rt_log("pthread_key_create: destructor %s will not run", rt_symbol_name(ARG(1)));
    *(int32_t *)PTR(ARG(0)) = (int32_t)k;
    RET(0);
}
IMPORT(pthread_getspecific) { RET(TlsGetValue((DWORD)ARG(0))); }
IMPORT(pthread_setspecific) { TlsSetValue((DWORD)ARG(0), PTR(ARG(1))); RET(0); }

IMPORT(pthread_once) {
    volatile LONG *once = PTR(ARG(0));
    if (*once == 2) { RET(0); return; }
    if (InterlockedCompareExchange(once, 1, 0) == 0) {
        rt_call(ARG(1), 0);
        InterlockedExchange(once, 2);
    } else {
        while (*once != 2) SwitchToThread();
    }
    RET(0);
}

/* ---- threads. pthread_t is a 64-bit value: the host RtThread pointer. */

typedef struct { uint64_t start, arg; HANDLE h; volatile uint64_t result; RtThread *t; volatile LONG ready; } ThreadStart;

static DWORD WINAPI thread_main(LPVOID p) {
    ThreadStart *ts = p;
    ts->t = rt_thread_current();
    InterlockedExchange(&ts->ready, 1);
    ts->result = rt_call(ts->start, 1, ts->arg);
    return 0;
}

#define MAX_THREADS 256
static ThreadStart *threads[MAX_THREADS];

IMPORT(pthread_create) {
    ThreadStart *ts = calloc(1, sizeof *ts);
    ts->start = ARG(2);
    ts->arg = ARG(3);
    ts->h = CreateThread(NULL, 0, thread_main, ts, 0, NULL);
    if (!ts->h) { free(ts); RET(EAGAIN); return; }
    while (!ts->ready) SwitchToThread();
    for (int i = 0; i < MAX_THREADS; i++)
        if (!threads[i] && InterlockedCompareExchangePointer((PVOID volatile *)&threads[i], ts, NULL) == NULL) break;
    *(uint64_t *)PTR(ARG(0)) = (uint64_t)(uintptr_t)ts->t;
    rt_log("pthread_create: %s", rt_symbol_name(ts->start));
    RET(0);
}

static ThreadStart *find_thread(uint64_t id) {
    for (int i = 0; i < MAX_THREADS; i++)
        if (threads[i] && (uint64_t)(uintptr_t)threads[i]->t == id) return threads[i];
    return NULL;
}

IMPORT(pthread_join) {
    ThreadStart *ts = find_thread(ARG(0));
    if (!ts) { RET(ESRCH); return; }
    WaitForSingleObject(ts->h, INFINITE);
    if (ARG(1)) *(uint64_t *)PTR(ARG(1)) = ts->result;
    RET(0);
}
IMPORT(pthread_detach) { RET(0); }
IMPORT(pthread_self) { RET(rt_thread_current()); }
IMPORT(pthread_equal) { RET(ARG(0) == ARG(1)); }

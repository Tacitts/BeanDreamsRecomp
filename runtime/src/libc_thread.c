/* bionic pthread stand-ins on top of SDL3 threads, mutexes, conditions and TLS (the same on every system). */
#include "rt.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>

#define G_ETIMEDOUT 110   /* bionic's value */
#define G_EBUSY 16
#define G_EAGAIN 11
#define G_ESRCH 3
#define G_EINVAL 22

/* Guest pthread objects hold a pointer to a host object in their first 8 bytes. Statically initialised
 * guest objects are all-zero (or small type bits), so the host object is created on first use. */
typedef void *(*make_fn)(void);
typedef void (*free_fn)(void *);

static SDL_SpinLock lazy_lock;

static void *lazy_get(uint64_t g, make_fn make, free_fn destroy) {
    if (g & 7) {
        /* bionic's pthread types are only 4-byte aligned, and an 8-byte atomic on an address that isn't a
         * multiple of 8 faults on ARM64 (Apple Silicon: SIGBUS). Such objects go through one lock instead. */
        void *cur;
        SDL_LockSpinlock(&lazy_lock);
        memcpy(&cur, PTR(g), sizeof cur);
        if ((uintptr_t)cur <= 0x10000) { cur = make(); memcpy(PTR(g), &cur, sizeof cur); }
        SDL_UnlockSpinlock(&lazy_lock);
        return cur;
    }
    void *volatile *slot = PTR(g);
    void *cur = *slot;
    if ((uintptr_t)cur > 0x10000) return cur;
    void *fresh = make();
    if (!SDL_CompareAndSwapAtomicPointer((void **)slot, cur, fresh)) { destroy(fresh); return *slot; }
    return fresh;
}

static void *make_mutex(void) { return SDL_CreateMutex(); }   /* recursive, like the game expects */
static void free_mutex(void *m) { SDL_DestroyMutex(m); }
static void *make_cond(void) { return SDL_CreateCondition(); }
static void free_cond(void *c) { SDL_DestroyCondition(c); }

static SDL_Mutex *mutex_get(uint64_t gm) { return lazy_get(gm, make_mutex, free_mutex); }
static SDL_Condition *cond_get(uint64_t gc) { return lazy_get(gc, make_cond, free_cond); }

/* ---- mutexes (guest pthread_mutex_t is 40 bytes) */

IMPORT(pthread_mutex_init) { memset(PTR(ARG(0)), 0, 40); mutex_get(ARG(0)); RET(0); }
IMPORT(pthread_mutex_destroy) {
    void **slot = PTR(ARG(0));
    if ((uintptr_t)*slot > 0x10000) SDL_DestroyMutex(*slot);
    *slot = NULL;
    RET(0);
}
IMPORT(pthread_mutex_lock) { SDL_LockMutex(mutex_get(ARG(0))); RET(0); }
IMPORT(pthread_mutex_trylock) { RET(SDL_TryLockMutex(mutex_get(ARG(0))) ? 0 : G_EBUSY); }
IMPORT(pthread_mutex_unlock) { SDL_UnlockMutex(mutex_get(ARG(0))); RET(0); }
IMPORT(pthread_mutexattr_init) { *(int64_t *)PTR(ARG(0)) = 0; RET(0); }
IMPORT(pthread_mutexattr_destroy) { RET(0); }
IMPORT(pthread_mutexattr_settype) { *(int64_t *)PTR(ARG(0)) = (int64_t)ARG(1); RET(0); }

/* ---- condition variables (guest pthread_cond_t is 48 bytes) */

IMPORT(pthread_cond_init) { memset(PTR(ARG(0)), 0, 48); RET(0); }
IMPORT(pthread_cond_destroy) {
    void **slot = PTR(ARG(0));
    if ((uintptr_t)*slot > 0x10000) SDL_DestroyCondition(*slot);
    *slot = NULL;
    RET(0);
}
IMPORT(pthread_cond_signal) { SDL_SignalCondition(cond_get(ARG(0))); RET(0); }
IMPORT(pthread_cond_broadcast) { SDL_BroadcastCondition(cond_get(ARG(0))); RET(0); }
IMPORT(pthread_cond_wait) { SDL_WaitCondition(cond_get(ARG(0)), mutex_get(ARG(1))); RET(0); }
IMPORT(pthread_cond_timedwait) {
    const int64_t *ts = PTR(ARG(2));   /* absolute CLOCK_REALTIME */
    SDL_Time now = 0;
    SDL_GetCurrentTime(&now);           /* nanoseconds since 1970 */
    int64_t until = ts[0] * 1000000000ll + ts[1];
    int64_t ms = until > now ? (until - now + 999999) / 1000000 : 0;
    if (ms > 0x7fffffff) ms = 0x7fffffff;
    bool ok = SDL_WaitConditionTimeout(cond_get(ARG(0)), mutex_get(ARG(1)), (Sint32)ms);
    RET(ok ? 0 : G_ETIMEDOUT);
}

/* ---- thread-specific data */

#define MAX_KEYS 128
static SDL_TLSID keys[MAX_KEYS];
static SDL_AtomicInt n_keys;

IMPORT(pthread_key_create) {
    int k = SDL_AddAtomicInt(&n_keys, 1);
    if (k >= MAX_KEYS) { RET(G_EAGAIN); return; }
    if (ARG(1)) rt_log("pthread_key_create: destructor %s will not run", rt_symbol_name(ARG(1)));
    *(int32_t *)PTR(ARG(0)) = k;
    RET(0);
}
IMPORT(pthread_getspecific) {
    uint64_t k = ARG(0);
    RET(k < MAX_KEYS ? SDL_GetTLS(&keys[k]) : NULL);
}
IMPORT(pthread_setspecific) {
    uint64_t k = ARG(0);
    if (k >= MAX_KEYS) { RET(G_EINVAL); return; }
    SDL_SetTLS(&keys[k], PTR(ARG(1)), NULL);
    RET(0);
}

IMPORT(pthread_once) {
    SDL_AtomicInt *once = PTR(ARG(0));
    if (SDL_GetAtomicInt(once) == 2) { RET(0); return; }
    if (SDL_CompareAndSwapAtomicInt(once, 0, 1)) {
        rt_call(ARG(1), 0);
        SDL_SetAtomicInt(once, 2);
    } else {
        while (SDL_GetAtomicInt(once) != 2) SDL_Delay(0);
    }
    RET(0);
}

/* ---- threads. pthread_t is a 64-bit value: the host RtThread pointer. */

typedef struct { uint64_t start, arg; SDL_Thread *h; uint64_t result; RtThread *t; SDL_AtomicInt ready; } ThreadStart;

static int SDLCALL thread_main(void *p) {
    ThreadStart *ts = p;
    ts->t = rt_thread_current();
    SDL_SetAtomicInt(&ts->ready, 1);
    ts->result = rt_call(ts->start, 1, ts->arg);
    return 0;
}

#define MAX_THREADS 256
static ThreadStart *threads[MAX_THREADS];

IMPORT(pthread_create) {
    ThreadStart *ts = calloc(1, sizeof *ts);
    ts->start = ARG(2);
    ts->arg = ARG(3);
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void *)thread_main);
    SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "game");
    SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, ts);
    SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 8 << 20);
    ts->h = SDL_CreateThreadWithProperties(props);
    SDL_DestroyProperties(props);
    if (!ts->h) { free(ts); RET(G_EAGAIN); return; }
    while (!SDL_GetAtomicInt(&ts->ready)) SDL_Delay(0);
    for (int i = 0; i < MAX_THREADS; i++)
        if (!threads[i] && SDL_CompareAndSwapAtomicPointer((void **)&threads[i], NULL, ts)) break;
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
    if (!ts || !ts->h) { RET(G_ESRCH); return; }
    SDL_WaitThread(ts->h, NULL);
    ts->h = NULL;
    if (ARG(1)) *(uint64_t *)PTR(ARG(1)) = ts->result;
    RET(0);
}
IMPORT(pthread_detach) { RET(0); }
IMPORT(pthread_self) { RET(rt_thread_current()); }
IMPORT(pthread_equal) { RET(ARG(0) == ARG(1)); }

// Windows synchronization on pthreads: kernel objects behind HANDLEs (events, mutexes,
// semaphores; threads join the same table later), waits, SRW locks, condition variables,
// sleep.
//
// All kernel-object state is guarded by one global mutex + condition variable. Every state
// change broadcasts, and waiters recheck. Simple and correct for WaitForMultipleObjects;
// fine at the object counts a game uses.
#include "sync.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define WAIT_OBJECT_0 0x00000000u
#define WAIT_ABANDONED 0x00000080u
#define WAIT_TIMEOUT 0x00000102u
#define WAIT_FAILED 0xFFFFFFFFu
#define INFINITE 0xFFFFFFFFu

static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

#define MAX_HANDLES 65536
static kobj *table[MAX_HANDLES];   // handle value = (index + 1) * 4, like Windows

void *handle_new(kobj *o) {
    pthread_mutex_lock(&big);
    for (int i = 0; i < MAX_HANDLES; i++)
        if (!table[i]) {
            table[i] = o; o->refs = 1;
            pthread_mutex_unlock(&big);
            return (void *)(uintptr_t)((i + 1) * 4);
        }
    pthread_mutex_unlock(&big);
    fprintf(stderr, "[sync] handle table full\n");
    return NULL;
}

kobj *handle_get(void *h) {
    uintptr_t v = (uintptr_t)h;
    if (!v || (v & 3) || v / 4 > MAX_HANDLES) return NULL;
    return table[v / 4 - 1];
}

void sync_signal_all(void) { pthread_cond_broadcast(&changed); }
void sync_lock(void) { pthread_mutex_lock(&big); }
void sync_unlock(void) { pthread_mutex_unlock(&big); }

static void set_err(DWORD e) { extern void shims_set_last_error(DWORD); shims_set_last_error(e); }

// ---- creation -----------------------------------------------------------------------
static void *new_obj(int type, int manual, int state, int count, int max) {
    kobj *o = calloc(1, sizeof *o);
    o->type = type; o->manual_reset = manual; o->signaled = state; o->count = count; o->max = max;
    return handle_new(o);
}
static void trace_new(const char *what, void *h, void *caller) {
    static int trace = -1;
    if (trace < 0) trace = getenv("GLADE_TRACE_WAITS") != NULL;
    if (trace) fprintf(stderr, "[wait] %s %p created from %p\n", what, h, caller);
}
WINAPI void *s_CreateEventW(void *sa, BOOL manual, BOOL initial, const WCHAR *name) {
    (void)sa; (void)name;
    void *h = new_obj(K_EVENT, manual, initial, 0, 0);
    trace_new("event", h, __builtin_return_address(0));
    return h;
}
WINAPI void *s_CreateEventExW(void *sa, const WCHAR *name, DWORD flags, DWORD access) {
    (void)sa; (void)name; (void)access;
    void *h = new_obj(K_EVENT, !!(flags & 1), !!(flags & 2), 0, 0);   // MANUAL_RESET 1, INITIAL_SET 2
    trace_new("event", h, __builtin_return_address(0));
    return h;
}
WINAPI void *s_CreateMutexW(void *sa, BOOL owned, const WCHAR *name) {
    (void)sa; (void)name;
    void *h = new_obj(K_MUTEX, 0, 0, 0, 0);
    if (owned) { kobj *o = handle_get(h); o->owner = pthread_self(); o->count = 1; }
    return h;
}
WINAPI void *s_CreateSemaphoreW(void *sa, int32_t initial, int32_t max, const WCHAR *name) {
    (void)sa; (void)name; return new_obj(K_SEMAPHORE, 0, 0, initial, max);
}
WINAPI void *s_CreateSemaphoreExW(void *sa, int32_t initial, int32_t max, const WCHAR *name, DWORD f, DWORD a) {
    (void)f; (void)a; return s_CreateSemaphoreW(sa, initial, max, name);
}

WINAPI BOOL s_CloseHandle(void *h) {
    uintptr_t v = (uintptr_t)h;
    if (v >= 0x10 && v <= 0x12) return TRUE;                 // std handles
    pthread_mutex_lock(&big);
    kobj *o = handle_get(h);
    if (!o) { pthread_mutex_unlock(&big); set_err(6); return FALSE; }   // ERROR_INVALID_HANDLE
    table[v / 4 - 1] = NULL;
    if (--o->refs == 0 && o->close) o->close(o);
    else if (o->refs == 0) free(o);
    pthread_mutex_unlock(&big);
    return TRUE;
}
WINAPI BOOL s_DuplicateHandle(void *sp, void *src, void *tp, void **dst, DWORD access, BOOL inherit, DWORD opts) {
    (void)sp; (void)tp; (void)access; (void)inherit; (void)opts;
    if ((intptr_t)src == -2) {   // GetCurrentThread(): make a real handle for this thread
        extern void *threads_handle_for_current(void);
        *dst = threads_handle_for_current();
        return *dst != NULL;
    }
    if ((intptr_t)src == -1) { *dst = src; return TRUE; }   // GetCurrentProcess()
    pthread_mutex_lock(&big);
    kobj *o = handle_get(src);
    if (!o) { pthread_mutex_unlock(&big); set_err(6); return FALSE; }
    o->refs++;
    pthread_mutex_unlock(&big);
    // New handle slot pointing at the same object.
    for (int i = 0; i < MAX_HANDLES; i++) {
        pthread_mutex_lock(&big);
        if (!table[i]) { table[i] = o; pthread_mutex_unlock(&big); *dst = (void *)(uintptr_t)((i + 1) * 4); return TRUE; }
        pthread_mutex_unlock(&big);
    }
    return FALSE;
}

// ---- signaling ----------------------------------------------------------------------
WINAPI BOOL s_SetEvent(void *h) {
    static int trace = -1;
    if (trace < 0) trace = getenv("GLADE_TRACE_WAITS") && !strcmp(getenv("GLADE_TRACE_WAITS"), "all");
    if (trace) { uint64_t tid; pthread_threadid_np(NULL, &tid); fprintf(stderr, "[wait] thread %llx sets event %p from %p\n", (unsigned long long)tid, h, __builtin_return_address(0)); }
    pthread_mutex_lock(&big);
    kobj *o = handle_get(h);
    if (o) { o->signaled = 1; pthread_cond_broadcast(&changed); }
    pthread_mutex_unlock(&big);
    return o != NULL;
}
WINAPI BOOL s_ResetEvent(void *h) {
    pthread_mutex_lock(&big);
    kobj *o = handle_get(h);
    if (o) o->signaled = 0;
    pthread_mutex_unlock(&big);
    return o != NULL;
}
WINAPI BOOL s_ReleaseMutex(void *h) {
    pthread_mutex_lock(&big);
    kobj *o = handle_get(h);
    BOOL ok = o && o->type == K_MUTEX && o->count > 0 && pthread_equal(o->owner, pthread_self());
    if (ok && --o->count == 0) pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&big);
    if (!ok) set_err(288);   // ERROR_NOT_OWNER
    return ok;
}
WINAPI BOOL s_ReleaseSemaphore(void *h, int32_t n, int32_t *prev) {
    pthread_mutex_lock(&big);
    kobj *o = handle_get(h);
    BOOL ok = o && o->type == K_SEMAPHORE && o->count + n <= o->max;
    if (ok) { if (prev) *prev = o->count; o->count += n; pthread_cond_broadcast(&changed); }
    pthread_mutex_unlock(&big);
    if (!ok) set_err(298);   // ERROR_TOO_MANY_POSTS
    return ok;
}

// ---- waiting ------------------------------------------------------------------------
// Must hold `big`. Returns 1 if the object is signaled for this thread.
static int is_ready(kobj *o) {
    switch (o->type) {
    case K_EVENT: case K_THREAD: return o->signaled;
    case K_MUTEX: return o->count == 0 || pthread_equal(o->owner, pthread_self());
    case K_SEMAPHORE: return o->count > 0;
    default: return 1;
    }
}
// Must hold `big`. Takes the object (auto-reset, mutex ownership, semaphore count).
static void acquire(kobj *o) {
    switch (o->type) {
    case K_EVENT: if (!o->manual_reset) o->signaled = 0; break;
    case K_MUTEX: o->owner = pthread_self(); o->count++; break;
    case K_SEMAPHORE: o->count--; break;
    }
}
static void deadline(struct timespec *ts, DWORD ms) {
    struct timeval tv; gettimeofday(&tv, NULL);
    ts->tv_sec = tv.tv_sec + ms / 1000;
    ts->tv_nsec = tv.tv_usec * 1000L + (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

// ---- APCs ---------------------------------------------------------------------------
// QueueUserAPC queues a call for a thread; it runs when that thread next waits alertably
// (WaitFor...Ex, SleepEx), and the wait then returns WAIT_IO_COMPLETION. IL2CPP uses this to
// wake its threads, e.g. to stop them at shutdown.
#define WAIT_IO_COMPLETION 0x000000C0u
typedef struct apc { pthread_t target; void (WINAPI *fn)(uintptr_t); uintptr_t data; struct apc *next; } apc;
static apc *apcs;                    // guarded by `big`

void sync_queue_apc(pthread_t target, void *fn, uintptr_t data) {
    apc *a = calloc(1, sizeof *a);
    a->target = target; a->fn = (void (WINAPI *)(uintptr_t))fn; a->data = data;
    pthread_mutex_lock(&big);
    apc **tail = &apcs;
    while (*tail) tail = &(*tail)->next;
    *tail = a;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&big);
}

// Must hold `big`. Runs this thread's queued APCs, in order, without the lock. Returns how many.
static int run_apcs(void) {
    int n = 0;
    for (;;) {
        apc **p = &apcs;
        while (*p && !pthread_equal((*p)->target, pthread_self())) p = &(*p)->next;
        if (!*p) return n;
        apc *a = *p;
        *p = a->next;
        pthread_mutex_unlock(&big);
        a->fn(a->data);
        free(a);
        pthread_mutex_lock(&big);
        n++;
    }
}

WINAPI DWORD s_WaitForMultipleObjectsEx(DWORD n, void *const *hs, BOOL all, DWORD ms, BOOL alertable) {
    struct timespec ts; if (ms != INFINITE) deadline(&ts, ms);
    pthread_mutex_lock(&big);
    for (;;) {
        if (alertable && run_apcs()) { pthread_mutex_unlock(&big); return WAIT_IO_COMPLETION; }
        kobj *objs[64]; int ready = 0, first = -1;
        for (DWORD i = 0; i < n && i < 64; i++) {
            objs[i] = handle_get(hs[i]);
            if (!objs[i]) { pthread_mutex_unlock(&big); set_err(6); return WAIT_FAILED; }
            if (is_ready(objs[i])) { ready++; if (first < 0) first = (int)i; }
        }
        if (all ? ready == (int)n : ready > 0) {
            if (all) for (DWORD i = 0; i < n; i++) acquire(objs[i]);
            else acquire(objs[first]);
            pthread_mutex_unlock(&big);
            return WAIT_OBJECT_0 + (all ? 0 : (DWORD)first);
        }
        if (ms == 0) { pthread_mutex_unlock(&big); return WAIT_TIMEOUT; }
        static int trace = -1;
        if (trace < 0) trace = getenv("GLADE_TRACE_WAITS") != NULL;
        if (trace && ms == INFINITE) {                // debugging: what a thread blocks on, and from where
            static const char *kinds[] = {"?", "event", "mutex", "semaphore", "thread", "file", "mapping"};
            uint64_t tid; pthread_threadid_np(NULL, &tid);
            fprintf(stderr, "[wait] thread %llx blocks on", (unsigned long long)tid);
            for (DWORD i = 0; i < n && i < 64; i++)
                fprintf(stderr, " %s %p (signaled %d, count %d)", kinds[objs[i]->type < 7 ? objs[i]->type : 0], hs[i],
                        objs[i]->signaled, objs[i]->count);
            fprintf(stderr, "%s, called from %p\n", alertable ? " alertable" : "", __builtin_return_address(0));
        }
        int r = ms == INFINITE ? pthread_cond_wait(&changed, &big) : pthread_cond_timedwait(&changed, &big, &ts);
        if (r == ETIMEDOUT) { pthread_mutex_unlock(&big); return WAIT_TIMEOUT; }
    }
}
WINAPI DWORD s_WaitForSingleObjectEx(void *h, DWORD ms, BOOL alertable) {
    return s_WaitForMultipleObjectsEx(1, &h, TRUE, ms, alertable);
}
WINAPI DWORD s_WaitForSingleObject(void *h, DWORD ms) { return s_WaitForSingleObjectEx(h, ms, FALSE); }

// ---- SRW locks and condition variables (pointer-sized, zero = initialized) ----------
static void *lazy(void **slot, size_t size, void (*init)(void *)) {
    if (!*slot) {
        void *p = malloc(size); init(p);
        if (!__sync_bool_compare_and_swap(slot, NULL, p)) free(p);   // lost the race; leak-free enough
    }
    return *slot;
}
static void init_rw(void *p) { pthread_rwlock_init(p, NULL); }
static void init_cv(void *p) { pthread_cond_init(p, NULL); }
#define RW(l) ((pthread_rwlock_t *)lazy((void **)(l), sizeof(pthread_rwlock_t), init_rw))
#define CV(c) ((pthread_cond_t *)lazy((void **)(c), sizeof(pthread_cond_t), init_cv))

WINAPI void s_InitializeSRWLock(void **l) { *l = NULL; }
WINAPI void s_AcquireSRWLockExclusive(void **l) { pthread_rwlock_wrlock(RW(l)); }
WINAPI void s_AcquireSRWLockShared(void **l) { pthread_rwlock_rdlock(RW(l)); }
WINAPI void s_ReleaseSRWLockExclusive(void **l) { pthread_rwlock_unlock(RW(l)); }
WINAPI void s_ReleaseSRWLockShared(void **l) { pthread_rwlock_unlock(RW(l)); }
WINAPI BOOL s_TryAcquireSRWLockExclusive(void **l) { return pthread_rwlock_trywrlock(RW(l)) == 0; }

WINAPI void s_InitializeConditionVariable(void **c) { *c = NULL; }
WINAPI void s_WakeConditionVariable(void **c) { pthread_cond_signal(CV(c)); }
WINAPI void s_WakeAllConditionVariable(void **c) { pthread_cond_broadcast(CV(c)); }
WINAPI BOOL s_SleepConditionVariableCS(void **c, void *cs, DWORD ms) {
    extern pthread_mutex_t *shims_cs_mutex(void *cs);
    pthread_mutex_t *m = shims_cs_mutex(cs);
    int r;
    if (ms == INFINITE) r = pthread_cond_wait(CV(c), m);
    else { struct timespec ts; deadline(&ts, ms); r = pthread_cond_timedwait(CV(c), m, &ts); }
    if (r == ETIMEDOUT) { set_err(1460); return FALSE; }   // ERROR_TIMEOUT
    return TRUE;
}

// ---- sleeping -----------------------------------------------------------------------
WINAPI void s_Sleep(DWORD ms) { if (ms == 0) sched_yield(); else usleep(ms * 1000); }
WINAPI DWORD s_SleepEx(DWORD ms, BOOL alertable) {
    if (!alertable) { s_Sleep(ms); return 0; }
    struct timespec ts; if (ms != INFINITE) deadline(&ts, ms);
    pthread_mutex_lock(&big);
    for (;;) {
        if (run_apcs()) { pthread_mutex_unlock(&big); return WAIT_IO_COMPLETION; }
        if (ms == 0) break;
        int r = ms == INFINITE ? pthread_cond_wait(&changed, &big) : pthread_cond_timedwait(&changed, &big, &ts);
        if (r == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&big);
    return 0;
}
WINAPI BOOL s_SwitchToThread(void) { sched_yield(); return TRUE; }

// CreateThread and friends on pthreads. Each thread gets its fake TEB and runs the image's
// TLS callbacks (DLL_THREAD_ATTACH) before the start routine, like Windows does.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sync.h"
#include "pe.h"
#include "teb.h"

typedef DWORD (WINAPI *thread_start_fn)(void *);

typedef struct {
    thread_start_fn start;
    void *param;
    pthread_t pt;
    mach_port_t port;
    DWORD exit_code;          // 259 = STILL_ACTIVE
    int suspended;            // CREATE_SUSPENDED: waits for ResumeThread
    int priority;
    pthread_cond_t resume;
} thread_data;

// CREATE_SUSPENDED threads wait on this lock + their own condition until ResumeThread.
static pthread_mutex_t resume_lock = PTHREAD_MUTEX_INITIALIZER;

static void *thread_entry(void *arg) {
    kobj *o = arg; thread_data *t = o->data;
    pthread_mutex_lock(&resume_lock);
    t->port = pthread_mach_thread_np(pthread_self());
    while (t->suspended) pthread_cond_wait(&t->resume, &resume_lock);
    pthread_mutex_unlock(&resume_lock);
    teb_current();   // creates the TEB and runs DLL_THREAD_ATTACH
    DWORD r = t->start(t->param);
    teb_run_tls_callbacks(3);
    sync_lock();
    t->exit_code = r;
    o->signaled = 1;
    sync_unlock();
    sync_signal_all();
    return NULL;
}

// A real handle for the calling thread (for DuplicateHandle(GetCurrentThread())), which the
// garbage collector uses to suspend the thread and read its registers later.
void *threads_handle_for_current(void) {
    kobj *o = calloc(1, sizeof *o);
    thread_data *t = calloc(1, sizeof *t);
    t->pt = pthread_self();
    t->port = pthread_mach_thread_np(pthread_self());
    t->exit_code = 259;
    pthread_cond_init(&t->resume, NULL);
    o->type = K_THREAD; o->manual_reset = 1; o->data = t;
    return handle_new(o);
}

WINAPI void *s_CreateThread(void *sa, size_t stack, thread_start_fn start, void *param, DWORD flags, DWORD *tid) {
    (void)sa;
    kobj *o = calloc(1, sizeof *o);
    thread_data *t = calloc(1, sizeof *t);
    t->start = start; t->param = param; t->exit_code = 259;
    t->suspended = (flags & 0x4) != 0;
    pthread_cond_init(&t->resume, NULL);
    o->type = K_THREAD; o->manual_reset = 1; o->data = t;
    void *h = handle_new(o);
    o->refs++;   // the running thread holds a reference
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack > (1 << 20) ? (stack + 0xFFFF) & ~(size_t)0xFFFF : (8 << 20));
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t->pt, &a, thread_entry, o)) { pthread_attr_destroy(&a); return NULL; }
    pthread_attr_destroy(&a);
    if (tid) { uint64_t id; pthread_threadid_np(t->pt, &id); *tid = (DWORD)id; }
    static int trace = -1;                                // read once: getenv locks, and threads get suspended
    if (trace < 0) trace = getenv("GLADE_TRACE_THREADS") != NULL;
    if (trace) {                 // start address, as a plug-in's own address where it is one
        extern const pe_image *plugins_module_for(uint64_t addr);
        const pe_image *m = plugins_module_for((uint64_t)(uintptr_t)start);
        fprintf(stderr, "[threads] CreateThread start %#llx%s%s\n",
                (unsigned long long)(m ? (uint64_t)(uintptr_t)start - (uint64_t)(uintptr_t)m->base + m->preferred : (uint64_t)(uintptr_t)start),
                m ? " (plug-in)" : "", t->suspended ? " suspended" : "");
    }
    return h;
}

WINAPI DWORD s_ResumeThread(void *h) {
    kobj *o = handle_get(h);
    if (!o || o->type != K_THREAD) return 0xFFFFFFFF;
    thread_data *t = o->data;
    pthread_mutex_lock(&resume_lock);
    DWORD prev = (DWORD)t->suspended;
    if (t->suspended) { t->suspended = 0; pthread_cond_broadcast(&t->resume); pthread_mutex_unlock(&resume_lock); return prev; }
    pthread_mutex_unlock(&resume_lock);
    // A thread suspended with SuspendThread: resume its Mach thread; return the previous count.
    if (!t->port) return 0xFFFFFFFF;
    struct thread_basic_info info; mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    prev = thread_info(t->port, THREAD_BASIC_INFO, (thread_info_t)&info, &cnt) == KERN_SUCCESS ? (DWORD)info.suspend_count : 1;
    if (prev) thread_resume(t->port);
    return prev;
}
WINAPI DWORD s_SuspendThread(void *h) {
    kobj *o = handle_get(h);
    if (!o || o->type != K_THREAD) return 0xFFFFFFFF;
    thread_data *t = o->data;
    if (!t->port) return 0xFFFFFFFF;
    // Windows returns the previous suspend count.
    struct thread_basic_info info; mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    DWORD prev = thread_info(t->port, THREAD_BASIC_INFO, (thread_info_t)&info, &cnt) == KERN_SUCCESS ? (DWORD)info.suspend_count : 0;
    return thread_suspend(t->port) == KERN_SUCCESS ? prev : 0xFFFFFFFF;
}
WINAPI BOOL s_GetExitCodeThread(void *h, DWORD *code) {
    kobj *o = handle_get(h);
    if (!o || o->type != K_THREAD) return FALSE;
    *code = ((thread_data *)o->data)->exit_code; return TRUE;
}
WINAPI int s_GetThreadPriority(void *h) { kobj *o = handle_get(h); return o && o->type == K_THREAD ? ((thread_data *)o->data)->priority : 0; }
WINAPI BOOL s_SetThreadPriority(void *h, int p) { kobj *o = handle_get(h); if (o && o->type == K_THREAD) ((thread_data *)o->data)->priority = p; return TRUE; }
WINAPI DWORD s_QueueUserAPC(void *fn, void *h, uintptr_t data) {
    pthread_t target;
    if ((intptr_t)h == -2) target = pthread_self();               // GetCurrentThread()
    else {
        kobj *o = handle_get(h);
        if (!o || o->type != K_THREAD) return 0;
        target = ((thread_data *)o->data)->pt;
    }
    sync_queue_apc(target, fn, data);
    return 1;
}

// GetThreadContext: the GC uses it to read a suspended thread's registers (stack pointer
// and the rest) so it can scan them for object references. Fill the Windows x64 CONTEXT
// from the Mach thread state.
WINAPI BOOL s_GetThreadContext(void *h, uint8_t *ctx) {
    kobj *o = handle_get(h);
    if (!o || o->type != K_THREAD) return FALSE;
    thread_data *t = o->data;
    x86_thread_state64_t st; mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(t->port, x86_THREAD_STATE64, (thread_state_t)&st, &cnt) != KERN_SUCCESS) return FALSE;
    // CONTEXT (x64): ... Rax at 0x78, Rcx 0x80, Rdx 0x88, Rbx 0x90, Rsp 0x98, Rbp 0xA0, Rsi 0xA8,
    // Rdi 0xB0, R8..R15 0xB8..0xF0, Rip 0xF8, EFlags at 0x44.
    uint64_t *r = (uint64_t *)(ctx + 0x78);
    r[0] = st.__rax; r[1] = st.__rcx; r[2] = st.__rdx; r[3] = st.__rbx; r[4] = st.__rsp; r[5] = st.__rbp;
    r[6] = st.__rsi; r[7] = st.__rdi; r[8] = st.__r8; r[9] = st.__r9; r[10] = st.__r10; r[11] = st.__r11;
    r[12] = st.__r12; r[13] = st.__r13; r[14] = st.__r14; r[15] = st.__r15; r[16] = st.__rip;
    *(DWORD *)(ctx + 0x44) = (DWORD)st.__rflags;
    return TRUE;
}

// A sampling profiler for a whole play session. `sample` and Instruments can't see x86 code under
// Rosetta (they get the translated arm64 addresses), but thread_get_state still returns a thread's
// x86 registers. A sampler thread reads every busy thread's rip every GLADE_PROF_US microseconds
// (default 2000) and walks its frame pointer chain. It reports:
// - frames longer than GLADE_HITCH_MS (default 250), to the log: the functions most often on top of
//   a stack during that frame;
// - the whole session, to GLADE_PROF_OUT (default <mods folder>/profile.txt), rewritten every 30 s
//   and at exit: frame-time statistics, the worst frames, and the hottest functions by self and
//   total samples. Lifted code (tools/recomp) names functions f_<address>.
//
// Build: tools/mods/build_mod.sh tools/mods/examples/hitch_profiler.c, then put it in the mods folder.
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach-o/getsect.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "glade_mod.h"

#define DEPTH 48
static void (*say)(const char *, ...);
static double hitch_ms = 250;
static unsigned interval_us = 2000;
static char out_path[1024];

// ---- samples, by pc (single writer: the sampler thread) ----------------------------------------
#define TABLE (1u << 20)
typedef struct { uint64_t pc; uint32_t self, total; } pc_count;
static pc_count *session;                    // the whole session
static pc_count *recent;                     // since the last frame (for hitch reports)
static atomic_int reset_recent;
static atomic_ulong busy_session, busy_recent;

static pc_count *slot(pc_count *t, uint64_t pc) {
    uint32_t h = (uint32_t)((pc * 0x9E3779B97F4A7C15ull) >> 44) & (TABLE - 1);
    for (unsigned i = 0; i < 64; i++, h = (h + 1) & (TABLE - 1))
        if (t[h].pc == pc || !t[h].pc) { t[h].pc = pc; return &t[h]; }
    return NULL;
}
static void count(pc_count *t, const uint64_t *pc, int n) {
    pc_count *s = slot(t, pc[0]);
    if (s) s->self++;
    for (int d = 0; d < n; d++) {
        int dup = 0;                         // recursion: once per stack
        for (int j = 0; j < d; j++) if (pc[j] == pc[d]) dup = 1;
        if (!dup && (s = slot(t, pc[d]))) s->total++;
    }
}

static uint64_t kern_lo, kern_hi;            // libsystem_kernel: a thread whose rip is there is idle
static int readable(uint64_t p) { return p >= 0x1000 && p < 0x800000000000ull && !(p & 7); }

static void *sampler(void *arg) {
    (void)arg;
    thread_act_t me = mach_thread_self();
    for (;;) {
        usleep(interval_us);
        if (atomic_exchange(&reset_recent, 0)) { memset(recent, 0, TABLE * sizeof *recent); busy_recent = 0; }
        thread_act_array_t th;
        mach_msg_type_number_t nth;
        if (task_threads(mach_task_self(), &th, &nth)) continue;
        for (unsigned i = 0; i < nth; i++) {
            x86_thread_state64_t st;
            mach_msg_type_number_t cnt = x86_THREAD_STATE64_COUNT;
            uint64_t pc[DEPTH];
            int n = 0;
            if (th[i] != me && !thread_suspend(th[i])) {
                if (!thread_get_state(th[i], x86_THREAD_STATE64, (thread_state_t)&st, &cnt) &&
                    !(st.__rip >= kern_lo && st.__rip < kern_hi)) {
                    pc[n++] = st.__rip;
                    uint64_t fp = st.__rbp;
                    for (int d = 0; d < 64 && n < DEPTH && readable(fp) && fp >= st.__rsp && fp - st.__rsp < (64u << 20); d++) {
                        uint64_t next = ((uint64_t *)fp)[0], ret = ((uint64_t *)fp)[1];
                        if (!ret) break;
                        pc[n++] = ret - 1;
                        if (next <= fp) break;
                        fp = next;
                    }
                }
                thread_resume(th[i]);
            }
            mach_port_deallocate(mach_task_self(), th[i]);
            if (n) {                         // counted after the resume: no thread waits on us
                count(session, pc, n);
                count(recent, pc, n);
                busy_session++;
                busy_recent++;
            }
        }
        vm_deallocate(mach_task_self(), (vm_address_t)th, nth * sizeof *th);
    }
    return NULL;
}

// ---- reports -----------------------------------------------------------------------------------
typedef struct { const void *sym; unsigned self, total; } sym_count;
static int by_total(const void *a, const void *b) { return (int)((const sym_count *)b)->total - (int)((const sym_count *)a)->total; }
static int by_self(const void *a, const void *b) { return (int)((const sym_count *)b)->self - (int)((const sym_count *)a)->self; }

static void name(const void *sym, char *out, size_t n) {
    Dl_info di;
    if (!sym || !dladdr(sym, &di)) { snprintf(out, n, "%p ?", sym); return; }
    const char *f = di.dli_fname ? strrchr(di.dli_fname, '/') : NULL;
    snprintf(out, n, "%s+%#lx %s", f ? f + 1 : "?", (unsigned long)((const char *)sym - (const char *)di.dli_fbase),
             di.dli_sname ? di.dli_sname : "");
}

// Merge a pc table into per-symbol counts (sorted by self, then the caller re-sorts).
static sym_count *by_symbol(const pc_count *t, unsigned *used_out) {
    const unsigned cap = 1 << 17;            // open addressing by symbol, then packed
    sym_count *c = calloc(cap, sizeof *c);
    unsigned used = 0;
    for (unsigned i = 0; i < TABLE; i++) {
        if (!t[i].pc) continue;
        Dl_info di;
        const void *sym = dladdr((void *)t[i].pc, &di) ? (di.dli_saddr ? di.dli_saddr : di.dli_fbase) : (void *)t[i].pc;
        uint32_t h = (uint32_t)(((uint64_t)(uintptr_t)sym * 0x9E3779B97F4A7C15ull) >> 47) & (cap - 1);
        while (c[h].sym && c[h].sym != sym) h = (h + 1) & (cap - 1);
        if (!c[h].sym) { if (used == cap - 1) continue; c[h].sym = sym; used++; }
        c[h].self += t[i].self;
        c[h].total += t[i].total;            // recursion through different pcs counts twice: rare
    }
    unsigned k = 0;
    for (unsigned i = 0; i < cap; i++) if (c[i].sym) c[k++] = c[i];
    *used_out = k;
    return c;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

#define MAX_FRAMES (1 << 21)
static float *frame_ms;
static unsigned nframes;
typedef struct { int frame; float ms; } worst_t;
static worst_t worst[20];
static double session_start;

static int cmp_float(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

static void write_session(void) {
    FILE *f = fopen(out_path, "w");
    if (!f) return;
    unsigned n = nframes;
    double sum = 0;
    for (unsigned i = 0; i < n; i++) sum += frame_ms[i];
    fprintf(f, "session: %.0f s, %u frames, %lu busy-thread samples every %u us\n",
            (now_ms() - session_start) / 1000, n, (unsigned long)busy_session, interval_us);
    if (n > 10) {
        float *s = malloc(n * sizeof *s);
        memcpy(s, frame_ms, n * sizeof *s);
        qsort(s, n, sizeof *s, cmp_float);
        double low = 0;
        unsigned k1 = n / 100 ? n / 100 : 1;
        for (unsigned i = n - k1; i < n; i++) low += s[i];
        unsigned over33 = 0, over100 = 0;
        for (unsigned i = 0; i < n; i++) { over33 += s[i] > 33.4f; over100 += s[i] > 100; }
        fprintf(f, "avg %.1f fps, 1%% low %.1f fps; frame ms p50 %.1f p95 %.1f p99 %.1f max %.0f; over 33 ms: %u, over 100 ms: %u\n",
                1000 * n / sum, 1000 * k1 / low, s[n / 2], s[n * 95 / 100], s[n * 99 / 100], s[n - 1], over33, over100);
        free(s);
    }
    fprintf(f, "\nworst frames:\n");
    for (int i = 0; i < 20 && worst[i].ms > 0; i++) fprintf(f, "  frame %d: %.0f ms\n", worst[i].frame, worst[i].ms);
    unsigned used;
    sym_count *c = by_symbol(session, &used);
    char buf[512];
    fprintf(f, "\nhottest functions, self (on top of a busy thread's stack):\n");
    qsort(c, used, sizeof *c, by_self);
    for (unsigned k = 0; k < used && k < 40; k++) {
        name(c[k].sym, buf, sizeof buf);
        fprintf(f, "  %5.1f%%  %7u  %s\n", 100.0 * c[k].self / (busy_session ? busy_session : 1), c[k].self, buf);
    }
    fprintf(f, "\nhottest functions, total (anywhere on a busy thread's stack):\n");
    qsort(c, used, sizeof *c, by_total);
    for (unsigned k = 0; k < used && k < 60; k++) {
        name(c[k].sym, buf, sizeof buf);
        fprintf(f, "  %5.1f%%  %7u  %s\n", 100.0 * c[k].total / (busy_session ? busy_session : 1), c[k].total, buf);
    }
    free(c);
    fclose(f);
}

static void report_hitch(int frame, double ms) {
    unsigned used;
    sym_count *c = by_symbol(recent, &used);
    qsort(c, used, sizeof *c, by_self);
    say("frame %d took %.0f ms (%lu busy samples); on top of the stack:", frame, ms, (unsigned long)busy_recent);
    char buf[512];
    for (unsigned k = 0; k < used && k < 8; k++) { name(c[k].sym, buf, sizeof buf); say("  %5u  %s", c[k].self, buf); }
    free(c);
}

static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;
static void write_locked(void) { pthread_mutex_lock(&write_lock); write_session(); pthread_mutex_unlock(&write_lock); }
static void on_exit_report(void) { write_locked(); }
static void *writer(void *arg) {             // off the main thread: a report takes a while
    (void)arg;
    for (;;) { sleep(30); write_locked(); }
    return NULL;
}

int glade_mod_init(const glade_mod_api *api) {
    say = api->log;
    const char *e;
    if ((e = getenv("GLADE_HITCH_MS"))) hitch_ms = atof(e);
    if ((e = getenv("GLADE_PROF_US"))) interval_us = (unsigned)atoi(e);
    if ((e = getenv("GLADE_PROF_OUT"))) snprintf(out_path, sizeof out_path, "%s", e);
    else snprintf(out_path, sizeof out_path, "%s/profile.txt", api->mods_dir);
    Dl_info di;                              // libsystem_kernel's code: syscall and trap stubs
    if (dladdr((void *)mach_msg, &di)) {
        unsigned long size = 0;
        uint8_t *text = getsectiondata((const struct mach_header_64 *)di.dli_fbase, "__TEXT", "__text", &size);
        if (text) kern_lo = (uint64_t)(uintptr_t)text, kern_hi = kern_lo + size;
    }
    session = calloc(TABLE, sizeof *session);
    recent = calloc(TABLE, sizeof *recent);
    frame_ms = malloc(MAX_FRAMES * sizeof *frame_ms);
    session_start = now_ms();
    atexit(on_exit_report);
    pthread_t t;
    pthread_create(&t, NULL, sampler, NULL);
    pthread_create(&t, NULL, writer, NULL);
    say("profiling every %u us; frames over %.0f ms reported here; session report in %s", interval_us, hitch_ms, out_path);
    return 0;
}

void glade_mod_frame(int frame) {
    static double last;
    double t = now_ms();
    if (last) {
        double ms = t - last;
        if (nframes < MAX_FRAMES) frame_ms[nframes++] = (float)ms;
        if (ms > worst[19].ms) {             // keep the 20 worst, sorted
            int i = 19;
            while (i > 0 && worst[i - 1].ms < ms) { worst[i] = worst[i - 1]; i--; }
            worst[i] = (worst_t){frame, (float)ms};
        }
        if (ms > hitch_ms) report_hitch(frame, ms);
    }
    atomic_store(&reset_recent, 1);
    last = now_ms();                         // a hitch report's own time isn't the next frame's
}

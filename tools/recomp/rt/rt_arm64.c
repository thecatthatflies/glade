// The recompiled-code runtime for lifted code built for arm64 (roadmap step 5, stage 4). Lifted
// code runs natively here, so there is no crossing into original x86 code: a call to an address
// with no lifted function goes to rt_native_call, which a host sets (an import thunk, a test
// harness), else it is fatal. Same image tables and lookup as rt.c.
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "recomp.h"

const unsigned char *rt_enabled;
const unsigned char *rt_direct_en;
const uint64_t *rt_teb_key_ptr;
void (*rt_native_call)(cpu_t *c, uint64_t target);

typedef struct { uint64_t slide, lo, hi; const lifted_entry *table; unsigned count; const unsigned char *enabled; } rt_image;
static rt_image images[32];
static unsigned nimages;

int rt_add_image(uint64_t slide, const lifted_entry *t, unsigned count, const unsigned char *enabled) {
    if (nimages == sizeof images / sizeof *images) { fprintf(stderr, "[rt] too many images\n"); abort(); }
    images[nimages] = (rt_image){slide, count ? t[0].va : 1, count ? t[count - 1].va : 0, t, count, enabled};
    __atomic_store_n(&nimages, nimages + 1, __ATOMIC_RELEASE);
    return 0;
}

static long find(const rt_image *im, uint64_t va) {
    unsigned lo = 0, hi = im->count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (im->table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < im->count && im->table[lo].va == va ? (long)lo : -1;
}

static lifted_fn lookup(uint64_t va);

// Indirect calls look the same targets up over and over (virtual methods, IL2CPP's method
// pointers): a per-thread direct-mapped cache in front of the tables. Only found functions are
// cached, as an image registered later may have one where there was none.
#define CACHE_BITS 12
// Misses are cached too (calls to imports and native code come through here first), tagged with
// how many images were registered then: a later image may have a function there.
static __thread struct { uint64_t va; lifted_fn fn; unsigned gen; } cache[1 << CACHE_BITS];

lifted_fn rt_lookup(uint64_t va) {
    unsigned k = (unsigned)((va ^ (va >> CACHE_BITS) ^ (va >> 2 * CACHE_BITS)) & ((1 << CACHE_BITS) - 1));
    unsigned gen = __atomic_load_n(&nimages, __ATOMIC_ACQUIRE);
    if (cache[k].va == va && va && (cache[k].fn || cache[k].gen == gen)) return cache[k].fn;
    lifted_fn f = lookup(va);
    cache[k].va = va, cache[k].fn = f, cache[k].gen = gen;
    return f;
}

static lifted_fn lookup(uint64_t va) {
    for (unsigned k = 0; k < nimages; k++) {
        const rt_image *im = &images[k];
        uint64_t v = va - im->slide;
        if (v < im->lo || v > im->hi) continue;
        long i = find(im, v);
        if (i < 0) continue;                 // another table for the same image may have it
        return !im->enabled || im->enabled[i] ? im->table[i].fn : 0;
    }
    return 0;
}

// Calls to watch (a debugging aid the host sets up): each is logged with its arguments and
// result by the watcher.
uint64_t rt_watch[16];
unsigned rt_nwatch;
void (*rt_watcher)(cpu_t *c, unsigned which, int after);

void rt_call_site(cpu_t *c, uint64_t target, uint64_t slide, const lifted_entry **site) {
    if (!rt_nwatch)
        for (unsigned k = 0; k < nimages; k++) {
            const rt_image *im = &images[k];
            if (im->slide != slide || im->enabled) continue;
            uint64_t v = target - slide;
            if (v < im->lo || v > im->hi) continue;
            long i = find(im, v);
            if (i < 0) continue;
            *site = &im->table[i];
            im->table[i].fn(c);
            return;
        }
    rt_call(c, target);
}

void rt_call(cpu_t *c, uint64_t target) {
    for (unsigned i = 0; i < rt_nwatch; i++)
        if (rt_watch[i] == target) {
            uint64_t sp = c->gpr[RSP];
            rt_watcher(c, i, 0);
            lifted_fn wf = rt_lookup(target);
            if (wf) wf(c); else rt_native_call(c, target);
            if (c->gpr[RSP] == sp + 8) rt_watcher(c, i, 1);
            return;
        }
    lifted_fn f = rt_lookup(target);
    if (f) { f(c); return; }
    if (rt_native_call) { rt_native_call(c, target); return; }
    fprintf(stderr, "[rt] call to %#llx: no lifted code there, and no way to run x86 code\n", (unsigned long long)target);
    abort();
}

// ---- exceptions: frame records and resuming into them (recomp.h) ----------------------------
static pthread_key_t frame_key;
static pthread_once_t frame_once = PTHREAD_ONCE_INIT;
static void make_frame_key(void) { pthread_key_create(&frame_key, NULL); }

void rt_frame_push(rt_frame *f, cpu_t *c, uint64_t rsp, const uint64_t *points, unsigned n) {
    pthread_once(&frame_once, make_frame_key);
    f->prev = pthread_getspecific(frame_key);
    f->c = c, f->rsp = rsp, f->points = points, f->npoints = n;
    pthread_setspecific(frame_key, f);
}

void rt_frame_pop(rt_frame *f) {
    pthread_setspecific(frame_key, f->prev);
}

void rt_resume(const cpu_t *ctx, uint64_t rip) {
    pthread_once(&frame_once, make_frame_key);
    for (rt_frame *f = pthread_getspecific(frame_key); f; f = f->prev) {
        if (f->rsp < ctx->gpr[RSP]) continue;    // a frame below the target: being unwound
        for (unsigned k = 0; k < f->npoints; k++)
            if (f->points[k] == rip) {
                pthread_setspecific(frame_key, f);   // records deeper than the target are gone
                f->ctx = *ctx;
                f->rip = rip;
                _longjmp(f->jb, 1);
            }
    }
    fprintf(stderr, "[rt] resume at %#llx (rsp %#llx): no live frame has that resume point\n",
            (unsigned long long)rip, (unsigned long long)ctx->gpr[RSP]);
    abort();
}

// A mod that runs lifted functions in the game: at startup it patches every function in
// patch_list (generated) to enter its lifted version, then reports how often lifted code was
// entered. Built by tools/recomp/patchrun.py.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "glade_mod.h"

extern const uint64_t patch_list[];
extern const unsigned patch_count;
lifted_fn rt_lookup(uint64_t va);
long rt_index(uint64_t va);
extern const unsigned char *rt_enabled;
static unsigned char *enabled;

static void check_entry(cpu_t *c);

// Patches one function and, when running a subset, enables its lifted version for calls too.
static int patch_one(unsigned i) {
    long k = rt_index(patch_list[i]);
    if (k < 0) return -1;
    if (enabled) enabled[k] = 1;
    return rt_patch(patch_list[i], getenv("GLADE_RT_CHECK") ? check_entry : lifted_table[k].fn);
}
static void (*say)(const char *, ...);

// GLADE_RT_CHECK: debugging, every patched function enters through check_entry, which runs the
// lifted function and reports when it returns with the stack pointer anywhere but just past the
// return address (the function is found by the original return address... so: by a table of
// one, the first patched function; use it with PATCH_RANGE of one function).
static lifted_fn checked;
static void check_entry(cpu_t *c) {
    uint64_t rsp0 = c->gpr[RSP], ra = LD64(rsp0);
    checked(c);
    if (c->gpr[RSP] != rsp0 + 8)
        say("lifted function returned with rsp %+lld (return address %#llx)", (long long)(c->gpr[RSP] - rsp0 - 8),
            (unsigned long long)ra);
}

// The patching happens in glade_mod_early, before any of the game's code runs: patching a function
// while another thread executes its first bytes runs half-written code.
void glade_mod_early(const glade_mod_api *api) {
    say = api->log;
    rt_set_table(lifted_table, lifted_count);
    // Let the loader's exception unwinder see through calls from lifted into original code.
    uint64_t (**fixup)(uint64_t, uint64_t) = dlsym(RTLD_DEFAULT, "glade_seh_return_fixup");
    if (!fixup) { say("the bridge has no exception unwinder hook; not patching"); return; }
    *fixup = rt_return_fixup;
    // PATCH_RANGE="lo:hi" patches only patch_list[lo..hi), PATCH_SKIP="i,j,..." leaves those out:
    // for bisecting (tools/recomp/find_culprit.py).
    unsigned lo = 0, hi = patch_count, n = 0;
    const char *range = getenv("PATCH_RANGE"), *skip = getenv("PATCH_SKIP");
    if (range || skip || getenv("PATCH_ONLY")) {     // a subset: only it runs lifted, calls included
        enabled = calloc(lifted_count, 1);
        rt_enabled = enabled;
        rt_direct_en = enabled;
    }
    if (range) { lo = (unsigned)atoi(range); if (strchr(range, ':')) hi = (unsigned)atoi(strchr(range, ':') + 1); }
    if (hi > patch_count) hi = patch_count;
    if (lo < hi) checked = rt_lookup(patch_list[lo]);
    // PATCH_ONLY="i,j,...": exactly these (for delta debugging); overrides the range and skips.
    const char *only = getenv("PATCH_ONLY");
    if (only) {
        if (*only) checked = rt_lookup(patch_list[atoi(only)]);
        for (const char *q = only; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL) {
            unsigned i = (unsigned)atoi(q);
            if (i < patch_count && patch_one(i) == 0) n++;
        }
        say("%u of %u functions now run lifted code (%u lifted in all)", n, patch_count, lifted_count);
        return;
    }
    for (unsigned i = lo; i < hi; i++) {
        int skipped = 0;
        for (const char *q = skip; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL)
            if ((unsigned)atoi(q) == i) { skipped = 1; break; }
        if (!skipped && patch_one(i) == 0) n++;
    }
    say("%u of %u functions now run lifted code (%u lifted in all)", n, patch_count, lifted_count);
    }

int glade_mod_init(const glade_mod_api *api) {
    (void)api;
    return 0;
}

void glade_mod_frame(int frame) {
    if (frame % 600 == 0) {
        rt_thread *t = rt_thread_init();
        say("frame %d: %llu entries into lifted code; main thread: %llu open calls out, %llu KB of side stack in use",
            frame, (unsigned long long)rt_entries, (unsigned long long)t->nshadow,
            (unsigned long long)(((uint64_t)(uintptr_t)t & ~15ull) - t->side_sp) / 1024);
    }
    if (frame == 600 && getenv("PATCH_DEBUG"))
        for (unsigned i = 0; i < patch_count; i++) {
            const uint8_t *b = (const uint8_t *)(uintptr_t)patch_list[i];
            say("patched %llx starts %02x %02x %02x %02x", (unsigned long long)patch_list[i], b[0], b[1], b[2], b[3]);
        }
}

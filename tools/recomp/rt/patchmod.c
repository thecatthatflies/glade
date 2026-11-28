// A mod that runs lifted functions in the game: at startup it patches every function in
// patch_list (generated) to enter its lifted version, then reports how often lifted code was
// entered. Built by tools/recomp/patchrun.py.
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

#include "recomp.h"
#include "wisps_mod.h"

extern const uint64_t patch_list[];
extern const unsigned patch_count;
lifted_fn rt_lookup(uint64_t va);
static void (*say)(const char *, ...);

int wisps_mod_init(const wisps_mod_api *api) {
    say = api->log;
    // Let the loader's exception unwinder see through calls from lifted into original code.
    uint64_t (**fixup)(uint64_t, uint64_t) = dlsym(RTLD_DEFAULT, "wisps_seh_return_fixup");
    if (!fixup) { say("the bridge has no exception unwinder hook; not patching"); return 1; }
    *fixup = rt_return_fixup;
    unsigned n = 0;
    for (unsigned i = 0; i < patch_count; i++)
        if (rt_patch(patch_list[i], rt_lookup(patch_list[i])) == 0) n++;
    say("%u of %u functions now run lifted code (%u lifted in all)", n, patch_count, lifted_count);
    return 0;
}

void wisps_mod_frame(int frame) {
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

// A mod that runs lifted functions in the game: at startup it patches every function in
// patch_list (generated) to enter its lifted version, then reports how often lifted code was
// entered. Built by tools/recomp/patchrun.py.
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
    unsigned n = 0;
    for (unsigned i = 0; i < patch_count; i++)
        if (rt_patch(patch_list[i], rt_lookup(patch_list[i])) == 0) n++;
    say("%u of %u functions now run lifted code (%u lifted in all)", n, patch_count, lifted_count);
    return 0;
}

void wisps_mod_frame(int frame) {
    if (frame % 600 == 0) say("frame %d: %llu entries into lifted code", frame, (unsigned long long)rt_entries);
}

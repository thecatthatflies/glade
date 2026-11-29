// A mod that runs lifted UnityPlayer.dylib functions (roadmap step 5, stage 3). At startup it finds
// where dyld put UnityPlayer.dylib, registers its lifted code with the runtime, and patches every
// function in patch_list (generated, by the image's own addresses) to enter its lifted version.
// Built by tools/recomp/unityrun.py.
//
// UNITY_PATCH_RANGE="lo:hi" patches only patch_list[lo..hi), UNITY_PATCH_ONLY="i,j,..." exactly
// those: either way only that subset runs lifted, calls between lifted functions included.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "glade_mod.h"
#include "recomp.h"

extern const uint64_t patch_list[];
extern const unsigned patch_count;
extern uint64_t up_slide;                    // rt/up_slide.c, in the core the lifted code links against

static void (*say)(const char *, ...);
static unsigned char *enabled;

static long index_of(uint64_t va) {
    unsigned lo = 0, hi = lifted_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (lifted_table[mid].va < va) lo = mid + 1;
        else hi = mid;
    }
    return lo < lifted_count && lifted_table[lo].va == va ? (long)lo : -1;
}

// Functions whose code something rewrote at startup (the bridge patches the player's serializer
// for Moon's generic fields) must keep running as that code: their lifted versions come from the
// file. changed[k] is set for every lifted function whose bytes in memory differ from the file's,
// each taken as running up to the next lifted function.
static unsigned char *changed;
static unsigned find_changed(const char *path, const struct mach_header_64 *mh) {
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { if (fd >= 0) close(fd); return 0; }
    const uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) return 0;
    unsigned n = 0;
    if (((const struct mach_header_64 *)file)->magic != MH_MAGIC_64) {
        say("UnityPlayer.dylib on disk isn't a thin 64-bit image; not checking for rewritten code");
    } else {
        // __TEXT: its file offset and address, to map an (unslid) address to the file
        uint64_t vmaddr = 0, fileoff = 0, vmsize = 0;
        const struct load_command *lc = (const struct load_command *)(mh + 1);
        for (uint32_t c = 0; c < mh->ncmds; c++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize))
            if (lc->cmd == LC_SEGMENT_64 && !strcmp(((const struct segment_command_64 *)lc)->segname, "__TEXT")) {
                const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
                vmaddr = sg->vmaddr, fileoff = sg->fileoff, vmsize = sg->vmsize;
            }
        for (unsigned k = 0; k < lifted_count; k++) {
            uint64_t va = lifted_table[k].va, end = k + 1 < lifted_count ? lifted_table[k + 1].va : va + 16;
            if (va < vmaddr || end > vmaddr + vmsize || fileoff + (end - vmaddr) > (uint64_t)st.st_size) continue;
            if (memcmp((const void *)(uintptr_t)(va + up_slide), file + fileoff + (va - vmaddr), end - va)) {
                changed[k] = 1;
                n++;
                say("UnityPlayer.dylib+%#llx was rewritten at startup: it stays original code", (unsigned long long)va);
            }
        }
    }
    munmap((void *)file, (size_t)st.st_size);
    return n;
}

static int patch_one(unsigned i) {
    long k = index_of(patch_list[i]);
    if (k < 0 || changed[k]) return -1;
    if (enabled) enabled[k] = 1;
    return rt_patch(patch_list[i] + up_slide, lifted_table[k].fn);
}

void glade_mod_early(const glade_mod_api *api) {
    say = api->log;
    int found = 0;
    const char *path = NULL;
    const struct mach_header_64 *mh = NULL;
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        size_t n = strlen(name);
        if (n >= 17 && !strcmp(name + n - 17, "UnityPlayer.dylib")) {
            up_slide = (uint64_t)_dyld_get_image_vmaddr_slide(i);
            path = name;
            mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
            found = 1;
            break;
        }
    }
    if (!found) { say("UnityPlayer.dylib isn't loaded; not patching"); return; }
    // Calls from lifted code into original code show up in exception unwinding as returns into
    // the runtime; the loader's unwinder maps them back (as for GameAssembly's lifted code).
    uint64_t (**fixup)(uint64_t, uint64_t) = dlsym(RTLD_DEFAULT, "glade_seh_return_fixup");
    if (fixup && !*fixup) *fixup = rt_return_fixup;
    const char *range = getenv("UNITY_PATCH_RANGE"), *only = getenv("UNITY_PATCH_ONLY");
    changed = calloc(lifted_count, 1);
    unsigned nchanged = find_changed(path, mh);
    if (range || only) enabled = calloc(lifted_count, 1);
    else if (nchanged) {                     // everything lifted runs lifted, but those
        enabled = malloc(lifted_count);
        for (unsigned k = 0; k < lifted_count; k++) enabled[k] = !changed[k];
    }
    rt_direct_en = enabled;
    if (getenv("UNITY_NO_DIRECT")) rt_direct_en = calloc(lifted_count, 1);   // A/B: every call through rt_call
    rt_add_image(up_slide, lifted_table, lifted_count, enabled);
    unsigned lo = 0, hi = patch_count, n = 0;
    if (only) {
        for (const char *q = only; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL) {
            unsigned i = (unsigned)atoi(q);
            if (i < patch_count && patch_one(i) == 0) n++;
        }
    } else {
        if (range) { lo = (unsigned)atoi(range); if (strchr(range, ':')) hi = (unsigned)atoi(strchr(range, ':') + 1); }
        if (hi > patch_count) hi = patch_count;
        for (unsigned i = lo; i < hi; i++)
            if (patch_one(i) == 0) n++;
    }
    say("%u of %u UnityPlayer functions now run lifted code (%u lifted in all; slide %#llx)", n, patch_count, lifted_count,
        (unsigned long long)up_slide);
}

int glade_mod_init(const glade_mod_api *api) {
    (void)api;
    return 0;
}

void glade_mod_frame(int frame) {
    if (frame % 600 == 0) {
        rt_thread *t = rt_thread_init();
        say("frame %d: %llu entries into lifted code; main thread: %llu open calls out", frame,
            (unsigned long long)rt_entries, (unsigned long long)t->nshadow);
    }
}

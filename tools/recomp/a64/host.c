// The game's player on arm64 (roadmap step 5, stage 4): what the app's own main executable does
// (main -> PlayerMain), with UnityPlayer.dylib's lifted code instead of its x86 code. Loads the
// image (xload.c), registers its lifted tables, sets up its Objective-C, runs its static
// initializers and calls PlayerMain. Lives in Contents/MacOS so the bundle (and the game's data)
// is found as for the original executable.
#include <crt_externs.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "a64.h"

uint64_t up_slide;                           // the lifted code's slide
// More tables for the same image, if linked (tools/recomp/a64extra.py).
#define MORE(n) extern const lifted_entry n##_table[] __attribute__((weak)); extern const unsigned n##_count __attribute__((weak));
MORE(extra) MORE(extra2) MORE(extra3) MORE(extra4)
extern void (*rt_native_call)(cpu_t *c, uint64_t target);

#define MAIN_STACK (64u << 20)
static uint64_t main_stack_top;

// Calls lifted function at (slid) address fn with up to 6 integer arguments on the main guest
// stack, or below the frame native code was called from if we're inside lifted code already.
static uint64_t lcall(uint64_t fn, const uint64_t *args, int n) {
    lifted_fn f = rt_lookup(fn);
    if (!f) { fprintf(stderr, "[host] %#llx isn't lifted\n", (unsigned long long)(fn - up_slide)); exit(2); }
    static const int regs[6] = {RDI, RSI, RDX, RCX, R8, R9};
    cpu_t c;
    memset(&c, 0, sizeof c);
    for (int i = 0; i < n && i < 6; i++) c.gpr[regs[i]] = args[i];
    uint64_t sp = a64_guest_sp();
    sp = (sp ? sp - 256 : main_stack_top) & ~15ull;
    sp -= 8;
    ST64(sp, 0);
    c.gpr[RSP] = sp;
    uint64_t prev = a64_guest_sp();
    f(&c);
    a64_set_guest_sp(prev);
    return c.gpr[RAX];
}

int main(int argc, char **argv) {
    char exe[4096];
    uint32_t n = sizeof exe;
    _NSGetExecutablePath(exe, &n);
    char path[4200];
    snprintf(path, sizeof path, "%s/../Frameworks/UnityPlayer.dylib", dirname(exe));
    static x_image img;
    if (x_load(path, &img)) return 2;
    a64_main_image = &img;
    up_slide = img.base;
    rt_native_call = a64_native_call;
    rt_add_image(img.base, lifted_table, lifted_count, NULL);
    if (extra_table) rt_add_image(img.base, extra_table, extra_count, NULL);
    if (extra2_table) rt_add_image(img.base, extra2_table, extra2_count, NULL);
    if (extra3_table) rt_add_image(img.base, extra3_table, extra3_count, NULL);
    if (extra4_table) rt_add_image(img.base, extra4_table, extra4_count, NULL);
    uint8_t *st = mmap(NULL, MAIN_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    main_stack_top = (uint64_t)(uintptr_t)st + MAIN_STACK - 4096;   // headroom: thunks read the slots above a frame

    a64_objc_setup(&img);

    // Static initializers, as dyld runs them: (argc, argv, envp, apple, program vars).
    uint64_t lo, size;
    if (!a64_section(&img, "__DATA", "__mod_init_func", &lo, &size)) {
        uint64_t args[4] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv, (uint64_t)(uintptr_t)*_NSGetEnviron(), 0};
        unsigned k = 0;
        for (uint64_t a = lo; a < lo + size; a += 8, k++) {
            uint64_t fn = *(uint64_t *)(uintptr_t)a;
            if (getenv("GLADE_A64_TRACE")) fprintf(stderr, "[host] initializer %u: %#llx\n", k, (unsigned long long)(fn - img.base));
            lcall(fn, args, 4);
        }
        fprintf(stderr, "[host] ran %u static initializers\n", k);
    }

    uint64_t player_main = x_symbol(&img, "__Z10PlayerMainiPPKc");
    if (!player_main) { fprintf(stderr, "[host] no PlayerMain\n"); return 2; }
    fprintf(stderr, "[host] PlayerMain\n");
    uint64_t args[2] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv};
    return (int)lcall(player_main, args, 2);
}

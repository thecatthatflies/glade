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

uint64_t up_slide;                           // UnityPlayer's lifted code's slide
uint64_t br_slide;                           // the bridge's (GameAssembly.dylib, x86, lifted too)
extern const lifted_entry b_lifted_table[] __attribute__((weak));   // the bridge's lifted code
extern const unsigned b_lifted_count __attribute__((weak));
extern const lifted_entry bx_table[] __attribute__((weak));        // more of it (a64extra.py --name bx)
extern const unsigned bx_count __attribute__((weak));
extern const lifted_entry g_lifted_table[] __attribute__((weak));   // GameAssembly.dll's (absolute addresses)
extern const unsigned g_lifted_count __attribute__((weak));
extern const lifted_entry gx_lifted_table[] __attribute__((weak));  // its leaf functions (no .pdata: peextra.py)
extern const unsigned gx_lifted_count __attribute__((weak));
void (*a64_bridge_open)(void);               // thunk.c calls it on the first dlopen of the bridge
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

static void run_initializers(x_image *img, int argc, char **argv) {
    uint64_t lo, size;
    if (a64_section(img, "__DATA", "__mod_init_func", &lo, &size)) return;
    uint64_t args[4] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv, (uint64_t)(uintptr_t)*_NSGetEnviron(), 0};
    unsigned k = 0;
    for (uint64_t a = lo; a < lo + size; a += 8, k++) {
        uint64_t fn = *(uint64_t *)(uintptr_t)a;
        if (getenv("GLADE_A64_TRACE")) fprintf(stderr, "[host] initializer %u: %#llx\n", k, (unsigned long long)(fn - img->base));
        lcall(fn, args, 4);
    }
    fprintf(stderr, "[host] %s: ran %u static initializers\n", strrchr(img->path, '/') + 1, k);
}

// GameAssembly.dll's lifted code is slide-relative (its preferred base is the shared cache's on
// arm64): ga_slide is set, and its table registered, when the PE loader maps it (thunk.c).
uint64_t ga_slide;
static uint64_t pe_preferred;

// The DLL's CRT memset and memmove (hand-written, with jump tables inside the code the lifter can't
// read) run as the native ones: Windows x64 arguments rcx, rdx, r8; each pops its return address.
// Registered when the DLL is mapped, before its sections are copied in: each checks on its first
// call that the bytes there are the function it stands for.
static const uint8_t sig_memset[16] = {0x4c, 0x8b, 0xd9, 0x0f, 0xb6, 0xd2, 0x49, 0xb9, 1, 1, 1, 1, 1, 1, 1, 1};
static const uint8_t sig_memmove[16] = {0x4c, 0x8b, 0xd9, 0x4c, 0x8b, 0xd2, 0x49, 0x83, 0xf8, 0x10, 0x76, 0x64, 0x49, 0x83, 0xf8, 0x20};
#define RVA_MEMSET 0x2ce740
#define RVA_MEMMOVE 0x2ce2e0
static void crt_check(int *ok, uint64_t rva, const uint8_t *sig, const char *name) {
    if (*ok) return;
    if (memcmp((const void *)(uintptr_t)(pe_preferred + ga_slide + rva), sig, 16)) {
        fprintf(stderr, "[host] GameAssembly.dll's %s isn't at %#llx (another build of the game?)\n", name, (unsigned long long)rva);
        abort();
    }
    *ok = 1;
}
static void w_memset(cpu_t *c) {
    static int ok;
    crt_check(&ok, RVA_MEMSET, sig_memset, "memset");
    memset((void *)(uintptr_t)c->gpr[RCX], (int)(c->gpr[RDX] & 0xff), (size_t)c->gpr[R8]);
    c->gpr[RAX] = c->gpr[RCX];
    c->gpr[RSP] += 8;
}
static void w_memmove(cpu_t *c) {
    static int ok;
    crt_check(&ok, RVA_MEMMOVE, sig_memmove, "memmove");
    memmove((void *)(uintptr_t)c->gpr[RCX], (const void *)(uintptr_t)c->gpr[RDX], (size_t)c->gpr[R8]);
    c->gpr[RAX] = c->gpr[RCX];
    c->gpr[RSP] += 8;
}

static void pe_mapped(uint64_t base) {
    ga_slide = base - pe_preferred;
    if (g_lifted_table) rt_add_image(ga_slide, g_lifted_table, g_lifted_count, NULL);
    if (gx_lifted_table) rt_add_image(ga_slide, gx_lifted_table, gx_lifted_count, NULL);
    a64_intercept(base + RVA_MEMSET, w_memset);
    a64_intercept(base + RVA_MEMMOVE, w_memmove);
    fprintf(stderr, "[host] GameAssembly.dll at %#llx (slide %#llx)\n", (unsigned long long)base, (unsigned long long)ga_slide);
}
static void find_pe(const char *macos_dir) {
    extern uint64_t a64_pe_preferred;
    extern void (*a64_pe_mapped)(uint64_t);
    char path[4200];
    snprintf(path, sizeof path, "%s/../Frameworks/GameAssembly.dll", macos_dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t h[1024];
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    uint32_t pe;
    memcpy(&pe, h + 0x3c, 4);
    if (n < 1024 || pe + 24 + 64 > n || memcmp(h + pe, "PE\0\0", 4)) return;
    memcpy(&pe_preferred, h + pe + 24 + 24, 8);      // PE32+ optional header: ImageBase
    a64_pe_preferred = pe_preferred;
    a64_pe_mapped = pe_mapped;
}

// The bridge's seh_restore_context(const CONTEXT *ctx): loads every register and continues at
// ctx->Rip with rsp = ctx->Rsp, the end of exception dispatch. Not lifted: resumed here into the
// lifted function holding that continuation (rt_resume).
static void seh_restore(cpu_t *c) {
    const uint8_t *ctx = (const uint8_t *)(uintptr_t)c->gpr[RDI];
    static const int off[16] = {0x78, 0x80, 0x88, 0x90, 0x98, 0xA0, 0xA8, 0xB0, 0xB8, 0xC0, 0xC8, 0xD0, 0xD8, 0xE0, 0xE8, 0xF0};
    cpu_t r;
    memset(&r, 0, sizeof r);
    for (int i = 0; i < 16; i++) memcpy(&r.gpr[i], ctx + off[i], 8);   // rax rcx rdx rbx rsp rbp rsi rdi r8-r15
    for (int i = 0; i < 16; i++) memcpy(r.xmm[i], ctx + 0x1A0 + 16 * i, 16);
    uint64_t rip;
    memcpy(&rip, ctx + 0xF8, 8);
    rt_resume(&r, rip);
}

// Unity's serialization code, lifted from a copy with the bridge's patch made in it
// (unityrun.py --moon-patch), calls this magic address for Moon's generic type rule: the bridge's
// moon_generic_ok(klass), lifted.
static uint64_t moon_generic_ok;
static void moon_check(cpu_t *c) {
    lifted_fn f = rt_lookup(moon_generic_ok);
    if (!f) { fprintf(stderr, "[host] the bridge's moon_generic_ok isn't lifted\n"); abort(); }
    f(c);                                    // the call pushed its return address; f's ret pops it
}

static x_image bridge;
static int g_argc;
static char **g_argv;
static void open_bridge(void) {              // what dyld does when Unity dlopens the bridge
    static int done;
    if (done || !bridge.base) return;
    done = 1;
    a64_objc_setup(&bridge);
    run_initializers(&bridge, g_argc, g_argv);
}

int main(int argc, char **argv) {
    g_argc = argc, g_argv = argv;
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
    // The main guest stack lives on the main thread's own stack (linked big), so the GC's scan of
    // the thread's stack covers it (see reverse.c).
    uint8_t *st = __builtin_alloca(MAIN_STACK);
    main_stack_top = (uint64_t)(uintptr_t)st + MAIN_STACK - 4096;   // headroom: thunks read the slots above a frame

    // The bridge (GameAssembly.dylib, x86) and GameAssembly.dll's lifted code, if linked in.
    if (b_lifted_table) {
        snprintf(path, sizeof path, "%s/../Frameworks/GameAssembly.dylib", dirname(exe));
        if (!x_load(path, &bridge)) {
            br_slide = bridge.base;
            extern const uint64_t *rt_teb_key_ptr;   // Windows code's gs: the bridge's TEB key (teb.c)
            rt_teb_key_ptr = (const uint64_t *)(uintptr_t)x_symbol(&bridge, "_teb_key");
            a64_intercept(x_symbol(&bridge, "_seh_restore_context"), seh_restore);
            moon_generic_ok = x_symbol(&bridge, "_moon_generic_ok");
            a64_intercept(0x7a7a6d6f6f6e0000ull, moon_check);   // unityrun.py --moon-patch's call
            rt_add_image(bridge.base, b_lifted_table, b_lifted_count, NULL);
            if (bx_table) rt_add_image(bridge.base, bx_table, bx_count, NULL);
            a64_bridge_open = open_bridge;
        }
    }
    find_pe(dirname(exe));

    a64_objc_setup(&img);
    run_initializers(&img, argc, argv);     // as dyld runs them: (argc, argv, envp, apple)

    uint64_t player_main = x_symbol(&img, "__Z10PlayerMainiPPKc");
    if (!player_main) { fprintf(stderr, "[host] no PlayerMain\n"); return 2; }
    fprintf(stderr, "[host] PlayerMain\n");
    uint64_t args[2] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv};
    return (int)lcall(player_main, args, 2);
}

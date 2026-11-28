// Instruction-level test of the lifter (tools/recomp/insn_test.py): runs each test function, one
// instruction (or a few) and a ret, as the real CPU and as lifted C, from the same random state,
// and compares every register and the two memory buffers rdi and rsi point into.
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"

typedef struct { const char *name; lifted_fn fn; const char *text; } insn_test;
extern const insn_test insn_tests[];
extern const unsigned insn_test_count;

#define BUF 512
static uint8_t buf_a[2][BUF], buf_b[2][BUF];
static uint64_t stack_mem[2][512];

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

// Floats worth hitting: signed zeros, infinities, NaNs, denormals, rounding halfway cases, values
// out of int32 range.
static const float special_f[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 1.5f, 2.5f, -2.5f, INFINITY, -INFINITY, NAN,
                                  1e-40f, -1e-40f, 3e9f, -3e9f, 2147483520.0f, 1e20f, 123.456f};
static const double special_d[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 2.5, -2.5, INFINITY, -INFINITY, NAN,
                                   1e-310, 3e9, -3e9, 9.3e18, -9.3e18, 1e300, 123.456};

static void random_xmm(uint8_t *x) {
    switch (rnd() % 4) {
    case 0: for (int i = 0; i < 16; i++) x[i] = (uint8_t)rnd(); break;
    case 1: for (int i = 0; i < 4; i++) { float f = special_f[rnd() % (sizeof special_f / sizeof *special_f)]; memcpy(x + 4 * i, &f, 4); } break;
    case 2: for (int i = 0; i < 2; i++) { double d = special_d[rnd() % (sizeof special_d / sizeof *special_d)]; memcpy(x + 8 * i, &d, 8); } break;
    default: for (int i = 0; i < 4; i++) { float f = (float)((int64_t)(rnd() % 2000001) - 1000000) / 64.0f; memcpy(x + 4 * i, &f, 4); } break;
    }
}

static void random_state(cpu_t *c, int k) {
    for (int i = 0; i < 16; i++) {
        uint64_t v = rnd();
        switch (rnd() % 4) { case 0: v &= 0xff; break; case 1: v &= 0xffffffff; break; case 2: v = (uint64_t)(int64_t)(int8_t)v; break; }
        c->gpr[i] = v;
    }
    c->gpr[RCX] = rnd() % 40;                            // rep counts
    c->gpr[RDI] = (uint64_t)(uintptr_t)(buf_a[k] + 64 + rnd() % 64);
    c->gpr[RSI] = (uint64_t)(uintptr_t)(buf_b[k] + 64 + rnd() % 64);
    c->gpr[RSP] = (uint64_t)(uintptr_t)&stack_mem[k][400];
    for (int i = 0; i < 16; i++) random_xmm(c->xmm[i]);
}

// Same bits, or both NaN in the same lane (x86 and C pick different NaN payloads in some cases;
// the lifter keeps them where it can, this only tolerates payload differences).
static int same_xmm(const uint8_t *a, const uint8_t *b) {
    if (!memcmp(a, b, 16)) return 1;
    for (int i = 0; i < 4; i++) {
        float x, y;
        memcpy(&x, a + 4 * i, 4); memcpy(&y, b + 4 * i, 4);
        if (memcmp(&x, &y, 4) && !(x != x && y != y)) return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    int trials = getenv("INSN_TRIALS") ? atoi(getenv("INSN_TRIALS")) : 2000;
    void *lib = dlopen(getenv("INSN_LIB"), RTLD_NOW);
    if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    rt_thread_init();
    extern uint64_t insn_slide;
    extern const uint64_t insn_t0_va;
    insn_slide = (uint64_t)(uintptr_t)dlsym(lib, "t_0") - insn_t0_va;   // where dyld put the library
    extern const lifted_entry insn_lifted[];
    rt_add_image(insn_slide, insn_lifted, 1, NULL);
    int failed = 0;
    for (unsigned t = 0; t < insn_test_count; t++) {
        const insn_test *it = &insn_tests[t];
        if (only && !strstr(it->text, only)) continue;
        uint64_t fn = (uint64_t)(uintptr_t)dlsym(lib, it->name);
        int bad = 0;
        for (int n = 0; n < trials && bad < 3; n++) {
            cpu_t a, b;
            for (int i = 0; i < BUF; i++) buf_a[0][i] = buf_a[1][i] = (uint8_t)rnd(), buf_b[0][i] = buf_b[1][i] = (uint8_t)rnd();
            uint64_t seed = rng;
            random_state(&a, 0);
            rng = seed;
            random_state(&b, 1);
            call_native(&a, fn);                         // the CPU: a real call, its ret pops
            b.gpr[RSP] -= 8;                             // lifted: as after a call
            ST64(b.gpr[RSP], 0);
            it->fn(&b);
            const char *what = NULL;
            int reg = -1;
            for (int i = 0; i < 16 && !what; i++) {
                uint64_t x = a.gpr[i], y = b.gpr[i];
                if (i == RDI || i == RSI) { x -= (uint64_t)(uintptr_t)(i == RDI ? buf_a[0] : buf_b[0]); y -= (uint64_t)(uintptr_t)(i == RDI ? buf_a[1] : buf_b[1]); }
                if (i == RSP) { x -= (uint64_t)(uintptr_t)stack_mem[0]; y -= (uint64_t)(uintptr_t)stack_mem[1]; }
                if (x != y) what = "gpr", reg = i;
            }
            for (int i = 0; i < 16 && !what; i++)
                if (!same_xmm(a.xmm[i], b.xmm[i])) what = "xmm", reg = i;
            if (!what && memcmp(buf_a[0], buf_a[1], BUF)) what = "memory at rdi";
            if (!what && memcmp(buf_b[0], buf_b[1], BUF)) what = "memory at rsi";
            if (what) {
                if (!bad) printf("FAIL %s\n", it->text);
                if (reg >= 0 && what[0] == 'g') printf("  gpr %d: cpu %#llx lifted %#llx\n", reg, (unsigned long long)a.gpr[reg], (unsigned long long)b.gpr[reg]);
                else if (reg >= 0) {
                    printf("  xmm%d: cpu ", reg);
                    for (int i = 15; i >= 0; i--) printf("%02x", a.xmm[reg][i]);
                    printf(" lifted ");
                    for (int i = 15; i >= 0; i--) printf("%02x", b.xmm[reg][i]);
                    printf("\n");
                } else printf("  %s differs\n", what);
                bad++;
            }
        }
        if (bad) failed++;
        else if (getenv("INSN_VERBOSE")) printf("ok   %s\n", it->text);
    }
    printf("%u tests, %d failed\n", insn_test_count, failed);
    return failed != 0;
}

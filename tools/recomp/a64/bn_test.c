// First run of lifted UnityPlayer code on arm64 (roadmap step 5, stage 4): loads the x86 image
// with xload, registers its lifted code, and computes n! with the OpenSSL bignum functions Unity
// carries (BN_new, BN_set_word, BN_mul_word, BN_bn2dec), which go through malloc, free and string
// functions as import thunks. tools/recomp/a64run.py builds it and checks the digits.
//
// usage: bn_test <UnityPlayer.dylib> <n> <BN_new> <BN_set_word> <BN_mul_word> <BN_bn2dec> (hex addresses)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a64.h"

uint64_t up_slide;                           // the lifted code's slide (rt/up_slide.c on x86)
extern const lifted_entry extra_table[] __attribute__((weak));   // a second table, if linked
extern const unsigned extra_count __attribute__((weak));
extern void (*rt_native_call)(cpu_t *c, uint64_t target);
static uint8_t *guest_stack;

// Calls lifted function va (the image's own address) with up to 6 integer arguments.
static uint64_t lcall(uint64_t va, uint64_t a0, uint64_t a1, uint64_t a2) {
    lifted_fn f = rt_lookup(up_slide + va);
    if (!f) { fprintf(stderr, "%#llx isn't lifted\n", (unsigned long long)va); exit(2); }
    cpu_t c;
    memset(&c, 0, sizeof c);
    c.gpr[RDI] = a0, c.gpr[RSI] = a1, c.gpr[RDX] = a2;
    uint64_t sp = ((uint64_t)(uintptr_t)(guest_stack + (8 << 20)) & ~15ull) - 8;   // as after a call
    ST64(sp, 0);
    c.gpr[RSP] = sp;
    f(&c);
    if (c.gpr[RSP] != sp + 8) fprintf(stderr, "warning: rsp off by %lld after %#llx\n", (long long)(c.gpr[RSP] - sp - 8), (unsigned long long)va);
    return c.gpr[RAX];
}

int main(int argc, char **argv) {
    if (argc < 7) { fprintf(stderr, "usage: %s <dylib> <n> <BN_new> <BN_set_word> <BN_mul_word> <BN_bn2dec>\n", argv[0]); return 2; }
    static x_image img;
    if (x_load(argv[1], &img)) return 2;
    a64_main_image = &img;
    up_slide = img.base;
    rt_native_call = a64_native_call;
    rt_add_image(img.base, lifted_table, lifted_count, NULL);
    if (extra_table) rt_add_image(img.base, extra_table, extra_count, NULL);
    guest_stack = malloc(8 << 20);
    int n = atoi(argv[2]);
    uint64_t bn_new = strtoull(argv[3], 0, 16), set_word = strtoull(argv[4], 0, 16),
             mul_word = strtoull(argv[5], 0, 16), bn2dec = strtoull(argv[6], 0, 16);
    uint64_t bn = lcall(bn_new, 0, 0, 0);
    if (!bn) { fprintf(stderr, "BN_new returned NULL\n"); return 1; }
    lcall(set_word, bn, 1, 0);
    for (int i = 2; i <= n; i++) lcall(mul_word, bn, (uint64_t)i, 0);
    const char *s = (const char *)(uintptr_t)lcall(bn2dec, bn, 0, 0);
    printf("%s\n", s ? s : "(null)");
    unsigned used = 0;
    for (unsigned i = 0; i < x_nimports; i++) if (x_imports[i].calls) used++;
    fprintf(stderr, "imports called: %u:", used);
    for (unsigned i = 0; i < x_nimports; i++)
        if (x_imports[i].calls) fprintf(stderr, " %s(%llu)", x_imports[i].name, (unsigned long long)x_imports[i].calls);
    fprintf(stderr, "\n");
    return 0;
}

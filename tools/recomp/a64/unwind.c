// libunwind for the x86 images' frames (roadmap step 5, stage 4). The bridge's SEH dispatcher
// (loader/seh.c, lifted) steps through Mach-O frames with libunwind's unw_* calls, which here are
// imports: the native libunwind can't step x86 frames, so these stand in for it. A cursor holds
// the 16 x86 registers and rip; unw_step reads the frame's compact unwind encoding from the
// image's own __unwind_info (as libunwind's CompactUnwinder does for x86-64) and steps it on the
// guest stack, which has the original x86 layout.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a64.h"

typedef struct { uint64_t magic, r[16], ip; } x_cursor;   // in the guest's unw_cursor_t (opaque, large)
#define CURSOR_MAGIC 0x7863757273307221ull
enum { U_RAX, U_RDX, U_RCX, U_RBX, U_RSI, U_RDI, U_RBP, U_RSP, U_R8 };   // libunwind's x86-64 numbers
static int ureg_to_gpr(int u) {             // ... to cpu_t's (rax rcx rdx rbx rsp rbp rsi rdi r8-r15)
    static const int m[8] = {RAX, RDX, RCX, RBX, RSI, RDI, RBP, RSP};
    return u < 8 ? m[u] : u;
}

// The compact unwind encoding for pc in image im (0: none).
static uint32_t encoding_for(const x_image *im, uint64_t pc, uint64_t *fstart) {
    uint64_t lo, size;
    if (a64_section(im, "__TEXT", "__unwind_info", &lo, &size)) return 0;
    const uint8_t *u = (const uint8_t *)(uintptr_t)lo;
    const uint32_t *h = (const uint32_t *)u;
    uint32_t common_off = h[1], ncommon = h[2], index_off = h[5], nindex = h[6];
    const uint32_t *common = (const uint32_t *)(u + common_off);
    uint32_t fo = (uint32_t)(pc - (im->base + im->seg_addr[0]));
    const uint32_t *ix = (const uint32_t *)(u + index_off);   // {function offset, 2nd level page, lsda}
    unsigned a = 0, b = nindex;                // the last entry is a sentinel
    while (b - a > 1) { unsigned m = (a + b) / 2; if (ix[3 * m] <= fo) a = m; else b = m; }
    if (a + 1 >= nindex || !ix[3 * a + 1]) return 0;
    const uint8_t *pg = u + ix[3 * a + 1];
    uint32_t kind = *(const uint32_t *)pg;
    if (kind == 2) {                           // regular: {function offset, encoding} pairs
        uint16_t eoff = *(const uint16_t *)(pg + 4), n = *(const uint16_t *)(pg + 6);
        const uint32_t *e = (const uint32_t *)(pg + eoff);
        int k = -1;
        for (unsigned i = 0; i < n; i++) { if (e[2 * i] <= fo) k = (int)i; else break; }
        if (k < 0) return 0;
        *fstart = im->base + im->seg_addr[0] + e[2 * k];
        return e[2 * k + 1];
    }
    if (kind == 3) {                           // compressed: 24-bit offset from the index's, 8-bit encoding index
        uint16_t eoff = *(const uint16_t *)(pg + 4), n = *(const uint16_t *)(pg + 6);
        uint16_t encoff = *(const uint16_t *)(pg + 8);
        const uint32_t *e = (const uint32_t *)(pg + eoff);
        const uint32_t *penc = (const uint32_t *)(pg + encoff);
        uint32_t base = ix[3 * a];
        int k = -1;
        for (unsigned i = 0; i < n; i++) { if (base + (e[i] & 0xffffff) <= fo) k = (int)i; else break; }
        if (k < 0) return 0;
        *fstart = im->base + im->seg_addr[0] + base + (e[k] & 0xffffff);
        uint32_t idx = e[k] >> 24;
        return idx < ncommon ? common[idx] : penc[idx - ncommon];
    }
    return 0;
}

static const int saved_reg[7] = {-1, RBX, R12, R13, R14, R15, RBP};   // compact unwind's register numbers

static int step(x_cursor *k) {
    const x_image *im = a64_image_at(k->ip);
    if (!im) return 0;
    uint64_t fstart = 0;
    uint32_t enc = encoding_for(im, k->ip - 1, &fstart);   // a return address: the call is before it
    uint64_t *r = k->r;
    switch (enc & 0x0f000000) {
    case 0x01000000: {                         // rbp frame: saved registers below rbp
        uint64_t rbp = r[RBP], off = (enc >> 16) & 0xff, regs = enc & 0x7fff;
        uint64_t at = rbp - 8 * off;
        for (int i = 0; i < 5; i++, regs >>= 3, at += 8)
            if (regs & 7) r[saved_reg[regs & 7]] = *(const uint64_t *)(uintptr_t)at;
        k->ip = *(const uint64_t *)(uintptr_t)(rbp + 8);
        r[RSP] = rbp + 16;
        r[RBP] = *(const uint64_t *)(uintptr_t)rbp;
        break;
    }
    case 0x02000000: case 0x03000000: {        // frameless: a fixed frame (or one sub's immediate)
        uint64_t size = ((enc >> 16) & 0xff) * 8;
        if ((enc & 0x0f000000) == 0x03000000)
            size = *(const uint32_t *)(uintptr_t)(fstart + ((enc >> 16) & 0xff)) + ((enc >> 13) & 7) * 8;
        uint32_t n = (enc >> 10) & 7, perm = enc & 0x3ff, pu[6] = {0};
        switch (n) {
        case 6: case 5: pu[0] = perm / 120; perm -= pu[0] * 120; pu[1] = perm / 24; perm -= pu[1] * 24;
                pu[2] = perm / 6; perm -= pu[2] * 6; pu[3] = perm / 2; perm -= pu[3] * 2; pu[4] = perm; break;
        case 4: pu[0] = perm / 60; perm -= pu[0] * 60; pu[1] = perm / 12; perm -= pu[1] * 12; pu[2] = perm / 3;
                perm -= pu[2] * 3; pu[3] = perm; break;
        case 3: pu[0] = perm / 20; perm -= pu[0] * 20; pu[1] = perm / 4; perm -= pu[1] * 4; pu[2] = perm; break;
        case 2: pu[0] = perm / 5; perm -= pu[0] * 5; pu[1] = perm; break;
        case 1: pu[0] = perm; break;
        }
        int used[7] = {0}, regs[6];
        for (uint32_t i = 0; i < n; i++) {
            int ren = 0;
            for (int v = 1; v < 7; v++)
                if (!used[v]) { if (ren == (int)pu[i]) { regs[i] = v; used[v] = 1; break; } ren++; }
        }
        uint64_t sp = r[RSP], at = sp + size - 8 - 8 * n;
        for (uint32_t i = 0; i < n; i++, at += 8) r[saved_reg[regs[i]]] = *(const uint64_t *)(uintptr_t)at;
        k->ip = *(const uint64_t *)(uintptr_t)(sp + size - 8);
        r[RSP] = sp + size;
        break;
    }
    case 0:                                    // no unwind info: a leaf with just its return address
        k->ip = *(const uint64_t *)(uintptr_t)r[RSP];
        r[RSP] += 8;
        break;
    default:                                   // DWARF: not read; end the walk here
        if (getenv("GLADE_EXC_TRACE")) fprintf(stderr, "[unwind] %s+%#llx: encoding %#x, not stepped\n",
                                               strrchr(im->path, '/') + 1, (unsigned long long)(k->ip - im->base), enc);
        return 0;
    }
    return k->ip ? 1 : 0;
}

// The unw_* imports: 1 if name is one (handled, result in rax, return address popped).
int a64_unwind_import(cpu_t *c, const char *name) {
    if (strncmp(name, "_unw_", 5)) return 0;
    x_cursor *k = (x_cursor *)(uintptr_t)c->gpr[RDI];
    uint64_t res = 0;
    if (!strcmp(name, "_unw_getcontext")) res = 0;
    else if (!strcmp(name, "_unw_init_local")) { memset(k, 0, sizeof *k); k->magic = CURSOR_MAGIC; }
    else if (!strcmp(name, "_unw_set_reg") || !strcmp(name, "_unw_get_reg")) {
        int reg = (int)c->gpr[RSI];
        uint64_t *slot = reg == -1 ? &k->ip : reg == -2 ? &k->r[RSP] : reg >= 0 && reg < 16 ? &k->r[ureg_to_gpr(reg)] : NULL;
        if (!slot || k->magic != CURSOR_MAGIC) res = (uint64_t)-6542;   // UNW_EBADREG
        else if (name[5] == 's') *slot = c->gpr[RDX];
        else *(uint64_t *)(uintptr_t)c->gpr[RDX] = *slot;
    } else if (!strcmp(name, "_unw_step")) res = k->magic == CURSOR_MAGIC ? (uint64_t)step(k) : 0;
    else return 0;
    c->gpr[RAX] = res;
    c->gpr[RSP] += 8;
    return 1;
}

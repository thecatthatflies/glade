// Calls between System V x86-64 and AAPCS64 (Apple) driven by an Objective-C type encoding, for
// what the plain register copy (thunk.c) gets wrong: structs by value and struct results.
//
// System V: a struct over 16 bytes (or with unaligned fields) goes in memory, on the stack; a
// smaller one is split into eightbytes, each INTEGER (next of rdi, rsi, rdx, rcx, r8, r9) or SSE
// (next xmm), all on the stack if the registers run out. Results the same way (rax/rdx,
// xmm0/xmm1), memory results through a hidden pointer in rdi, returned in rax.
// AAPCS64: a homogeneous floating-point aggregate (1-4 members, all float or all double) goes one
// member per v register; another composite up to 16 bytes in one or two x registers; a larger one
// is copied and passed by pointer. A large result goes through x8. Apple packs stack arguments by
// their natural alignment.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a64.h"

// ---- type encodings ------------------------------------------------------------------------
typedef struct {
    unsigned size, align;
    char fp[4];                              // HFA members: 'f' or 'd', if an HFA
    int nfp;                                 // HFA member count (0: not an HFA)
    int is_float;                            // a scalar float/double
    int is_struct;
    uint8_t cls[2];                          // System V classes of its eightbytes: 'I', 'S', 0
} ty;

static const char *skip_quals(const char *t) {
    while (*t && strchr("rnNoORV", *t)) t++;
    return t;
}

// Folds a scalar of class k at byte offset off into the eightbyte classes.
static void sysv_mark(ty *t, unsigned off, char k) {
    unsigned e = off / 8;
    if (e < 2 && t->cls[e] != 'I') t->cls[e] = (k == 'I') ? 'I' : 'S';
}

// Parses one type at *p, laying it out at offset base inside *agg (the enclosing struct, for
// classification and HFA detection). Returns the type's own size/alignment in *out.
static const char *parse(const char *p, ty *out, ty *agg, unsigned base) {
    p = skip_quals(p);
    memset(out, 0, sizeof *out);
    char c = *p++;
    unsigned sz = 0, al = 0;
    char fk = 0;
    switch (c) {
    case 'c': case 'C': case 'B': sz = al = 1; break;
    case 's': case 'S': sz = al = 2; break;
    case 'i': case 'I': sz = al = 4; break;
    case 'l': case 'L': case 'q': case 'Q': case '*': case '#': case ':': sz = al = 8; break;
    case '@': sz = al = 8; if (*p == '?') p++; else if (*p == '"') { p = strchr(p + 1, '"') + 1; } break;
    case '^': { ty sub; sz = al = 8; p = parse(p, &sub, NULL, 0); break; }
    case 'f': sz = al = 4; fk = 'f'; break;
    case 'd': sz = al = 8; fk = 'd'; break;
    case 'v': sz = 0; al = 1; break;
    case '?': sz = al = 8; break;
    case 'b': { while (*p >= '0' && *p <= '9') p++; sz = al = 4; break; }   // bitfield: approximate
    case '[': {
        unsigned n = 0;
        while (*p >= '0' && *p <= '9') n = n * 10 + (unsigned)(*p++ - '0');
        ty el;
        unsigned off = 0;
        for (unsigned i = 0; i < (n ? n : 1); i++) {
            const char *q = parse(p, &el, agg, base + off);
            if (i == (n ? n : 1) - 1) p = q;
            off += el.size;
        }
        if (*p == ']') p++;
        out->size = n * el.size;
        out->align = el.align ? el.align : 1;
        out->is_struct = 1;
        return p;
    }
    case '{': case '(': {
        char close = c == '{' ? '}' : ')';
        while (*p && *p != '=' && *p != close) p++;
        if (*p == '=') p++;
        unsigned off = 0, maxal = 1, maxsz = 0;
        while (*p && *p != close) {
            if (*p == '"') { p = strchr(p + 1, '"') + 1; continue; }   // field names
            ty f;
            unsigned at = c == '{' ? off : 0;
            ty probe;
            parse(p, &probe, NULL, 0);                                 // alignment first
            if (c == '{') at = off = (off + probe.align - 1) & ~(probe.align - 1);
            p = parse(p, &f, agg, base + at);
            if (c == '{') off += f.size; else if (f.size > maxsz) maxsz = f.size;
            if (f.align > maxal) maxal = f.align;
        }
        if (*p == close) p++;
        out->size = ((c == '{' ? off : maxsz) + maxal - 1) & ~(maxal - 1);
        out->align = maxal;
        out->is_struct = 1;
        return p;
    }
    default: sz = al = 8; break;
    }
    out->size = sz;
    out->align = al;
    out->is_float = fk != 0;
    if (agg && sz) {                         // a scalar inside the aggregate being classified
        sysv_mark(agg, base, fk ? 'S' : 'I');
        if (fk && agg->nfp >= 0 && agg->nfp < 4 && (agg->nfp == 0 || agg->fp[0] == fk)) agg->fp[agg->nfp++] = fk;
        else agg->nfp = -1;
    }
    return p;
}

// A full description of one argument or result type.
static const char *describe(const char *p, ty *t) {
    ty agg;
    memset(&agg, 0, sizeof agg);
    p = parse(p, t, &agg, 0);
    while (*p >= '0' && *p <= '9') p++;      // offsets in method encodings
    t->cls[0] = agg.cls[0], t->cls[1] = agg.cls[1];
    if (t->is_struct && agg.nfp > 0 && t->size == (unsigned)agg.nfp * (agg.fp[0] == 'f' ? 4 : 8)) {
        t->nfp = agg.nfp;
        memcpy(t->fp, agg.fp, 4);
    }
    return p;
}

static int sysv_memory(const ty *t) { return t->size > 16 || (t->is_struct && t->size && !t->cls[0]); }

// ---- a call ---------------------------------------------------------------------------------
static const int int_regs[6] = {RDI, RSI, RDX, RCX, R8, R9};

// Calls native fn from lifted code with the arguments of `types` (an Objective-C method type
// encoding: result first, then each argument). Returns 0, or -1 if the encoding can't be handled.
// A type encoding parsed once per thread: the result, and each argument with a size, with whether
// it can carry a block or code pointer. (Runtime encodings are stable strings: keyed by pointer.)
#define MAXARGS 24
typedef struct { const char *types; int n; ty res; ty args[MAXARGS]; char code[MAXARGS]; } parsed_types;
static const parsed_types *parse_types(const char *types) {
    static __thread parsed_types cache[64];
    parsed_types *e = &cache[((uintptr_t)types >> 3) & 63];
    if (e->types == types) return e;
    const char *p = describe(types, &e->res);
    int n = 0;
    while (*p) {
        const char *q = skip_quals(p);
        int code_like = (q[0] == '@' && q[1] == '?') || (q[0] == '^' && (q[1] == '?' || q[1] == 'v')) || q[0] == '?';
        ty a;
        p = describe(p, &a);
        if (!a.size) continue;
        if (n == MAXARGS) { e->types = NULL; return NULL; }
        e->args[n] = a, e->code[n++] = (char)code_like;
    }
    e->n = n, e->types = types;
    return e;
}

int a64_call_typed(cpu_t *c, void *fn, const char *types) {
    const parsed_types *pt = parse_types(types);
    if (!pt) return -1;
    ty res = pt->res;
    uint64_t sp = c->gpr[RSP];               // [sp]: return address; stack arguments from sp + 8
    unsigned gi = 0, si = 0;                 // System V registers used
    uint64_t sstack = sp + 8;                // next System V stack argument
    a64_regs in, out;
    memset(&in, 0, sizeof in);
    unsigned xi = 0, vi = 0;
    uint64_t astack = 0;                     // bytes of AAPCS64 stack arguments
    uint8_t *astk = (uint8_t *)in.stack;
    uint64_t sret = 0;                       // System V's hidden result pointer
    if (res.size && sysv_memory(&res)) sret = c->gpr[int_regs[gi++]];
    static __thread uint8_t big[16][64];     // copies of large arguments AAPCS64 passes by pointer
    unsigned nbig = 0;
    unsigned maybe_code = 0;                 // x registers holding a block or a pointer that may be code
    for (int ai = 0; ai < pt->n; ai++) {
        ty a = pt->args[ai];
        int code_like = pt->code[ai];        // a block ('@?'), a function or untyped pointer ('^?', '^v'), unknown ('?')
        uint8_t buf[64] = {0};
        if (a.size > sizeof buf) return -1;
        // Fetch from System V.
        if (sysv_memory(&a)) {
            memcpy(buf, (void *)(uintptr_t)sstack, a.size);
            sstack += (a.size + 7) & ~7u;
        } else {
            unsigned ne = (a.size + 7) / 8, need_i = 0, need_s = 0;
            for (unsigned e = 0; e < ne; e++) (a.is_struct ? a.cls[e] : (a.is_float ? 'S' : 'I')) == 'S' ? need_s++ : need_i++;
            if (gi + need_i > 6 || si + need_s > 8) {
                memcpy(buf, (void *)(uintptr_t)sstack, a.size);
                sstack += (a.size + 7) & ~7u;
            } else {
                for (unsigned e = 0; e < ne; e++) {
                    char k = a.is_struct ? a.cls[e] : (a.is_float ? 'S' : 'I');
                    unsigned n = a.size - 8 * e < 8 ? a.size - 8 * e : 8;
                    if (k == 'S') memcpy(buf + 8 * e, c->xmm[si++], n);
                    else memcpy(buf + 8 * e, &c->gpr[int_regs[gi++]], n);
                }
            }
        }
        // Place for AAPCS64.
        if (a.nfp && vi + (unsigned)a.nfp <= 8) {                      // HFA: a member per v register
            unsigned m = a.fp[0] == 'f' ? 4 : 8;
            for (int k = 0; k < a.nfp; k++) { memset(in.v[vi], 0, 16); memcpy(in.v[vi++], buf + m * k, m); }
        } else if (a.is_float && vi < 8) {
            memset(in.v[vi], 0, 16);
            memcpy(in.v[vi++], buf, a.size);
        } else if (a.is_struct && a.size > 16 && !a.nfp) {             // by pointer to a copy
            if (nbig == 16) return -1;
            memcpy(big[nbig], buf, a.size);
            uint64_t ptr = (uint64_t)(uintptr_t)big[nbig++];
            if (xi < 8) in.x[xi++] = ptr;
            else { astack = (astack + 7) & ~7ull; memcpy(astk + astack, &ptr, 8); astack += 8; }
        } else {
            unsigned nx = (a.size + 7) / 8;
            if (!a.is_float && !a.nfp && xi + nx <= 8) {
                if (code_like) maybe_code |= 1u << xi;
                for (unsigned e = 0; e < nx; e++) memcpy(&in.x[xi++], buf + 8 * e, 8);
            } else {                         // on the stack, by natural alignment (Apple)
                xi = a.is_float || a.nfp ? xi : 8;
                unsigned al = a.align < 8 ? a.align : 8;
                astack = (astack + al - 1) & ~(uint64_t)(al - 1);
                if (astack + a.size > sizeof in.stack) return -1;
                memcpy(astk + astack, buf, a.size);
                astack += a.size;
            }
        }
    }
    in.nstack = (astack + 7) / 8;
    uint8_t rbuf[64] = {0};
    int a64_indirect = res.is_struct && res.size > 16 && !res.nfp;
    if (a64_indirect) in.x[8] = (uint64_t)(uintptr_t)(sret ? (uint8_t *)(uintptr_t)sret : rbuf);
    // Callbacks and blocks (completion handlers) as in generic calls, but only where the encoding
    // says one can be: objects and scalars are most arguments, and checking each costs.
    a64_wrap_args_mask(&in, maybe_code);
    uint64_t prev = a64_guest_sp();
    a64_set_guest_sp(sp);
    a64_call(&in, fn, &out);
    a64_set_guest_sp(prev);
    // The result, from AAPCS64 to System V.
    if (res.size && !a64_indirect) {
        if (res.nfp) { unsigned m = res.fp[0] == 'f' ? 4 : 8; for (int k = 0; k < res.nfp; k++) memcpy(rbuf + m * k, out.v[k], m); }
        else if (res.is_float) memcpy(rbuf, out.v[0], res.size);
        else memcpy(rbuf, out.x, res.size <= 16 ? res.size : 16);
        if (sret) memcpy((void *)(uintptr_t)sret, rbuf, res.size);
        else {
            unsigned ne = (res.size + 7) / 8, ri = 0, rs = 0;
            for (unsigned e = 0; e < ne; e++) {
                char k = res.is_struct ? res.cls[e] : (res.is_float ? 'S' : 'I');
                if (k == 'S') { memset(c->xmm[rs], 0, 16); memcpy(c->xmm[rs++], rbuf + 8 * e, 8); }
                else memcpy(&c->gpr[ri++ ? RDX : RAX], rbuf + 8 * e, 8);
            }
        }
    }
    if (sret) c->gpr[RAX] = sret;
    c->gpr[RSP] = sp + 8;
    return 0;
}

// The other way: native code calling lifted function f with arguments of `types` (AAPCS64 in *r,
// with r->nstack holding the address of the caller's stack arguments), on guest stack sp. The
// result goes back into *r (x0, x1, q0-q3; through x8 for a large one).
int a64_enter_typed(lifted_fn f, a64_regs *r, const char *types, uint64_t sp) {
    ty res;
    const char *p = describe(types, &res);
    cpu_t c;
    memset(&c, 0, sizeof c);
    unsigned xi = 0, vi = 0, gi = 0, si = 0;
    const uint8_t *astk = (const uint8_t *)(uintptr_t)r->nstack;
    uint64_t aoff = 0;
    uint8_t sstk[256];                       // System V stack arguments, built here, copied below
    unsigned soff = 0;
    uint8_t rbuf[64] = {0};
    int a64_indirect = res.is_struct && res.size > 16 && !res.nfp;
    int sysv_mem = res.size && sysv_memory(&res);
    uint64_t sret = 0;
    if (sysv_mem) {
        sret = a64_indirect ? r->x[8] : (uint64_t)(uintptr_t)rbuf;
        c.gpr[int_regs[gi++]] = sret;
    }
    while (*p) {
        ty a;
        p = describe(p, &a);
        if (!a.size) continue;
        uint8_t buf[64] = {0};
        if (a.size > sizeof buf) return -1;
        // Fetch from AAPCS64.
        if (a.nfp && vi + (unsigned)a.nfp <= 8) {
            unsigned m = a.fp[0] == 'f' ? 4 : 8;
            for (int k = 0; k < a.nfp; k++) memcpy(buf + m * k, r->v[vi++], m);
        } else if (a.is_float && vi < 8) {
            memcpy(buf, r->v[vi++], a.size);
        } else if (a.is_struct && a.size > 16 && !a.nfp) {
            uint64_t ptr;
            if (xi < 8) ptr = r->x[xi++];
            else { aoff = (aoff + 7) & ~7ull; memcpy(&ptr, astk + aoff, 8); aoff += 8; }
            memcpy(buf, (void *)(uintptr_t)ptr, a.size);
        } else {
            unsigned nx = (a.size + 7) / 8;
            if (!a.is_float && !a.nfp && xi + nx <= 8) {
                for (unsigned e = 0; e < nx; e++) memcpy(buf + 8 * e, &r->x[xi++], 8);
            } else {
                xi = a.is_float || a.nfp ? xi : 8;
                unsigned al = a.align < 8 ? a.align : 8;
                aoff = (aoff + al - 1) & ~(uint64_t)(al - 1);
                memcpy(buf, astk + aoff, a.size);
                aoff += a.size;
            }
        }
        // Place for System V.
        int mem = sysv_memory(&a);
        unsigned ne = (a.size + 7) / 8, need_i = 0, need_s = 0;
        if (!mem) {
            for (unsigned e = 0; e < ne; e++) (a.is_struct ? a.cls[e] : (a.is_float ? 'S' : 'I')) == 'S' ? need_s++ : need_i++;
            mem = gi + need_i > 6 || si + need_s > 8;
        }
        if (mem) {
            if (soff + ((a.size + 7) & ~7u) > sizeof sstk) return -1;
            memcpy(sstk + soff, buf, a.size);
            soff += (a.size + 7) & ~7u;
        } else {
            for (unsigned e = 0; e < ne; e++) {
                char k = a.is_struct ? a.cls[e] : (a.is_float ? 'S' : 'I');
                unsigned n = a.size - 8 * e < 8 ? a.size - 8 * e : 8;
                if (k == 'S') memcpy(c.xmm[si++], buf + 8 * e, n);
                else memcpy(&c.gpr[int_regs[gi++]], buf + 8 * e, n);
            }
        }
    }
    sp = (sp - soff) & ~15ull;
    memcpy((void *)(uintptr_t)sp, sstk, soff);
    sp -= 8;
    ST64(sp, 0);                             // the return address
    c.gpr[RSP] = sp;
    f(&c);
    // The result, from System V to AAPCS64.
    if (res.size) {
        if (!sysv_mem) {
            unsigned ne = (res.size + 7) / 8, ri = 0, rs = 0;
            for (unsigned e = 0; e < ne; e++) {
                char k = res.is_struct ? res.cls[e] : (res.is_float ? 'S' : 'I');
                if (k == 'S') memcpy(rbuf + 8 * e, c.xmm[rs++], 8);
                else memcpy(rbuf + 8 * e, &c.gpr[ri++ ? RDX : RAX], 8);
            }
        }
        if (!a64_indirect) {
            if (res.nfp) { unsigned m = res.fp[0] == 'f' ? 4 : 8; for (int k = 0; k < res.nfp; k++) { memset(r->v[k], 0, 16); memcpy(r->v[k], rbuf + m * k, m); } }
            else if (res.is_float) { memset(r->v[0], 0, 16); memcpy(r->v[0], rbuf, res.size); }
            else { memset(r->x, 0, 16); memcpy(r->x, rbuf, res.size <= 16 ? res.size : 16); }
        }
    }
    return 0;
}

// Runtime for code lifted by tools/recomp/lift.py (static recompiler, roadmap step 5).
// A lifted function is `void f_<va>(cpu_t *c)`: it reads its arguments from the register state
// and leaves its results there, exactly as the original x86-64 function would. Memory is shared
// with the original program (same addresses), including the stack that c->gpr[RSP] points into.
#pragma once
#include <stdint.h>
#include <string.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

typedef struct cpu {
    uint64_t gpr[16];
    _Alignas(16) uint8_t xmm[16][16];
} cpu_t;

typedef void (*lifted_fn)(cpu_t *);

// An xmm register in lifted code.
typedef union { uint8_t b[16]; uint16_t w[8]; int16_t h[8]; int8_t c[16]; float f[4]; double d[2]; uint32_t u[4]; int32_t i[4]; uint64_t q[2]; int64_t l[2]; } xmm_t;
// Loads n bytes (4, 8 or 16) into the low end of an otherwise zero register.
static inline xmm_t LDX(uint64_t a, int n) { xmm_t v = {{0}}; memcpy(&v, (const void *)(uintptr_t)a, n); return v; }
static inline xmm_t XQ(uint64_t q) { xmm_t v = {{0}}; v.q[0] = q; return v; }
// cvttss2si / cvttsd2si: out of range and NaN give the "integer indefinite" value.
static inline uint64_t cvtt_32(double v) { return (v != v || v >= 2147483648.0 || v < -2147483648.0) ? 0x80000000u : (uint32_t)(int32_t)v; }
// cvtps2dq / cvtss2si / cvtsd2si: rounded by the current mode (MXCSR on x86, nearest by default).
static inline uint64_t cvtr_32(double v) { double r = __builtin_rint(v); return (r != r || r >= 2147483648.0 || r < -2147483648.0) ? 0x80000000u : (uint32_t)(int32_t)r; }
static inline uint64_t cvtr_64(double v) { double r = __builtin_rint(v); return (r != r || r >= 9223372036854775808.0 || r < -9223372036854775808.0) ? 0x8000000000000000ull : (uint64_t)(int64_t)r; }
// stmxcsr / ldmxcsr: the thread's real MXCSR when the lifted code runs on x86. On arm64, built
// from FPCR (rounding mode, flush to zero) and FPSR (the sticky exception flags); exceptions stay
// masked (x86's default; nothing here enables traps).
#if defined(__aarch64__)
static inline uint64_t rt_get_fpcr(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static inline uint64_t rt_get_fpsr(void) { uint64_t v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return v; }
static inline void rt_set_fpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" : : "r"(v)); }
static inline void rt_set_fpsr(uint64_t v) { __asm__ volatile("msr fpsr, %0" : : "r"(v)); }
#endif
static inline uint32_t rt_stmxcsr(void) {
#if defined(__x86_64__)
    return __builtin_ia32_stmxcsr();
#elif defined(__aarch64__)
    static const uint8_t rc[4] = {0, 2, 1, 3};         // FPCR RMode (N, +inf, -inf, 0) -> MXCSR RC (N, -inf, +inf, 0)
    uint64_t cr = rt_get_fpcr(), sr = rt_get_fpsr();
    uint32_t v = 0x1f80 | (uint32_t)rc[(cr >> 22) & 3] << 13;
    if (cr & (1u << 24)) v |= 0x8040;                   // FZ flushes inputs and outputs: FTZ + DAZ
    v |= (sr & 1) | (sr >> 1 & 1) << 2 | (sr >> 2 & 1) << 3 | (sr >> 3 & 1) << 4 | (sr >> 4 & 1) << 5 | (sr >> 7 & 1) << 1;
    return v;
#else
    return 0x1f80;
#endif
}
static inline void rt_ldmxcsr(uint32_t v) {
#if defined(__x86_64__)
    __builtin_ia32_ldmxcsr(v);
#elif defined(__aarch64__)
    static const uint8_t rm[4] = {0, 2, 1, 3};         // MXCSR RC -> FPCR RMode
    uint64_t cr = rt_get_fpcr() & ~((3ull << 22) | (1ull << 24));
    cr |= (uint64_t)rm[(v >> 13) & 3] << 22;
    if (v & 0x8040) cr |= 1ull << 24;                   // either of FTZ / DAZ: arm64 has one switch
    rt_set_fpcr(cr);
    uint64_t sr = rt_get_fpsr() & ~0x9full;
    sr |= (v & 1) | (v >> 2 & 1) << 1 | (v >> 3 & 1) << 2 | (v >> 4 & 1) << 3 | (v >> 5 & 1) << 4 | (v >> 1 & 1) << 7;
    rt_set_fpsr(sr);
#else
    (void)v;
#endif
}
static inline uint64_t cvtt_64(double v) { return (v != v || v >= 9223372036854775808.0 || v < -9223372036854775808.0) ? 0x8000000000000000ull : (uint64_t)(int64_t)v; }

// gs: on macOS points at the thread's TSD array, where pthread keys live (Unity inlines
// pthread_getspecific as gs:[8 * key]). arm64 keeps the same array at TPIDRRO_EL0, and keys made
// through the native pthread functions index both alike.
#if defined(__aarch64__)
static inline uint64_t rt_gs_base(void) { uint64_t v; __asm__("mrs %0, tpidrro_el0" : "=r"(v)); return v & ~7ull; }
#else
uint64_t rt_gs_base(void);                   // rt.c
#endif

// Saturation for packed integer arithmetic.
#define SAT_S8(v)  ((int8_t)((v) > 127 ? 127 : (v) < -128 ? -128 : (v)))
#define SAT_U8(v)  ((uint8_t)((v) > 255 ? 255 : (v) < 0 ? 0 : (v)))
#define SAT_S16(v) ((int16_t)((v) > 32767 ? 32767 : (v) < -32768 ? -32768 : (v)))
#define SAT_U16(v) ((uint16_t)((v) > 65535 ? 65535 : (v) < 0 ? 0 : (v)))

// cpuid: the real one on x86. On arm64, an x86 CPU with what the lifter supports: SSE to SSSE3,
// cmpxchg16b, popcnt; no SSE4 or AVX (so code picking paths by cpuid stays on lifted ground).
#if defined(__x86_64__)
extern int rt_ssse3_cpu;                     // GLADE_SSSE3_CPU=1 (rt.c): report the arm64 player's CPU on x86 too
#endif
static inline void rt_cpuid(uint32_t leaf, uint32_t sub, uint32_t o[4]) {
#if defined(__x86_64__)
    if (!rt_ssse3_cpu) { __asm__ volatile("cpuid" : "=a"(o[0]), "=b"(o[1]), "=c"(o[2]), "=d"(o[3]) : "a"(leaf), "c"(sub)); return; }
#endif
    {
    static const char brand[48] = "Glade x86-64 on arm64";
    (void)sub;
    o[0] = o[1] = o[2] = o[3] = 0;
    switch (leaf) {
    case 0: o[0] = 1; memcpy(&o[1], "Genu", 4); memcpy(&o[3], "ineI", 4); memcpy(&o[2], "ntel", 4); break;
    case 1:
        o[0] = 0x000306a9;                   // family 6 (an Ivy Bridge signature)
        o[1] = 0x00010800;                   // clflush 64 bytes, 1 logical processor
        o[2] = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 23);   // sse3 ssse3 cx16 popcnt
        o[3] = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;                               // fpu tsc cx8 cmov clfsh mmx fxsr sse sse2
    case 0x80000000: o[0] = 0x80000004; break;
    case 0x80000001: o[3] = (1u << 11) | (1u << 20) | (1u << 29); break;   // syscall nx lm
    case 0x80000002: case 0x80000003: case 0x80000004: memcpy(o, brand + 16 * (leaf - 0x80000002), 16); break;
    }
    }
}
static inline uint64_t rt_xgetbv(uint32_t which) {
#if defined(__x86_64__)
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(which));
    return ((uint64_t)hi << 32) | lo;
#else
    return which == 0 ? 3 : 0;               // x87 and SSE state only
#endif
}
static inline uint64_t rt_rdtsc(void) {
#if defined(__x86_64__)
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#else
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#endif
}

// Windows code's gs: the thread's TEB, kept by the loader (teb.c) under a pthread key, whose
// variable the host points rt_teb_key_ptr at.
extern const uint64_t *rt_teb_key_ptr;
#define rt_teb_base() LD64(rt_gs_base() + *rt_teb_key_ptr * 8)

// Exceptions on arm64: a function holding catch continuations keeps a frame record while it runs;
// rt_resume (on the way out of exception dispatch, with the target CONTEXT as a cpu_t and rip)
// longjmps into the innermost live record whose function has that resume point and whose frame
// holds the target stack pointer.
int _setjmp(int *) __attribute__((returns_twice));      // libc's, declared here: lifted code is built
void _longjmp(int *, int) __attribute__((noreturn));    // without system headers
typedef struct rt_frame {
    struct rt_frame *prev;
    cpu_t *c;
    uint64_t rsp;                            // the guest stack pointer at entry (its return address)
    const uint64_t *points;
    unsigned npoints;
    int jb[48];                              // _setjmp's buffer (arm64's _JBLEN; more than x86-64's)
    cpu_t ctx;                               // set by rt_resume
    uint64_t rip;
} rt_frame;
void rt_frame_push(rt_frame *f, cpu_t *c, uint64_t rsp, const uint64_t *points, unsigned n);
void rt_frame_pop(rt_frame *f);
void rt_resume(const cpu_t *ctx, uint64_t rip) __attribute__((noreturn));

// ---- memory -------------------------------------------------------------------------------
// The thread's own stack (rsp-relative operands, push/pop/call): plain accesses even with RT_TSO.
#define LDS8(a)  (*(const uint8_t *)(uintptr_t)(a))
#define LDS16(a) ({ uint16_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 2); _v; })
#define LDS32(a) ({ uint32_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 4); _v; })
#define LDS64(a) ({ uint64_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 8); _v; })
#define STS8(a, v)  (*(uint8_t *)(uintptr_t)(a) = (uint8_t)(v))
#define STS16(a, v) do { uint16_t _v = (uint16_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 2); } while (0)
#define STS32(a, v) do { uint32_t _v = (uint32_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 4); } while (0)
#define STS64(a, v) do { uint64_t _v = (uint64_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 8); } while (0)
#if defined(RT_TSO) && defined(__aarch64__)
// x86's memory order on arm64 (built with -DRT_TSO): x86 code relies on its loads not passing
// earlier loads and its stores not passing earlier stores (a lock-free queue publishes with a
// plain mov), which arm64 doesn't promise. Loads are acquires and stores releases (ldapr/stlr
// when aligned, as atomics need; a fence around a plain access when not).
#define RT_LD_(T, a) ({ uintptr_t _a = (uintptr_t)(a); T _v;                                          \
    if (!(_a & (sizeof(T) - 1))) _v = __atomic_load_n((const T *)_a, __ATOMIC_ACQUIRE);               \
    else { memcpy(&_v, (const void *)_a, sizeof(T)); __atomic_thread_fence(__ATOMIC_ACQUIRE); } _v; })
#define RT_ST_(T, a, v) do { uintptr_t _a = (uintptr_t)(a); T _v = (T)(v);                            \
    if (!(_a & (sizeof(T) - 1))) __atomic_store_n((T *)_a, _v, __ATOMIC_RELEASE);                      \
    else { __atomic_thread_fence(__ATOMIC_RELEASE); memcpy((void *)_a, &_v, sizeof(T)); } } while (0)
#define LD8(a)  RT_LD_(uint8_t, a)
#define LD16(a) RT_LD_(uint16_t, a)
#define LD32(a) RT_LD_(uint32_t, a)
#define LD64(a) RT_LD_(uint64_t, a)
#define ST8(a, v)  RT_ST_(uint8_t, a, v)
#define ST16(a, v) RT_ST_(uint16_t, a, v)
#define ST32(a, v) RT_ST_(uint32_t, a, v)
#define ST64(a, v) RT_ST_(uint64_t, a, v)
#else
#define LD8(a)  (*(const uint8_t *)(uintptr_t)(a))
#define LD16(a) ({ uint16_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 2); _v; })
#define LD32(a) ({ uint32_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 4); _v; })
#define LD64(a) ({ uint64_t _v; memcpy(&_v, (const void *)(uintptr_t)(a), 8); _v; })
#define ST8(a, v)  (*(uint8_t *)(uintptr_t)(a) = (uint8_t)(v))
#define ST16(a, v) do { uint16_t _v = (uint16_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 2); } while (0)
#define ST32(a, v) do { uint32_t _v = (uint32_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 4); } while (0)
#define ST64(a, v) do { uint64_t _v = (uint64_t)(v); memcpy((void *)(uintptr_t)(a), &_v, 8); } while (0)
#endif

// ---- lazy flags -----------------------------------------------------------------------------
// The lifter records the last flag-setting operation in locals (kind, operands, result, size);
// clang folds the kind away, so `cmp a, b` + `jb` ends up as a plain `a < b`.
// FK_RAW: flags given directly in b (bit 0 ZF, 1 PF, 2 CF, 3 SF; OF = 0), as comiss and sahf set them.
enum { FK_ADD, FK_SUB, FK_LOGIC, FK_INC, FK_DEC, FK_SHL, FK_SHR, FK_SAR, FK_NEG, FK_MUL, FK_CF, FK_RAW };

static inline uint64_t fmask(int sz) { return sz == 8 ? ~0ull : (1ull << (sz * 8)) - 1; }
static inline int fsign(uint64_t v, int sz) { return (int)((v >> (sz * 8 - 1)) & 1); }

static inline int f_zf(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    (void)a;
    if (k == FK_RAW) return (int)(b & 1);
    return (r & fmask(sz)) == 0;
}
static inline int f_sf(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    (void)a;
    if (k == FK_RAW) return (int)((b >> 3) & 1);
    return fsign(r, sz);
}
// For INC/DEC (which keep CF) the lifter passes the carry to keep in b.
static inline int f_cf(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    uint64_t m = fmask(sz);
    switch (k) {
    case FK_ADD: return (r & m) < (a & m);
    case FK_SUB: return (a & m) < (b & m);
    case FK_NEG: return (a & m) != 0;
    case FK_INC: case FK_DEC: case FK_CF: return (int)b;
    case FK_SHL: return b ? (int)((a >> (sz * 8 - b)) & 1) : 0;
    case FK_SHR: case FK_SAR: return b ? (int)((a >> (b - 1)) & 1) : 0;
    case FK_MUL: return (int)b;              // the lifter computes overflow for imul
    case FK_RAW: return (int)((b >> 2) & 1);
    default: return 0;
    }
}
static inline int f_of(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    switch (k) {
    case FK_ADD: return fsign((a ^ r) & (b ^ r), sz);
    case FK_SUB: return fsign((a ^ b) & (a ^ r), sz);
    case FK_INC: return (r & fmask(sz)) == (1ull << (sz * 8 - 1));
    case FK_DEC: return (a & fmask(sz)) == (1ull << (sz * 8 - 1));
    case FK_NEG: return (a & fmask(sz)) == (1ull << (sz * 8 - 1));
    case FK_SHL: return b == 1 ? fsign(r, sz) ^ (int)((a >> (sz * 8 - 1)) & 1) : 0;
    case FK_SHR: return b == 1 ? fsign(a, sz) : 0;
    case FK_MUL: return (int)b;
    default: return 0;
    }
}
// AF (carry out of bit 3), for lahf: from the operands of an add or subtract.
static inline int f_af(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    (void)sz;
    switch (k) {
    case FK_ADD: case FK_SUB: return (int)(((a ^ b ^ r) >> 4) & 1);
    case FK_INC: case FK_DEC: return (int)(((a ^ 1 ^ r) >> 4) & 1);
    case FK_NEG: return (int)(((a ^ r) >> 4) & 1);
    default: return 0;
    }
}
static inline int f_pf(int k, uint64_t a, uint64_t b, uint64_t r, int sz) {
    (void)a; (void)sz;
    if (k == FK_RAW) return (int)((b >> 1) & 1);
    return !(__builtin_popcount((unsigned)(r & 0xff)) & 1);
}

#define FL fk, fa, fb, fr, fsz
#define CC_O  (f_of(FL))
#define CC_NO (!f_of(FL))
#define CC_B  (f_cf(FL))
#define CC_AE (!f_cf(FL))
#define CC_E  (f_zf(FL))
#define CC_NE (!f_zf(FL))
#define CC_BE (f_cf(FL) || f_zf(FL))
#define CC_A  (!f_cf(FL) && !f_zf(FL))
#define CC_S  (f_sf(FL))
#define CC_NS (!f_sf(FL))
#define CC_P  (f_pf(FL))
#define CC_NP (!f_pf(FL))
#define CC_L  (f_sf(FL) != f_of(FL))
#define CC_GE (f_sf(FL) == f_of(FL))
#define CC_LE (f_zf(FL) || f_sf(FL) != f_of(FL))
#define CC_G  (!f_zf(FL) && f_sf(FL) == f_of(FL))

// ---- calls ----------------------------------------------------------------------------------
// Every call from lifted code, direct or indirect, and every tail jump out of a function. On
// entry the return address is on the stack (c->gpr[RSP] points at it); on return it has been
// popped, as after a real `ret`. Runs the lifted function for `target` if there is one, else
// the original machine code (rt/call_native_x86.S).
void rt_call(cpu_t *c, uint64_t target);
// Calls original x86-64 code with exactly the registers in c (c->gpr[RSP] is the stack pointer
// before the call), and stores the registers it returns with back into c. Reentrant.
void call_native(cpu_t *c, uint64_t fn);
// Per-thread state for crossing between lifted and original code (call_native_x86.S).
// For each call from lifted code into original code that is still running: where its return
// address sits on the x86 stack, the original return address (the thunk's is there meanwhile),
// and the side stack pointer to go back to if an exception unwinds past it.
#define RT_SHADOW_MAX 4096
#define RT_LOOKUP_CACHE 4096                 // a power of two
// `host` is call_native's own frame on the side stack (call_native_x86.S fills it in).
typedef struct { uint64_t slot, ra, side_sp, host; } rt_shadow;
typedef struct {                             // field offsets are used by call_native_x86.S
    uint64_t side_sp, fn;                    // 0, 8
    uint64_t native_slot;                    // 16: slot of the innermost such call, or ~0
    uint64_t nshadow;                        // 24
    uint64_t scratch;                        // 32
    rt_shadow shadow[RT_SHADOW_MAX];         // 40, 32 bytes each
    struct { uint64_t va; lifted_fn fn; } lookup_cache[RT_LOOKUP_CACHE];   // rt_lookup's answers
    uint64_t gs_base;                        // rt_gs_base's answer (x86)
} rt_thread;
rt_thread *rt_thread_init(void);
// The unwinder's view of a frame that returns into call_native: the original return address.
uint64_t rt_return_fixup(uint64_t rip, uint64_t rsp);
// Patching original functions to run their lifted versions.
#define RT_PATCH_SIZE 14
int rt_patch(uint64_t va, lifted_fn f);
extern uint64_t rt_entries;                  // entries into lifted code from original code
// The lifted functions: generated, sorted by address.
typedef struct { uint64_t va; lifted_fn fn; } lifted_entry;
// A computed call from a call site that caches its target: calls target like rt_call and, when
// it is a lifted function of the image at `slide`, stores its table entry in *site.
void rt_call_site(cpu_t *c, uint64_t target, uint64_t slide, const lifted_entry **site);
extern const lifted_entry lifted_table[];
// Direct calls between lifted functions (lift.resolve_direct) go through this: one byte per
// lifted_table entry, NULL meaning all enabled. The mod sets it before any lifted code runs.
extern const unsigned char *rt_direct_en;
#define DIRECT_OK(i) (!rt_direct_en || rt_direct_en[i])
extern const unsigned lifted_count;
// The runtime finds lifted functions through a table it is handed rather than lifted_table
// itself, so it can live in a library of its own that the lifted code links against (the
// whole game's lifted code is split over several libraries; see patchrun.py).
void rt_set_table(const lifted_entry *table, unsigned count);
// Another image with lifted code, one dyld slides (UnityPlayer.dylib): its table is keyed by the
// image's own addresses, and `slide` is where dyld put it relative to those.
// `enabled` (one byte per table entry, or NULL for all) limits it to a subset, as rt_enabled does.
int rt_add_image(uint64_t slide, const lifted_entry *table, unsigned count, const unsigned char *enabled);

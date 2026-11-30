// Windows x64 structured exception handling for the loaded DLL.
//
// GameAssembly.dll statically links the MSVC C++ runtime, so C++ (and therefore IL2CPP managed)
// exceptions go _CxxThrowException -> RaiseException, and the runtime's frame handlers
// (__CxxFrameHandler4, __C_specific_handler) drive catching through the Rtl* unwind API. This file
// implements that API from the image's .pdata/.xdata:
//   RtlLookupFunctionEntry, RtlVirtualUnwind, RtlPcToFileHeader  - unwind-table queries
//   RaiseException                                              - two-phase dispatch (phase 1)
//   RtlUnwindEx / RtlUnwind                                     - unwinding to a target (phase 2),
//                                                                 incl. STATUS_UNWIND_CONSOLIDATE
// Register capture/restore lives in seh_asm.S. Only frames inside the DLL are walked; reaching
// code outside it (the Mac player, our shims) means nobody caught the exception.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libunwind.h>
#include <dlfcn.h>
#include "pe.h"
#include "quiet_exit.h"

typedef uint32_t DWORD;

typedef struct __attribute__((aligned(16))) {
    uint64_t PHome[6];
    DWORD ContextFlags, MxCsr;
    uint16_t SegCs, SegDs, SegEs, SegFs, SegGs, SegSs;
    DWORD EFlags;
    uint64_t Dr[6];
    uint64_t Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8, R9, R10, R11, R12, R13, R14, R15;
    uint64_t Rip;
    uint8_t FltSave[512];            // XMM_SAVE_AREA32; Xmm0..15 at FltSave + 0xA0
    uint8_t Vector[26 * 16];
    uint64_t VectorControl, DebugControl, LastBranchToRip, LastBranchFromRip, LastExceptionToRip, LastExceptionFromRip;
} CONTEXT64;
_Static_assert(sizeof(CONTEXT64) == 0x4D0, "CONTEXT size");
_Static_assert(__builtin_offsetof(CONTEXT64, Rax) == 0x78, "CONTEXT.Rax");
_Static_assert(__builtin_offsetof(CONTEXT64, Rip) == 0xF8, "CONTEXT.Rip");

typedef struct {
    DWORD Code, Flags;
    uint64_t Record, Address;
    DWORD NumberParameters, pad;
    uint64_t Information[15];
} EXCREC;

typedef struct { DWORD Begin, End, Unwind; } RTFUNC;

typedef struct {
    uint64_t ControlPc, ImageBase;
    RTFUNC *FunctionEntry;
    uint64_t EstablisherFrame, TargetIp;
    CONTEXT64 *ContextRecord;
    void *LanguageHandler, *HandlerData, *HistoryTable;
    DWORD ScopeIndex, Fill0;
} DISPCTX;

typedef WINAPI int (*LANG_HANDLER)(EXCREC *, uint64_t, CONTEXT64 *, DISPCTX *);

enum { EXC_NONCONTINUABLE = 1, EXC_UNWINDING = 2, EXC_EXIT_UNWIND = 4, EXC_TARGET_UNWIND = 0x20,
       EXC_COLLIDED_UNWIND = 0x40 };
enum { CONTINUE_EXECUTION = 0, CONTINUE_SEARCH = 1, NESTED_EXCEPTION = 2, COLLIDED_UNWIND = 3 };
enum { UNW_EHANDLER = 1, UNW_UHANDLER = 2, UNW_CHAININFO = 4 };
#define STATUS_UNWIND 0xC0000027u
#define STATUS_UNWIND_CONSOLIDATE 0x80000029u
#define CXX_EXCEPTION 0xE06D7363u

extern const pe_image *shims_image(void);
extern const pe_image *shims_module_for(uint64_t addr);
extern void seh_restore_context(const CONTEXT64 *ctx) __attribute__((noreturn));
extern uint64_t seh_call_consolidate(CONTEXT64 *target, void *callback, EXCREC *rec);
extern char seh_consolidate_ret[];
extern int seh_call_handler(void *handler, EXCREC *rec, uint64_t frame, CONTEXT64 *ctx, DISPCTX *d, CONTEXT64 *resume);
extern char seh_handler_ret[];

#define GPR(c, i) ((&(c)->Rax)[i])
#define XMM(c, i) ((c)->FltSave + 0xA0 + 16 * (i))

// ---- unwind tables -----------------------------------------------------------------------
static RTFUNC *lookup(uint64_t pc, uint64_t *base) {
    const pe_image *img = shims_module_for(pc);    // GameAssembly.dll or a real plugin DLL
    *base = 0;
    if (!img) return NULL;
    uint64_t b = (uint64_t)img->base;
    *base = b;
    uint32_t rva = (uint32_t)(pc - b);
    RTFUNC *t = (RTFUNC *)(b + img->pdata_rva);
    size_t lo = 0, hi = img->pdata_size / sizeof(RTFUNC);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (rva < t[mid].Begin) hi = mid;
        else if (rva >= t[mid].End) lo = mid + 1;
        else {
            RTFUNC *fe = &t[mid];
            while (fe->Unwind & 1) fe = (RTFUNC *)(b + (fe->Unwind & ~1u));   // indirect entry
            return fe;
        }
    }
    return NULL;
}

static int opcode_slots(uint8_t op, uint8_t info) {
    switch (op) {
    case 1: return info ? 3 : 2;           // UWOP_ALLOC_LARGE
    case 4: case 6: case 8: return 2;      // SAVE_NONVOL, EPILOG, SAVE_XMM128
    case 5: case 9: return 3;              // SAVE_NONVOL_FAR, SAVE_XMM128_FAR
    default: return 1;
    }
}

// Unwind one frame of a function that has unwind info. Updates ctx to the caller's state.
// Returns the language handler of the requested type (UNW_EHANDLER/UNW_UHANDLER), or NULL.
static void *virtual_unwind(int type, uint64_t base, uint64_t pc, RTFUNC *fe, CONTEXT64 *c,
                            void **handler_data, uint64_t *establisher) {
    uint8_t *info = (uint8_t *)(base + fe->Unwind);
    uint64_t off = pc - (base + fe->Begin);
    int in_prolog = off < info[1];
    int fpreg = info[3] & 15, fpoff = info[3] >> 4;

    // Establisher frame: the frame register if the prolog has set it up, else rsp.
    uint64_t frame = c->Rsp;
    if (fpreg) {
        int set = !in_prolog;
        uint16_t *codes = (uint16_t *)(info + 4);
        for (int i = 0; i < info[2] && !set; i += opcode_slots((codes[i] >> 8) & 15, codes[i] >> 12))
            if (((codes[i] >> 8) & 15) == 3 && (codes[i] & 0xFF) <= off) set = 1;
        if (set) frame = GPR(c, fpreg) - (uint64_t)fpoff * 16;
    }

    int machframe = 0;
    void *handler = NULL;
    for (;;) {
        int flags = info[0] >> 3, n = info[2];
        uint16_t *codes = (uint16_t *)(info + 4);
        int prolog = off < info[1];
        for (int i = 0; i < n;) {
            uint8_t co = codes[i] & 0xFF, op = (codes[i] >> 8) & 15, inf = codes[i] >> 12;
            int slots = opcode_slots(op, inf);
            if (prolog && co > off) { i += slots; continue; }      // not executed yet
            uint64_t *rsp = (uint64_t *)c->Rsp;
            switch (op) {
            case 0: GPR(c, inf) = *rsp; c->Rsp += 8; break;                         // PUSH_NONVOL
            case 1: c->Rsp += inf ? *(uint32_t *)&codes[i + 1] : codes[i + 1] * 8u; break;
            case 2: c->Rsp += inf * 8u + 8; break;                                  // ALLOC_SMALL
            case 3: c->Rsp = GPR(c, fpreg) - (uint64_t)fpoff * 16; break;           // SET_FPREG
            case 4: GPR(c, inf) = *(uint64_t *)(frame + codes[i + 1] * 8u); break;  // SAVE_NONVOL
            case 5: GPR(c, inf) = *(uint64_t *)(frame + *(uint32_t *)&codes[i + 1]); break;
            case 8: memcpy(XMM(c, inf), (void *)(frame + codes[i + 1] * 16u), 16); break;
            case 9: memcpy(XMM(c, inf), (void *)(frame + *(uint32_t *)&codes[i + 1]), 16); break;
            case 10:                                                                // PUSH_MACHFRAME
                if (inf) c->Rsp += 8;
                c->Rip = ((uint64_t *)c->Rsp)[0];
                c->Rsp = ((uint64_t *)c->Rsp)[3];
                machframe = 1;
                break;
            default: break;                                                         // EPILOG etc.
            }
            i += slots;
        }
        uint8_t *tail = (uint8_t *)(codes + ((n + 1) & ~1));
        if (flags & UNW_CHAININFO) {
            fe = (RTFUNC *)tail;
            info = (uint8_t *)(base + fe->Unwind);
            off = pc - (base + fe->Begin);
            continue;
        }
        if (!in_prolog && (flags & type)) {
            handler = (void *)(base + *(uint32_t *)tail);
            if (handler_data) *handler_data = tail + 4;
        }
        break;
    }
    if (!machframe) { c->Rip = *(uint64_t *)c->Rsp; c->Rsp += 8; }
    *establisher = frame;
    return handler;
}

// Step over a native macOS frame (the Mac player or our own SysV code, e.g. an icall that raised a
// managed exception through il2cpp_raise_exception) with the system unwinder. General-purpose
// registers come back right; xmm6-15 saved by an ms_abi thunk are not restored (libunwind does
// not track vector registers).
// The generic icall thunks (bridge/icall_thunks.c) are ms_abi functions whose unwind info saves
// xmm6-15, which libunwind rejects (UNW_EBADREG). They all share one frame layout (clang -O1):
//   push rbp; mov rbp,rsp; push rsi; push rdi; sub $0xb0,rsp; movaps xmm6..15 -> -0xb0(rbp)..-0x20(rbp)
// so step over them by hand, restoring everything an ms_abi caller relies on.
extern void *icall_thunks[] __attribute__((weak));
extern const int icall_thunk_count __attribute__((weak));
static int in_icall_thunk(uint64_t pc) {
    static uint64_t lo = 1, hi = 0;
    if (lo > hi) {
        lo = UINT64_MAX; hi = 0;
        if (&icall_thunk_count && icall_thunks)
            for (int i = 0; i < icall_thunk_count; i++) {
                uint64_t a = (uint64_t)icall_thunks[i];
                if (a < lo) lo = a;
                if (a > hi) hi = a;
            }
        hi += 0xC0;
    }
    return pc >= lo && pc < hi;
}

extern uint64_t (*glade_seh_return_fixup)(uint64_t rip, uint64_t rsp);   // below
static int unwind_native(CONTEXT64 *c) {
    if (in_icall_thunk(c->Rip)) {
        uint64_t rbp = c->Rbp;
        c->Rsi = *(uint64_t *)(rbp - 8);
        c->Rdi = *(uint64_t *)(rbp - 16);
        for (int i = 6; i < 16; i++) memcpy(XMM(c, i), (void *)(rbp - 0xb0 + 16 * (i - 6)), 16);
        c->Rip = *(uint64_t *)(rbp + 8);
        c->Rsp = rbp + 16;
        c->Rbp = *(uint64_t *)rbp;
        return 0;
    }
    Dl_info di;
    if (!dladdr((void *)c->Rip, &di)) {
        if (getenv("GLADE_EXC_TRACE")) fprintf(stderr, "[exc] native unwind: %#llx is in no loaded image\n", (unsigned long long)c->Rip);
        return -1;
    }
    unw_context_t uc;
    unw_cursor_t cur;
    unw_getcontext(&uc);
    if (unw_init_local(&cur, &uc)) return -1;
    static const int regs[] = {UNW_X86_64_RAX, UNW_X86_64_RCX, UNW_X86_64_RDX, UNW_X86_64_RBX, UNW_X86_64_RSP,
                               UNW_X86_64_RBP, UNW_X86_64_RSI, UNW_X86_64_RDI, UNW_X86_64_R8, UNW_X86_64_R9,
                               UNW_X86_64_R10, UNW_X86_64_R11, UNW_X86_64_R12, UNW_X86_64_R13, UNW_X86_64_R14,
                               UNW_X86_64_R15};
    for (int i = 0; i < 16; i++) unw_set_reg(&cur, regs[i], (unw_word_t)GPR(c, i));
    unw_set_reg(&cur, UNW_REG_IP, (unw_word_t)c->Rip);          // last: selects the unwind info
    int st = unw_step(&cur);
    if (st == 0 && glade_seh_return_fixup) {
        // libunwind ends the walk when the caller's pc has no unwind info, after stepping. A call
        // from recompiled code returns into the runtime's thunk, which has none; the step itself
        // succeeded, so take the registers it got to if the fixup knows that return address.
        unw_word_t ip, sp;
        if (!unw_get_reg(&cur, UNW_REG_IP, &ip) && !unw_get_reg(&cur, UNW_X86_64_RSP, &sp) &&
            glade_seh_return_fixup(ip, sp))
            st = 1;
    }
    if (st <= 0) {
        if (getenv("GLADE_EXC_TRACE")) fprintf(stderr, "[exc] native unwind: unw_step=%d at %s+%#llx (%s)\n", st,
                                               di.dli_fname, (unsigned long long)(c->Rip - (uint64_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
        return -1;
    }
    for (int i = 0; i < 16; i++) { unw_word_t v; if (!unw_get_reg(&cur, regs[i], &v)) GPR(c, i) = v; }
    unw_word_t ip;
    if (unw_get_reg(&cur, UNW_REG_IP, &ip) || !ip) return -1;
    c->Rip = ip;
    return 0;
}

// Code recompiled from the DLL (tools/recomp) calls original code through a thunk, so the return
// address in such a frame is the thunk's. A recompiled-code runtime sets this to map it back to
// the original return address (0: not one of its frames); the frame layout is the original's.
__attribute__((visibility("default"))) uint64_t (*glade_seh_return_fixup)(uint64_t rip, uint64_t rsp);
static int getenv_flag_trace(void);
static void fix_return(CONTEXT64 *c) {
    uint64_t r;
    if (glade_seh_return_fixup && (r = glade_seh_return_fixup(c->Rip, c->Rsp))) {
        if (getenv_flag_trace()) fprintf(stderr, "[exc]   (return address %#llx in a call out of recompiled code: %#llx)\n",
                                         (unsigned long long)c->Rip, (unsigned long long)r);
        c->Rip = r;
    }
}

// Unwind the frame described by d->ContextRecord into *out, filling the dispatcher context.
// Returns 0, or -1 when the frame is not in the DLL (stop walking).
static int unwind_frame(int type, DISPCTX *d, CONTEXT64 *out) {
    *out = *d->ContextRecord;
    fix_return(out);
    d->ControlPc = out->Rip;
    d->LanguageHandler = d->HandlerData = NULL;
    d->FunctionEntry = NULL;
    if (out->Rip == (uint64_t)seh_consolidate_ret || out->Rip == (uint64_t)seh_handler_ret) {   // see seh_asm.S
        d->EstablisherFrame = out->Rsp;
        *out = **(CONTEXT64 **)(out->Rsp + 0x28);
        return 0;
    }
    uint64_t base;
    RTFUNC *fe = lookup(out->Rip, &base);
    if (!base) {                                                 // not the DLL: a native frame
        d->EstablisherFrame = out->Rsp;
        d->ImageBase = 0;
        return unwind_native(out);
    }
    d->ImageBase = base;
    d->FunctionEntry = fe;
    if (!fe) {                                                   // leaf function: just a return address
        d->EstablisherFrame = out->Rsp;
        out->Rip = *(uint64_t *)out->Rsp;
        out->Rsp += 8;
        return 0;
    }
    d->LanguageHandler = virtual_unwind(type, base, d->ControlPc, fe, out, &d->HandlerData, &d->EstablisherFrame);
    return 0;
}

// ---- reporting ---------------------------------------------------------------------------
static void print_utf16(const uint16_t *s, int n) {
    for (int i = 0; i < n && i < 400; i++) fputc(s[i] < 128 ? s[i] : '?', stderr);
}

static void report_unhandled(const EXCREC *rec, const CONTEXT64 *ctx) {
    const pe_image *img = shims_image();
    uint64_t base = img ? (uint64_t)img->base : 0;
    fprintf(stderr, "\n[exc] unhandled exception %#x flags %#x raised at GameAssembly.dll+%#llx\n", rec->Code,
            rec->Flags, (unsigned long long)(ctx->Rip - base));
    if (rec->Code == CXX_EXCEPTION && rec->NumberParameters >= 4) {
        uint8_t *ib = (uint8_t *)rec->Information[3];
        const int32_t *ti = (const int32_t *)rec->Information[2];
        const int32_t *cta = (const int32_t *)(ib + ti[3]);
        for (int i = 0; i < cta[0]; i++) {
            const int32_t *ct = (const int32_t *)(ib + cta[1 + i]);
            fprintf(stderr, "[exc]   C++ type: %s\n", (const char *)(ib + ct[1]) + 16);
        }
        // IL2CPP throws Il2CppExceptionWrapper { Il2CppException *ex; }: show the managed exception.
        void **obj = (void **)rec->Information[1];
        uint8_t *ex = obj ? (uint8_t *)obj[0] : NULL;
        if (ex) {
            uint8_t *klass = *(uint8_t **)ex;
            if (klass) fprintf(stderr, "[exc]   managed: %s.%s\n", *(char **)(klass + 24), *(char **)(klass + 16));
            uint8_t *msg = *(uint8_t **)(ex + 24);                 // Il2CppException.message
            if (msg) { fprintf(stderr, "[exc]   message: "); print_utf16((uint16_t *)(msg + 20), *(int32_t *)(msg + 16)); fputc('\n', stderr); }
            uint8_t *st = *(uint8_t **)(ex + 64);                  // stack_trace
            if (st) { fprintf(stderr, "[exc]   stack: "); print_utf16((uint16_t *)(st + 20), *(int32_t *)(st + 16)); fputc('\n', stderr); }
        }
    }
    // Native call chain inside the DLL.
    CONTEXT64 c = *ctx, n;
    DISPCTX d = {0};
    d.ContextRecord = &c;
    for (int i = 0; i < 40; i++) {
        uint64_t pc = c.Rip;
        if (unwind_frame(0, &d, &n) < 0) { fprintf(stderr, "[exc]   (end of walk at %#llx)\n", (unsigned long long)pc); break; }
        Dl_info di;
        if (d.ImageBase) fprintf(stderr, "[exc]   at GameAssembly.dll+%#llx\n", (unsigned long long)(pc - base));
        else if (dladdr((void *)pc, &di) && di.dli_fname)
            fprintf(stderr, "[exc]   at %s+%#llx (%s)\n", strrchr(di.dli_fname, '/') + 1,
                    (unsigned long long)(pc - (uint64_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "?");
        c = n;
    }
    fflush(stderr);
}

static int getenv_flag_trace(void) { static int v = -1; if (v < 0) v = getenv("GLADE_EXC_TRACE") != NULL; return v; }

// ---- dispatch (phase 1) -------------------------------------------------------------------
__attribute__((noreturn)) static void restore(CONTEXT64 *ctx, EXCREC *rec) {
    if (rec && rec->Code == STATUS_UNWIND_CONSOLIDATE && rec->NumberParameters >= 1)
        ctx->Rip = seh_call_consolidate(ctx, (void *)rec->Information[0], rec);
    seh_restore_context(ctx);
}

static void dispatch(EXCREC *rec, CONTEXT64 *orig) {
    CONTEXT64 ctx = *orig, next, as_raised = *orig;
    DISPCTX d = {0};
    d.ContextRecord = &ctx;
    for (int depth = 0; depth < 4096; depth++) {
        if (unwind_frame(UNW_EHANDLER, &d, &next) < 0) break;
        if (getenv_flag_trace())
            fprintf(stderr, "[exc]   frame %d: pc %#llx (dll+%#llx) rsp %#llx -> next pc %#llx rsp %#llx%s\n", depth,
                    (unsigned long long)d.ControlPc, (unsigned long long)(d.ImageBase ? d.ControlPc - d.ImageBase : 0),
                    (unsigned long long)ctx.Rsp, (unsigned long long)next.Rip, (unsigned long long)next.Rsp,
                    d.LanguageHandler ? " (has a handler)" : "");
        if (d.LanguageHandler) {
            int r = seh_call_handler(d.LanguageHandler, rec, d.EstablisherFrame, &ctx, &d, orig);
            rec->Flags &= EXC_NONCONTINUABLE;
            if (r == CONTINUE_EXECUTION) {
                if (rec->Flags & EXC_NONCONTINUABLE) break;
                // Continuing where RaiseException was called, with nothing changed (a __except
                // filter that just wants execution to go on, as around MS_VC_EXCEPTION): return
                // from it. (Lifted code can only be resumed at its catch points.)
                if (!memcmp(orig, &as_raised, sizeof as_raised)) return;
                restore(orig, NULL);
            }
            // CONTINUE_SEARCH; NESTED_EXCEPTION is treated the same (no nested dispatch tracking).
        }
        ctx = next;
    }
    report_unhandled(rec, orig);
    quiet_exit();
}

void seh_raise(CONTEXT64 *caller, DWORD code, DWORD flags, DWORD n, const uint64_t *args) {
    if (code == 0x406D1388 && n >= 3 && args[0] == 0x1000) {
        // MS_VC_EXCEPTION "set thread name": only debuggers care; the caller's __except swallows it.
        extern int pthread_setname_np(const char *);
        if ((int32_t)args[2] == -1 && args[1]) pthread_setname_np((const char *)args[1]);
        return;
    }
    EXCREC rec = {0};
    rec.Code = code;
    rec.Flags = flags & EXC_NONCONTINUABLE;
    rec.Address = caller->Rip;
    rec.NumberParameters = n > 15 ? 15 : n;
    for (DWORD i = 0; i < rec.NumberParameters; i++) rec.Information[i] = args[i];
    if (getenv_flag_trace()) fprintf(stderr, "[exc] raise %#x at GameAssembly.dll+%#llx\n", code,
                                     (unsigned long long)(caller->Rip - (uint64_t)shims_image()->base));
    dispatch(&rec, caller);
}

// ---- unwind (phase 2) --------------------------------------------------------------------
void seh_unwind(CONTEXT64 *caller, uint64_t end_frame, uint64_t target_ip, EXCREC *rec, uint64_t retval,
                CONTEXT64 *orig_ctx) {
    (void)orig_ctx;
    EXCREC local;
    if (!rec) {
        memset(&local, 0, sizeof local);
        local.Code = STATUS_UNWIND;
        local.Address = caller->Rip;
        rec = &local;
    }
    rec->Flags |= EXC_UNWINDING | (end_frame ? 0 : EXC_EXIT_UNWIND);
    CONTEXT64 cur = *caller, next;
    DISPCTX d = {0};
    d.TargetIp = target_ip;
    d.ContextRecord = &cur;
    for (int depth = 0;; depth++) {
        if (depth > 4096 || unwind_frame(UNW_UHANDLER, &d, &next) < 0) {
            fprintf(stderr, "[exc] RtlUnwindEx: target frame %#llx not found\n", (unsigned long long)end_frame);
            report_unhandled(rec, caller);
            quiet_exit();
        }
        if (d.LanguageHandler) {
            if (end_frame && d.EstablisherFrame > end_frame) {
                fprintf(stderr, "[exc] RtlUnwindEx: walked past the target frame\n");
                quiet_exit();
            }
            if (d.EstablisherFrame == end_frame) rec->Flags |= EXC_TARGET_UNWIND;
            int r = seh_call_handler(d.LanguageHandler, rec, d.EstablisherFrame, &cur, &d, caller);
            if (r == COLLIDED_UNWIND) {
                fprintf(stderr, "[exc] RtlUnwindEx: collided unwind (not supported)\n");
                quiet_exit();
            }
            rec->Flags &= ~(DWORD)EXC_COLLIDED_UNWIND;
        }
        if (d.EstablisherFrame == end_frame) break;
        cur = next;
    }
    cur.Rax = retval;
    cur.Rip = target_ip;
    restore(&cur, rec);
}

// ---- table queries ------------------------------------------------------------------------
// IL2CPP builds a managed exception's StackTrace from this (it maps each address back to a
// method). Walk the DLL's frames with the .pdata unwinder, starting at our caller; stop at the
// first frame outside the DLL (the Mac player calling into scripts).
void s_RtlCaptureContext(CONTEXT64 *ctx) __attribute__((ms_abi));
__attribute__((noinline)) WINAPI uint16_t s_RtlCaptureStackBackTrace(DWORD skip, DWORD count, void **frames, DWORD *hash) {
    CONTEXT64 c;
    s_RtlCaptureContext(&c);                                     // callee-saved registers as our caller left them
    uint64_t *fp = (uint64_t *)__builtin_frame_address(0);       // built with frame pointers
    c.Rip = fp[1];
    c.Rsp = (uint64_t)(fp + 2);
    c.Rbp = fp[0];
    uint32_t h = 0;
    uint16_t n = 0;
    for (int depth = 0; depth < 256 && n < count; depth++) {
        uint64_t base;
        fix_return(&c);
        RTFUNC *fe = lookup(c.Rip, &base);
        if (!base) break;
        if (depth >= (int)skip) { frames[n++] = (void *)c.Rip; h = h * 31 + (uint32_t)c.Rip; }
        if (!fe) { c.Rip = *(uint64_t *)c.Rsp; c.Rsp += 8; }    // leaf
        else { void *hd; uint64_t est; virtual_unwind(0, base, c.Rip, fe, &c, &hd, &est); }
        if (!c.Rip) break;
    }
    if (hash) *hash = h;
    return n;
}

WINAPI void *s_RtlLookupFunctionEntry(uint64_t pc, uint64_t *image_base, void *history) {
    (void)history;
    uint64_t b;
    RTFUNC *fe = lookup(pc, &b);
    if (image_base) *image_base = b;
    return fe;
}

WINAPI void *s_RtlVirtualUnwind(DWORD type, uint64_t base, uint64_t pc, RTFUNC *fe, CONTEXT64 *ctx,
                                void **handler_data, uint64_t *establisher, void *ctx_ptrs) {
    (void)ctx_ptrs;
    uint64_t frame = 0;
    void *data = NULL;
    void *h = virtual_unwind((int)type, base, pc, fe, ctx, &data, &frame);
    if (handler_data) *handler_data = data;
    if (establisher) *establisher = frame;
    return h;
}

WINAPI void *s_RtlPcToFileHeader(uint64_t pc, void **base_out) {
    const pe_image *img = shims_module_for(pc);
    void *b = img ? img->base : NULL;
    if (base_out) *base_out = b;
    return b;
}

// Bridge core: load + start GameAssembly.dll on first use, resolve its exports, give each
// calling thread a fake TEB, and convert the Mac paths the player passes into Windows paths.
#include "../loader/quiet_exit.h"
#include "bridge.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <unistd.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../loader/pe.h"
#include "../loader/shims.h"
#include "../loader/teb.h"

static pe_image img;
static pthread_once_t once = PTHREAD_ONCE_INIT;

// ---- diagnostics: hook a function inside UnityPlayer.dylib -----------------------------
// GLADE_HOOK=<hex offset into UnityPlayer.dylib> (from the dSYM, e.g. CachedReader::OutOfBoundsError)
// replaces that function with one that prints the call stack as UnityPlayer.dylib offsets and
// aborts. Symbolize offline: atos -o <dSYM>/Contents/Resources/DWARF/UnityPlayer.dylib -l 0 <offsets>
static uintptr_t unity_base;
// Callee-saved registers of the hooked code, captured by hook_entry before any C runs.
uintptr_t glade_hook_regs[5];
void glade_hook_entry(void);
__asm__(".globl _glade_hook_entry\n_glade_hook_entry:\n"
        "  movq %rbx, _glade_hook_regs(%rip)\n  movq %r12, _glade_hook_regs+8(%rip)\n"
        "  movq %r13, _glade_hook_regs+16(%rip)\n  movq %r14, _glade_hook_regs+24(%rip)\n"
        "  movq %r15, _glade_hook_regs+32(%rip)\n  jmp _glade_hook_hit\n");
// GLADE_HOOK_QUEUE=1 (nondevelopment player only): print the serialization command queue of the
// script object being read when the hook hits. Each command is 0x70 bytes: transfer function
// pointer, then SerializationCommandArguments (fieldName +0x08, fieldTypeName +0x10,
// metaFlags +0x28, nested command count +0x50). Nested objects' commands follow inline.
// TransferScriptingObject keeps begin/next/end at rbp-0x78/-0x70/-0x68 (call returns to +0x89d221);
// Transfer_ManagedObject keeps next at rbp-0x88 (call returns to +0x8a0504).
static void dump_serialization_queue(void) {
    uintptr_t current[16]; int depth = 0;
    uint8_t *begin = NULL, *end = NULL;
    uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
    for (int i = 0; i < 64 && fp; i++) {
        uintptr_t *next = (uintptr_t *)fp[0], ret = fp[1] - unity_base;
        if (ret == 0x8a0504 && depth < 16) current[depth++] = *(uintptr_t *)((uint8_t *)next - 0x88) - 0x70;
        if (ret == 0x89d221) {
            begin = *(uint8_t **)((uint8_t *)next - 0x78);
            end = *(uint8_t **)((uint8_t *)next - 0x68);
            if (depth < 16) current[depth++] = *(uintptr_t *)((uint8_t *)next - 0x70) - 0x70;
            break;
        }
        if (next <= fp) break;
        fp = next;
    }
    if (!begin) { fprintf(stderr, "[queue] TransferScriptingObject frame not found\n"); return; }
    fprintf(stderr, "[queue] %ld commands\n", (long)((end - begin) / 0x70));
    for (uint8_t *c = begin; c < end; c += 0x70) {
        uint8_t *a = c + 8;
        const char *name = *(const char **)(a + 0x08), *type = *(const char **)(a + 0x10);
        int marked = 0;
        for (int k = 0; k < depth; k++) if (current[k] == (uintptr_t)c) marked = 1;
        fprintf(stderr, "[queue] %4ld %s fn=%#lx flags=%#x nested=%d %s : %s\n", (long)((c - begin) / 0x70),
                marked ? "=>" : "  ", (unsigned long)(*(uintptr_t *)c - unity_base), *(uint32_t *)(a + 0x28),
                *(int32_t *)(a + 0x50), name ? name : "?", type ? type : "?");
    }
}
void glade_hook_hit(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3);
void glade_hook_hit(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    uintptr_t rbx_ = glade_hook_regs[0], r12_ = glade_hook_regs[1], r13_ = glade_hook_regs[2],
              r14_ = glade_hook_regs[3], r15_ = glade_hook_regs[4];
    void *frames[48]; int n = backtrace(frames, 48);
    fprintf(stderr, "\n[hook] hit with args %#lx %#lx %#lx %#lx; UnityPlayer.dylib offsets (newest first):\n",
            (unsigned long)a0, (unsigned long)a1, (unsigned long)a2, (unsigned long)a3);
    if (getenv("GLADE_HOOK_DUMP")) {                       // callee-saved regs, and 12 qwords at each
        uintptr_t r[5] = {rbx_, r12_, r13_, r14_, r15_};
        static const char *nm[5] = {"rbx", "r12", "r13", "r14", "r15"};
        for (int k = 0; k < 5; k++) {
            fprintf(stderr, "[hook] %s=%#lx", nm[k], (unsigned long)r[k]);
            if (r[k] > 0x100000000ul && r[k] < 0x800000000000ul && !(r[k] & 7))
                for (int i = 0; i < 12; i++) fprintf(stderr, " %#lx", (unsigned long)((uintptr_t *)r[k])[i]);
            fprintf(stderr, "\n");
        }
    }
    if (getenv("GLADE_HOOK_QUEUE")) dump_serialization_queue();
    for (int i = 0; i < n; i++) {
        Dl_info di; uintptr_t a = (uintptr_t)frames[i];
        if (dladdr(frames[i], &di) && di.dli_fname && strstr(di.dli_fname, "UnityPlayer.dylib"))
            fprintf(stderr, "[hook]   0x%lx\n", (unsigned long)(a - unity_base));
    }
    // We may have been jumped to from the middle of a function, which can defeat backtrace():
    // also walk the saved-rbp chain by hand (Unity is built with frame pointers).
    uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
    for (int i = 0; i < 40 && fp; i++) {
        uintptr_t *next = (uintptr_t *)fp[0], ret = fp[1];
        if (ret > unity_base && ret < unity_base + 0x4000000)
            fprintf(stderr, "[hook]   0x%lx\n", (unsigned long)(ret - unity_base));
        if (next <= fp) break;
        fp = next;
    }
    fflush(stderr);
    quiet_exit();
}
static void install_hook(void) {
    const char *off = getenv("GLADE_HOOK");
    if (!off) return;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "UnityPlayer.dylib")) unity_base = (uintptr_t)_dyld_get_image_header(i);
    if (!unity_base) { fprintf(stderr, "[hook] UnityPlayer.dylib not loaded\n"); return; }
    uint8_t *target = (uint8_t *)(unity_base + strtoul(off, NULL, 16));
    uintptr_t pg = (uintptr_t)target & ~(uintptr_t)(getpagesize() - 1);
    if (mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("[hook] mprotect"); return; }
    target[0] = 0x48; target[1] = 0xB8;                       // movabs rax, hook_hit
    uint64_t h = (uint64_t)(uintptr_t)glade_hook_entry; memcpy(target + 2, &h, 8);
    target[10] = 0xFF; target[11] = 0xE0;                     // jmp rax
    mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_EXEC);
    fprintf(stderr, "[hook] installed at UnityPlayer.dylib+%s\n", off);
}

// ---- Moon's serialization rules ---------------------------------------------------------------
// Moon's engine serializes fields whose type is a generic class/struct instance
// (e.g. `NamedValues<byte>`), which stock Unity only learned in 2020.1, but ONLY when the generic
// type definition carries Moon's own `[UnityEngine.SerializableGeneric]` attribute (MoonReference<T>,
// NamedValues<T>, ...). Plain [Serializable] generics such as CharacterStateWrapper<T> are skipped:
// SeinCharacter's 67 CharacterStateWrapper fields take 0 bytes in the data.
// The 2018.4 player's EmitSerializationCommandsForField accepts only VALUETYPE (0x11) and CLASS
// (0x12) as nested objects, so two patches:
//   range:   addl $-0x11,%eax ; cmpl $1,%eax ; ja   -> cmpl $4, so GENERICINST (0x15) gets through
//   generic: stock lets a GENERICINST through only if its class name matches one specific generic
//            (ExposedReference<T>). Replace that name check with a call to
//            glade_moon_generic_ok(klass): CanTransferTypeAsNestedObject && [SerializableGeneric].
#include <mach-o/getsect.h>
static void patch_one(uint8_t *text, size_t size, const uint8_t *pat, size_t n, size_t at, uint8_t val, const char *what) {
    uint8_t *hit = NULL; int count = 0;
    for (size_t i = 0; i + n <= size; i++)
        if (!memcmp(text + i, pat, n)) { hit = text + i; count++; }
    if (count != 1) { fprintf(stderr, "[bridge] serialization patch '%s': %d matches, not patched\n", what, count); return; }
    uintptr_t pg = (uintptr_t)(hit + at) & ~(uintptr_t)(getpagesize() - 1);
    if (mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("[bridge] mprotect"); return; }
    hit[at] = val;
    mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_EXEC);
    fprintf(stderr, "[bridge] serialization patch '%s' applied\n", what);
}

// our own forwarders (il2cpp_forward.c), called directly
Il2CppDomain *il2cpp_domain_get(void);
const Il2CppAssembly **il2cpp_domain_get_assemblies(const Il2CppDomain *domain, size_t *size);
const Il2CppImage *il2cpp_assembly_get_image(const Il2CppAssembly *assembly);
Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name);
bool il2cpp_class_has_attribute(Il2CppClass *klass, Il2CppClass *attr_class);
const char *il2cpp_class_get_name(Il2CppClass *klass);
static bool (*player_can_transfer_nested)(Il2CppClass *);   // the player's CanTransferTypeAsNestedObject
static Il2CppClass *serializable_generic_attr;
static bool moon_generic_ok(Il2CppClass *klass) {
    if (!player_can_transfer_nested(klass)) return false;
    if (!serializable_generic_attr) {
        size_t n = 0;
        const Il2CppAssembly **as = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
        for (size_t i = 0; i < n && !serializable_generic_attr; i++)
            serializable_generic_attr = il2cpp_class_from_name(il2cpp_assembly_get_image(as[i]), "UnityEngine", "SerializableGenericAttribute");
        if (!serializable_generic_attr) {
            fprintf(stderr, "[bridge] UnityEngine.SerializableGenericAttribute not found; no generic types serialized\n");
            return false;
        }
    }
    bool ok = il2cpp_class_has_attribute(klass, serializable_generic_attr);
    static int trace = -1;
    if (trace < 0) trace = getenv("GLADE_TRACE_GENERICS") != NULL;
    if (trace) fprintf(stderr, "[generic] %s -> %s\n", il2cpp_class_get_name(klass), ok ? "serialized" : "skipped");
    return ok;
}
static void patch_generic_check(uint8_t *text, size_t size) {
    static const uint8_t pat[] = {0x8d, 0x48, 0xef, 0x83, 0xf9, 0x02, 0x72};   // lea -0x11(%rax),%ecx; cmp $2; jb
    uint8_t *p = NULL; int count = 0;
    for (size_t i = 0; i + 0x60 <= size; i++) if (!memcmp(text + i, pat, sizeof pat)) { p = text + i; count++; }
    // +0x08 cmp $0x15; jne skip   +0x11..+0x4e the ExposedReference<T> name check
    // +0x4e mov 0x8(%r12),%rdi    +0x53 call CanTransferTypeAsNestedObject   +0x58 test %al,%al; je skip
    if (count != 1 || memcmp(p + 0x08, "\x83\xf8\x15\x0f\x85", 5) || memcmp(p + 0x20, "\x0f\x84", 2) ||
        memcmp(p + 0x46, "\x85\xc0\x0f\x85", 4) || memcmp(p + 0x4e, "\x49\x8b\x7c\x24\x08", 5) ||
        p[0x53] != 0xe8 || memcmp(p + 0x58, "\x84\xc0\x0f\x84", 4)) {
        fprintf(stderr, "[bridge] serialization patch 'generic types': code not recognised, not patched\n");
        return;
    }
    int32_t rel; memcpy(&rel, p + 0x54, 4);
    player_can_transfer_nested = (bool (*)(Il2CppClass *))(p + 0x58 + rel);
    // at +0x11:  mov 0x8(%r12),%rdi ; movabs $moon_generic_ok,%rax ; call *%rax ; jmp +0x58
    uint8_t code[22] = {0x49, 0x8b, 0x7c, 0x24, 0x08, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0, 0xe9};
    uint64_t fn = (uint64_t)(uintptr_t)moon_generic_ok; memcpy(code + 7, &fn, 8);
    int32_t back = 0x58 - (0x11 + (int32_t)sizeof code); memcpy(code + 18, &back, 4);
    uintptr_t pg = (uintptr_t)p & ~(uintptr_t)(getpagesize() - 1);
    if (mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("[bridge] mprotect"); return; }
    memcpy(p + 0x11, code, sizeof code);
    mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_EXEC);
    fprintf(stderr, "[bridge] serialization patch 'generic types' applied\n");
}
static void patch_generic_serialization(void) {
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        if (!strstr(_dyld_get_image_name(i), "UnityPlayer.dylib")) continue;
        unsigned long size = 0;
        uint8_t *text = getsectiondata((const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__text", &size);
        if (!text) return;
        static const uint8_t field[] = {0x83, 0xc0, 0xef, 0x83, 0xf8, 0x01};
        if (!getenv("GLADE_NO_GENERIC_FIELDS")) patch_one(text, size, field, sizeof field, 5, 0x04, "generic fields");
        if (!getenv("GLADE_NO_GENERIC_ELEMS")) patch_generic_check(text, size);
        return;
    }
}

// ---- player-specific data addresses ------------------------------------------------------------
// Some engine state has no exported symbol. Its address in each known Unity 2018.4.24f1 Mac player
// build, keyed by the dylib's LC_UUID (offsets from the player's dSYM).
#include <mach-o/loader.h>
#include <uuid/uuid.h>
static const struct { const char *uuid; uintptr_t graphics_caps_ptr, format_descs; } known_players[] = {
    {"724FF3F5-8CDD-36CA-8811-5D92CE470968", 0x1627ac0, 0x161ca50},   // macosx64_nondevelopment_il2cpp
};
static uintptr_t player_offset(size_t field) {
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        if (!strstr(_dyld_get_image_name(i), "UnityPlayer.dylib")) continue;
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        const struct load_command *lc = (const struct load_command *)(mh + 1);
        for (uint32_t c = 0; c < mh->ncmds; c++, lc = (const struct load_command *)((const char *)lc + lc->cmdsize)) {
            if (lc->cmd != LC_UUID) continue;
            uuid_string_t str;
            uuid_unparse_upper(((const struct uuid_command *)lc)->uuid, str);
            for (size_t k = 0; k < sizeof known_players / sizeof *known_players; k++)
                if (!strcmp(known_players[k].uuid, str))
                    return (uintptr_t)mh + *(const uintptr_t *)((const char *)&known_players[k] + field);
            fprintf(stderr, "[bridge] unknown UnityPlayer.dylib build %s: player-specific fixes skipped\n", str);
            return 0;
        }
    }
    return 0;
}

// Unity 2018.4's Metal backend leaves some formats out of its caps table that Apple GPUs support,
// so textures in them fail to create ("'R32_UInt' is not supported for Render usage"). Wisps' tiled
// light culling writes its light indices to an R32_UInt render texture from a compute shader.
// GraphicsCaps keeps a usage bitmask per GraphicsFormat at +0x11c; bit = 1 << FormatUsage.
enum { kFormatR32_UInt = 37, kFormatR32_SInt = 41, kUsageRender = 3, kUsageLoadStore = 8 };
void glade_fix_metal_format_caps(void) {
    static int done;
    if (done++) return;
    uintptr_t at = player_offset(offsetof(__typeof__(known_players[0]), graphics_caps_ptr));
    uint8_t *caps = at ? *(uint8_t **)at : NULL;
    if (!caps) return;
    uint32_t *usage = (uint32_t *)(caps + 0x11c);
    if (getenv("GLADE_TRACE_CAPS")) fprintf(stderr, "[bridge] caps %p R32_UInt usage before %#x\n", (void *)caps, usage[kFormatR32_UInt]);
    usage[kFormatR32_UInt] |= 1u << kUsageRender | 1u << kUsageLoadStore;
    // Render usage also needs a legacy RenderTextureFormat for the GraphicsFormat (GetDesc(f)+0x20),
    // and stock 2018.4 has none for R32_UInt. Moon's engine accepts it; use R32_SInt's (RInt).
    uintptr_t descs = player_offset(offsetof(__typeof__(known_players[0]), format_descs));
    if (descs) {
        int32_t *rt_u = (int32_t *)(descs + 0x38 * kFormatR32_UInt + 0x20);
        int32_t *rt_s = (int32_t *)(descs + 0x38 * kFormatR32_SInt + 0x20);
        if (getenv("GLADE_TRACE_CAPS")) fprintf(stderr, "[bridge] RT format of R32_UInt %d, R32_SInt %d\n", *rt_u, *rt_s);
        *rt_u = *rt_s;
    }
    fprintf(stderr, "[bridge] Metal caps: R32_UInt usable as a render and random-write target\n");
}

// ---- crash catcher ---------------------------------------------------------------------
// On SIGSEGV/SIGBUS/SIGILL/SIGFPE: print the faulting address and the saved-rbp call chain
// (labelled UnityPlayer.dylib+off / GameAssembly.dll+off / other) on an alternate stack (works
// for stack overflows), then exit quietly so macOS shows no crash-report window.
#include <signal.h>
#include <sys/ucontext.h>
static uintptr_t ga_base, ga_size;
static void label(uintptr_t a, char *out, size_t n) {
    if (unity_base && a >= unity_base && a < unity_base + 0x4000000) snprintf(out, n, "UnityPlayer.dylib+%#lx", (unsigned long)(a - unity_base));
    else if (ga_base && a >= ga_base && a < ga_base + ga_size) snprintf(out, n, "GameAssembly.dll+%#lx", (unsigned long)(a - ga_base));
    else { Dl_info di; if (dladdr((void *)a, &di) && di.dli_sname) snprintf(out, n, "%s(%s)", di.dli_sname, strrchr(di.dli_fname, '/') + 1);
           else snprintf(out, n, "%#lx", (unsigned long)a); }
}
static void on_crash(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    uintptr_t rip = uc->uc_mcontext->__ss.__rip, rsp = uc->uc_mcontext->__ss.__rsp, rbp = uc->uc_mcontext->__ss.__rbp;
    char l[256]; label(rip, l, sizeof l);
    fprintf(stderr, "\n[crash] signal %d at %s, fault address %p, rsp %#lx\n", sig, l, si->si_addr, (unsigned long)rsp);
    _STRUCT_X86_THREAD_STATE64 *r = &uc->uc_mcontext->__ss;
    fprintf(stderr, "[crash] rip %#llx rax %#llx rbx %#llx rcx %#llx rdx %#llx rsi %#llx rdi %#llx rbp %#llx\n"
                    "[crash] r8 %#llx r9 %#llx r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx\n",
            r->__rip, r->__rax, r->__rbx, r->__rcx, r->__rdx, r->__rsi, r->__rdi, r->__rbp,
            r->__r8, r->__r9, r->__r10, r->__r11, r->__r12, r->__r13, r->__r14, r->__r15);
    { Dl_info di; if (dladdr((void *)rip, &di) && di.dli_saddr)
        fprintf(stderr, "[crash] %s+%#lx in %s\n", di.dli_sname ? di.dli_sname : "?", (unsigned long)(rip - (uintptr_t)di.dli_saddr), di.dli_fname); }
    uintptr_t *fp = (uintptr_t *)rbp;
    for (int i = 0; i < 64 && fp && ((uintptr_t)fp & 7) == 0; i++) {
        uintptr_t ret = fp[1]; label(ret, l, sizeof l);
        fprintf(stderr, "[crash]   %s\n", l);
        uintptr_t *next = (uintptr_t *)fp[0];
        if (next <= fp || (uintptr_t)next - (uintptr_t)fp > (64 << 20)) break;
        fp = next;
    }
    // Also scan raw stack words near the fault for return addresses into the two binaries.
    uintptr_t *sp = (uintptr_t *)rsp;
    fprintf(stderr, "[crash] code addresses on the stack:\n");
    for (int i = 0, shown = 0; i < 4096 && shown < 40; i++) {
        uintptr_t v = sp[i];
        if ((unity_base && v > unity_base && v < unity_base + 0x4000000) || (ga_base && v > ga_base && v < ga_base + ga_size)) {
            label(v, l, sizeof l); fprintf(stderr, "[crash]   [rsp+%#x] %s\n", i * 8, l); shown++;
        }
    }
    fflush(stderr);
    _exit(128 + sig);
}
static void install_crash_catcher(void) {
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "UnityPlayer.dylib")) unity_base = (uintptr_t)_dyld_get_image_header(i);
    static char altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack, .ss_flags = 0};
    sigaltstack(&ss, NULL);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
    for (int i = 0; i < 4; i++) sigaction(sigs[i], &sa, NULL);
    // sigaltstack is per thread: this covers the thread that loads the DLL (the main thread).
}

static void start_dll(void) {
    install_hook();
    patch_generic_serialization();
    char path[PATH_MAX];
    const char *env = getenv("GLADE_GAMEASSEMBLY_DLL");
    if (env) snprintf(path, sizeof path, "%s", env);
    else {
        // Default: GameAssembly.dll next to this dylib.
        Dl_info info; dladdr((void *)start_dll, &info);
        char self[PATH_MAX]; snprintf(self, sizeof self, "%s", info.dli_fname);
        snprintf(path, sizeof path, "%s/GameAssembly.dll", dirname(self));
    }
    fprintf(stderr, "[bridge] loading %s\n", path);
    if (pe_load(path, win32_shims, &img)) { fprintf(stderr, "[bridge] failed to load the DLL\n"); quiet_exit(); }
    shims_set_module(&img, path);
    ga_base = (uintptr_t)img.base; ga_size = img.size;
    if (!getenv("GLADE_NO_CRASH_CATCHER")) install_crash_catcher();
    teb_init_process(&img);
    teb_run_tls_callbacks(1);
    typedef int (WINAPI *dllmain_fn)(void *, uint32_t, void *);
    int ok = ((dllmain_fn)(img.base + img.entry_rva))(img.base, 1, NULL);
    teb_mark_process_ready();
    fprintf(stderr, "[bridge] DllMain returned %d\n", ok);
}

void *bridge_resolve(const char *name) {
    pthread_once(&once, start_dll);
    void *p = pe_export(&img, name);
    if (!p) { fprintf(stderr, "[bridge] GameAssembly.dll has no export %s\n", name); quiet_exit(); }
    return p;
}

void bridge_enter(void) { teb_current(); }
// GLADE_TRACE_IL2CPP=1 logs each il2cpp API call the player makes, by name (to compare runs).
void bridge_trace(const char *name) {
    static int on = -1;
    if (on < 0) on = getenv("GLADE_TRACE_IL2CPP") != NULL;
    if (on) fprintf(stderr, "[il2cpp] %s\n", name);
}

// ---- paths: the Mac player passes POSIX paths; the Windows code wants Z:\ paths --------
static char *win_path(const char *mac) {
    if (!mac) return NULL;
    size_t n = strlen(mac);
    char *w = malloc(n + 3);
    if (mac[0] == '/') { w[0] = 'Z'; w[1] = ':'; memcpy(w + 2, mac, n + 1); }
    else memcpy(w, mac, n + 1);
    for (char *c = w; *c; c++) if (*c == '/') *c = '\\';
    return w;   // kept alive: il2cpp may store the pointer
}

#define PATH_API(fn)                                                         \
    BRIDGE_EXPORT void fn(const char *path) {                                \
        static void (WINAPI *fp)(const char *);                              \
        if (!fp) fp = bridge_resolve(#fn);                                   \
        bridge_enter();                                                      \
        char *w = win_path(path);                                            \
        fprintf(stderr, "[bridge] " #fn "(%s)\n", w ? w : "(null)");         \
        fp(w);                                                               \
    }
PATH_API(il2cpp_set_config_dir)
PATH_API(il2cpp_set_data_dir)
PATH_API(il2cpp_set_temp_dir)
PATH_API(il2cpp_set_config)

BRIDGE_EXPORT void il2cpp_set_commandline_arguments(int argc, const char *const argv[], const char *basedir) {
    static void (WINAPI *fp)(int, const char *const[], const char *);
    if (!fp) fp = bridge_resolve("il2cpp_set_commandline_arguments");
    bridge_enter();
    const char **wargv = calloc((size_t)argc + 1, sizeof *wargv);
    for (int i = 0; i < argc; i++) wargv[i] = argv[i] && argv[i][0] == '/' ? win_path(argv[i]) : argv[i];
    fp(argc, wargv, win_path(basedir));
}

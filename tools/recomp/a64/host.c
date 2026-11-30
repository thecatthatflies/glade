// The game's player on arm64 (roadmap step 5, stage 4): what the app's own main executable does
// (main -> PlayerMain), with UnityPlayer.dylib's lifted code instead of its x86 code. Loads the
// image (xload.c), registers its lifted tables, sets up its Objective-C, runs its static
// initializers and calls PlayerMain. Lives in Contents/MacOS so the bundle (and the game's data)
// is found as for the original executable.
#include <crt_externs.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <strings.h>
#include <unistd.h>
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

extern uint64_t rt_watch[16];
extern unsigned rt_nwatch;
extern void (*rt_watcher)(cpu_t *, unsigned, int);
enum { WATCH_GA = 1000 };
static unsigned watch_idx[16];
static void watcher(cpu_t *c, unsigned which, int after);
static void *peek_thread(void *arg) {
    uint64_t at = *(uint64_t *)arg;
    for (int i = 0;; i++) {
        sleep(2);
        uint64_t k = *(volatile uint64_t *)(uintptr_t)at, sf = k ? *(volatile uint64_t *)(uintptr_t)(k + 0xb8) : 0;
        if (!sf) { fprintf(stderr, "[peek] %ds: class not set up yet\n", 2 * i); continue; }
        const uint8_t *b = (const uint8_t *)(uintptr_t)sf;
        fprintf(stderr, "[peek] %ds:", 2 * i);
        for (int j = 0; j < 16; j++) fprintf(stderr, " %02x", b[j]);
        fprintf(stderr, "\n");
    }
    return NULL;
}
// The Wwise plug-in DLLs (tools/recomp/akrun.py): mapped by the bridge's PE loader after
// GameAssembly.dll, at the same preferred base, so which DLL a mapping holds is found out on the
// first call into it, by its PE header's time stamp and size.
typedef struct { const char *name; uint32_t stamp, size; const lifted_entry *table; const unsigned *count; uint64_t *slide; } ak_image;
extern const ak_image ak_images[] __attribute__((weak));
extern const unsigned ak_image_count __attribute__((weak));
static struct { uint64_t base, size; int done; } late[32];
static unsigned nlate;
static pthread_mutex_t late_lock = PTHREAD_MUTEX_INITIALIZER;
static void intercept_crt(uint64_t base);
static int late_image(uint64_t target) {
    int found = 0;
    pthread_mutex_lock(&late_lock);
    for (unsigned i = 0; i < nlate; i++) {
        if (late[i].done || target - late[i].base >= late[i].size) continue;
        const uint8_t *b = (const uint8_t *)(uintptr_t)late[i].base;
        uint32_t lfanew = *(const uint32_t *)(b + 0x3c), stamp = *(const uint32_t *)(b + lfanew + 8);
        // The DLL's own name, from its export directory (plug-ins built together share a time
        // stamp and can share a size): data directory 0 of the PE32+ optional header.
        uint32_t exp = *(const uint32_t *)(b + lfanew + 24 + 112);
        const char *dll = exp ? (const char *)(b + *(const uint32_t *)(b + exp + 12)) : "";
        for (unsigned k = 0; &ak_image_count && k < ak_image_count; k++)
            if (ak_images[k].stamp == stamp && ak_images[k].size == late[i].size && !strcasecmp(ak_images[k].name, dll)) {
                *ak_images[k].slide = late[i].base - pe_preferred;
                rt_add_image(*ak_images[k].slide, ak_images[k].table, *ak_images[k].count, NULL);
                intercept_crt(late[i].base);
                fprintf(stderr, "[host] %s at %#llx: %u lifted functions\n", ak_images[k].name,
                        (unsigned long long)late[i].base, *ak_images[k].count);
                found = 1;
                break;
            }
        late[i].done = 1;                    // (a DLL with no lifted code: nothing more to do)
    }
    pthread_mutex_unlock(&late_lock);
    return found;
}
// The same CRT routines in a plug-in DLL, found by their first bytes in its code sections.
static void n_memset(cpu_t *c) {
    memset((void *)(uintptr_t)c->gpr[RCX], (int)(c->gpr[RDX] & 0xff), (size_t)c->gpr[R8]);
    c->gpr[RAX] = c->gpr[RCX];
    c->gpr[RSP] += 8;
}
static void n_memmove(cpu_t *c) {
    memmove((void *)(uintptr_t)c->gpr[RCX], (const void *)(uintptr_t)c->gpr[RDX], (size_t)c->gpr[R8]);
    c->gpr[RAX] = c->gpr[RCX];
    c->gpr[RSP] += 8;
}
static void intercept_crt(uint64_t base) {
    const uint8_t *b = (const uint8_t *)(uintptr_t)base;
    uint32_t pe = *(const uint32_t *)(b + 0x3c);
    unsigned nsec = *(const uint16_t *)(b + pe + 6), opt = *(const uint16_t *)(b + pe + 20);
    for (unsigned i = 0; i < nsec; i++) {
        const uint8_t *sh = b + pe + 24 + opt + 40 * i;
        uint32_t vsize = *(const uint32_t *)(sh + 8), rva = *(const uint32_t *)(sh + 12), flags = *(const uint32_t *)(sh + 36);
        if (!(flags & 0x20000000)) continue;                     // IMAGE_SCN_MEM_EXECUTE
        for (uint32_t o = rva; o + 16 <= rva + vsize; o += 16) {  // (functions are 16-byte aligned)
            if (!memcmp(b + o, sig_memset, 16)) a64_intercept(base + o, n_memset);
            else if (!memcmp(b + o, sig_memmove, 16)) a64_intercept(base + o, n_memmove);
        }
    }
}
static void pe_mapped(uint64_t base, uint64_t size) {
    static int once;                         // the first is GameAssembly.dll, then plug-in DLLs
    if (once++) {
        pthread_mutex_lock(&late_lock);
        if (nlate < 32) late[nlate].base = base, late[nlate].size = size, late[nlate++].done = 0;
        pthread_mutex_unlock(&late_lock);
        return;
    }
    ga_slide = base - pe_preferred;
    if (g_lifted_table) rt_add_image(ga_slide, g_lifted_table, g_lifted_count, NULL);
    if (gx_lifted_table) rt_add_image(ga_slide, gx_lifted_table, gx_lifted_count, NULL);
    a64_intercept(base + RVA_MEMSET, w_memset);
    a64_intercept(base + RVA_MEMMOVE, w_memmove);
    fprintf(stderr, "[host] GameAssembly.dll at %#llx (slide %#llx)\n", (unsigned long long)base, (unsigned long long)ga_slide);
    // GLADE_A64_PEEK=<va>: debugging, every 2 s log the first 16 bytes of the static fields of the
    // IL2CPP class whose pointer GameAssembly.dll keeps at va (klass->static_fields at +0xb8).
    if (getenv("GLADE_A64_PEEK")) {
        static uint64_t peek;
        peek = strtoull(getenv("GLADE_A64_PEEK"), NULL, 16) + ga_slide;
        pthread_t t;
        pthread_create(&t, NULL, peek_thread, &peek);
    }
    // GLADE_A64_WATCH_GA=<va>[,<va>...]: debugging, log calls to these GameAssembly.dll functions
    // (preferred-base addresses, as Il2CppDumper lists them) with the class of their first two arguments.
    const char *w = getenv("GLADE_A64_WATCH_GA");
    for (; w && *w && rt_nwatch < 16; w = strchr(w, ',') ? strchr(w, ',') + 1 : NULL) {
        watch_idx[rt_nwatch] = WATCH_GA;
        rt_watch[rt_nwatch++] = strtoull(w, NULL, 16) + ga_slide;
        rt_watcher = watcher;
    }
}
static void find_pe(const char *macos_dir) {
    extern uint64_t a64_pe_preferred;
    extern void (*a64_pe_mapped)(uint64_t, uint64_t);
    extern int (*a64_late_image)(uint64_t);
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
    a64_late_image = late_image;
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

static int readable(uint64_t a, size_t n);
static const char *cstr(uint64_t p);
static x_image bridge;
static const char *watch_names[] = {"_il2cpp_class_from_name", "_il2cpp_runtime_object_init_exception", "_il2cpp_object_new",
                                    "_il2cpp_class_get_name", "_il2cpp_class_get_flags", "_il2cpp_class_is_interface",
                                    "_il2cpp_class_is_abstract", "_il2cpp_class_has_attribute", "_il2cpp_type_get_type",
                                    "_il2cpp_class_is_valuetype", "_il2cpp_class_is_enum", "_il2cpp_field_get_name",
                                    "_il2cpp_class_is_subclass_of"};
static const char *klass_name(uint64_t k) {
    static char buf[160];
    const char *n = k && readable(k + 0x10, 16) ? cstr(*(const uint64_t *)(uintptr_t)(k + 0x10)) : NULL;
    const char *ns = k && readable(k + 0x18, 8) ? cstr(*(const uint64_t *)(uintptr_t)(k + 0x18)) : NULL;
    snprintf(buf, sizeof buf, "%s%s%s", ns ? ns : "", ns && *ns ? "." : "", n ? n : "?");
    return buf;
}
static void watcher(cpu_t *c, unsigned which, int after) {
    switch (watch_idx[which]) {
    case WATCH_GA: {
        uint64_t a0 = c->gpr[RCX], a1 = c->gpr[RDX];
        if (!after) fprintf(stderr, "[watch] ga %#llx(%s, %s; rdx %#llx r8 %#llx) from %#llx\n", (unsigned long long)(rt_watch[which] - ga_slide),
                            readable(a0, 8) ? klass_name(*(const uint64_t *)(uintptr_t)a0) : "-",
                            readable(a1, 8) ? klass_name(*(const uint64_t *)(uintptr_t)a1) : "-",
                            (unsigned long long)a1, (unsigned long long)c->gpr[R8],
                            (unsigned long long)(*(const uint64_t *)(uintptr_t)c->gpr[RSP] - ga_slide));
        break;
    }
    case 0: if (!after) fprintf(stderr, "[watch] class_from_name(%s, %s)", cstr(c->gpr[RSI]) ? cstr(c->gpr[RSI]) : "", cstr(c->gpr[RDX]) ? cstr(c->gpr[RDX]) : "?");
            else fprintf(stderr, " -> %#llx %s\n", (unsigned long long)c->gpr[RAX], c->gpr[RAX] ? klass_name(c->gpr[RAX]) : ""); break;
    case 1: if (!after) fprintf(stderr, "[watch] object_init(%s)\n", klass_name(readable(c->gpr[RDI], 8) ? *(const uint64_t *)(uintptr_t)c->gpr[RDI] : 0)); break;
    case 2: if (!after) fprintf(stderr, "[watch] object_new(%s)\n", klass_name(c->gpr[RDI])); break;
    case 11:
        if (after) fprintf(stderr, "[watch] field %s\n", cstr(c->gpr[RAX]) ? cstr(c->gpr[RAX]) : "?"); break;
    case 8:
        if (!after) fprintf(stderr, "[watch] type_get_type("); else fprintf(stderr, ") -> %#llx\n", (unsigned long long)c->gpr[RAX]); break;
    default:                                  // f(klass, ...) -> rax
        if (!after) fprintf(stderr, "[watch] %s(%s", watch_names[watch_idx[which]] + 8, klass_name(c->gpr[RDI]));
        else fprintf(stderr, ") -> %#llx\n", (unsigned long long)c->gpr[RAX]);
        break;
    }
}
static int g_argc;
static char **g_argv;
static void open_bridge(void) {              // what dyld does when Unity dlopens the bridge
    static int done;
    if (done || !bridge.base) return;
    done = 1;
    a64_objc_setup(&bridge);
    run_initializers(&bridge, g_argc, g_argv);
}

// A native crash report for the arm64 player: the fault, the registers, and for each register that
// points at something that looks like an IL2CPP object, its class name (klass->name at +0x10,
// namespace at +0x18). The x86 images' own handlers aren't installed (thunk.c).
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <sys/ucontext.h>
static x_image *bridge_img;
static int readable(uint64_t a, size_t n) {
    mach_vm_address_t addr = a;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    if (a < 0x10000 || mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj)) return 0;
    return addr <= a && a + n <= addr + size && (info.protection & VM_PROT_READ);
}
static const char *cstr(uint64_t p) {
    if (!readable(p, 1)) return NULL;
    for (int i = 0; i < 80; i++) { if (!readable(p + i, 1)) return NULL; char ch = *(const char *)(uintptr_t)(p + i); if (!ch) return i ? (const char *)(uintptr_t)p : NULL; if (ch < 32 || ch > 126) return NULL; }
    return NULL;
}
static void crash(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    fprintf(stderr, "[host] signal %d at pc %#llx, address %p\n", sig, (unsigned long long)uc->uc_mcontext->__ss.__pc, si->si_addr);
    static int depth;
    if (depth++) _exit(128 + sig);           // a fault in here: stop
    {
        Dl_info di;
        uint64_t pcs[2] = {uc->uc_mcontext->__ss.__pc, uc->uc_mcontext->__ss.__lr};
        for (int i = 0; i < 2; i++)
            if (dladdr((void *)(uintptr_t)pcs[i], &di) && di.dli_sname)
                fprintf(stderr, "  %s %s+%#llx (%s)\n", i ? "lr" : "pc", di.dli_sname, (unsigned long long)(pcs[i] - (uint64_t)(uintptr_t)di.dli_saddr), strrchr(di.dli_fname, '/') + 1);
        void *bt[24];
        int n = backtrace(bt, 24);
        backtrace_symbols_fd(bt, n, 2);
    }
    for (int i = 0; i < 29; i++) {
        uint64_t v = uc->uc_mcontext->__ss.__x[i];
        const char *cls = NULL, *ns = NULL;
        if (readable(v, 8)) {
            uint64_t k = *(const uint64_t *)(uintptr_t)v;
            if (readable(k + 0x10, 16)) { cls = cstr(*(const uint64_t *)(uintptr_t)(k + 0x10)); ns = cstr(*(const uint64_t *)(uintptr_t)(k + 0x18)); }
            if (!cls && readable(v + 0x10, 16)) { cls = cstr(*(const uint64_t *)(uintptr_t)(v + 0x10)); ns = cstr(*(const uint64_t *)(uintptr_t)(v + 0x18)); if (cls) ns = ns ? ns : "", cls = cls; }
        }
        fprintf(stderr, "  x%-2d %#18llx%s%s%s%s\n", i, (unsigned long long)v, cls ? "  " : "", ns ? ns : "", ns && *ns ? "." : "", cls ? cls : "");
    }
    if (getenv("GLADE_A64_SLOTS") && a64_main_image && bridge_img) {   // where Unity keeps some il2cpp API pointers
        static const char *names[] = {"_il2cpp_type_get_type", "_il2cpp_class_get_flags", "_il2cpp_class_is_subclass_of",
                                      "_il2cpp_class_is_enum", "_il2cpp_class_is_valuetype", "_il2cpp_class_get_type"};
        for (unsigned n = 0; n < sizeof names / sizeof *names; n++) {
            uint64_t want = x_symbol(bridge_img, names[n]);
            for (uint64_t a = a64_main_image->base + 0x1529000; a < a64_main_image->base + a64_main_image->size; a += 8)
                if (*(const uint64_t *)(uintptr_t)a == want) fprintf(stderr, "[slots] %s at UnityPlayer+%#llx\n", names[n], (unsigned long long)(a - a64_main_image->base));
        }
    }
    signal(sig, SIG_DFL);
}
static void install_crash_report(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    static uint8_t altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    sigaltstack(&ss, NULL);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGTRAP, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
}

int main(int argc, char **argv) {
    a64_x86_fp = getenv("GLADE_A64_AH") != NULL;
    if (a64_x86_fp) { uint64_t cr; __asm__ volatile("mrs %0, fpcr" : "=r"(cr)); __asm__ volatile("msr fpcr, %0" :: "r"(cr | 2)); }
    install_crash_report();
    g_argc = argc, g_argv = argv;
    // The game's Windows plugins: Wwise's are lifted (akrun.py) when ak_images is linked in, and
    // the bridge loads them for real; without it they get stand-ins (loader/plugins.c).
    if (!&ak_image_count || !ak_image_count || getenv("GLADE_A64_NO_WWISE")) setenv("GLADE_NO_REAL_PLUGINS", "1", 0);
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
            bridge_img = &bridge;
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
    if (getenv("GLADE_A64_WATCH") && bridge.base) {         // log some il2cpp API calls
        extern uint64_t rt_watch[16];
        extern unsigned rt_nwatch;
        extern void (*rt_watcher)(cpu_t *, unsigned, int);
        for (unsigned i = 0; i < sizeof watch_names / sizeof *watch_names; i++)
            if ((rt_watch[rt_nwatch] = x_symbol(&bridge, watch_names[i]))) watch_idx[rt_nwatch++] = i;
        rt_watcher = watcher;
    }

    if (getenv("GLADE_A64_TRACE_BLOCKS"))
        fprintf(stderr, "[block] global block isa in Unity %#llx, native %p (data import, a function marker?)\n",
                (unsigned long long)*(uint64_t *)(uintptr_t)(img.base + 0x1551DB0), dlsym(RTLD_DEFAULT, "_NSConcreteGlobalBlock"));
    a64_objc_setup(&img);
    run_initializers(&img, argc, argv);     // as dyld runs them: (argc, argv, envp, apple)

    uint64_t player_main = x_symbol(&img, "__Z10PlayerMainiPPKc");
    if (!player_main) { fprintf(stderr, "[host] no PlayerMain\n"); return 2; }
    fprintf(stderr, "[host] PlayerMain\n");
    uint64_t args[2] = {(uint64_t)argc, (uint64_t)(uintptr_t)argv};
    return (int)lcall(player_main, args, 2);
}

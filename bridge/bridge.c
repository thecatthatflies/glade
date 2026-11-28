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
// WISPS_HOOK=<hex offset into UnityPlayer.dylib> (from the dSYM, e.g. CachedReader::OutOfBoundsError)
// replaces that function with one that prints the call stack as UnityPlayer.dylib offsets and
// aborts. Symbolize offline: atos -o <dSYM>/Contents/Resources/DWARF/UnityPlayer.dylib -l 0 <offsets>
static uintptr_t unity_base;
static void hook_hit(uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    void *frames[48]; int n = backtrace(frames, 48);
    fprintf(stderr, "\n[hook] hit with args %#lx %#lx %#lx %#lx; UnityPlayer.dylib offsets (newest first):\n",
            (unsigned long)a0, (unsigned long)a1, (unsigned long)a2, (unsigned long)a3);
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
    const char *off = getenv("WISPS_HOOK");
    if (!off) return;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "UnityPlayer.dylib")) unity_base = (uintptr_t)_dyld_get_image_header(i);
    if (!unity_base) { fprintf(stderr, "[hook] UnityPlayer.dylib not loaded\n"); return; }
    uint8_t *target = (uint8_t *)(unity_base + strtoul(off, NULL, 16));
    uintptr_t pg = (uintptr_t)target & ~(uintptr_t)(getpagesize() - 1);
    if (mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_WRITE | PROT_EXEC)) { perror("[hook] mprotect"); return; }
    target[0] = 0x48; target[1] = 0xB8;                       // movabs rax, hook_hit
    uint64_t h = (uint64_t)(uintptr_t)hook_hit; memcpy(target + 2, &h, 8);
    target[10] = 0xFF; target[11] = 0xE0;                     // jmp rax
    mprotect((void *)pg, getpagesize() * 2, PROT_READ | PROT_EXEC);
    fprintf(stderr, "[hook] installed at UnityPlayer.dylib+%s\n", off);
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
    char path[PATH_MAX];
    const char *env = getenv("WISPS_GAMEASSEMBLY_DLL");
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
    if (!getenv("WISPS_NO_CRASH_CATCHER")) install_crash_catcher();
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

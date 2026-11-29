// Hand-written bridge functions: everything where the Mac player hands the Windows code a
// function pointer to call back (memory allocator, logging, plugin lookup, engine icalls...).
// Mac function pointers use the SysV convention, so each is wrapped in an ms_abi function.
#include "../loader/quiet_exit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bridge.h"

// ---- memory callbacks (Unity routes IL2CPP allocations through its own allocator) -------
static Il2CppMemoryCallbacks mac_mem;
static WINAPI void *w_malloc(size_t n) { return mac_mem.malloc_func(n); }
static WINAPI void *w_aligned_malloc(size_t n, size_t a) { return mac_mem.aligned_malloc_func(n, a); }
static WINAPI void w_free(void *p) { mac_mem.free_func(p); }
static WINAPI void w_aligned_free(void *p) { mac_mem.aligned_free_func(p); }
static WINAPI void *w_calloc(size_t n, size_t s) { return mac_mem.calloc_func(n, s); }
static WINAPI void *w_realloc(void *p, size_t n) { return mac_mem.realloc_func(p, n); }
static WINAPI void *w_aligned_realloc(void *p, size_t n, size_t a) { return mac_mem.aligned_realloc_func(p, n, a); }
typedef struct {   // same layout, ms_abi members
    WINAPI void *(*malloc_func)(size_t);
    WINAPI void *(*aligned_malloc_func)(size_t, size_t);
    WINAPI void (*free_func)(void *);
    WINAPI void (*aligned_free_func)(void *);
    WINAPI void *(*calloc_func)(size_t, size_t);
    WINAPI void *(*realloc_func)(void *, size_t);
    WINAPI void *(*aligned_realloc_func)(void *, size_t, size_t);
} win_mem_callbacks;
static win_mem_callbacks win_mem = {w_malloc, w_aligned_malloc, w_free, w_aligned_free, w_calloc, w_realloc, w_aligned_realloc};

BRIDGE_EXPORT void il2cpp_set_memory_callbacks(Il2CppMemoryCallbacks *cb) {
    static void (WINAPI *fp)(win_mem_callbacks *);
    if (!fp) fp = bridge_resolve("il2cpp_set_memory_callbacks");
    bridge_enter();
    mac_mem = *cb;
    fp(&win_mem);
}

// ---- engine icalls ------------------------------------------------------------------
// Overrides: engine calls whose Mac answer would make the game take a non-PC path.
// Application.platform -> WindowsPlayer (2), so the desktop PC code paths and options run
// exactly as on Windows (the game was only ever built for Windows and consoles).
static WINAPI int32_t ov_platform(void) { return 2; }   // RuntimePlatform.WindowsPlayer
static const struct { const char *name; void *fn; } icall_overrides[] = {
    {"UnityEngine.Application::get_platform", (void *)ov_platform},
    {0},
};
extern void *icall_targets[], *icall_thunks[];
extern const int icall_thunk_count;
static int icall_count;
typedef struct { const char *name; void *mac; void *thunk; } icall_entry;
static icall_entry *icalls;

typedef struct { const char *name; void *thunk; void **target; } typed_icall;
extern const typed_icall typed_icalls[];      // typed_icalls.c: float/double-exact thunks
void moon_register_icalls(void (WINAPI *add)(const char *, void *));
void *moon_wrap_icall(const char *name, void *mac_fn);

BRIDGE_EXPORT void il2cpp_add_internal_call(const char *name, Il2CppMethodPointer method) {
    static void (WINAPI *fp)(const char *, void *);
    if (!fp) {
        fp = bridge_resolve("il2cpp_add_internal_call");
        bridge_enter();
        moon_register_icalls(fp);              // Moon Studios' engine API (moon_icalls.c)
    }
    bridge_enter();
    if (icall_count >= icall_thunk_count) { fprintf(stderr, "[bridge] out of icall thunks\n"); quiet_exit(); }
    for (int k = 0; icall_overrides[k].name; k++)
        if (!strcmp(name, icall_overrides[k].name)) {
            fprintf(stderr, "[bridge] override %s\n", name);
            fp(name, icall_overrides[k].fn);
            return;
        }
    int i = icall_count++;
    icall_targets[i] = (void *)method;
    if (!icalls) icalls = calloc((size_t)icall_thunk_count, sizeof *icalls);
    void *thunk = icall_thunks[i];
    for (int k = 0; typed_icalls[k].name; k++)          // float/double arguments: exact thunk
        if (!strcmp(name, typed_icalls[k].name)) { *typed_icalls[k].target = (void *)method; thunk = typed_icalls[k].thunk; break; }
    void *wrapped = moon_wrap_icall(name, (void *)method);
    if (wrapped) thunk = wrapped;
    icalls[i] = (icall_entry){strdup(name), (void *)method, thunk};
    fp(icalls[i].name, thunk);
    static FILE *log; static int checked;
    if (!checked) { checked = 1; const char *p = getenv("GLADE_ICALL_LOG"); if (p) log = fopen(p, "w"); }
    if (log) { fprintf(log, "%s\n", name); fflush(log); }
    if (icall_count % 2000 == 0) fprintf(stderr, "[bridge] %d engine icalls registered\n", icall_count);
}
BRIDGE_EXPORT Il2CppMethodPointer il2cpp_resolve_icall(const char *name) {
    // The player wants a Mac-callable pointer: hand back what it registered.
    for (int i = 0; i < icall_count; i++)
        if (!strcmp(icalls[i].name, name)) return (Il2CppMethodPointer)icalls[i].mac;
    fprintf(stderr, "[bridge] il2cpp_resolve_icall(%s): not registered from the Mac side\n", name);
    return NULL;
}
int bridge_icall_count(void) { return icall_count; }
// The Mac (SysV) function the player registered under `name`, or NULL.
void *bridge_mac_icall(const char *name) {
    for (int i = 0; i < icall_count; i++)
        if (!strcmp(icalls[i].name, name)) return icalls[i].mac;
    return NULL;
}

// ---- logging and plugin lookup ------------------------------------------------------
static Il2CppLogCallback mac_log;
static WINAPI void w_log(const char *msg) { if (mac_log) mac_log(msg); else fprintf(stderr, "[il2cpp] %s\n", msg); }
BRIDGE_EXPORT void il2cpp_register_log_callback(Il2CppLogCallback cb) {
    static void (WINAPI *fp)(void *);
    if (!fp) fp = bridge_resolve("il2cpp_register_log_callback");
    bridge_enter();
    mac_log = cb;
    fp((void *)w_log);
}

// On Windows the plugin callback takes and returns UTF-16 (wchar_t) strings; on Mac, char.
typedef const char *(*mac_find_plugin)(const char *);
static mac_find_plugin mac_plugin_cb;
static __thread uint16_t plugin_result[1024];
static WINAPI const uint16_t *w_find_plugin(const uint16_t *name) {
    char n[512]; size_t i = 0;
    for (; name[i] && i < sizeof n - 1; i++) n[i] = (char)name[i];
    n[i] = 0;
    const char *r = mac_plugin_cb ? mac_plugin_cb(n) : n;
    fprintf(stderr, "[bridge] find plugin %s -> %s\n", n, r ? r : "(null)");
    if (!r) return name;
    for (i = 0; r[i] && i < 1023; i++) plugin_result[i] = (uint8_t)r[i];
    plugin_result[i] = 0;
    return plugin_result;
}
BRIDGE_EXPORT void il2cpp_set_find_plugin_callback(Il2CppSetFindPlugInCallback cb) {
    static void (WINAPI *fp)(void *);
    if (!fp) fp = bridge_resolve("il2cpp_set_find_plugin_callback");
    bridge_enter();
    mac_plugin_cb = (mac_find_plugin)cb;
    fp((void *)w_find_plugin);
}

// ---- GC liveness (used by Unity's memory profiler / Resources.UnloadUnusedAssets) ----
static il2cpp_register_object_callback mac_reg;
static il2cpp_WorldChangedCallback mac_started, mac_stopped;
static WINAPI void w_reg(Il2CppObject **arr, int size, void *ud) { mac_reg(arr, size, ud); }
static WINAPI void w_started(void) { if (mac_started) mac_started(); }
static WINAPI void w_stopped(void) { if (mac_stopped) mac_stopped(); }
BRIDGE_EXPORT void *il2cpp_unity_liveness_calculation_begin(Il2CppClass *filter, int max, il2cpp_register_object_callback cb,
                                                            void *ud, il2cpp_WorldChangedCallback on_start, il2cpp_WorldChangedCallback on_stop) {
    static void *(WINAPI *fp)(Il2CppClass *, int, void *, void *, void *, void *);
    if (!fp) fp = bridge_resolve("il2cpp_unity_liveness_calculation_begin");
    bridge_enter();
    mac_reg = cb; mac_started = on_start; mac_stopped = on_stop;
    return fp(filter, max, (void *)w_reg, ud, (void *)w_started, (void *)w_stopped);
}

// ---- stack walking ------------------------------------------------------------------
typedef struct { Il2CppFrameWalkFunc fn; void *ud; } walk_ctx;
static WINAPI void w_walk(const Il2CppStackFrameInfo *info, void *ud) { walk_ctx *c = ud; c->fn(info, c->ud); }
BRIDGE_EXPORT void il2cpp_current_thread_walk_frame_stack(Il2CppFrameWalkFunc fn, void *ud) {
    static void (WINAPI *fp)(void *, void *);
    if (!fp) fp = bridge_resolve("il2cpp_current_thread_walk_frame_stack");
    bridge_enter();
    walk_ctx c = {fn, ud}; fp((void *)w_walk, &c);
}
BRIDGE_EXPORT void il2cpp_thread_walk_frame_stack(Il2CppThread *t, Il2CppFrameWalkFunc fn, void *ud) {
    static void (WINAPI *fp)(Il2CppThread *, void *, void *);
    if (!fp) fp = bridge_resolve("il2cpp_thread_walk_frame_stack");
    bridge_enter();
    walk_ctx c = {fn, ud}; fp(t, (void *)w_walk, &c);
}

// ---- not bridged: profiler hooks and the TLS (HTTPS) interface ----------------------
// A release player doesn't install the profiler; UnityTLS is only for HTTPS from C#.
BRIDGE_EXPORT void il2cpp_profiler_install(Il2CppProfiler *p, Il2CppProfileFunc f) { (void)p; (void)f; }
BRIDGE_EXPORT void il2cpp_profiler_install_enter_leave(Il2CppProfileMethodFunc a, Il2CppProfileMethodFunc b) { (void)a; (void)b; }
BRIDGE_EXPORT void il2cpp_profiler_install_allocation(Il2CppProfileAllocFunc f) { (void)f; }
BRIDGE_EXPORT void il2cpp_profiler_install_gc(Il2CppProfileGCFunc f, Il2CppProfileGCResizeFunc g) { (void)f; (void)g; }
BRIDGE_EXPORT void il2cpp_profiler_install_fileio(Il2CppProfileFileIOFunc f) { (void)f; }
BRIDGE_EXPORT void il2cpp_profiler_install_thread(Il2CppProfileThreadFunc a, Il2CppProfileThreadFunc b) { (void)a; (void)b; }
BRIDGE_EXPORT void il2cpp_unity_install_unitytls_interface(const void *tls) { (void)tls; }

// ---- class lookups ---------------------------------------------------------------------------
// Handwritten so misses can be traced: GLADE_TRACE_CLASS_MISSES=1 logs every namespace.name the
// player asks for and the DLL doesn't have (how MonoScripts are resolved to classes).
const char *il2cpp_image_get_name(const Il2CppImage *image);
BRIDGE_EXPORT Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name) {
    static Il2CppClass *(WINAPI *fp)(const Il2CppImage *, const char *, const char *);
    static int trace = -1;
    if (!fp) fp = bridge_resolve("il2cpp_class_from_name");
    bridge_enter();
    Il2CppClass *k = fp(image, namespaze, name);
    if (trace < 0) trace = getenv("GLADE_TRACE_CLASS_MISSES") != NULL;
    if (!k && trace)
        fprintf(stderr, "[class] miss %s: %s%s%s\n", image ? il2cpp_image_get_name(image) : "?",
                namespaze ? namespaze : "", namespaze && *namespaze ? "." : "", name ? name : "?");
    return k;
}

// ---- icall signatures from the game's own metadata (installer, first run) -------------------
// GLADE_ICALL_SIGS=<file>: for every icall the player registered, the managed method it binds to
// (found through the IL2CPP API, the [MethodImpl(InternalCall)] method of that name) and the
// register class of each parameter, for bridge/gen_typed_icalls.py. This is what the
// installer uses instead of a decompiler dump: one headless run, then the thunks are generated.
// Line format: name <TAB> static(0|1) <TAB> return kind <TAB> parameter kinds (comma separated),
// kinds: I integer/pointer, F float, D double, S struct by value, V void.
const Il2CppAssembly **il2cpp_domain_get_assemblies(const Il2CppDomain *domain, size_t *size);
Il2CppDomain *il2cpp_domain_get(void);
const Il2CppImage *il2cpp_assembly_get_image(const Il2CppAssembly *assembly);
Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name);
Il2CppClass *il2cpp_class_get_nested_types(Il2CppClass *klass, void **iter);
const char *il2cpp_class_get_name(Il2CppClass *klass);
const MethodInfo *il2cpp_class_get_methods(Il2CppClass *klass, void **iter);
const char *il2cpp_method_get_name(const MethodInfo *method);
uint32_t il2cpp_method_get_flags(const MethodInfo *method, uint32_t *iflags);
uint32_t il2cpp_method_get_param_count(const MethodInfo *method);
const Il2CppType *il2cpp_method_get_param(const MethodInfo *method, uint32_t index);
const Il2CppType *il2cpp_method_get_return_type(const MethodInfo *method);
int il2cpp_type_get_type(const Il2CppType *type);
bool il2cpp_type_is_byref(const Il2CppType *type);
Il2CppClass *il2cpp_class_from_type(const Il2CppType *type);
bool il2cpp_class_is_enum(const Il2CppClass *klass);
bool il2cpp_class_is_valuetype(const Il2CppClass *klass);

static Il2CppClass *sig_class(const char *qualified) {     // "Ns.Outer/Inner"
    char buf[512]; snprintf(buf, sizeof buf, "%s", qualified);
    char *nested = strchr(buf, '/');
    if (nested) *nested++ = 0;
    char *dot = strrchr(buf, '.');
    const char *ns = dot ? buf : "", *name = dot ? dot + 1 : buf;
    if (dot) *dot = 0;
    size_t n = 0;
    const Il2CppAssembly **as = il2cpp_domain_get_assemblies(il2cpp_domain_get(), &n);
    Il2CppClass *k = NULL;
    for (size_t i = 0; i < n && !k; i++) k = il2cpp_class_from_name(il2cpp_assembly_get_image(as[i]), ns, name);
    while (k && nested) {
        char *next = strchr(nested, '/');
        if (next) *next++ = 0;
        void *iter = NULL; Il2CppClass *c, *found = NULL;
        while ((c = il2cpp_class_get_nested_types(k, &iter))) if (!strcmp(il2cpp_class_get_name(c), nested)) found = c;
        k = found; nested = next;
    }
    return k;
}
// Does the P/Invoke declaration klass::method return a pointer (IntPtr)? Wwise's SWIG bindings
// return their objects that way (loader/shims.c's stand-ins hand out zeroed memory for them).
int bridge_pinvoke_returns_ptr(const char *klass, const char *method) {
    Il2CppClass *k = sig_class(klass);
    if (!k) return 0;
    void *iter = NULL;
    const MethodInfo *m;
    while ((m = il2cpp_class_get_methods(k, &iter)))
        if (!strcmp(il2cpp_method_get_name(m), method)) {
            const Il2CppType *t = il2cpp_method_get_return_type(m);
            return t && il2cpp_type_get_type(t) == 0x18;      // IL2CPP_TYPE_I (IntPtr)
        }
    return 0;
}
static char sig_kind(const Il2CppType *t) {
    if (!t) return 'V';
    if (il2cpp_type_is_byref(t)) return 'I';
    switch (il2cpp_type_get_type(t)) {
    case 0x01: return 'V';                                  // void
    case 0x0C: return 'F';
    case 0x0D: return 'D';
    case 0x11: return il2cpp_class_is_enum(il2cpp_class_from_type(t)) ? 'I' : 'S';   // value type
    case 0x15: {                                            // generic instance: a struct if a value type
        Il2CppClass *k = il2cpp_class_from_type(t);
        return k && il2cpp_class_is_valuetype(k) && !il2cpp_class_is_enum(k) ? 'S' : 'I';
    }
    default: return 'I';
    }
}
void bridge_dump_icall_sigs(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    int found = 0, missing = 0;
    for (int i = 0; i < icall_count; i++) {
        const char *full = icalls[i].name, *sep = strstr(full, "::");
        if (!sep) continue;
        char cls[512]; snprintf(cls, sizeof cls, "%.*s", (int)(sep - full), full);
        Il2CppClass *k = sig_class(cls);
        const MethodInfo *m = NULL, *cand;
        void *iter = NULL;
        while (k && (cand = il2cpp_class_get_methods(k, &iter))) {
            uint32_t iflags = 0;
            il2cpp_method_get_flags(cand, &iflags);
            if (!strcmp(il2cpp_method_get_name(cand), sep + 2) && (iflags & 0x1000)) { m = cand; break; }   // InternalCall
        }
        if (!m) { missing++; continue; }
        uint32_t iflags = 0, flags = il2cpp_method_get_flags(m, &iflags);
        fprintf(f, "%s\t%d\t%c\t", full, (flags & 0x10) != 0, sig_kind(il2cpp_method_get_return_type(m)));
        for (uint32_t p = 0; p < il2cpp_method_get_param_count(m); p++)
            fprintf(f, "%s%c", p ? "," : "", sig_kind(il2cpp_method_get_param(m, p)));
        fprintf(f, "\n");
        found++;
    }
    fclose(f);
    fprintf(stderr, "[bridge] icall signatures: %d written to %s, %d without a managed method\n", found, path, missing);
}

// ---- shutdown ---------------------------------------------------------------------------
// Quitting can hang: after Application.Quit the main thread waits in IL2CPP's shutdown on a wait
// handle nothing sets (most likely the game waiting for an online request that never finishes
// here). Saves are written at checkpoints, not on quit, so if shutdown hasn't finished after a few
// seconds, end the process.
#include <pthread.h>
#include <unistd.h>
static void *shutdown_watchdog(void *arg) {
    (void)arg;
    sleep(3);
    fprintf(stderr, "[bridge] shutdown still waiting after 3 s; exiting\n");
    fflush(NULL);
    _exit(0);
}
BRIDGE_EXPORT void il2cpp_shutdown(void) {
    static void (WINAPI *fp)(void);
    if (!fp) fp = bridge_resolve("il2cpp_shutdown");
    pthread_t t;
    if (pthread_create(&t, NULL, shutdown_watchdog, NULL) == 0) pthread_detach(t);
    bridge_enter();
    fp();
}

// ---- startup ---------------------------------------------------------------------------
// Mods get their early call here: the game's code is loaded (bridge_resolve loads it) but none of
// it has run, so a mod can patch it with no other thread inside it.
void glade_mods_early(void);   // mods.c
BRIDGE_EXPORT void il2cpp_init(const char *domain_name) {
    static void (WINAPI *fp)(const char *);
    if (!fp) fp = bridge_resolve("il2cpp_init");
    glade_mods_early();
    bridge_enter();
    fp(domain_name);
}

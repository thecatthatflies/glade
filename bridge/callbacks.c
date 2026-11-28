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
    if (!checked) { checked = 1; const char *p = getenv("WISPS_ICALL_LOG"); if (p) log = fopen(p, "w"); }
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
// Handwritten so misses can be traced: WISPS_TRACE_CLASS_MISSES=1 logs every namespace.name the
// player asks for and the DLL doesn't have (how MonoScripts are resolved to classes).
const char *il2cpp_image_get_name(const Il2CppImage *image);
BRIDGE_EXPORT Il2CppClass *il2cpp_class_from_name(const Il2CppImage *image, const char *namespaze, const char *name) {
    static Il2CppClass *(WINAPI *fp)(const Il2CppImage *, const char *, const char *);
    static int trace = -1;
    if (!fp) fp = bridge_resolve("il2cpp_class_from_name");
    bridge_enter();
    Il2CppClass *k = fp(image, namespaze, name);
    if (trace < 0) trace = getenv("WISPS_TRACE_CLASS_MISSES") != NULL;
    if (!k && trace)
        fprintf(stderr, "[class] miss %s: %s%s%s\n", image ? il2cpp_image_get_name(image) : "?",
                namespaze ? namespaze : "", namespaze && *namespaze ? "." : "", name ? name : "?");
    return k;
}

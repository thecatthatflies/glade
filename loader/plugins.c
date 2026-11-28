// Real game plugin DLLs, loaded with the same PE loader as GameAssembly.dll.
//
// Most Windows plugins the game P/Invokes get a stand-in module (shims.c). Plugins that can run
// as they are on top of our Win32 shims are loaded for real instead: Wwise (AkSoundEngine.dll and
// its effect plug-ins Ak*.dll). The C# bindings call their exports from Windows code, so no
// calling-convention thunks are needed. Each module gets its TLS block on every thread, its gs
// loads patched, and its TLS callbacks and DllMain run, like the Windows loader does.
//
// XAudio2 (which Wwise loads at run time for output) is reported as not installed for now, so
// Wwise runs without an audio device.
#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "pe.h"
#include "shims.h"
#include "teb.h"

typedef uint16_t WCHAR;
typedef uint32_t DWORD;
typedef int BOOL;

#define MAX_REAL_PLUGINS 16
typedef struct {
    pe_image img;
    char name[64];               // file name, e.g. "AkSoundEngine.dll"
    WCHAR path_w[1024];          // Z:\... path for GetModuleFileNameW
    char path_a[1024];
} plugin_module;
static plugin_module *plugins[MAX_REAL_PLUGINS];
static int nplugins;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
extern const pe_shim win32_shims[];

static int wants_real(const char *file) {
    if (getenv("WISPS_NO_REAL_PLUGINS")) return 0;
    return !strncasecmp(file, "Ak", 2);     // Wwise and its effect plug-ins
}

// <app>/Contents/MacOS/UnityPlayer -> <app>/Contents/Resources/Data/Plugins (WISPS_PLUGIN_DIR wins).
static const char *plugin_dir(void) {
    static char dir[PATH_MAX];
    if (dir[0]) return dir;
    const char *env = getenv("WISPS_PLUGIN_DIR");
    if (env) { snprintf(dir, sizeof dir, "%s", env); return dir; }
    char exe[PATH_MAX]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n)) return dir;
    char real[PATH_MAX];
    if (!realpath(exe, real)) snprintf(real, sizeof real, "%s", exe);
    snprintf(dir, sizeof dir, "%s/../Resources/Data/Plugins", dirname(real));
    return dir;
}

static void to_windows_path(const char *posix, char *a, size_t na, WCHAR *w, size_t nw) {
    snprintf(a, na, "Z:%s", posix);
    for (char *c = a; *c; c++) if (*c == '/') *c = '\\';
    size_t i = 0;
    for (; a[i] && i + 1 < nw; i++) w[i] = (unsigned char)a[i];
    w[i] = 0;
}

// WISPS_TRACE_WWISE: log when Wwise instantiates its system sink plug-in. The two registrations
// (plug-in ids 0xAE and 0xB0) in Wwise 2019.1.7's AkSoundEngine.dll hold the factory pointer at
// these RVAs; the pointer is swapped for a logging wrapper if it holds the expected factory.
typedef void *(WINAPI *factory_fn)(void *);
static factory_fn real_sink_factory;
static WINAPI void *sink_factory(void *alloc) {
    void *o = real_sink_factory(alloc);
    fprintf(stderr, "[plugins] Wwise creates its system sink -> %p\n", o);
    return o;
}
static void wwise_trace_sink_factory(pe_image *img) {
    static const uint32_t slots[] = {0x2736e8, 0x273788};
    for (int i = 0; i < 2; i++) {
        uint64_t *slot = (uint64_t *)(img->base + slots[i]);
        uint64_t want = (uint64_t)img->base + 0xcb3d0;
        if (*slot != want) { fprintf(stderr, "[plugins] sink registration %d not where expected\n", i); continue; }
        real_sink_factory = (factory_fn)(uintptr_t)want;
        *slot = (uint64_t)(uintptr_t)sink_factory;
    }
}

typedef BOOL (WINAPI *dll_main_fn)(void *module, DWORD reason, void *reserved);
typedef void (WINAPI *tls_callback_fn)(void *module, DWORD reason, void *reserved);

// LoadLibrary of a plugin by file name. Returns the module base, NULL if this plugin isn't loaded
// for real (the caller then hands out a stand-in), or (void *)-1 if it is "not installed".
void *plugins_load(const char *file) {
    if (!strncasecmp(file, "XAudio2", 7)) return (void *)-1;   // no audio device yet
    if (!strncasecmp(file, "MSSpatial", 9)) return (void *)-1; // Windows Sonic spatial audio: not on macOS
    if (!wants_real(file)) return NULL;
    char base[64];
    snprintf(base, sizeof base, "%s", file);
    if (!strchr(base, '.')) strncat(base, ".dll", sizeof base - strlen(base) - 1);
    pthread_mutex_lock(&lock);
    for (int i = 0; i < nplugins; i++)
        if (!strcasecmp(plugins[i]->name, base)) { pthread_mutex_unlock(&lock); return plugins[i]->img.base; }
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", plugin_dir(), base);
    struct stat st;
    if (stat(path, &st) || nplugins == MAX_REAL_PLUGINS) { pthread_mutex_unlock(&lock); return NULL; }
    plugin_module *m = calloc(1, sizeof *m);
    if (pe_load(path, win32_shims, &m->img)) {
        fprintf(stderr, "[plugins] %s: failed to load\n", base);
        free(m);
        pthread_mutex_unlock(&lock);
        return NULL;
    }
    snprintf(m->name, sizeof m->name, "%s", base);
    if (getenv("WISPS_TRACE_PLUGINS")) {
        fprintf(stderr, "[plugins] %s mapped at %p size %#zx (preferred %#llx)\n", base, (void *)m->img.base, m->img.size,
                (unsigned long long)m->img.preferred);
        if (m->img.tls_rva) {
            uint64_t *d = (uint64_t *)(m->img.base + m->img.tls_rva);
            fprintf(stderr, "[plugins]   TLS start %#llx end %#llx index %#llx callbacks %#llx\n", (unsigned long long)d[0],
                    (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3]);
        }
    }
    char real[PATH_MAX];
    if (!realpath(path, real)) snprintf(real, sizeof real, "%s", path);
    to_windows_path(real, m->path_a, sizeof m->path_a, m->path_w, sizeof m->path_w / sizeof(WCHAR));
    plugins[nplugins++] = m;     // visible to the module lookups before any of its code runs
    pthread_mutex_unlock(&lock);

    if (getenv("WISPS_TRACE_WWISE") && !strcasecmp(base, "AkSoundEngine.dll")) wwise_trace_sink_factory(&m->img);
    int gs = teb_add_module(&m->img);
    fprintf(stderr, "[plugins] %s loaded at %p (%d unresolved imports, %d gs loads patched)\n", base,
            (void *)m->img.base, m->img.unresolved, gs);
    teb_current();
    if (m->img.tls_rva) {                    // TLS callbacks, DLL_PROCESS_ATTACH
        void **cbs = (void **)(uintptr_t)*(uint64_t *)(m->img.base + m->img.tls_rva + 24);
        for (void **cb = cbs; cb && *cb; cb++) ((tls_callback_fn)*cb)(m->img.base, 1, NULL);
    }
    if (m->img.entry_rva) {
        BOOL ok = ((dll_main_fn)(m->img.base + m->img.entry_rva))(m->img.base, 1, NULL);
        fprintf(stderr, "[plugins] %s DllMain returned %d\n", base, ok);
    }
    return m->img.base;
}

static plugin_module *by_base(const void *mod) {
    for (int i = 0; i < nplugins; i++) if (plugins[i]->img.base == mod) return plugins[i];
    return NULL;
}

// Wwise's Unity integration builds its paths from Application.streamingAssetsPath and then trims
// leading backslashes (AkBasePathGetter.FixSlashes), harmless with Windows' "C:\..." paths but
// on macOS "/Users/..." becomes the relative "Users\...", so Wwise never found its SoundBanks
// (and with no banks, events never end, which stalls timelines waiting on voice lines). These
// wrappers put the root back on paths that lost it.
typedef int (WINAPI *path_fn)(const WCHAR *);
static path_fn real_set_base_path, real_add_base_path, real_set_decoded_bank_path;
static const WCHAR *rooted(const WCHAR *p, WCHAR *buf, size_t n) {
    if (!p || !p[0] || p[0] == '\\' || p[0] == '/' || (p[0] && p[1] == ':')) return p;
    size_t i = 0;
    buf[i++] = '\\';
    for (; p[i - 1] && i + 1 < n; i++) buf[i] = p[i - 1];
    buf[i] = 0;
    return buf;
}
static WINAPI int set_base_path(const WCHAR *p) { WCHAR b[1024]; return real_set_base_path(rooted(p, b, 1024)); }
static WINAPI int add_base_path(const WCHAR *p) { WCHAR b[1024]; return real_add_base_path(rooted(p, b, 1024)); }
static WINAPI int set_decoded_bank_path(const WCHAR *p) { WCHAR b[1024]; return real_set_decoded_bank_path(rooted(p, b, 1024)); }
// The game's main output uses an audio device shareset built on Windows Sonic (MSSpatial.dll, which
// does not exist on macOS), so Wwise created no output at all. Use the bank's system sink device,
// which on Windows goes through WASAPI (wasapi.c).
typedef void (WINAPI *set_u32_fn)(void *, uint32_t);
static set_u32_fn real_set_shareset;
static WINAPI void set_shareset(void *settings, uint32_t id) {
    // Wisps' Init.bnk has three audio devices: 0x1142D44C (Windows Sonic, MSSpatial.dll),
    // 0x8A218EF8 (sink 0xB5) and 0xE611314A (the system sink 0xAE, WASAPI). With 0 Wwise took the
    // bank's default, the Windows Sonic one, and silently created no output at all.
    uint32_t want = getenv("WISPS_WWISE_SHARESET") ? (uint32_t)strtoul(getenv("WISPS_WWISE_SHARESET"), NULL, 0) : 0xE611314Au;
    if (getenv("WISPS_TRACE_PLUGINS")) fprintf(stderr, "[plugins] Wwise audioDeviceShareset %#x -> %#x\n", id, want);
    real_set_shareset(settings, want);
}
// WISPS_TRACE_WWISE: Wwise's own error messages (the game's logger only reports some of them).
typedef void (WINAPI *logger_fn)(const char *);
typedef void (WINAPI *set_logger_fn)(logger_fn);
static logger_fn game_logger;
static set_logger_fn real_set_logger;
static WINAPI void wwise_log(const char *msg) {
    if (msg) {
        char out[512]; size_t k = 0;
        if (msg[0] && !msg[1]) {                 // UTF-16 after all
            const uint16_t *w = (const uint16_t *)msg;
            for (; w[k] && k + 1 < sizeof out; k++) out[k] = w[k] < 128 ? (char)w[k] : '?';
        } else for (; msg[k] && k + 1 < sizeof out; k++) out[k] = msg[k];
        out[k] = 0;
        fprintf(stderr, "[wwise] %s\n", out);
    }
    if (game_logger) game_logger(msg);
}
static WINAPI void set_logger(logger_fn f) { game_logger = f; real_set_logger(f ? wwise_log : NULL); }
// Diagnostics (WISPS_TRACE_PLUGINS): the output API the game asks for and what Init returns.
typedef void (WINAPI *set_api_fn)(void *, int);
typedef int (WINAPI *init_fn)(void *);
static set_api_fn real_set_api;
static init_fn real_init;
static WINAPI void set_api(void *settings, int api) {
    fprintf(stderr, "[plugins] Wwise eAudioAPI = %#x\n", api);
    real_set_api(settings, api);
}
static void dump_wwise_plugin_list(void) {
    void *h = plugins_handle_by_name("AkSoundEngine.dll");
    int dummy;
    uint8_t **head = h ? plugins_export(h, "g_pAKPluginList", &dummy) : NULL;
    if (!head) { fprintf(stderr, "[plugins] no g_pAKPluginList\n"); return; }
    int n = 0;
    for (uint8_t *r = *head; r && n < 64; r = *(uint8_t **)r, n++)
        fprintf(stderr, "[plugins]   registered: type %u company %u id %#x\n", *(uint32_t *)(r + 8), *(uint32_t *)(r + 12), *(uint32_t *)(r + 16));
    fprintf(stderr, "[plugins] %d plug-in registrations\n", n);
}
static WINAPI int wwise_init(void *settings) {
    if (getenv("WISPS_TRACE_PLUGINS")) dump_wwise_plugin_list();
    int r = real_init(settings);
    if (getenv("WISPS_TRACE_PLUGINS")) fprintf(stderr, "[plugins] Wwise Init -> %d\n", r);
    return r;
}

void *plugins_export(void *mod, const char *name, int *is_plugin) {
    plugin_module *m = by_base(mod);
    *is_plugin = m != NULL;
    void *fn = m ? pe_export(&m->img, name) : NULL;
    if (m && getenv("WISPS_TRACE_PLUGIN_EXPORTS")) fprintf(stderr, "[plugins] %s!%s%s\n", m->name, name, fn ? "" : " (missing)");
    if (!fn) return fn;
    if (!strcmp(name, "CSharp_SetBasePath")) { real_set_base_path = fn; return (void *)set_base_path; }
    if (!strcmp(name, "CSharp_AddBasePath")) { real_add_base_path = fn; return (void *)add_base_path; }
    if (!strcmp(name, "CSharp_SetDecodedBankPath")) { real_set_decoded_bank_path = fn; return (void *)set_decoded_bank_path; }
    if (getenv("WISPS_TRACE_WWISE") && !strcmp(name, "CSharp_SetErrorLogger__SWIG_0")) { real_set_logger = fn; return (void *)set_logger; }
    if (!strcmp(name, "CSharp_AkOutputSettings_audioDeviceShareset_set")) { real_set_shareset = fn; return (void *)set_shareset; }
    if (getenv("WISPS_TRACE_PLUGINS") && !strcmp(name, "CSharp_AkPlatformInitSettings_eAudioAPI_set")) { real_set_api = fn; return (void *)set_api; }
    if (getenv("WISPS_TRACE_PLUGINS") && !strcmp(name, "CSharp_Init")) { real_init = fn; return (void *)wwise_init; }
    return fn;
}

void *plugins_handle_by_name(const char *file) {
    for (int i = 0; i < nplugins; i++) {
        size_t n = strlen(file);
        if (!strcasecmp(plugins[i]->name, file) ||
            (!strncasecmp(plugins[i]->name, file, n) && !strcasecmp(plugins[i]->name + n, ".dll")))
            return plugins[i]->img.base;
    }
    return NULL;
}

const pe_image *plugins_module_for(uint64_t addr) {
    for (int i = 0; i < nplugins; i++) {
        uint64_t b = (uint64_t)plugins[i]->img.base;
        if (addr >= b && addr < b + plugins[i]->img.size) return &plugins[i]->img;
    }
    return NULL;
}

const WCHAR *plugins_path_w(const void *mod) { plugin_module *m = by_base(mod); return m ? m->path_w : NULL; }
const char *plugins_path_a(const void *mod) { plugin_module *m = by_base(mod); return m ? m->path_a : NULL; }

// ---- extra Win32 functions the plugins import ------------------------------------------------
// SETUPAPI (audio device enumeration): no devices.
WINAPI void *s_SetupDiGetClassDevsW(const void *g, const WCHAR *e, void *w, DWORD f) {
    (void)g; (void)e; (void)w; (void)f; shims_set_last_error(2); return (void *)(intptr_t)-1;
}
WINAPI BOOL s_SetupDi_false(void) { shims_set_last_error(259); return 0; }   // ERROR_NO_MORE_ITEMS
WINAPI BOOL s_SetupDiDestroyDeviceInfoList(void *h) { (void)h; return 1; }
// USER32: device-change notifications and window subclassing (Wwise watches for headphones).
WINAPI void *s_RegisterDeviceNotificationW(void *r, void *f, DWORD fl) { (void)r; (void)f; (void)fl; return (void *)0x5EED; }
WINAPI BOOL s_UnregisterDeviceNotification(void *h) { (void)h; return 1; }
WINAPI intptr_t s_CallWindowProcW(void *p, void *w, unsigned m, uintptr_t wp, intptr_t lp) {
    (void)p; (void)w; (void)m; (void)wp; (void)lp; return 0;
}
// ole32
WINAPI int32_t s_PropVariantClear(void *pv) { if (pv) memset(pv, 0, 24); return 0; }
// COM classes: only the MMDevice enumerator (Wwise's WASAPI output, wasapi.c).
int wasapi_create(const void *clsid, const void *iid, void **out);   // wasapi.c
WINAPI int32_t s_CoCreateInstance(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out) {
    (void)outer; (void)ctx;
    if (getenv("WISPS_TRACE_PLUGINS")) {
        const uint32_t *g = clsid;
        fprintf(stderr, "[plugins] CoCreateInstance {%08X-...} %08X%08X%08X\n", g[0], g[1], g[2], g[3]);
    }
    if (out && wasapi_create(clsid, iid, out)) return 0;   // the WASAPI device enumerator (CoreAudio)
    if (out) *out = NULL;
    return (int32_t)0x80040154;              // REGDB_E_CLASSNOTREG
}
// KERNEL32
WINAPI DWORD s_SetThreadAffinityMask(void *t, uintptr_t mask) { (void)t; (void)mask; return 1; }
WINAPI int32_t s_UnhandledExceptionFilter(void *e) { (void)e; return 0; }   // EXCEPTION_CONTINUE_SEARCH
WINAPI uint64_t s_VerSetConditionMask(uint64_t cond, DWORD type, uint8_t op) {
    for (int i = 0; i < 8; i++) if (type & (1u << i)) cond |= (uint64_t)(op & 7) << (i * 3);
    return cond;
}
WINAPI BOOL s_VerifyVersionInfoW(void *info, DWORD type, uint64_t cond) { (void)info; (void)type; (void)cond; return 1; }  // Windows 10
WINAPI void *s_InterlockedFlushSList(void *head) {      // SLIST_HEADER: first qword holds the list
    return (void *)__atomic_exchange_n((uintptr_t *)head, 0, __ATOMIC_SEQ_CST);
}

// WISPS_TRACE_WWISE: a few of Wwise 2019.1.7's internal flags, every 600 frames (called from the
// bridge's per-frame hook): suspended (0x27DED6), its neighbour (0x27DED5), render-anyway (0x273620).
void plugins_wwise_debug(int frame) {
    if (frame % 600 || !getenv("WISPS_TRACE_WWISE")) return;
    uint8_t *b = plugins_handle_by_name("AkSoundEngine.dll");
    if (!b) return;
    fprintf(stderr, "[wwise] frame %d: flags ded5=%u ded6=%u 3620=%u\n", frame, b[0x27ded5], b[0x27ded6], b[0x273620]);
}

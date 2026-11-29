// First batch of Win32 shims: what the MSVC C runtime's DLL startup needs.
// Grows as the loader hits "unimplemented import" stubs.
#include "shims.h"

#include <errno.h>
#include <limits.h>
#include <malloc/malloc.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <unistd.h>

#include "sync.h"
#include "teb.h"


static const pe_image *self_img;
uint8_t *pe_image_base_for_diag;
static WCHAR self_path_w[1024];

static void set_last_error(DWORD e) { *(DWORD *)(teb_current() + TEB_LAST_ERROR) = e; }
void shims_set_last_error(DWORD e) { set_last_error(e); }

// UTF-8 <-> UTF-16 (BMP + surrogate pairs) for the W functions.
static size_t utf8_to_utf16(const char *s, WCHAR *out, size_t cap) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t c = *p++;
        if (c >= 0xF0) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (c >= 0xE0) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (c >= 0xC0) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
        if (c >= 0x10000) {
            c -= 0x10000;
            if (out && n + 1 < cap) { out[n] = 0xD800 | (c >> 10); out[n + 1] = 0xDC00 | (c & 0x3FF); }
            n += 2;
        } else { if (out && n < cap) out[n] = (WCHAR)c; n++; }
    }
    if (out && cap) out[n < cap ? n : cap - 1] = 0;
    return n;
}

const pe_image *shims_image(void) { return self_img; }
const pe_image *shims_module_for(uint64_t addr) {
    if (self_img && addr >= (uint64_t)self_img->base && addr < (uint64_t)self_img->base + self_img->size) return self_img;
    return plugins_module_for(addr);
}

void shims_set_module(const pe_image *img, const char *path) {
    self_img = img;
    pe_image_base_for_diag = img->base;
    char abs[PATH_MAX];
    if (!realpath(path, abs)) snprintf(abs, sizeof abs, "%s", path);
    for (char *c = abs; *c; c++) if (*c == '/') *c = '\\';     // Windows-looking path
    char win[PATH_MAX + 3]; snprintf(win, sizeof win, "Z:%s", abs);
    utf8_to_utf16(win, self_path_w, 1024);
}

// ---- errors, pointers, misc ---------------------------------------------------------
static WINAPI DWORD s_GetLastError(void) { return *(DWORD *)(teb_current() + TEB_LAST_ERROR); }
static WINAPI void s_SetLastError(DWORD e) { set_last_error(e); }
static WINAPI void *s_EncodePointer(void *p) { return p; }
static WINAPI void *s_DecodePointer(void *p) { return p; }
static WINAPI BOOL s_IsDebuggerPresent(void) { return FALSE; }
static WINAPI BOOL s_IsProcessorFeaturePresent(DWORD f) {
    // 10 SSE2, 13 SSE3 (PF_SSE3_INSTRUCTIONS_AVAILABLE), 23 FASTFAIL, 6/7 SSE/3DNOW-ish.
    switch (f) { case 6: case 10: case 13: case 23: return TRUE; default: return FALSE; }
}
static WINAPI void *s_SetUnhandledExceptionFilter(void *f) { (void)f; return NULL; }
static WINAPI void s_InitializeSListHead(void *h) { memset(h, 0, 16); }

// ---- process / thread identity ------------------------------------------------------
static WINAPI void *s_GetCurrentProcess(void) { return (void *)(intptr_t)-1; }
static WINAPI void *s_GetCurrentThread(void) { return (void *)(intptr_t)-2; }
static WINAPI DWORD s_GetCurrentProcessId(void) { return (DWORD)getpid(); }
static WINAPI DWORD s_GetCurrentThreadId(void) {
    uint64_t tid; pthread_threadid_np(NULL, &tid); return (DWORD)tid;
}

// ---- time ---------------------------------------------------------------------------
static WINAPI BOOL s_QueryPerformanceFrequency(int64_t *f) { *f = 1000000000LL; return TRUE; }
static WINAPI BOOL s_QueryPerformanceCounter(int64_t *c) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    *c = (int64_t)(mach_absolute_time() * tb.numer / tb.denom); return TRUE;
}
static WINAPI void s_GetSystemTimeAsFileTime(uint64_t *ft) {
    struct timeval tv; gettimeofday(&tv, NULL);
    // FILETIME = 100ns ticks since 1601-01-01.
    *ft = ((uint64_t)tv.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)tv.tv_usec * 10;
}
static WINAPI DWORD s_GetTickCount(void) {
    int64_t c; s_QueryPerformanceCounter(&c); return (DWORD)(c / 1000000);
}

// ---- heap ---------------------------------------------------------------------------
// One process heap backed by malloc. HEAP_ZERO_MEMORY = 0x8.
static WINAPI void *s_GetProcessHeap(void) { return (void *)(intptr_t)0x1000; }
static WINAPI void *s_HeapAlloc(void *h, DWORD flags, size_t n) {
    (void)h; void *p = (flags & 8) ? calloc(1, n ? n : 1) : malloc(n ? n : 1);
    if (!p) set_last_error(8); return p;
}
static WINAPI BOOL s_HeapFree(void *h, DWORD flags, void *p) { (void)h; (void)flags; free(p); return TRUE; }
static WINAPI void *s_HeapReAlloc(void *h, DWORD flags, void *p, size_t n) {
    (void)h; size_t old = p ? malloc_size(p) : 0;
    void *q = realloc(p, n ? n : 1);
    if (q && (flags & 8) && n > old) memset((char *)q + old, 0, n - old);
    return q;
}
static WINAPI size_t s_HeapSize(void *h, DWORD flags, const void *p) { (void)h; (void)flags; return malloc_size(p); }
static WINAPI BOOL s_HeapQueryInformation(void *h, int cls, void *info, size_t len, size_t *ret) {
    (void)h; (void)cls; if (info && len >= 4) *(DWORD *)info = 2; if (ret) *ret = 4; return TRUE;
}
static WINAPI void *s_GlobalAlloc(DWORD flags, size_t n) { return (flags & 0x40) ? calloc(1, n) : malloc(n); }
static WINAPI void *s_GlobalFree(void *p) { free(p); return NULL; }

// ---- critical sections (stored in the caller's 40-byte CRITICAL_SECTION) -------------
// We keep a pointer to a heap-allocated recursive pthread mutex in the first 8 bytes.
pthread_mutex_t *shims_cs_mutex(void *cs);
static pthread_mutex_t *cs_mutex(void *cs) { return shims_cs_mutex(cs); }
pthread_mutex_t *shims_cs_mutex(void *cs) {
    pthread_mutex_t **slot = (pthread_mutex_t **)cs;
    if (!*slot) {
        pthread_mutex_t *m = malloc(sizeof *m);
        pthread_mutexattr_t a; pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(m, &a); pthread_mutexattr_destroy(&a);
        if (!__sync_bool_compare_and_swap(slot, NULL, m)) { pthread_mutex_destroy(m); free(m); }
    }
    return *slot;
}
static WINAPI void s_InitializeCriticalSection(void *cs) { memset(cs, 0, 40); cs_mutex(cs); }
static WINAPI BOOL s_InitializeCriticalSectionAndSpinCount(void *cs, DWORD spin) { (void)spin; s_InitializeCriticalSection(cs); return TRUE; }
static WINAPI void s_EnterCriticalSection(void *cs) { pthread_mutex_lock(cs_mutex(cs)); }
static WINAPI void s_LeaveCriticalSection(void *cs) { pthread_mutex_unlock(cs_mutex(cs)); }
static WINAPI void s_DeleteCriticalSection(void *cs) {
    pthread_mutex_t *m = *(pthread_mutex_t **)cs;
    if (m) { pthread_mutex_destroy(m); free(m); }
    memset(cs, 0, 40);
}

// ---- TLS slots ------------------------------------------------------------------------
#define TLS_SLOTS 1088
static pthread_key_t tls_keys[TLS_SLOTS];
static uint8_t tls_used[TLS_SLOTS];
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;
static WINAPI DWORD s_TlsAlloc(void) {
    pthread_mutex_lock(&tls_lock);
    for (DWORD i = 0; i < TLS_SLOTS; i++)
        if (!tls_used[i] && !pthread_key_create(&tls_keys[i], NULL)) {
            tls_used[i] = 1; pthread_mutex_unlock(&tls_lock); return i;
        }
    pthread_mutex_unlock(&tls_lock);
    return 0xFFFFFFFF;
}
static WINAPI BOOL s_TlsFree(DWORD i) {
    if (i >= TLS_SLOTS || !tls_used[i]) return FALSE;
    pthread_key_delete(tls_keys[i]); tls_used[i] = 0; return TRUE;
}
static WINAPI void *s_TlsGetValue(DWORD i) { set_last_error(0); return i < TLS_SLOTS ? pthread_getspecific(tls_keys[i]) : NULL; }
static WINAPI BOOL s_TlsSetValue(DWORD i, void *v) { return i < TLS_SLOTS && !pthread_setspecific(tls_keys[i], v); }

// ---- modules --------------------------------------------------------------------------
static WINAPI void *s_GetModuleHandleW(const WCHAR *name) {
    // NULL = the main module; for our purposes that is GameAssembly itself.
    if (!name) return self_img ? self_img->base : NULL;
    char n[64] = {0}; for (int i = 0; i < 63 && name[i]; i++) n[i] = (char)name[i];
    if (!strncasecmp(n, "kernel32", 8) || !strncasecmp(n, "ntdll", 5) || !strncasecmp(n, "kernelbase", 10))
        return (void *)(intptr_t)0x7FF00000;   // fake handle; GetProcAddress on it looks up shims
    void *plugin = plugins_handle_by_name(n);
    if (plugin) return plugin;
    set_last_error(126);
    return NULL;
}
static WINAPI BOOL s_GetModuleHandleExW(DWORD flags, const WCHAR *name, void **out) {
    // Flag 4 = FROM_ADDRESS: return the module containing that address.
    if (flags & 4) {
        const pe_image *m = shims_module_for((uint64_t)(uintptr_t)name);
        *out = m ? m->base : (self_img ? self_img->base : NULL);
    } else *out = s_GetModuleHandleW(name);
    return *out != NULL;
}
static WINAPI DWORD s_GetModuleFileNameW(void *mod, WCHAR *buf, DWORD size) {
    const WCHAR *path = plugins_path_w(mod);
    if (!path) path = self_path_w;
    size_t n = 0; while (path[n]) n++;
    if (!size) return 0;
    size_t c = n < size - 1 ? n : size - 1;
    memcpy(buf, path, c * 2); buf[c] = 0;
    if (n >= size) { set_last_error(122); return size; }
    return (DWORD)n;
}
WINAPI DWORD s_GetModuleFileNameW_export(void *mod, WCHAR *buf, DWORD size) { return s_GetModuleFileNameW(mod, buf, size); }
static WINAPI BOOL s_GetModuleHandleExA(DWORD flags, const char *name, void **out) {
    if (flags & 4) return s_GetModuleHandleExW(flags, (const WCHAR *)name, out);    // an address
    WCHAR w[512]; utf8_to_utf16(name ? name : "", w, 512);
    return s_GetModuleHandleExW(flags, name ? w : NULL, out);
}
// ---- game plugin stand-ins --------------------------------------------------------------
// Windows plugins the game P/Invokes (Wwise, Xbox GDK, video, Chromium...) can't load on Mac.
// LoadLibrary returns a stand-in module; every function looked up on it is a shared stub that
// returns 0 (S_OK for the Xbox SDK's HRESULTs, NULL for pointers, "false" for flags).
// Lookups are logged once each so we can see which plugin features the game uses.
#define PLUGIN_BASE 0x7FE00000u
#define MAX_PLUGINS 64
static char plugin_names[MAX_PLUGINS][128];
static int plugin_count;
static void *ret0_stub;
static void *plugin_handle(const char *name) {
    for (int i = 0; i < plugin_count; i++)
        if (!strcasecmp(plugin_names[i], name)) return (void *)(uintptr_t)(PLUGIN_BASE + 0x1000u * (unsigned)i);
    if (plugin_count >= MAX_PLUGINS) return NULL;
    snprintf(plugin_names[plugin_count], 128, "%s", name);
    fprintf(stderr, "[plugin] %s -> stand-in module (all functions return 0)\n", name);
    return (void *)(uintptr_t)(PLUGIN_BASE + 0x1000u * (unsigned)plugin_count++);
}
// Wwise's C# side is SWIG: a constructor's native half returns the new object, and a getter of a
// nested settings struct a pointer into its parent. NULL from those made the bindings hand back
// null objects, and Wwise's bootstrap threw before its event system was set up (then the game
// threw on every sound, every physics step). Zeroed memory stands in for them instead.
static WINAPI void *swig_object_stub(void) { return calloc(1, 1024); }
int bridge_pinvoke_returns_ptr(const char *klass, const char *method) __attribute__((weak));   // bridge/callbacks.c
static int swig_returns_object(const char *name) {
    if (strncmp(name, "CSharp_", 7)) return 0;
    if (!strncmp(name, "CSharp_new_", 11)) return 1;
    // Anything else its C# declaration says returns a pointer (a nested struct's getter, ...).
    return &bridge_pinvoke_returns_ptr && bridge_pinvoke_returns_ptr("AkSoundEnginePINVOKE", name);
}
static void *plugin_proc(void *mod, const char *name) {
    uintptr_t i = ((uintptr_t)mod - PLUGIN_BASE) / 0x1000u;
    if (!ret0_stub) {
        uint8_t *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        p[0] = 0x31; p[1] = 0xC0;        // xor eax, eax
        p[2] = 0x0F; p[3] = 0x57; p[4] = 0xC0;   // xorps xmm0, xmm0 (float returns = 0.0)
        p[5] = 0xC3;                      // ret
        mprotect(p, 4096, PROT_READ | PROT_EXEC);
        ret0_stub = p;
    }
    if (!strncmp(name, "g_", 2)) {            // a data export (Wwise's g_pAKPluginList): there is none
        fprintf(stderr, "[plugin] %s!%s -> NULL (data)\n", i < (uintptr_t)plugin_count ? plugin_names[i] : "?", name);
        return NULL;
    }
    if (swig_returns_object(name)) {
        fprintf(stderr, "[plugin] %s!%s -> a zeroed object\n", i < (uintptr_t)plugin_count ? plugin_names[i] : "?", name);
        return (void *)swig_object_stub;
    }
    fprintf(stderr, "[plugin] %s!%s -> returns 0\n", i < (uintptr_t)plugin_count ? plugin_names[i] : "?", name);
    return ret0_stub;
}
static int is_plugin_handle(void *mod) {
    uintptr_t v = (uintptr_t)mod;
    return v >= PLUGIN_BASE && v < PLUGIN_BASE + 0x1000u * MAX_PLUGINS;
}

static WINAPI void *s_GetProcAddress(void *mod, const char *name) {
    if ((uintptr_t)name < 0x10000) { set_last_error(127); return NULL; }   // by ordinal
    if (self_img && mod == self_img->base) return pe_export(self_img, name);
    int real;
    void *fn = plugins_export(mod, name, &real);
    if (real) { if (!fn) set_last_error(127); return fn; }
    if (is_plugin_handle(mod)) return plugin_proc(mod, name);
    for (const pe_shim *s = win32_shims; s->name; s++) if (!strcmp(s->name, name)) return s->fn;
    fprintf(stderr, "[shim] GetProcAddress(%s) -> NULL\n", name);
    set_last_error(127);
    return NULL;
}
static WINAPI void *s_LoadLibraryExW(const WCHAR *name, void *file, DWORD flags) {
    (void)file; (void)flags;
    char n[260] = {0}; for (int i = 0; i < 259 && name && name[i]; i++) n[i] = (char)name[i];
    // Windows system DLLs (kernel32, api-ms-win-core-*): our shims stand in for all of them,
    // so hand back one fake module handle; GetProcAddress on it searches the shim table.
    static const char *ours[] = {"kernel32", "kernelbase", "api-ms-win-", "ntdll", "ole32", "oleaut32", "advapi32",
                                 "shell32", "user32", "ws2_32", "iphlpapi", "xinput", NULL};
    int is_ours = 0;
    for (int i = 0; ours[i]; i++) if (!strncasecmp(n, ours[i], strlen(ours[i]))) is_ours = 1;
    if (is_ours)
        return (void *)(intptr_t)0x7FF00000;
    // Anything else is a game plugin: loaded for real if it can run as is (plugins.c), else a
    // stand-in (see plugin_handle).
    const char *base = strrchr(n, '\\'); base = base ? base + 1 : n;
    const char *slash = strrchr(base, '/'); base = slash ? slash + 1 : base;
    void *real = plugins_load(base);
    if (getenv("GLADE_TRACE_PLUGINS")) fprintf(stderr, "[plugins] LoadLibrary(%s) -> %s\n", base, real == (void *)-1 ? "not installed" : real ? "loaded" : "stand-in");
    if (real == (void *)-1) { set_last_error(126); return NULL; }   // "not installed"
    if (real) return real;
    void *h = plugin_handle(base);
    if (h) return h;
    fprintf(stderr, "[shim] LoadLibrary(%s) -> NULL (too many plugins)\n", n);
    set_last_error(126);
    return NULL;
}
static WINAPI void *s_LoadLibraryW(const WCHAR *name) { return s_LoadLibraryExW(name, NULL, 0); }
static void a_to_w(const char *a, WCHAR *w, size_t n) { utf8_to_utf16(a ? a : "", w, n); }
static WINAPI void *s_LoadLibraryA(const char *name) { WCHAR w[512]; a_to_w(name, w, 512); return s_LoadLibraryExW(w, NULL, 0); }
static WINAPI BOOL s_GetModuleHandleExA(DWORD flags, const char *name, void **out);
static WINAPI DWORD s_GetModuleFileNameA(void *mod, char *buf, DWORD size) {
    WCHAR w[1024]; DWORD n = s_GetModuleFileNameW(mod, w, 1024);
    if (!size) return 0;
    DWORD i = 0;
    for (; i < n && i + 1 < size; i++) buf[i] = (char)w[i];
    buf[i] = 0;
    return i;
}
static WINAPI BOOL s_FreeLibrary(void *m) { (void)m; return TRUE; }

// ---- startup info, command line, environment --------------------------------------
static WCHAR cmdline_w[2048];
static char cmdline_a[2048];
static WINAPI WCHAR *s_GetCommandLineW(void) {
    if (!cmdline_w[0]) utf8_to_utf16("\"glade.exe\"", cmdline_w, 2048);
    return cmdline_w;
}
static WINAPI char *s_GetCommandLineA(void) {
    if (!cmdline_a[0]) strcpy(cmdline_a, "\"glade.exe\"");
    return cmdline_a;
}
static WINAPI WCHAR *s_GetEnvironmentStringsW(void) {
    // Double-NUL-terminated block; empty environment is enough for the CRT.
    WCHAR *b = calloc(2, sizeof(WCHAR)); return b;
}
static WINAPI BOOL s_FreeEnvironmentStringsW(WCHAR *b) { free(b); return TRUE; }
static WINAPI void s_GetStartupInfoW(void *si) { memset(si, 0, 104); *(DWORD *)si = 104; }
static WINAPI void *s_GetStdHandle(DWORD which) {
    // STD_INPUT -10, OUTPUT -11, ERROR -12 -> fake handles 0x10..0x12 that WriteFile maps to fds.
    switch ((int32_t)which) { case -10: return (void *)0x10; case -11: return (void *)0x11; case -12: return (void *)0x12; }
    return (void *)(intptr_t)-1;
}
static WINAPI DWORD s_GetFileType(void *h) {
    uintptr_t v = (uintptr_t)h; return (v >= 0x10 && v <= 0x12) ? 2 /* FILE_TYPE_CHAR */ : 1 /* DISK */;
}
static WINAPI BOOL s_SetStdHandle(DWORD which, void *h) { (void)which; (void)h; return TRUE; }

// ---- code pages ----------------------------------------------------------------------
static WINAPI DWORD s_GetACP(void) { return 65001; }   // UTF-8
static WINAPI DWORD s_GetOEMCP(void) { return 437; }
static WINAPI BOOL s_IsValidCodePage(DWORD cp) { return cp == 65001 || cp == 437 || cp == 1252; }
static WINAPI BOOL s_GetCPInfo(DWORD cp, uint8_t *info) {
    // CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12]
    memset(info, 0, 20); *(DWORD *)info = cp == 65001 ? 4 : 1; info[4] = '?'; return TRUE;
}
static WINAPI int s_MultiByteToWideChar(DWORD cp, DWORD flags, const char *s, int n, WCHAR *out, int cap) {
    (void)cp; (void)flags;
    size_t len = n < 0 ? strlen(s) + 1 : (size_t)n;
    char *tmp = malloc(len + 1); memcpy(tmp, s, len); tmp[len] = 0;
    // Embedded NULs (n includes the terminator) are handled by converting up to len.
    size_t need = utf8_to_utf16(tmp, NULL, 0) + (n < 0 || (len && s[len - 1] == 0) ? 1 : 0);
    if (cap) {
        if ((size_t)cap < need) { free(tmp); set_last_error(122); return 0; }
        utf8_to_utf16(tmp, out, (size_t)cap);
    }
    free(tmp);
    return (int)need;
}
static WINAPI int s_WideCharToMultiByte(DWORD cp, DWORD flags, const WCHAR *s, int n, char *out, int cap,
                                        const char *def, BOOL *used) {
    (void)cp; (void)flags; (void)def; if (used) *used = FALSE;
    size_t len = 0;
    if (n < 0) { while (s[len]) len++; len++; } else len = (size_t)n;
    // Encode to a temp buffer then copy.
    char *tmp = malloc(len * 4 + 1); size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < len) { c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
        if (c < 0x80) tmp[o++] = (char)c;
        else if (c < 0x800) { tmp[o++] = 0xC0 | (c >> 6); tmp[o++] = 0x80 | (c & 63); }
        else if (c < 0x10000) { tmp[o++] = 0xE0 | (c >> 12); tmp[o++] = 0x80 | ((c >> 6) & 63); tmp[o++] = 0x80 | (c & 63); }
        else { tmp[o++] = 0xF0 | (c >> 18); tmp[o++] = 0x80 | ((c >> 12) & 63); tmp[o++] = 0x80 | ((c >> 6) & 63); tmp[o++] = 0x80 | (c & 63); }
    }
    if (cap) {
        if ((size_t)cap < o) { free(tmp); set_last_error(122); return 0; }
        memcpy(out, tmp, o);
    }
    free(tmp);
    return (int)o;
}

// ---- system info ------------------------------------------------------------------
static WINAPI void s_GetSystemInfo(uint8_t *si) {
    // SYSTEM_INFO (48 bytes): arch(2) res(2) pageSize(4) minAddr(8) maxAddr(8) activeMask(8)
    // nProcs(4) procType(4) allocGranularity(4) level(2) revision(2)
    memset(si, 0, 48);
    *(uint16_t *)si = 9;                     // PROCESSOR_ARCHITECTURE_AMD64
    *(DWORD *)(si + 4) = 4096;
    *(uint64_t *)(si + 8) = 0x10000;
    *(uint64_t *)(si + 16) = 0x7FFFFFFEFFFFULL;
    int n = 1; size_t sz = sizeof n; sysctlbyname("hw.logicalcpu", &n, &sz, NULL, 0);
    *(uint64_t *)(si + 24) = (n >= 64) ? ~0ULL : ((1ULL << n) - 1);
    *(DWORD *)(si + 32) = (DWORD)n;
    *(DWORD *)(si + 36) = 8664;
    *(DWORD *)(si + 40) = 0x10000;
    *(uint16_t *)(si + 44) = 6;
}
static WINAPI void s_GetNativeSystemInfo(uint8_t *si) { s_GetSystemInfo(si); }


// Implemented in files.c, threads.c, misc.c (real prototypes live there; the table only needs addresses).
extern WINAPI void s_CreateFileW(void);
extern WINAPI void s_ReadFile(void);
extern WINAPI void s_WriteFile(void);
extern WINAPI void s_GetFileSizeEx(void);
extern WINAPI void s_SetFilePointerEx(void);
extern WINAPI void s_SetFilePointer(void);
extern WINAPI void s_SetEndOfFile(void);
extern WINAPI void s_FlushFileBuffers(void);
extern WINAPI void s_GetFileAttributesExW(void);
extern WINAPI void s_SetFileAttributesW(void);
extern WINAPI void s_GetFileInformationByHandleEx(void);
extern WINAPI void s_DeleteFileW(void);
extern WINAPI void s_CreateDirectoryW(void);
extern WINAPI void s_RemoveDirectoryW(void);
extern WINAPI void s_MoveFileExW(void);
extern WINAPI void s_CopyFileW(void);
extern WINAPI void s_FindFirstFileExW(void);
extern WINAPI void s_FindNextFileW(void);
extern WINAPI void s_FindClose(void);
extern WINAPI void s_GetCurrentDirectoryW(void);
extern WINAPI void s_GetTempPathW(void);
extern WINAPI void s_GetLongPathNameW(void);
extern WINAPI void s_CreateFileMappingW(void);
extern WINAPI void s_MapViewOfFile(void);
extern WINAPI void s_UnmapViewOfFile(void);
extern WINAPI void s_VirtualAlloc(void);
extern WINAPI void s_VirtualFree(void);
extern WINAPI void s_VirtualQuery(void);
extern WINAPI void s_CreateThread(void);
extern WINAPI void s_ResumeThread(void);
extern WINAPI void s_SuspendThread(void);
extern WINAPI void s_GetExitCodeThread(void);
extern WINAPI void s_GetThreadPriority(void);
extern WINAPI void s_SetThreadPriority(void);
extern WINAPI void s_QueueUserAPC(void);
extern WINAPI void s_GetThreadContext(void);
extern WINAPI void s_GetUserDefaultLCID(void);
extern WINAPI void s_GetThreadLocale(void);
extern WINAPI void s_IsValidLocale(void);
extern WINAPI void s_GetLocaleInfoW(void);
extern WINAPI void s_EnumSystemLocalesW(void);
extern WINAPI void s_CompareStringW(void);
extern WINAPI void s_LCMapStringW(void);
extern WINAPI void s_GetStringTypeW(void);
extern WINAPI void s_GetTimeZoneInformation(void);
extern WINAPI void s_GetDynamicTimeZoneInformation(void);
extern WINAPI void s_GetVersionExW(void);
extern WINAPI void s_GetComputerNameW(void);
extern WINAPI void s_GetEnvironmentVariableW(void);
extern WINAPI void s_SetEnvironmentVariableW(void);
extern WINAPI void s_ExitProcess(void);
extern WINAPI void s_TerminateProcess(void);
extern WINAPI void s_GetExitCodeProcess(void);
extern WINAPI void s_GetSystemTimes(void);
extern WINAPI void s_K32GetProcessImageFileNameW(void);
extern WINAPI void s_FormatMessageW(void);
extern WINAPI void s_GetConsoleMode(void);
extern WINAPI void s_GetConsoleCP(void);
extern WINAPI void s_WriteConsoleW(void);
extern WINAPI void s_ReadConsoleW(void);
extern WINAPI void s_CreatePipe(void);
extern WINAPI void s_GetOverlappedResult(void);
extern WINAPI void s_MessageBoxA(void);
extern WINAPI void s_GetActiveWindow(void);
extern WINAPI void s_GetWindowLong(void);
extern WINAPI void s_SetWindowLong(void);
extern WINAPI void s_GetWindowRect(void);
extern WINAPI void s_SetWindowPos(void);
extern WINAPI void s_ShowWindow(void);
extern WINAPI void s_ShowCursor(void);
extern WINAPI void s_XInputGetState(void);
extern WINAPI void s_XInputSetState(void);
extern WINAPI void s_XInputGetCapabilities(void);
extern WINAPI void s_CoInitializeEx(void);
extern WINAPI void s_CoUninitialize(void);
extern WINAPI void s_CoTaskMemAlloc(void);
extern WINAPI void s_CoTaskMemFree(void);
extern WINAPI void s_CoGetContextToken(void);
extern WINAPI void s_CoCreateFreeThreadedMarshaler(void);
extern WINAPI void s_CryptAcquireContextW(void);
extern WINAPI void s_CryptGenRandom(void);
extern WINAPI void s_CryptReleaseContext(void);
extern WINAPI void s_GetUserNameW(void);
extern WINAPI void s_SHGetFolderPathW(void);
extern WINAPI void s_SHGetKnownFolderPath(void);
extern WINAPI void s_GetNetworkParams(void);
extern WINAPI void s_WSAStartup(void);
extern WINAPI void s_WSACleanup(void);
extern WINAPI void s_WSAGetLastError(void);
extern WINAPI void s_htonl(void);
extern WINAPI void s_htons(void);
extern WINAPI void s_ntohl(void);
extern WINAPI void s_ntohs(void);
extern WINAPI void s_gethostname(void);
extern WINAPI void s___WSAFDIsSet(void);
extern WINAPI void s_getaddrinfo(void);
extern WINAPI void s_freeaddrinfo(void);
extern WINAPI void s_inet_pton(void);
extern WINAPI void s_inet_ntop(void);
extern WINAPI void s_net_fail(void);
extern WINAPI void s_net_fail_ptr(void);
extern WINAPI void s_SysAllocStringLen(void);
extern WINAPI void s_SysFreeString(void);
extern WINAPI void s_SysStringLen(void);
extern WINAPI void s_RaiseException(void);
extern WINAPI void s_RtlCaptureStackBackTrace(void);
extern WINAPI void s_RtlCaptureContext(void);
extern WINAPI void s_RtlUnwindEx(void);
extern WINAPI void s_RtlUnwind(void);
extern WINAPI void s_RtlLookupFunctionEntry(void);
extern WINAPI void s_RtlVirtualUnwind(void);
extern WINAPI void s_RtlPcToFileHeader(void);

extern WINAPI void s_SetupDiGetClassDevsW(void), s_SetupDi_false(void), s_SetupDiDestroyDeviceInfoList(void);
extern WINAPI void s_RegisterDeviceNotificationW(void), s_UnregisterDeviceNotification(void), s_CallWindowProcW(void);
extern WINAPI void s_PropVariantClear(void), s_SetThreadAffinityMask(void), s_UnhandledExceptionFilter(void), s_CoCreateInstance(void);
extern WINAPI void s_VerSetConditionMask(void), s_VerifyVersionInfoW(void), s_InterlockedFlushSList(void);
extern WINAPI void s_FindFirstFileExA(void), s_FindNextFileA(void), s_GetFileAttributesW(void), s_GetFileSize(void);
#define S(dll, fn) {dll, #fn, (void *)s_##fn}
#define K(fn) S("KERNEL32.dll", fn)
const pe_shim win32_shims[] = {
    K(GetLastError), K(SetLastError), K(EncodePointer), K(DecodePointer), K(IsDebuggerPresent),
    K(IsProcessorFeaturePresent), K(SetUnhandledExceptionFilter), K(InitializeSListHead),
    K(GetCurrentProcess), K(GetCurrentThread), K(GetCurrentProcessId), K(GetCurrentThreadId),
    K(QueryPerformanceFrequency), K(QueryPerformanceCounter), K(GetSystemTimeAsFileTime), K(GetTickCount),
    K(GetProcessHeap), K(HeapAlloc), K(HeapFree), K(HeapReAlloc), K(HeapSize), K(HeapQueryInformation),
    K(GlobalAlloc), K(GlobalFree),
    K(InitializeCriticalSection), K(InitializeCriticalSectionAndSpinCount), K(EnterCriticalSection),
    K(LeaveCriticalSection), K(DeleteCriticalSection),
    K(TlsAlloc), K(TlsFree), K(TlsGetValue), K(TlsSetValue),
    K(GetModuleHandleW), K(GetModuleHandleExW), K(GetModuleFileNameW), K(GetProcAddress),
    K(LoadLibraryExW), K(LoadLibraryW), K(FreeLibrary),
    K(GetCommandLineW), K(GetCommandLineA), K(GetEnvironmentStringsW), K(FreeEnvironmentStringsW),
    K(GetStartupInfoW), K(GetStdHandle), K(GetFileType), K(SetStdHandle),
    K(GetACP), K(GetOEMCP), K(IsValidCodePage), K(GetCPInfo), K(MultiByteToWideChar), K(WideCharToMultiByte),
    K(GetSystemInfo), K(GetNativeSystemInfo),
    K(CreateEventW), K(CreateEventExW), K(CreateMutexW), K(CreateSemaphoreW), K(CreateSemaphoreExW),
    K(CloseHandle), K(DuplicateHandle), K(SetEvent), K(ResetEvent), K(ReleaseMutex), K(ReleaseSemaphore),
    K(WaitForMultipleObjectsEx), K(WaitForSingleObjectEx), K(WaitForSingleObject),
    K(InitializeSRWLock), K(AcquireSRWLockExclusive), K(AcquireSRWLockShared), K(ReleaseSRWLockExclusive),
    K(ReleaseSRWLockShared), K(TryAcquireSRWLockExclusive),
    K(InitializeConditionVariable), K(WakeConditionVariable), K(WakeAllConditionVariable), K(SleepConditionVariableCS),
    K(Sleep), K(SleepEx), K(SwitchToThread),
    K(CreateFileW), K(ReadFile), K(WriteFile), K(GetFileSizeEx), K(SetFilePointerEx), K(SetFilePointer), K(SetEndOfFile), K(FlushFileBuffers), K(GetFileAttributesExW), K(SetFileAttributesW), K(GetFileInformationByHandleEx), K(DeleteFileW), K(CreateDirectoryW), K(RemoveDirectoryW), K(MoveFileExW), K(CopyFileW), K(FindFirstFileExW), K(FindNextFileW), K(FindClose), K(GetCurrentDirectoryW), K(GetTempPathW), K(GetLongPathNameW), K(CreateFileMappingW), K(MapViewOfFile), K(UnmapViewOfFile), K(VirtualAlloc), K(VirtualFree), K(VirtualQuery), K(CreateThread), K(ResumeThread), K(SuspendThread), K(GetExitCodeThread), K(GetThreadPriority), K(SetThreadPriority), K(QueueUserAPC), K(GetThreadContext), K(GetUserDefaultLCID), K(GetThreadLocale), K(IsValidLocale), K(GetLocaleInfoW), K(EnumSystemLocalesW), K(CompareStringW), K(LCMapStringW), K(GetStringTypeW), K(GetTimeZoneInformation), K(GetDynamicTimeZoneInformation), K(GetVersionExW), K(GetComputerNameW), K(GetEnvironmentVariableW), K(SetEnvironmentVariableW), K(ExitProcess), K(TerminateProcess), K(GetExitCodeProcess), K(GetSystemTimes), K(K32GetProcessImageFileNameW), K(FormatMessageW), K(GetConsoleMode), K(GetConsoleCP), K(WriteConsoleW), K(ReadConsoleW), K(CreatePipe), K(GetOverlappedResult),
    S("USER32.dll", MessageBoxA), S("USER32.dll", GetActiveWindow),
    {"USER32.dll", "GetForegroundWindow", (void *)s_GetActiveWindow},
    {"USER32.dll", "GetWindowLong", (void *)s_GetWindowLong}, {"USER32.dll", "GetWindowLongW", (void *)s_GetWindowLong},
    {"USER32.dll", "GetWindowLongA", (void *)s_GetWindowLong}, {"USER32.dll", "GetWindowLongPtrW", (void *)s_GetWindowLong},
    {"USER32.dll", "GetWindowLongPtrA", (void *)s_GetWindowLong},
    {"USER32.dll", "SetWindowLong", (void *)s_SetWindowLong}, {"USER32.dll", "SetWindowLongW", (void *)s_SetWindowLong},
    {"USER32.dll", "SetWindowLongA", (void *)s_SetWindowLong}, {"USER32.dll", "SetWindowLongPtrW", (void *)s_SetWindowLong},
    {"USER32.dll", "SetWindowLongPtrA", (void *)s_SetWindowLong},
    S("USER32.dll", GetWindowRect), S("USER32.dll", SetWindowPos), S("USER32.dll", ShowWindow), S("USER32.dll", ShowCursor),
    S("XINPUT1_4.dll", XInputGetState), S("XINPUT1_4.dll", XInputSetState), S("XINPUT1_4.dll", XInputGetCapabilities),
    S("ole32.dll", CoInitializeEx), S("ole32.dll", CoUninitialize), S("ole32.dll", CoTaskMemAlloc), S("ole32.dll", CoTaskMemFree), S("ole32.dll", CoGetContextToken), S("ole32.dll", CoCreateFreeThreadedMarshaler),
    S("ADVAPI32.dll", CryptAcquireContextW), S("ADVAPI32.dll", CryptGenRandom), S("ADVAPI32.dll", CryptReleaseContext), S("ADVAPI32.dll", GetUserNameW),
    S("SHELL32.dll", SHGetFolderPathW), S("SHELL32.dll", SHGetKnownFolderPath),
    S("IPHLPAPI.DLL", GetNetworkParams),
    {"WS2_32.dll", "#1", (void *)s_net_fail},
    {"WS2_32.dll", "#2", (void *)s_net_fail},
    {"WS2_32.dll", "#3", (void *)s_net_fail},
    {"WS2_32.dll", "#4", (void *)s_net_fail},
    {"WS2_32.dll", "#8", (void *)s_htonl},
    {"WS2_32.dll", "#9", (void *)s_htons},
    {"WS2_32.dll", "#10", (void *)s_net_fail},
    {"WS2_32.dll", "#12", (void *)s_net_fail_ptr},
    {"WS2_32.dll", "#13", (void *)s_net_fail},
    {"WS2_32.dll", "#14", (void *)s_ntohl},
    {"WS2_32.dll", "#15", (void *)s_ntohs},
    {"WS2_32.dll", "#16", (void *)s_net_fail},
    {"WS2_32.dll", "#17", (void *)s_net_fail},
    {"WS2_32.dll", "#18", (void *)s_net_fail},
    {"WS2_32.dll", "#19", (void *)s_net_fail},
    {"WS2_32.dll", "#20", (void *)s_net_fail},
    {"WS2_32.dll", "#21", (void *)s_net_fail},
    {"WS2_32.dll", "#22", (void *)s_net_fail},
    {"WS2_32.dll", "#23", (void *)s_net_fail},
    {"WS2_32.dll", "#52", (void *)s_net_fail_ptr},
    {"WS2_32.dll", "#57", (void *)s_gethostname},
    {"WS2_32.dll", "#111", (void *)s_WSAGetLastError},
    {"WS2_32.dll", "#115", (void *)s_WSAStartup},
    {"WS2_32.dll", "#116", (void *)s_WSACleanup},
    {"WS2_32.dll", "#151", (void *)s___WSAFDIsSet},
    {"WS2_32.dll", "WSARecv", (void *)s_net_fail},
    {"WS2_32.dll", "WSASend", (void *)s_net_fail},
    {"WS2_32.dll", "WSAPoll", (void *)s_net_fail},
    {"WS2_32.dll", "WSAIoctl", (void *)s_net_fail},
    {"WS2_32.dll", "getnameinfo", (void *)s_net_fail},
    {"WS2_32.dll", "getaddrinfo", (void *)s_getaddrinfo},
    {"WS2_32.dll", "freeaddrinfo", (void *)s_freeaddrinfo},
    {"WS2_32.dll", "inet_pton", (void *)s_inet_pton},
    {"WS2_32.dll", "inet_ntop", (void *)s_inet_ntop},
    {"OLEAUT32.dll", "#4", (void *)s_SysAllocStringLen},
    {"OLEAUT32.dll", "#6", (void *)s_SysFreeString},
    {"OLEAUT32.dll", "#7", (void *)s_SysStringLen},
    K(LoadLibraryA), K(GetModuleFileNameA), K(GetModuleHandleExA),
    K(SetThreadAffinityMask), K(UnhandledExceptionFilter), K(VerSetConditionMask), K(VerifyVersionInfoW),
    K(InterlockedFlushSList), K(FindFirstFileExA), K(FindNextFileA), K(GetFileAttributesW), K(GetFileSize),
    S("SETUPAPI.dll", SetupDiGetClassDevsW), S("SETUPAPI.dll", SetupDiDestroyDeviceInfoList),
    {"SETUPAPI.dll", "SetupDiEnumDeviceInterfaces", (void *)s_SetupDi_false},
    {"SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailW", (void *)s_SetupDi_false},
    {"SETUPAPI.dll", "SetupDiGetDeviceInstanceIdW", (void *)s_SetupDi_false},
    S("USER32.dll", RegisterDeviceNotificationW), S("USER32.dll", UnregisterDeviceNotification),
    S("USER32.dll", CallWindowProcW), S("ole32.dll", PropVariantClear), S("ole32.dll", CoCreateInstance),
    K(RaiseException), K(RtlCaptureStackBackTrace), K(RtlCaptureContext), K(RtlUnwindEx), K(RtlUnwind),
    K(RtlLookupFunctionEntry), K(RtlVirtualUnwind), K(RtlPcToFileHeader),
    {0},
};

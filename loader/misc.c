// Locale, OS version, environment, process, console, COM, crypto, shell folders, sockets
// placeholders: the rest of what GameAssembly.dll imports.
#include "quiet_exit.h"
#include <ctype.h>
#include <pthread.h>
#include <limits.h>
#include <pwd.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wctype.h>

#include "files.h"
#include "sync.h"

extern void shims_set_last_error(DWORD e);

// ---- locale (everything is en-US) --------------------------------------------------
WINAPI DWORD s_GetUserDefaultLCID(void) { return 0x409; }
WINAPI DWORD s_GetThreadLocale(void) { return 0x409; }
WINAPI BOOL s_IsValidLocale(DWORD lcid, DWORD flags) { (void)flags; return lcid == 0x409 || lcid == 0x7F || lcid == 0x400 || lcid == 0x800; }

static int put_w(const char *v, WCHAR *buf, int n) {
    int len = (int)strlen(v) + 1;
    if (!n) return len;
    if (n < len) { shims_set_last_error(122); return 0; }
    utf8_to_w(v, buf, (size_t)n); return len;
}
WINAPI int s_GetLocaleInfoW(DWORD lcid, DWORD type, WCHAR *buf, int n) {
    (void)lcid;
    if (type & 0x20000000) {   // LOCALE_RETURN_NUMBER: value as a DWORD in the buffer
        DWORD v = 0;
        switch (type & 0xFFFF) { case 0x1004: v = 65001; break; case 0x000B: v = 437; break; case 0x0001: v = 0x409; break; }
        if (n >= 2) memcpy(buf, &v, 4);
        return 2;
    }
    const char *v;
    switch (type & 0xFFFF) {
    case 0x0059: v = "en"; break;           // LOCALE_SISO639LANGNAME
    case 0x005A: v = "US"; break;           // LOCALE_SISO3166CTRYNAME
    case 0x005C: v = "en-US"; break;        // LOCALE_SNAME
    case 0x0001: v = "0409"; break;         // LOCALE_ILANGUAGE
    case 0x0002: case 0x0072: v = "English"; break;
    case 0x0006: case 0x1001: v = "United States"; break;
    case 0x000B: v = "437"; break;          // LOCALE_IDEFAULTCODEPAGE
    case 0x1004: v = "65001"; break;        // LOCALE_IDEFAULTANSICODEPAGE
    case 0x000E: v = "."; break;            // decimal
    case 0x000F: v = ","; break;            // thousands
    case 0x0014: v = "$"; break;
    case 0x001D: v = "/"; break;            // date sep
    case 0x001E: v = ":"; break;            // time sep
    case 0x001F: v = "M/d/yyyy"; break;
    case 0x0020: v = "dddd, MMMM d, yyyy"; break;
    case 0x1003: v = "h:mm:ss tt"; break;
    default: v = ""; break;
    }
    return put_w(v, buf, n);
}
typedef BOOL (WINAPI *locale_enum_fn)(WCHAR *);
WINAPI BOOL s_EnumSystemLocalesW(locale_enum_fn cb, DWORD flags) {
    (void)flags; WCHAR s[16]; utf8_to_w("00000409", s, 16); cb(s); return TRUE;
}

static WCHAR fold(WCHAR c, int ignore_case) { return ignore_case ? (WCHAR)towlower(c) : c; }
WINAPI int s_CompareStringW(DWORD lcid, DWORD flags, const WCHAR *a, int na, const WCHAR *b, int nb) {
    (void)lcid;
    size_t la = na < 0 ? w_len(a) : (size_t)na, lb = nb < 0 ? w_len(b) : (size_t)nb;
    int ic = flags & 1;   // NORM_IGNORECASE
    for (size_t i = 0; i < la && i < lb; i++) {
        WCHAR x = fold(a[i], ic), y = fold(b[i], ic);
        if (x != y) return x < y ? 1 : 3;
    }
    return la == lb ? 2 : (la < lb ? 1 : 3);   // CSTR_LESS_THAN 1, EQUAL 2, GREATER 3
}
WINAPI int s_LCMapStringW(DWORD lcid, DWORD flags, const WCHAR *src, int n, WCHAR *dst, int m) {
    (void)lcid;
    size_t len = n < 0 ? w_len(src) + 1 : (size_t)n;
    if (!m) return (int)len;
    if ((size_t)m < len) { shims_set_last_error(122); return 0; }
    for (size_t i = 0; i < len; i++)
        dst[i] = (flags & 0x100) ? (WCHAR)towlower(src[i]) : (flags & 0x200) ? (WCHAR)towupper(src[i]) : src[i];
    return (int)len;
}
WINAPI BOOL s_GetStringTypeW(DWORD type, const WCHAR *s, int n, uint16_t *out) {
    size_t len = n < 0 ? w_len(s) + 1 : (size_t)n;
    for (size_t i = 0; i < len; i++) {
        wint_t c = s[i]; uint16_t t = 0;
        if (type == 1) {   // CT_CTYPE1
            if (iswupper(c)) t |= 0x1; if (iswlower(c)) t |= 0x2; if (iswdigit(c)) t |= 0x4;
            if (iswspace(c)) t |= 0x8; if (iswpunct(c)) t |= 0x10; if (iswcntrl(c)) t |= 0x20;
            if (c == ' ' || c == '\t') t |= 0x40; if (iswxdigit(c)) t |= 0x80; if (iswalpha(c)) t |= 0x100;
            if (c) t |= 0x200;   // C1_DEFINED
        }
        out[i] = t;
    }
    return TRUE;
}

// ---- time zone ----------------------------------------------------------------------
WINAPI DWORD s_GetTimeZoneInformation(uint8_t *tzi) { memset(tzi, 0, 172); return 0; }
WINAPI DWORD s_GetDynamicTimeZoneInformation(uint8_t *tzi) { memset(tzi, 0, 432); return 0; }

// ---- OS identity --------------------------------------------------------------------
WINAPI BOOL s_GetVersionExW(uint8_t *vi) {
    // OSVERSIONINFO(EX)W: size, major, minor, build, platform, szCSDVersion[128] ...
    DWORD size = *(DWORD *)vi;
    memset(vi + 4, 0, size - 4);
    *(DWORD *)(vi + 4) = 10; *(DWORD *)(vi + 8) = 0; *(DWORD *)(vi + 12) = 19045; *(DWORD *)(vi + 16) = 2;
    return TRUE;
}
WINAPI BOOL s_GetComputerNameW(WCHAR *buf, DWORD *n) {
    char h[256]; gethostname(h, sizeof h); char *dot = strchr(h, '.'); if (dot) *dot = 0;
    size_t len = utf8_to_w(h, NULL, 0);
    if (*n <= len) { *n = (DWORD)len + 1; shims_set_last_error(111); return FALSE; }
    utf8_to_w(h, buf, *n); *n = (DWORD)len; return TRUE;
}
WINAPI BOOL s_GetUserNameW(WCHAR *buf, DWORD *n) {
    struct passwd *pw = getpwuid(getuid()); const char *u = pw ? pw->pw_name : "player";
    size_t len = utf8_to_w(u, NULL, 0);
    if (*n <= len) { *n = (DWORD)len + 1; shims_set_last_error(122); return FALSE; }
    utf8_to_w(u, buf, *n); *n = (DWORD)len + 1; return TRUE;
}

// ---- environment --------------------------------------------------------------------
static void app_dir(const char *sub, char *out, size_t cap);
WINAPI DWORD s_GetEnvironmentVariableW(const WCHAR *name, WCHAR *buf, DWORD n) {
    char k[512]; w_to_utf8(name, k, sizeof k);
    const char *v = getenv(k);
    // Windows' per-user folders, which the game builds its save and settings paths from:
    // all under ~/Library/Application Support/Glade (see app_dir).
    static const char *const folders[][2] = {{"LOCALAPPDATA", "AppData/Local"}, {"APPDATA", "AppData/Roaming"},
                                             {"USERPROFILE", "User"}};
    for (size_t i = 0; !v && i < sizeof folders / sizeof folders[0]; i++)
        if (!strcasecmp(k, folders[i][0])) {
            char mac[PATH_MAX]; static char win[PATH_MAX + 8];
            app_dir(folders[i][1], mac, sizeof mac);
            snprintf(win, sizeof win, "Z:%s", mac);
            for (char *c = win; *c; c++) if (*c == '/') *c = '\\';
            v = win;
        }
    if (!v) { shims_set_last_error(203); return 0; }   // ERROR_ENVVAR_NOT_FOUND
    size_t len = utf8_to_w(v, NULL, 0);
    if (n <= len) return (DWORD)len + 1;
    utf8_to_w(v, buf, n); return (DWORD)len;
}
WINAPI BOOL s_SetEnvironmentVariableW(const WCHAR *name, const WCHAR *val) {
    char k[512], v[4096]; w_to_utf8(name, k, sizeof k);
    if (!val) { unsetenv(k); return TRUE; }
    w_to_utf8(val, v, sizeof v); setenv(k, v, 1); return TRUE;
}

// ---- process -------------------------------------------------------------------------
WINAPI void s_ExitProcess(DWORD code) { fflush(NULL); _exit((int)code); }
WINAPI BOOL s_TerminateProcess(void *h, DWORD code) { (void)h; fflush(NULL); _exit((int)code); }
WINAPI BOOL s_GetExitCodeProcess(void *h, DWORD *code) { (void)h; *code = 259; return TRUE; }
WINAPI BOOL s_GetSystemTimes(uint64_t *idle, uint64_t *kernel, uint64_t *user) {
    if (idle) *idle = 0; if (kernel) *kernel = 0; if (user) *user = 0; return TRUE;
}
extern WINAPI DWORD s_GetModuleFileNameW_export(void *mod, WCHAR *buf, DWORD size);
WINAPI DWORD s_K32GetProcessImageFileNameW(void *h, WCHAR *buf, DWORD n) { (void)h; return s_GetModuleFileNameW_export(NULL, buf, n); }
WINAPI DWORD s_FormatMessageW(DWORD flags, const void *src, DWORD id, DWORD lang, WCHAR *buf, DWORD n, void *args) {
    (void)src; (void)lang; (void)args;
    char msg[64]; snprintf(msg, sizeof msg, "Windows error %u", id);
    if (flags & 0x100) {   // FORMAT_MESSAGE_ALLOCATE_BUFFER: buf is WCHAR**
        size_t len = strlen(msg) + 1; WCHAR *p = malloc(len * 2); utf8_to_w(msg, p, len);
        *(WCHAR **)buf = p; return (DWORD)len - 1;
    }
    return (DWORD)put_w(msg, buf, (int)n) - 1;
}

// ---- console -------------------------------------------------------------------------
WINAPI BOOL s_GetConsoleMode(void *h, DWORD *mode) { (void)h; (void)mode; return FALSE; }   // not a console
WINAPI DWORD s_GetConsoleCP(void) { return 65001; }
WINAPI BOOL s_WriteConsoleW(void *h, const WCHAR *s, DWORD n, DWORD *put, void *r) {
    (void)r; char tmp[8192]; WCHAR w[2049]; DWORD k = n < 2048 ? n : 2048;
    memcpy(w, s, k * 2); w[k] = 0; w_to_utf8(w, tmp, sizeof tmp);
    int fd = file_fd(h); if (fd < 0) fd = 1;
    write(fd, tmp, strlen(tmp)); if (put) *put = k; return TRUE;
}
WINAPI BOOL s_ReadConsoleW(void *h, WCHAR *buf, DWORD n, DWORD *got, void *c) { (void)h; (void)buf; (void)n; (void)c; if (got) *got = 0; return TRUE; }
WINAPI BOOL s_CreatePipe(void **rd, void **wr, void *sa, DWORD size) { (void)rd; (void)wr; (void)sa; (void)size; shims_set_last_error(50); return FALSE; }
WINAPI BOOL s_GetOverlappedResult(void *h, uint8_t *ov, DWORD *n, BOOL wait) { (void)h; (void)wait; *n = (DWORD)*(uint64_t *)(ov + 8); return TRUE; }
// The game P/Invokes user32!GetActiveWindow (window handle for its own display code). There is
// no Win32 window; hand back a stable fake HWND so callers treat the game window as present.
WINAPI void *s_GetActiveWindow(void) { return (void *)(uintptr_t)0x10010; }

// Window styles the game reads/writes when switching windowed/fullscreen. The real window is
// the Mac player's; these only keep the game's own bookkeeping consistent.
static int64_t win_style = 0x10CF0000, win_exstyle = 0x100;     // WS_OVERLAPPEDWINDOW|WS_VISIBLE
WINAPI int64_t s_GetWindowLong(void *wnd, int index) {
    (void)wnd;
    return index == -16 ? win_style : index == -20 ? win_exstyle : 0;
}
WINAPI int64_t s_SetWindowLong(void *wnd, int index, int64_t v) {
    (void)wnd;
    int64_t old = s_GetWindowLong(wnd, index);
    if (index == -16) win_style = v; else if (index == -20) win_exstyle = v;
    return old;
}
WINAPI int s_GetWindowRect(void *wnd, int32_t *r) {
    (void)wnd;
    r[0] = 0; r[1] = 0; r[2] = 1920; r[3] = 1080;               // TODO: the player window's real frame
    return 1;
}
WINAPI int s_SetWindowPos(void *w, void *after, int x, int y, int cx, int cy, unsigned flags) {
    (void)w; (void)after; (void)x; (void)y; (void)cx; (void)cy; (void)flags; return 1;
}
WINAPI int s_ShowWindow(void *w, int cmd) { (void)w; (void)cmd; return 1; }
WINAPI int s_ShowCursor(int show) { static int count = 0; count += show ? 1 : -1; return count; }

// XInput: loader/xinput.m (macOS GameController).

WINAPI int s_MessageBoxA(void *wnd, const char *text, const char *caption, unsigned type) {
    (void)wnd; (void)type; fprintf(stderr, "[MessageBox] %s: %s\n", caption ? caption : "", text ? text : ""); return 1;
}

// ---- COM ------------------------------------------------------------------------------
WINAPI int32_t s_CoInitializeEx(void *r, DWORD m) { (void)r; (void)m; return 0; }
WINAPI void s_CoUninitialize(void) {}
WINAPI void *s_CoTaskMemAlloc(size_t n) { return malloc(n); }
WINAPI void s_CoTaskMemFree(void *p) { free(p); }
WINAPI int32_t s_CoGetContextToken(uintptr_t *t) { *t = 0; return (int32_t)0x80004001; }   // E_NOTIMPL
WINAPI int32_t s_CoCreateFreeThreadedMarshaler(void *outer, void **out) { (void)outer; *out = NULL; return (int32_t)0x80004001; }

// ---- crypto (random bytes) -----------------------------------------------------------
WINAPI BOOL s_CryptAcquireContextW(uintptr_t *prov, const WCHAR *c, const WCHAR *p, DWORD t, DWORD f) {
    (void)c; (void)p; (void)t; (void)f; *prov = 1; return TRUE;
}
WINAPI BOOL s_CryptGenRandom(uintptr_t prov, DWORD n, uint8_t *buf) { (void)prov; arc4random_buf(buf, n); return TRUE; }
WINAPI BOOL s_CryptReleaseContext(uintptr_t prov, DWORD f) { (void)prov; (void)f; return TRUE; }

// ---- shell folders --------------------------------------------------------------------
// Everything a Windows game would put in Documents / AppData goes under
// ~/Library/Application Support/Glade/<folder>.
//
// Before the project was called Glade that folder was "Ori WotW": the first time, move it
// (saves, settings, mods, the installer's work folder). A rename on the same volume, and only
// when there is no Glade folder yet.
__attribute__((visibility("default"))) const char *glade_settings_dir(void) {
    static char dir[PATH_MAX];
    if (dir[0]) return dir;
    const char *home = getenv("HOME");
    char old[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/Library/Application Support/Glade", home ? home : "/tmp");
    snprintf(old, sizeof old, "%s/Library/Application Support/Ori WotW", home ? home : "/tmp");
    struct stat st;
    if (stat(dir, &st) != 0 && stat(old, &st) == 0 && rename(old, dir) == 0)
        fprintf(stderr, "[glade] moved %s to %s\n", old, dir);
    return dir;
}
static void app_dir(const char *sub, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", glade_settings_dir(), sub);
    char cmd[PATH_MAX]; snprintf(cmd, sizeof cmd, "%s", out);
    for (char *p = cmd + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(cmd, 0755); *p = '/'; }
    mkdir(cmd, 0755);
}
WINAPI int32_t s_SHGetFolderPathW(void *wnd, int csidl, void *tok, DWORD flags, WCHAR *buf) {
    (void)wnd; (void)tok; (void)flags;
    char p[PATH_MAX]; app_dir((csidl & 0xFF) == 0x05 ? "Documents" : "AppData", p, sizeof p);
    mac_path_to_win(p, buf, 260); return 0;
}
WINAPI int32_t s_SHGetKnownFolderPath(const void *rfid, DWORD flags, void *tok, WCHAR **out) {
    (void)rfid; (void)flags; (void)tok;
    char p[PATH_MAX]; app_dir("KnownFolder", p, sizeof p);
    WCHAR *w = malloc(PATH_MAX * 2); mac_path_to_win(p, w, PATH_MAX); *out = w; return 0;
}

// ---- networking: not needed for a single-player game; fail politely ------------------
WINAPI DWORD s_GetNetworkParams(void *info, DWORD *len) { (void)info; (void)len; return 50; }   // ERROR_NOT_SUPPORTED

// ---- exceptions (diagnostic for now) -----------------------------------------------------
// MSVC C++ throws use code 0xE06D7363 ('msc') with params:
//   [0] magic 0x19930520, [1] exception object, [2] ThrowInfo, [3] image base (x64 RVAs).
// Decode the thrown type's name so we know what the runtime is complaining about.
extern uint8_t *pe_image_base_for_diag;
// RaiseException and the Rtl* unwind API: see seh.c / seh_asm.S.

// RtlCaptureStackBackTrace walks the DLL frames with the .pdata unwinder: see seh.c.

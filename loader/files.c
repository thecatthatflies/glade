// Files, directories, file mappings and virtual memory, for Windows code on macOS.
// Windows paths "Z:\a\b" map to "/a/b" (drive Z: = the Mac root, like Wine); relative
// paths just get their backslashes flipped.
#include "files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sync.h"

extern void shims_set_last_error(DWORD e);
#define INVALID_HANDLE ((void *)(intptr_t)-1)

static DWORD win_error(int e) {
    switch (e) {
    case ENOENT: return 2;      // ERROR_FILE_NOT_FOUND
    case ENOTDIR: return 3;     // ERROR_PATH_NOT_FOUND
    case EACCES: case EPERM: return 5;
    case EEXIST: return 183;    // ERROR_ALREADY_EXISTS
    case ENOTEMPTY: return 145;
    case ENOSPC: return 112;
    default: return 31;         // ERROR_GEN_FAILURE
    }
}
static void fail(int e) { shims_set_last_error(win_error(e)); }

// ---- strings and paths --------------------------------------------------------------
size_t w_len(const WCHAR *s) { size_t n = 0; while (s && s[n]) n++; return n; }

void w_to_utf8(const WCHAR *s, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; s && s[i] && o + 4 < cap; i++) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && s[i + 1]) { c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
        if (c < 0x80) out[o++] = (char)c;
        else if (c < 0x800) { out[o++] = 0xC0 | (c >> 6); out[o++] = 0x80 | (c & 63); }
        else if (c < 0x10000) { out[o++] = 0xE0 | (c >> 12); out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
        else { out[o++] = 0xF0 | (c >> 18); out[o++] = 0x80 | ((c >> 12) & 63); out[o++] = 0x80 | ((c >> 6) & 63); out[o++] = 0x80 | (c & 63); }
    }
    out[o] = 0;
}

size_t utf8_to_w(const char *s, WCHAR *out, size_t cap) {
    size_t n = 0; const unsigned char *p = (const unsigned char *)s;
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

void win_path_to_mac(const WCHAR *w, char *out, size_t cap) {
    char tmp[PATH_MAX * 2];
    w_to_utf8(w, tmp, sizeof tmp);
    const char *p = tmp;
    if (!strncmp(p, "\\\\?\\", 4)) p += 4;                       // \\?\ long-path prefix
    if ((p[0] == 'Z' || p[0] == 'z') && p[1] == ':') p += 2;     // drive Z: = /
    else if (p[0] && p[1] == ':') {
        // Other drives: map C:\ to the user's home so "C:\Users\..." style paths still land somewhere sane.
        const char *home = getenv("HOME"); snprintf(out, cap, "%s/WindowsC%s", home ? home : "", p + 2);
        for (char *c = out; *c; c++) if (*c == '\\') *c = '/';
        return;
    }
    // Code written for Windows sometimes trims leading separators (Wwise's FixSlashes), harmless
    // before a drive letter but it turns "/Users/..." into the relative "Users\...". A relative
    // path starting with one of macOS's top-level folders gets its root back.
    static const char *const roots[] = {"Users", "Volumes", "Applications", "Library", "System", "private", "tmp", "var", "opt", NULL};
    int rootless = 0;
    if (p[0] != '\\' && p[0] != '/')
        for (int i = 0; roots[i]; i++) {
            size_t n = strlen(roots[i]);
            if (!strncmp(p, roots[i], n) && (p[n] == '\\' || p[n] == '/')) rootless = 1;
        }
    snprintf(out, cap, "%s%s", rootless ? "/" : "", p);
    for (char *c = out; *c; c++) if (*c == '\\') *c = '/';
}

void mac_path_to_win(const char *mac, WCHAR *out, size_t cap) {
    char tmp[PATH_MAX + 4]; snprintf(tmp, sizeof tmp, "Z:%s", mac);
    for (char *c = tmp; *c; c++) if (*c == '/') *c = '\\';
    utf8_to_w(tmp, out, cap);
}

// ---- file handles -------------------------------------------------------------------
typedef struct { int fd; char path[PATH_MAX]; } file_data;

static void close_file(kobj *o) { file_data *f = o->data; if (f) { close(f->fd); free(f); } free(o); }

int file_fd(void *h) {
    uintptr_t v = (uintptr_t)h;
    if (v >= 0x10 && v <= 0x12) return (int)(v - 0x10);
    kobj *o = handle_get(h);
    return (o && o->type == K_FILE) ? ((file_data *)o->data)->fd : -1;
}

static void trace_path(const char *what, const WCHAR *w) {   // GLADE_TRACE_FILES: game file accesses outside its data
    static int on = -1;
    if (on < 0) on = getenv("GLADE_TRACE_FILES") != NULL;
    if (!on || !w) return;
    char m[PATH_MAX];
    win_path_to_mac(w, m, sizeof m);
    if (strstr(m, "/Contents/Resources/Data/") && !strstr(m, "SoundBanks")) return;   // the game's own data: too many (banks shown)
    fprintf(stderr, "[files] %s %s\n", what, m);
}
WINAPI void *s_CreateFileW(const WCHAR *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, void *tmpl) {
    trace_path((access & 0x40000000) ? "CreateFile(write)" : "CreateFile", name);
    (void)share; (void)sa; (void)tmpl;
    char path[PATH_MAX]; win_path_to_mac(name, path, sizeof path);
    int rw = (access & 0x40000000) || (access & 0x2) ? ((access & 0x80000000) || (access & 0x1) ? O_RDWR : O_WRONLY) : O_RDONLY;
    int of = 0;
    switch (disp) {
    case 1: of = O_CREAT | O_EXCL; break;    // CREATE_NEW
    case 2: of = O_CREAT | O_TRUNC; break;   // CREATE_ALWAYS
    case 3: of = 0; break;                   // OPEN_EXISTING
    case 4: of = O_CREAT; break;             // OPEN_ALWAYS
    case 5: of = O_TRUNC; break;             // TRUNCATE_EXISTING
    }
    struct stat st;
    int existed = stat(path, &st) == 0;
    int fd;
    if (existed && S_ISDIR(st.st_mode)) {
        if (!(flags & 0x02000000)) { fail(EACCES); return INVALID_HANDLE; }   // need BACKUP_SEMANTICS
        fd = open(path, O_RDONLY);
    } else fd = open(path, rw | of, 0644);
    if (fd < 0) { fail(errno); return INVALID_HANDLE; }
    kobj *o = calloc(1, sizeof *o);
    file_data *f = calloc(1, sizeof *f);
    f->fd = fd; snprintf(f->path, sizeof f->path, "%s", path);
    o->type = K_FILE; o->data = f; o->close = close_file;
    shims_set_last_error((existed && (disp == 2 || disp == 4)) ? 183 : 0);
    return handle_new(o);
}

WINAPI BOOL s_ReadFile(void *h, void *buf, DWORD n, DWORD *got, void *ov) {
    int fd = file_fd(h);
    if (fd < 0) { shims_set_last_error(6); return FALSE; }
    ssize_t r;
    if (ov) { uint64_t off = *(DWORD *)((char *)ov + 16) | ((uint64_t)*(DWORD *)((char *)ov + 20) << 32); r = pread(fd, buf, n, (off_t)off); }
    else r = read(fd, buf, n);
    if (r < 0) { fail(errno); return FALSE; }
    if (got) *got = (DWORD)r;
    if (ov) { *(uint64_t *)ov = 0; *(uint64_t *)((char *)ov + 8) = (uint64_t)r; }   // Internal, InternalHigh
    return TRUE;
}

WINAPI BOOL s_WriteFile(void *h, const void *buf, DWORD n, DWORD *put, void *ov) {
    int fd = file_fd(h);
    if (fd < 0) { shims_set_last_error(6); return FALSE; }
    ssize_t r;
    if (ov) { uint64_t off = *(DWORD *)((char *)ov + 16) | ((uint64_t)*(DWORD *)((char *)ov + 20) << 32); r = pwrite(fd, buf, n, (off_t)off); }
    else r = write(fd, buf, n);
    if (r < 0) { fail(errno); return FALSE; }
    if (put) *put = (DWORD)r;
    return TRUE;
}

WINAPI BOOL s_GetFileSizeEx(void *h, int64_t *size) {
    struct stat st; int fd = file_fd(h);
    if (fd < 0 || fstat(fd, &st)) { shims_set_last_error(6); return FALSE; }
    *size = st.st_size; return TRUE;
}
WINAPI BOOL s_SetFilePointerEx(void *h, int64_t dist, int64_t *newpos, DWORD method) {
    int fd = file_fd(h);
    off_t r = lseek(fd, dist, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { fail(errno); return FALSE; }
    if (newpos) *newpos = r; return TRUE;
}
WINAPI DWORD s_SetFilePointer(void *h, int32_t lo, int32_t *hi, DWORD method) {
    int64_t d = hi ? ((int64_t)*hi << 32) | (uint32_t)lo : lo, np;
    if (!s_SetFilePointerEx(h, d, &np, method)) return 0xFFFFFFFF;
    if (hi) *hi = (int32_t)(np >> 32);
    return (DWORD)np;
}
WINAPI BOOL s_SetEndOfFile(void *h) {
    int fd = file_fd(h); off_t pos = lseek(fd, 0, SEEK_CUR);
    if (ftruncate(fd, pos)) { fail(errno); return FALSE; } return TRUE;
}
WINAPI BOOL s_FlushFileBuffers(void *h) { int fd = file_fd(h); if (fd > 2) fsync(fd); return TRUE; }

// ---- attributes and metadata --------------------------------------------------------
static uint64_t to_filetime(struct timespec ts) {
    return ((uint64_t)ts.tv_sec + 11644473600ULL) * 10000000ULL + (uint64_t)ts.tv_nsec / 100;
}
static DWORD attrs_of(const struct stat *st, const char *path) {
    DWORD a = S_ISDIR(st->st_mode) ? 0x10 : 0x80;                    // DIRECTORY : NORMAL
    const char *base = strrchr(path, '/'); base = base ? base + 1 : path;
    if (base[0] == '.' && base[1]) a |= 0x2;                          // HIDDEN
    if (!(st->st_mode & S_IWUSR)) a |= 0x1;                           // READONLY
    if (a & 0x10) a &= ~0x80u;
    return a;
}

WINAPI BOOL s_GetFileAttributesExW(const WCHAR *name, int level, uint8_t *out) {
    trace_path("GetFileAttributes", name);
    (void)level;
    char path[PATH_MAX]; win_path_to_mac(name, path, sizeof path);
    struct stat st;
    if (stat(path, &st)) { fail(errno); return FALSE; }
    // WIN32_FILE_ATTRIBUTE_DATA: attrs, creation, access, write FILETIMEs, sizeHigh, sizeLow
    *(DWORD *)out = attrs_of(&st, path);
    uint64_t c = to_filetime(st.st_birthtimespec), a = to_filetime(st.st_atimespec), w = to_filetime(st.st_mtimespec);
    memcpy(out + 4, &c, 8); memcpy(out + 12, &a, 8); memcpy(out + 20, &w, 8);
    *(DWORD *)(out + 28) = (DWORD)((uint64_t)st.st_size >> 32);
    *(DWORD *)(out + 32) = (DWORD)st.st_size;
    return TRUE;
}
WINAPI BOOL s_SetFileAttributesW(const WCHAR *name, DWORD attrs) {
    char path[PATH_MAX]; win_path_to_mac(name, path, sizeof path);
    struct stat st; if (stat(path, &st)) { fail(errno); return FALSE; }
    mode_t m = (attrs & 1) ? (st.st_mode & ~(mode_t)0222) : (st.st_mode | S_IWUSR);
    chmod(path, m); return TRUE;
}
WINAPI BOOL s_GetFileInformationByHandleEx(void *h, int cls, uint8_t *out, DWORD size) {
    struct stat st; int fd = file_fd(h);
    if (fd < 0 || fstat(fd, &st)) { shims_set_last_error(6); return FALSE; }
    memset(out, 0, size);
    if (cls == 0 && size >= 40) {             // FileBasicInfo: 4 times + attributes
        uint64_t c = to_filetime(st.st_birthtimespec), a = to_filetime(st.st_atimespec), w = to_filetime(st.st_mtimespec);
        memcpy(out, &c, 8); memcpy(out + 8, &a, 8); memcpy(out + 16, &w, 8); memcpy(out + 24, &w, 8);
        *(DWORD *)(out + 32) = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
        return TRUE;
    }
    if (cls == 1 && size >= 24) {             // FileStandardInfo: alloc, EOF, links, delete, dir
        *(int64_t *)out = st.st_blocks * 512; *(int64_t *)(out + 8) = st.st_size;
        *(DWORD *)(out + 16) = (DWORD)st.st_nlink; out[21] = S_ISDIR(st.st_mode);
        return TRUE;
    }
    shims_set_last_error(87);                 // ERROR_INVALID_PARAMETER
    return FALSE;
}
WINAPI BOOL s_DeleteFileW(const WCHAR *n) { char p[PATH_MAX]; win_path_to_mac(n, p, sizeof p); if (unlink(p)) { fail(errno); return FALSE; } return TRUE; }
WINAPI BOOL s_CreateDirectoryW(const WCHAR *n, void *sa) { (void)sa; char p[PATH_MAX]; win_path_to_mac(n, p, sizeof p); if (mkdir(p, 0755)) { fail(errno); return FALSE; } return TRUE; }
WINAPI BOOL s_RemoveDirectoryW(const WCHAR *n) { char p[PATH_MAX]; win_path_to_mac(n, p, sizeof p); if (rmdir(p)) { fail(errno); return FALSE; } return TRUE; }
WINAPI BOOL s_MoveFileExW(const WCHAR *a, const WCHAR *b, DWORD flags) {
    char pa[PATH_MAX], pb[PATH_MAX]; win_path_to_mac(a, pa, sizeof pa); win_path_to_mac(b, pb, sizeof pb);
    struct stat st;
    if (!(flags & 1) && !stat(pb, &st)) { shims_set_last_error(183); return FALSE; }   // no REPLACE_EXISTING
    if (rename(pa, pb)) { fail(errno); return FALSE; } return TRUE;
}
WINAPI BOOL s_CopyFileW(const WCHAR *a, const WCHAR *b, BOOL fail_if_exists) {
    char pa[PATH_MAX], pb[PATH_MAX]; win_path_to_mac(a, pa, sizeof pa); win_path_to_mac(b, pb, sizeof pb);
    int in = open(pa, O_RDONLY); if (in < 0) { fail(errno); return FALSE; }
    int out = open(pb, O_WRONLY | O_CREAT | O_TRUNC | (fail_if_exists ? O_EXCL : 0), 0644);
    if (out < 0) { fail(errno); close(in); return FALSE; }
    char buf[65536]; ssize_t r;
    while ((r = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)r) != r) break;
    close(in); close(out); return TRUE;
}

// ---- directory search ---------------------------------------------------------------
typedef struct { DIR *d; char dir[PATH_MAX]; char pattern[256]; } find_data;
static void close_find(kobj *o) { find_data *f = o->data; if (f) { closedir(f->d); free(f); } free(o); }

static BOOL fill_find(find_data *f, uint8_t *out) {
    struct dirent *e;
    while ((e = readdir(f->d))) {
        if (fnmatch(f->pattern, e->d_name, FNM_CASEFOLD) && strcmp(f->pattern, "*.*")) continue;
        char full[PATH_MAX * 2]; snprintf(full, sizeof full, "%s/%s", f->dir, e->d_name);
        struct stat st; if (stat(full, &st)) memset(&st, 0, sizeof st);
        // WIN32_FIND_DATAW: attrs, 3 FILETIMEs, sizeHigh, sizeLow, res0, res1, cFileName[260], cAlt[14]
        memset(out, 0, 592);
        *(DWORD *)out = attrs_of(&st, full);
        uint64_t c = to_filetime(st.st_birthtimespec), a = to_filetime(st.st_atimespec), w = to_filetime(st.st_mtimespec);
        memcpy(out + 4, &c, 8); memcpy(out + 12, &a, 8); memcpy(out + 20, &w, 8);
        *(DWORD *)(out + 28) = (DWORD)((uint64_t)st.st_size >> 32);
        *(DWORD *)(out + 32) = (DWORD)st.st_size;
        utf8_to_w(e->d_name, (WCHAR *)(out + 44), 260);
        return TRUE;
    }
    shims_set_last_error(18);   // ERROR_NO_MORE_FILES
    return FALSE;
}
WINAPI void *s_FindFirstFileExW(const WCHAR *spec, int level, uint8_t *out, int op, void *filter, DWORD flags) {
    trace_path("FindFirstFile", spec);
    (void)level; (void)op; (void)filter; (void)flags;
    char path[PATH_MAX]; win_path_to_mac(spec, path, sizeof path);
    find_data *f = calloc(1, sizeof *f);
    char *slash = strrchr(path, '/');
    if (slash) { *slash = 0; snprintf(f->dir, sizeof f->dir, "%s", *path ? path : "/"); snprintf(f->pattern, sizeof f->pattern, "%s", slash + 1); }
    else { snprintf(f->dir, sizeof f->dir, "."); snprintf(f->pattern, sizeof f->pattern, "%s", path); }
    if (!(f->d = opendir(f->dir))) { fail(errno); free(f); return INVALID_HANDLE; }
    if (!fill_find(f, out)) { closedir(f->d); free(f); shims_set_last_error(2); return INVALID_HANDLE; }
    kobj *o = calloc(1, sizeof *o); o->type = K_FILE + 100; o->data = f; o->close = close_find;
    return handle_new(o);
}
WINAPI BOOL s_FindNextFileW(void *h, uint8_t *out) { kobj *o = handle_get(h); return o ? fill_find(o->data, out) : FALSE; }
WINAPI BOOL s_FindClose(void *h) { return s_CloseHandle(h); }

// ANSI variants (Wwise): convert and reuse the W functions.
static void find_w_to_a(const uint8_t *w, uint8_t *a) {     // WIN32_FIND_DATAW -> WIN32_FIND_DATAA
    memcpy(a, w, 44);
    const WCHAR *n = (const WCHAR *)(w + 44);
    char *o = (char *)(a + 44);
    int i = 0;
    for (; i < 259 && n[i]; i++) o[i] = n[i] < 128 ? (char)n[i] : '?';
    o[i] = 0;
    memset(a + 44 + 260, 0, 14);
}
static void a_to_w_path(const char *a, WCHAR *w, size_t n) { size_t i = 0; for (; a && a[i] && i + 1 < n; i++) w[i] = (unsigned char)a[i]; w[i] = 0; }
WINAPI void *s_FindFirstFileExA(const char *spec, int level, uint8_t *out, int op, void *filter, DWORD flags) {
    WCHAR w[PATH_MAX]; uint8_t data[592];
    a_to_w_path(spec, w, PATH_MAX);
    void *h = s_FindFirstFileExW(w, level, data, op, filter, flags);
    if (h != INVALID_HANDLE) find_w_to_a(data, out);
    return h;
}
WINAPI BOOL s_FindNextFileA(void *h, uint8_t *out) {
    uint8_t data[592];
    if (!s_FindNextFileW(h, data)) return FALSE;
    find_w_to_a(data, out);
    return TRUE;
}
WINAPI DWORD s_GetFileAttributesW(const WCHAR *name) {
    uint8_t data[36];
    return s_GetFileAttributesExW(name, 0, data) ? *(DWORD *)data : 0xFFFFFFFFu;   // INVALID_FILE_ATTRIBUTES
}
WINAPI DWORD s_GetFileSize(void *h, DWORD *high) {
    int64_t size;
    if (!s_GetFileSizeEx(h, &size)) return 0xFFFFFFFFu;
    if (high) *high = (DWORD)((uint64_t)size >> 32);
    return (DWORD)size;
}

// ---- well-known directories ---------------------------------------------------------
WINAPI DWORD s_GetCurrentDirectoryW(DWORD n, WCHAR *buf) {
    char cwd[PATH_MAX]; if (!getcwd(cwd, sizeof cwd)) return 0;
    WCHAR w[PATH_MAX + 4]; mac_path_to_win(cwd, w, PATH_MAX + 4);
    size_t len = w_len(w);
    if (n <= len) return (DWORD)len + 1;
    memcpy(buf, w, (len + 1) * 2); return (DWORD)len;
}
WINAPI DWORD s_GetTempPathW(DWORD n, WCHAR *buf) {
    const char *t = getenv("TMPDIR"); char p[PATH_MAX]; snprintf(p, sizeof p, "%s", t ? t : "/tmp/");
    size_t l = strlen(p); if (p[l - 1] != '/') strcat(p, "/");
    WCHAR w[PATH_MAX + 4]; mac_path_to_win(p, w, PATH_MAX + 4);
    size_t len = w_len(w);
    if (n <= len) return (DWORD)len + 1;
    memcpy(buf, w, (len + 1) * 2); return (DWORD)len;
}
WINAPI DWORD s_GetLongPathNameW(const WCHAR *in, WCHAR *out, DWORD n) {
    size_t len = w_len(in);
    if (n <= len) return (DWORD)len + 1;
    memmove(out, in, (len + 1) * 2); return (DWORD)len;
}

// ---- file mappings --------------------------------------------------------------------
typedef struct { int fd; uint64_t size; DWORD protect; } mapping_data;
static void close_mapping(kobj *o) { free(o->data); free(o); }

WINAPI void *s_CreateFileMappingW(void *file, void *sa, DWORD protect, DWORD hi, DWORD lo, const WCHAR *name) {
    (void)sa; (void)name;
    mapping_data *m = calloc(1, sizeof *m);
    m->fd = ((intptr_t)file == -1) ? -1 : file_fd(file);
    m->size = ((uint64_t)hi << 32) | lo;
    m->protect = protect;
    if (!m->size && m->fd >= 0) { struct stat st; fstat(m->fd, &st); m->size = (uint64_t)st.st_size; }
    kobj *o = calloc(1, sizeof *o); o->type = K_MAPPING; o->data = m; o->close = close_mapping;
    return handle_new(o);
}

#define MAX_VIEWS 4096
static struct { void *addr; size_t len; } views[MAX_VIEWS];

WINAPI void *s_MapViewOfFile(void *h, DWORD access, DWORD offhi, DWORD offlo, size_t bytes) {
    kobj *o = handle_get(h);
    if (!o || o->type != K_MAPPING) { shims_set_last_error(6); return NULL; }
    mapping_data *m = o->data;
    uint64_t off = ((uint64_t)offhi << 32) | offlo;
    size_t len = bytes ? bytes : (size_t)(m->size - off);
    int write = (access & 0x2) || (access & 0x1F) == 0x1F;     // FILE_MAP_WRITE / ALL_ACCESS
    int copy = access & 0x1;                                    // FILE_MAP_COPY
    void *p = m->fd >= 0
        ? mmap(NULL, len, PROT_READ | (write || copy ? PROT_WRITE : 0), copy ? MAP_PRIVATE : MAP_SHARED, m->fd, (off_t)off)
        : mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { fail(errno); return NULL; }
    for (int i = 0; i < MAX_VIEWS; i++) if (!views[i].addr) { views[i].addr = p; views[i].len = len; break; }
    return p;
}
WINAPI BOOL s_UnmapViewOfFile(const void *p) {
    for (int i = 0; i < MAX_VIEWS; i++)
        if (views[i].addr == p) { munmap(views[i].addr, views[i].len); views[i].addr = NULL; return TRUE; }
    return FALSE;
}

// ---- virtual memory -----------------------------------------------------------------
static int prot_of(DWORD p) {
    switch (p & 0xFF) {
    case 0x01: return PROT_NONE;
    case 0x02: return PROT_READ;
    case 0x04: case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC;
    case 0x20: return PROT_READ | PROT_EXEC;
    case 0x40: case 0x80: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return PROT_READ | PROT_WRITE;
    }
}
WINAPI void *s_VirtualAlloc(void *addr, size_t size, DWORD type, DWORD protect) {
    size_t pg = (size_t)getpagesize();
    if (addr && (type & 0x1000) && !(type & 0x2000)) {
        // MEM_COMMIT inside an earlier reservation: just set protection.
        uintptr_t a = (uintptr_t)addr & ~(pg - 1);
        size_t len = ((uintptr_t)addr + size - a + pg - 1) & ~(pg - 1);
        if (mprotect((void *)a, len, prot_of(protect))) { fail(errno); return NULL; }
        return addr;
    }
    int prot = (type & 0x1000) ? prot_of(protect) : PROT_NONE;   // reserve-only -> no access yet
    void *p = mmap(addr, size, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { shims_set_last_error(8); return NULL; }
    if (addr && p != addr) { munmap(p, size); shims_set_last_error(487); return NULL; }
    return p;
}
WINAPI BOOL s_VirtualFree(void *addr, size_t size, DWORD type) {
    if (type & 0x8000) {   // MEM_RELEASE (size must be 0): we don't track sizes; leave mapped
        (void)size; return TRUE;
    }
    mprotect(addr, size, PROT_NONE); return TRUE;   // MEM_DECOMMIT
}
WINAPI size_t s_VirtualQuery(const void *addr, uint8_t *mbi, size_t len) {
    // MEMORY_BASIC_INFORMATION: Base, AllocBase, AllocProtect(4)+pad, RegionSize, State, Protect, Type
    if (len < 48) return 0;
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)addr; mach_vm_size_t sz = 0;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj;
    memset(mbi, 0, 48);
    if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS)
        return 0;
    if (a > (uintptr_t)addr) {   // addr is in a free gap before region a
        *(uint64_t *)mbi = (uintptr_t)addr & ~(uint64_t)0xFFF;
        *(uint64_t *)(mbi + 24) = a - *(uint64_t *)mbi;
        *(DWORD *)(mbi + 32) = 0x10000;   // MEM_FREE
        *(DWORD *)(mbi + 36) = 0x01;
        return 48;
    }
    DWORD prot = info.protection == VM_PROT_NONE ? 0x01
               : (info.protection & VM_PROT_EXECUTE) ? ((info.protection & VM_PROT_WRITE) ? 0x40 : 0x20)
               : (info.protection & VM_PROT_WRITE) ? 0x04 : 0x02;
    // Like Windows: BaseAddress is the page containing addr and RegionSize runs from there to
    // the end of the region (not the whole region). The GC sizes thread stacks this way.
    uint64_t page = (uintptr_t)addr & ~(uint64_t)0xFFF;
    *(uint64_t *)mbi = page; *(uint64_t *)(mbi + 8) = a; *(DWORD *)(mbi + 16) = prot;
    *(uint64_t *)(mbi + 24) = a + sz - page;
    *(DWORD *)(mbi + 32) = 0x1000;        // MEM_COMMIT
    *(DWORD *)(mbi + 36) = prot;
    *(DWORD *)(mbi + 40) = 0x20000;       // MEM_PRIVATE
    return 48;
}

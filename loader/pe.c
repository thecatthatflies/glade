#include "quiet_exit.h"
#include "pe.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define RVA(img, rva) ((img)->base + (rva))

#pragma pack(push, 1)
typedef struct { uint32_t va, size; } dir_t;
typedef struct {
    char name[8]; uint32_t vsize, va, rawsize, rawptr, relocptr, lineptr;
    uint16_t nrelocs, nlines; uint32_t flags;
} section_t;
typedef struct {
    uint32_t chars, timestamp; uint16_t major, minor;
    uint32_t name, base, nfuncs, nnames, funcs, names, ordinals;
} export_dir_t;
typedef struct { uint32_t ilt, timestamp, forwarder, name, iat; } import_desc_t;
#pragma pack(pop)

enum { DIR_EXPORT = 0, DIR_IMPORT = 1, DIR_EXCEPTION = 3, DIR_BASERELOC = 5, DIR_TLS = 9 };

// ---- "not implemented" stubs --------------------------------------------------------
// Each unresolved import gets a tiny x86-64 thunk:
//     mov ecx, <index> ; movabs rax, unimplemented ; jmp rax
// (17 bytes, laid out 32 bytes apart). The handler prints which import was called and
// stops, so a missing shim shows up by name instead of as a random crash.
#define MAX_STUBS 1024
#define STUB_STRIDE 32
static const char *stub_names[MAX_STUBS];
static int stub_count;
static uint8_t *stub_page;

const char *pe_unimplemented_name(int i) { return (i >= 0 && i < stub_count) ? stub_names[i] : "?"; }

static WINAPI void unimplemented(int index) {
    fprintf(stderr, "\n[pe] called an unimplemented import: %s\n", pe_unimplemented_name(index));
    fflush(stderr);
    quiet_exit();
}

static void *make_stub(const char *dll, const char *name) {
    if (!stub_page) {
        stub_page = mmap(NULL, MAX_STUBS * STUB_STRIDE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (stub_page == MAP_FAILED) { perror("mmap stubs"); exit(1); }
    }
    if (stub_count >= MAX_STUBS) { fprintf(stderr, "[pe] too many stubs\n"); exit(1); }
    mprotect(stub_page, MAX_STUBS * STUB_STRIDE, PROT_READ | PROT_WRITE);   // sealed after each load
    char *label = malloc(strlen(dll) + strlen(name) + 2);
    sprintf(label, "%s!%s", dll, name);
    int i = stub_count++;
    stub_names[i] = label;
    uint8_t *p = stub_page + i * STUB_STRIDE;
    p[0] = 0xB9; memcpy(p + 1, &i, 4);                               // mov ecx, i
    p[5] = 0x48; p[6] = 0xB8;                                         // movabs rax, imm64
    uint64_t h = (uint64_t)(uintptr_t)unimplemented; memcpy(p + 7, &h, 8);
    p[15] = 0xFF; p[16] = 0xE0;                                       // jmp rax
    return p;
}

static void seal_stubs(void) {
    if (stub_page) mprotect(stub_page, MAX_STUBS * STUB_STRIDE, PROT_READ | PROT_EXEC);
}

// ---- loading ----------------------------------------------------------------------
static void *find_shim(const pe_shim *shims, const char *dll, const char *name) {
    for (const pe_shim *s = shims; s && s->name; s++)
        if (!strcasecmp(s->dll, dll) && !strcmp(s->name, name)) return s->fn;
    return NULL;
}

int pe_load(const char *path, const pe_shim *shims, pe_image *img) {
    memset(img, 0, sizeof *img);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return -1; }
    struct stat st; fstat(fd, &st);
    uint8_t *file = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) { perror("mmap file"); return -1; }

    if (file[0] != 'M' || file[1] != 'Z') { fprintf(stderr, "[pe] not a PE file\n"); return -1; }
    uint32_t nt = *(uint32_t *)(file + 0x3C);
    if (memcmp(file + nt, "PE\0\0", 4)) { fprintf(stderr, "[pe] bad NT signature\n"); return -1; }
    uint8_t *coff = file + nt + 4, *opt = coff + 20;
    uint16_t nsections = *(uint16_t *)(coff + 2), optsize = *(uint16_t *)(coff + 16);
    if (*(uint16_t *)opt != 0x20B) { fprintf(stderr, "[pe] not PE32+ (64-bit)\n"); return -1; }
    img->entry_rva = *(uint32_t *)(opt + 16);
    img->preferred = *(uint64_t *)(opt + 24);
    img->size = *(uint32_t *)(opt + 56);
    uint32_t headers = *(uint32_t *)(opt + 60);
    uint32_t ndirs = *(uint32_t *)(opt + 108);
    dir_t *dirs = (dir_t *)(opt + 112);
    section_t *sec = (section_t *)(opt + optsize);

    // Try the preferred base first (saves relocating), else anywhere.
    uint8_t *base = mmap((void *)(uintptr_t)img->preferred, img->size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) { perror("mmap image"); return -1; }
    img->base = base;
    memcpy(base, file, headers);
    for (int i = 0; i < nsections; i++) {
        uint32_t n = sec[i].rawsize < sec[i].vsize ? sec[i].rawsize : sec[i].vsize;
        if (n) memcpy(base + sec[i].va, file + sec[i].rawptr, n);
    }

    // Base relocations.
    int64_t delta = (int64_t)((uintptr_t)base - img->preferred);
    if (delta && ndirs > DIR_BASERELOC && dirs[DIR_BASERELOC].size) {
        uint8_t *p = RVA(img, dirs[DIR_BASERELOC].va), *end = p + dirs[DIR_BASERELOC].size;
        while (p < end) {
            uint32_t page = *(uint32_t *)p, blk = *(uint32_t *)(p + 4);
            if (!blk) break;
            for (uint16_t *e = (uint16_t *)(p + 8); (uint8_t *)e < p + blk; e++) {
                int type = *e >> 12, off = *e & 0xFFF;
                if (type == 10) *(uint64_t *)(base + page + off) += delta;       // DIR64
                else if (type != 0) { fprintf(stderr, "[pe] reloc type %d\n", type); return -1; }
            }
            p += blk;
        }
    }

    // Imports.
    if (ndirs > DIR_IMPORT && dirs[DIR_IMPORT].size) {
        for (import_desc_t *d = (import_desc_t *)RVA(img, dirs[DIR_IMPORT].va); d->name; d++) {
            const char *dll = (const char *)RVA(img, d->name);
            uint64_t *ilt = (uint64_t *)RVA(img, d->ilt ? d->ilt : d->iat);
            uint64_t *iat = (uint64_t *)RVA(img, d->iat);
            for (; *ilt; ilt++, iat++) {
                char ordname[32]; const char *name;
                if (*ilt >> 63) { snprintf(ordname, sizeof ordname, "#%u", (unsigned)(*ilt & 0xFFFF)); name = ordname; }
                else name = (const char *)RVA(img, (uint32_t)*ilt + 2);
                void *fn = find_shim(shims, dll, name);
                if (!fn) { fn = make_stub(dll, name); img->unresolved++; }
                *iat = (uint64_t)(uintptr_t)fn;
            }
        }
    }
    seal_stubs();

    if (ndirs > DIR_EXPORT) { img->export_rva = dirs[DIR_EXPORT].va; img->export_size = dirs[DIR_EXPORT].size; }
    if (ndirs > DIR_EXCEPTION) { img->pdata_rva = dirs[DIR_EXCEPTION].va; img->pdata_size = dirs[DIR_EXCEPTION].size; }
    if (ndirs > DIR_TLS) img->tls_rva = dirs[DIR_TLS].va;

    // Section protections: code read+execute, everything else read+write.
    for (int i = 0; i < nsections; i++) {
        uintptr_t start = (uintptr_t)base + sec[i].va, len = sec[i].vsize;
        uintptr_t pg = start & ~(uintptr_t)(getpagesize() - 1);
        int prot = (sec[i].flags & 0x20000000) ? PROT_READ | PROT_EXEC : PROT_READ | PROT_WRITE;
        if (mprotect((void *)pg, start + len - pg, prot)) { perror("mprotect"); return -1; }
    }
    munmap(file, st.st_size);
    return 0;
}

void *pe_export(const pe_image *img, const char *name) {
    if (!img->export_rva) return NULL;
    export_dir_t *e = (export_dir_t *)RVA(img, img->export_rva);
    uint32_t *names = (uint32_t *)RVA(img, e->names), *funcs = (uint32_t *)RVA(img, e->funcs);
    uint16_t *ords = (uint16_t *)RVA(img, e->ordinals);
    for (uint32_t i = 0; i < e->nnames; i++)
        if (!strcmp((const char *)RVA(img, names[i]), name)) return RVA(img, funcs[ords[i]]);
    return NULL;
}

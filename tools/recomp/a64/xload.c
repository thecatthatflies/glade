// Loads an x86-64 Mach-O image (UnityPlayer.dylib) into an arm64 process for its lifted code: a
// small dyld (roadmap step 5, stage 4). The image's code never runs; its data does, and the lifted
// code reads and writes it through slide-relative addresses, so the image is mapped as dyld would
// map it: segments at base + vmaddr, pointers rebased, imports bound.
//
// Imports: a data symbol (NSApp, kCFAllocatorDefault, an Objective-C class, __stack_chk_guard)
// binds to the native one, since the two architectures share data layouts. A function binds to a
// marker address in a reserved range; a call there from lifted code goes to the import's thunk
// (a64/thunk.c). Weak binds keep the image's own definitions.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/fixup-chains.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "a64.h"

uint64_t a64_code_lo, a64_code_hi;
x_image *a64_images[8];
unsigned a64_nimages;
x_image *a64_image_at(uint64_t addr) {
    // Most values asked about (arguments of native calls) are in no image: the span of all of
    // them first, recomputed when one is added.
    static unsigned seen;
    static uint64_t lo, hi;
    if (seen != a64_nimages) {
        uint64_t l = ~0ull, h = 0;
        for (unsigned i = 0; i < a64_nimages; i++) {
            if (a64_images[i]->base < l) l = a64_images[i]->base;
            if (a64_images[i]->base + a64_images[i]->size > h) h = a64_images[i]->base + a64_images[i]->size;
        }
        lo = l, hi = h, seen = a64_nimages;
    }
    if (addr < lo || addr >= hi) return NULL;
    for (unsigned i = 0; i < a64_nimages; i++)
        if (addr - a64_images[i]->base < a64_images[i]->size) return a64_images[i];
    return NULL;
}

x_import *x_imports;
unsigned x_nimports;
uint64_t x_marker_base;
static unsigned cap_imports;

static uint64_t uleb(const uint8_t **p) {
    uint64_t v = 0; int s = 0;
    for (;;) { uint8_t b = *(*p)++; v |= (uint64_t)(b & 0x7f) << s; s += 7; if (!(b & 0x80)) return v; }
}
static int64_t sleb(const uint8_t **p) {
    int64_t v = 0; int s = 0; uint8_t b;
    do { b = *(*p)++; v |= (int64_t)(b & 0x7f) << s; s += 7; } while (b & 0x80);
    if (s < 64 && (b & 0x40)) v |= -(1ll << s);
    return v;
}

// Is p native code? It is if it lies in a section of instructions of the image that holds it (by
// section: arm64's system libraries keep constants such as kCFAllocatorDefault in __TEXT too).
int x_is_native_code(const void *p) {
    Dl_info di;
    if (!dladdr(p, &di) || !di.dli_fbase) return 0;
    const struct mach_header_64 *mh = di.dli_fbase;
    intptr_t slide = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if ((const void *)_dyld_get_image_header(i) == mh) { slide = _dyld_get_image_vmaddr_slide(i); break; }
    const struct load_command *lc = (const struct load_command *)(mh + 1);
    for (uint32_t c = 0; c < mh->ncmds; c++, lc = (const void *)((const char *)lc + lc->cmdsize))
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)lc;
            uint64_t lo = sg->vmaddr + slide;
            if ((uint64_t)(uintptr_t)p < lo || (uint64_t)(uintptr_t)p >= lo + sg->vmsize) continue;
            if (!(sg->initprot & VM_PROT_EXECUTE)) return 0;
            const struct section_64 *sc = (const struct section_64 *)(sg + 1);
            for (uint32_t k = 0; k < sg->nsects; k++)
                if ((uint64_t)(uintptr_t)p >= sc[k].addr + slide && (uint64_t)(uintptr_t)p < sc[k].addr + slide + sc[k].size)
                    return (sc[k].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0;
            return 1;
        }
    return 0;
}

static uint64_t import_marker(const char *name, void *native) {
    for (unsigned i = 0; i < x_nimports; i++)
        if (!strcmp(x_imports[i].name, name)) return x_marker_base + 16ull * i;
    if (x_nimports == cap_imports) {
        cap_imports = cap_imports ? cap_imports * 2 : 1024;
        x_imports = realloc(x_imports, cap_imports * sizeof *x_imports);
    }
    x_import *im = &x_imports[x_nimports];
    memset(im, 0, sizeof *im);
    im->name = strdup(name);
    im->fn = native;
    a64_classify(im);
    return x_marker_base + 16ull * x_nimports++;
}

static void bind_one(x_image *img, uint64_t addr, const char *sym, int64_t addend, int weak, unsigned *unresolved) {
    uint64_t *slot = (uint64_t *)(uintptr_t)(img->base + addr);
    if (weak) return;                        // keep the image's own definition
    void *p = dlsym(RTLD_DEFAULT, sym[0] == '_' ? sym + 1 : sym);
    const char *dollar = strchr(sym, '$');
    if (!p && dollar) {                      // x86's variants (stat$INODE64, fopen$UNIX2003, ...): arm64
        char plain[256];                     // has only the modern ones, by the plain name, with the
        size_t n = (size_t)(dollar - sym);   // same layouts ($INODE64's stat and dirent)
        if (n < sizeof plain) {
            memcpy(plain, sym, n);
            plain[n] = 0;
            p = dlsym(RTLD_DEFAULT, plain[0] == '_' ? plain + 1 : plain);
        }
    }
    if (p && !x_is_native_code(p)) { *slot = (uint64_t)(uintptr_t)p + addend; return; }
    if (!p) (*unresolved)++;
    *slot = import_marker(sym, p) + addend;  // a function, or missing (its thunk says so if called)
}

static void run_binds(x_image *img, const uint8_t *p, const uint8_t *end, int lazy, int weak, unsigned *unresolved) {
    const char *sym = NULL;
    int64_t addend = 0;
    uint64_t addr = 0;
    while (p < end) {
        uint8_t b = *p++, op = b & 0xf0, imm = b & 0x0f;
        switch (op) {
        case 0x00: if (!lazy) return; break;                          // DONE (separates lazy entries)
        case 0x10: case 0x30: break;                                   // dylib ordinal (flat lookup here)
        case 0x20: uleb(&p); break;
        case 0x40: sym = (const char *)p; p += strlen(sym) + 1; break; // symbol name
        case 0x50: break;                                              // type: pointer
        case 0x60: addend = sleb(&p); break;
        case 0x70: addr = img->seg_addr[imm] + uleb(&p); break;
        case 0x80: addr += uleb(&p); break;
        case 0x90: bind_one(img, addr, sym, addend, weak, unresolved); addr += 8; break;
        case 0xa0: bind_one(img, addr, sym, addend, weak, unresolved); addr += 8 + uleb(&p); break;
        case 0xb0: bind_one(img, addr, sym, addend, weak, unresolved); addr += 8 + imm * 8ull; break;
        case 0xc0: {
            uint64_t count = uleb(&p), skip = uleb(&p);
            for (uint64_t i = 0; i < count; i++) { bind_one(img, addr, sym, addend, weak, unresolved); addr += 8 + skip; }
            break;
        }
        default: fprintf(stderr, "[xload] bind opcode %#x?\n", b); return;
        }
    }
}

static void run_rebases(x_image *img, const uint8_t *p, const uint8_t *end) {
    uint64_t addr = 0, slide = img->base;
    while (p < end) {
        uint8_t b = *p++, op = b & 0xf0, imm = b & 0x0f;
        switch (op) {
        case 0x00: return;
        case 0x10: break;                                              // type: pointer
        case 0x20: addr = img->seg_addr[imm] + uleb(&p); break;
        case 0x30: addr += uleb(&p); break;
        case 0x40: addr += imm * 8ull; break;
        case 0x50: for (int i = 0; i < imm; i++) { *(uint64_t *)(uintptr_t)(img->base + addr) += slide; addr += 8; } break;
        case 0x60: { uint64_t n = uleb(&p); for (uint64_t i = 0; i < n; i++) { *(uint64_t *)(uintptr_t)(img->base + addr) += slide; addr += 8; } break; }
        case 0x70: *(uint64_t *)(uintptr_t)(img->base + addr) += slide; addr += 8 + uleb(&p); break;
        case 0x80: {
            uint64_t n = uleb(&p), skip = uleb(&p);
            for (uint64_t i = 0; i < n; i++) { *(uint64_t *)(uintptr_t)(img->base + addr) += slide; addr += 8 + skip; }
            break;
        }
        default: fprintf(stderr, "[xload] rebase opcode %#x?\n", b); return;
        }
    }
}

// Chained fixups (newer toolchains: LC_DYLD_CHAINED_FIXUPS): each page's pointers form a chain
// through the data itself, each entry a rebase (target address) or a bind (an import index).
static int run_chained(x_image *img, const uint8_t *file, const struct linkedit_data_command *cf, unsigned *unresolved) {
    const struct dyld_chained_fixups_header *h = (const void *)(file + cf->dataoff);
    if (h->fixups_version != 0) return -1;
    const char *syms = (const char *)h + h->symbols_offset;
    const uint8_t *imports = (const uint8_t *)h + h->imports_offset;
    const struct dyld_chained_starts_in_image *si = (const void *)((const uint8_t *)h + h->starts_offset);
    for (uint32_t sg = 0; sg < si->seg_count; sg++) {
        if (!si->seg_info_offset[sg]) continue;
        const struct dyld_chained_starts_in_segment *ss = (const void *)((const uint8_t *)si + si->seg_info_offset[sg]);
        if (ss->pointer_format != DYLD_CHAINED_PTR_64 && ss->pointer_format != DYLD_CHAINED_PTR_64_OFFSET) {
            fprintf(stderr, "[xload] chained pointer format %u?\n", ss->pointer_format);
            return -1;
        }
        for (uint16_t pg = 0; pg < ss->page_count; pg++) {
            uint16_t start = ss->page_start[pg];
            if (start == DYLD_CHAINED_PTR_START_NONE) continue;
            uint64_t addr = ss->segment_offset + (uint64_t)pg * ss->page_size + start;
            for (;;) {
                uint64_t *slot = (uint64_t *)(uintptr_t)(img->base + addr), v = *slot, next;
                if (v >> 63) {                                    // bind
                    const struct dyld_chained_ptr_64_bind *b = (const void *)&v;
                    uint32_t name_off;
                    int64_t addend = b->addend;
                    switch (h->imports_format) {
                    case DYLD_CHAINED_IMPORT: name_off = ((const struct dyld_chained_import *)imports)[b->ordinal].name_offset; break;
                    case DYLD_CHAINED_IMPORT_ADDEND: {
                        const struct dyld_chained_import_addend *ia = &((const struct dyld_chained_import_addend *)imports)[b->ordinal];
                        name_off = ia->name_offset; addend += ia->addend; break;
                    }
                    default: {
                        const struct dyld_chained_import_addend64 *ia = &((const struct dyld_chained_import_addend64 *)imports)[b->ordinal];
                        name_off = (uint32_t)ia->name_offset; addend += (int64_t)ia->addend; break;
                    }
                    }
                    next = b->next;
                    bind_one(img, addr, syms + name_off, addend, 0, unresolved);
                } else {                                          // rebase: an address in the image
                    const struct dyld_chained_ptr_64_rebase *r = (const void *)&v;
                    next = r->next;
                    *slot = img->base + r->target + ((uint64_t)r->high8 << 56);
                }
                if (!next) break;
                addr += next * 4;
            }
        }
    }
    return 0;
}

// ---- thread-local variables -------------------------------------------------------------------
// dyld would point each __thread_vars descriptor {thunk, key, offset} at its tlv_get_addr with a
// key of its own; here the thunk is an address the thunks intercept (tlv_get) and the key indexes
// tlvs[]. A thread's block is a copy of the image's TLV template (its __thread_data, then
// __thread_bss's zeros), made on the thread's first access. x86's convention for the thunk: the
// descriptor in rdi, the address back in rax, every other register kept.
#include <pthread.h>
typedef struct { uint64_t lo, size; pthread_key_t key; } tlv_image;
static tlv_image tlvs[8];
static unsigned ntlv;
#define X_TLV_THUNK 0x7a7a746c76000000ull

static void tlv_get(cpu_t *c) {
    const uint64_t *d = (const uint64_t *)(uintptr_t)c->gpr[RDI];
    tlv_image *t = &tlvs[d[1] < ntlv ? d[1] : 0];
    uint8_t *blk = pthread_getspecific(t->key);
    if (!blk) {
        blk = malloc(t->size ? t->size : 1);
        memcpy(blk, (const void *)(uintptr_t)t->lo, t->size);
        pthread_setspecific(t->key, blk);
    }
    c->gpr[RAX] = (uint64_t)(uintptr_t)blk + d[2];
    c->gpr[RSP] += 8;                        // the thunk's ret
}

static void tlv_setup(x_image *img, const struct mach_header_64 *mh) {
    uint64_t lo = ~0ull, hi = 0, vlo = 0, vn = 0;
    const struct load_command *lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const void *)lc;
        const struct section_64 *sc = (const struct section_64 *)(sg + 1);
        for (uint32_t k = 0; k < sg->nsects; k++) {
            uint32_t type = sc[k].flags & SECTION_TYPE;
            if (type == S_THREAD_LOCAL_REGULAR || type == S_THREAD_LOCAL_ZEROFILL) {
                if (sc[k].addr < lo) lo = sc[k].addr;
                if (sc[k].addr + sc[k].size > hi) hi = sc[k].addr + sc[k].size;
            }
            if (type == S_THREAD_LOCAL_VARIABLES) vlo = sc[k].addr, vn = sc[k].size / 24;
        }
    }
    if (!vn || ntlv == sizeof tlvs / sizeof *tlvs) return;
    tlv_image *t = &tlvs[ntlv];
    t->lo = img->base + (lo == ~0ull ? 0 : lo);
    t->size = hi > lo ? hi - lo : 0;
    pthread_key_create(&t->key, free);
    uint64_t *d = (uint64_t *)(uintptr_t)(img->base + vlo);
    for (uint64_t i = 0; i < vn; i++) d[3 * i] = X_TLV_THUNK, d[3 * i + 1] = ntlv;
    if (!ntlv) a64_intercept(X_TLV_THUNK, tlv_get);
    ntlv++;
    fprintf(stderr, "[xload] %llu thread-local variables (%llu bytes a thread)\n", (unsigned long long)vn, (unsigned long long)t->size);
}

int x_load(const char *path, x_image *img) {
    memset(img, 0, sizeof *img);
    img->path = strdup(path);
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    uint8_t *file = malloc(n);
    fseek(f, 0, SEEK_SET);
    if (fread(file, 1, n, f) != (size_t)n) { fclose(f); return -1; }
    fclose(f);
    const struct mach_header_64 *mh = (const void *)file;
    if (mh->magic != MH_MAGIC_64 || mh->cputype != CPU_TYPE_X86_64) { fprintf(stderr, "[xload] %s: not a thin x86-64 image\n", path); return -1; }
    const struct dyld_info_command *di = NULL;
    const struct symtab_command *st = NULL;
    const struct linkedit_data_command *chained = NULL;
    uint64_t linkedit_vm = 0, linkedit_off = 0;
    uint64_t top = 0;
    unsigned nseg = 0;
    const struct load_command *lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize)) {
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)lc;
            if (nseg < 16) img->seg_addr[nseg++] = sg->vmaddr;
            if (!strcmp(sg->segname, "__LINKEDIT")) linkedit_vm = sg->vmaddr, linkedit_off = sg->fileoff;
            if (sg->vmaddr + sg->vmsize > top) top = sg->vmaddr + sg->vmsize;
        }
        if (lc->cmd == LC_DYLD_INFO_ONLY || lc->cmd == LC_DYLD_INFO) di = (const void *)lc;
        if (lc->cmd == LC_SYMTAB) st = (const void *)lc;
        if (lc->cmd == LC_DYLD_CHAINED_FIXUPS) chained = (const void *)lc;
    }
    // The libraries it links, as dyld would load them: the system ones exist natively (the
    // app's own x86 libraries can't be loaded; their imports stay missing).
    lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize))
        if (lc->cmd == LC_LOAD_DYLIB || lc->cmd == LC_LOAD_WEAK_DYLIB || lc->cmd == LC_REEXPORT_DYLIB) {
            const char *dl = (const char *)lc + ((const struct dylib_command *)lc)->dylib.name.offset;
            if (dl[0] == '/' && !dlopen(dl, RTLD_GLOBAL | RTLD_LAZY))
                fprintf(stderr, "[xload] can't load %s: %s\n", dl, dlerror());
        }
    uint8_t *base = mmap(NULL, top, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) return -1;
    lc = (const void *)(mh + 1);
    for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const void *)((const char *)lc + lc->cmdsize))
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *sg = (const void *)lc;
            if (sg->filesize) memcpy(base + sg->vmaddr, file + sg->fileoff, sg->filesize);
            if (sg->initprot & VM_PROT_EXECUTE) {
                img->text_lo = (uint64_t)(uintptr_t)base + sg->vmaddr;
                img->text_hi = img->text_lo + sg->vmsize;
            }
        }
    img->base = (uint64_t)(uintptr_t)base;
    img->size = top;
    if (st && linkedit_vm) {
        img->symtab = img->base + linkedit_vm + (st->symoff - linkedit_off);
        img->strtab = img->base + linkedit_vm + (st->stroff - linkedit_off);
        img->nsyms = st->nsyms;
    }
    if (!x_marker_base) {                    // marker addresses: a reserved range nothing else uses
        void *m = mmap(NULL, 1 << 24, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        x_marker_base = (uint64_t)(uintptr_t)m;
    }
    unsigned unresolved = 0, before = x_nimports;
    if (chained && run_chained(img, file, chained, &unresolved)) return -1;
    if (di) {
        run_rebases(img, file + di->rebase_off, file + di->rebase_off + di->rebase_size);
        run_binds(img, file + di->bind_off, file + di->bind_off + di->bind_size, 0, 0, &unresolved);
        run_binds(img, file + di->lazy_bind_off, file + di->lazy_bind_off + di->lazy_bind_size, 1, 0, &unresolved);
        run_binds(img, file + di->weak_bind_off, file + di->weak_bind_off + di->weak_bind_size, 0, 1, &unresolved);
    }
    tlv_setup(img, mh);                      // after the binds (which bound the thunks to _tlv_bootstrap)
    free(file);
    if (a64_nimages < 8) a64_images[a64_nimages++] = img;
    if (!a64_code_hi || img->text_lo < a64_code_lo) a64_code_lo = img->text_lo;
    if (img->text_hi > a64_code_hi) a64_code_hi = img->text_hi;
    fprintf(stderr, "[xload] %s at %p: %u new function imports (%u binds not found natively)\n",
            strrchr(path, '/') ? strrchr(path, '/') + 1 : path, base, x_nimports - before, unresolved);
    return 0;
}

#include <mach-o/nlist.h>
uint64_t x_symbol(const x_image *img, const char *name) {
    const struct nlist_64 *nl = (const struct nlist_64 *)(uintptr_t)img->symtab;
    for (uint64_t i = 0; i < img->nsyms; i++)
        if ((nl[i].n_type & N_TYPE) == N_SECT && !strcmp((const char *)(uintptr_t)(img->strtab + nl[i].n_un.n_strx), name))
            return img->base + nl[i].n_value;
    return 0;
}

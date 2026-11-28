#include "teb.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static pthread_key_t teb_key;
static uint8_t *fake_peb;
static pe_image *module;

// Module TLS (from the PE TLS directory).
static uint8_t *tls_template;
static size_t tls_template_size, tls_zero_fill;
static uint32_t *tls_index_ptr;
static void **tls_callbacks;

static int process_ready;   // set once the main thread's TEB + DllMain setup is done

typedef void (WINAPI *tls_callback_fn)(void *module, uint32_t reason, void *reserved);

uint8_t *teb_current(void) {
    uint8_t *teb = pthread_getspecific(teb_key);
    if (teb) return teb;
    teb = calloc(1, TEB_SIZE);
    pthread_t self = pthread_self();
    uint8_t *stack_top = pthread_get_stackaddr_np(self);   // highest address
    size_t stack_size = pthread_get_stacksize_np(self);
    *(void **)(teb + TEB_STACK_BASE) = stack_top;
    *(void **)(teb + TEB_STACK_LIMIT) = stack_top - stack_size;
    *(void **)(teb + TEB_SELF) = teb;
    *(void **)(teb + TEB_PEB) = fake_peb;
    uint64_t tid; pthread_threadid_np(NULL, &tid);
    *(uint64_t *)(teb + TEB_CLIENT_ID) = (uint64_t)getpid();
    *(uint64_t *)(teb + TEB_CLIENT_ID + 8) = tid;
    if (tls_index_ptr) {
        // ThreadLocalStoragePointer -> array of per-module TLS blocks; ours is at _tls_index.
        void **array = calloc(*tls_index_ptr + 1, sizeof(void *));
        uint8_t *block = calloc(1, tls_template_size + tls_zero_fill + 16);
        memcpy(block, tls_template, tls_template_size);
        array[*tls_index_ptr] = block;
        *(void ***)(teb + TEB_TLS_POINTER) = array;
    }
    pthread_setspecific(teb_key, teb);
    // A thread touching DLL code for the first time after process setup (our CreateThread
    // threads, or the Mac player's own threads calling il2cpp_*): run DLL_THREAD_ATTACH like
    // Windows does for every new thread.
    if (process_ready) teb_run_tls_callbacks(2);
    return teb;
}

void teb_mark_process_ready(void) { process_ready = 1; }

void teb_run_tls_callbacks(uint32_t reason) {
    for (void **cb = tls_callbacks; cb && *cb; cb++)
        ((tls_callback_fn)*cb)(module ? module->base : NULL, reason, NULL);
}

// ---- gs patching --------------------------------------------------------------------
// Matches: [65] [REX.W (48-4F, W set)] 8B ModRM(mod=00, rm=100) SIB(0x25) disp32
//   = mov r64, qword gs:[disp32]                                      (9 bytes)
// Replaced with: E8 rel32 (call thunk) ; 0F 1F 40 00 (4-byte NOP)
// Thunk:  65 REX 8B ModRM(reg, rm=100) 25 <key*8>   mov reg, gs:[key*8]    (our TEB)
//         REX 8B ModRM(10, reg, reg) [SIB 24] disp32   mov reg, [reg+disp32]
//         C3                                           ret
static uint8_t *thunk_page, *thunk_next;
static size_t thunk_cap;

static uint8_t *alloc_thunk(uint8_t *near, size_t n) {
    if (!thunk_page) {
        thunk_cap = 1 << 16;
        // Place the thunks just past the image so a rel32 call reaches them.
        uintptr_t hint = ((uintptr_t)near + (1u << 30)) & ~(uintptr_t)0xFFFF;
        thunk_page = mmap((void *)hint, thunk_cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (thunk_page == MAP_FAILED) { perror("mmap thunks"); exit(1); }
        thunk_next = thunk_page;
    }
    if (thunk_next + n > thunk_page + thunk_cap) { fprintf(stderr, "[teb] out of thunk space\n"); exit(1); }
    uint8_t *t = thunk_next;
    thunk_next += (n + 15) & ~(size_t)15;
    return t;
}

int teb_patch_gs(uint8_t *code, size_t len, int *unhandled) {
    int patched = 0;
    if (unhandled) *unhandled = 0;
    for (size_t i = 0; i + 9 <= len; i++) {
        if (code[i] != 0x65) continue;
        uint8_t rex = code[i + 1], op = code[i + 2], modrm = code[i + 3], sib = code[i + 4];
        int is_rexw = (rex & 0xF8) == 0x48;
        if (!(is_rexw && op == 0x8B && (modrm & 0xC7) == 0x04 && sib == 0x25)) {
            // A gs prefix in some other form; count it so the caller knows (could also be data).
            if (unhandled && (is_rexw || op == 0x8B)) (*unhandled)++;
            continue;
        }
        int32_t disp; memcpy(&disp, code + i + 5, 4);
        int reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
        int lo = reg & 7, hi = reg >> 3;

        uint8_t t[32]; int n = 0;
        t[n++] = 0x65; t[n++] = 0x48 | (hi << 2); t[n++] = 0x8B; t[n++] = (uint8_t)((lo << 3) | 4); t[n++] = 0x25;
        int32_t keyoff = (int32_t)(teb_key * sizeof(void *)); memcpy(t + n, &keyoff, 4); n += 4;
        t[n++] = 0x48 | (hi << 2) | hi; t[n++] = 0x8B; t[n++] = (uint8_t)(0x80 | (lo << 3) | lo);
        if (lo == 4) t[n++] = 0x24;                                   // rsp/r12 base needs SIB
        memcpy(t + n, &disp, 4); n += 4;
        t[n++] = 0xC3;

        uint8_t *thunk = alloc_thunk(code, n);
        memcpy(thunk, t, n);
        int64_t rel = (int64_t)(thunk - (code + i + 5));
        if (rel != (int32_t)rel) { fprintf(stderr, "[teb] thunk out of rel32 range\n"); exit(1); }
        int32_t rel32 = (int32_t)rel;
        code[i] = 0xE8; memcpy(code + i + 1, &rel32, 4);
        code[i + 5] = 0x0F; code[i + 6] = 0x1F; code[i + 7] = 0x40; code[i + 8] = 0x00;
        patched++;
        i += 8;
    }
    if (thunk_page) mprotect(thunk_page, thunk_cap, PROT_READ | PROT_EXEC);
    return patched;
}

// ---- process setup ----------------------------------------------------------------
#pragma pack(push, 1)
typedef struct {
    uint64_t start, end, index_addr, callbacks_addr; uint32_t zero_fill, characteristics;
} tls_dir64;
#pragma pack(pop)

int teb_init_process(pe_image *img) {
    module = img;
    if (pthread_key_create(&teb_key, NULL)) { perror("pthread_key_create"); return -1; }
    fake_peb = calloc(1, 0x1000);
    if (img->tls_rva) {
        tls_dir64 *d = (tls_dir64 *)(img->base + img->tls_rva);
        // Addresses in the TLS directory are absolute VAs (already relocated by pe_load).
        tls_template = (uint8_t *)(uintptr_t)d->start;
        tls_template_size = d->end - d->start;
        tls_zero_fill = d->zero_fill;
        tls_index_ptr = (uint32_t *)(uintptr_t)d->index_addr;
        *tls_index_ptr = 0;
        tls_callbacks = (void **)(uintptr_t)d->callbacks_addr;
    }

    // Patch gs loads in executable sections (temporarily writable).
    int total = 0, unhandled_total = 0;
    uint8_t *nt = img->base + *(uint32_t *)(img->base + 0x3C);
    uint16_t nsec = *(uint16_t *)(nt + 6), optsize = *(uint16_t *)(nt + 20);
    uint8_t *sec = nt + 24 + optsize;
    size_t pg = (size_t)getpagesize();
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t vsize = *(uint32_t *)(sec + 8), va = *(uint32_t *)(sec + 12), flags = *(uint32_t *)(sec + 36);
        if (!(flags & 0x20000000)) continue;
        uint8_t *start = img->base + va;
        uintptr_t p0 = (uintptr_t)start & ~(pg - 1);
        size_t span = (uintptr_t)start + vsize - p0;
        mprotect((void *)p0, span, PROT_READ | PROT_WRITE);
        int unhandled = 0;
        total += teb_patch_gs(start, vsize, &unhandled);
        unhandled_total += unhandled;
        mprotect((void *)p0, span, PROT_READ | PROT_EXEC);
    }
    teb_current();
    // unhandled_total counts any 0x65 byte next to a REX.W/MOV byte, which also happens inside
    // ordinary instructions and immediates, so it is not a list of missed sites. The real
    // check is analysis/gs-sites.txt (full disassembly): 11 gs loads, all of the patched form.
    (void)unhandled_total;
    fprintf(stderr, "[teb] pthread key %lu, patched %d gs loads\n", (unsigned long)teb_key, total);
    return total;
}

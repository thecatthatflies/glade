// Unit test for the gs patcher: hand-assembled Windows-style TEB reads, patched, then run.
// build: clang -arch x86_64 -g loader/test_teb.c loader/teb.c -o loader/test_teb && loader/test_teb
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include "teb.h"

typedef uint64_t (WINAPI *fn0)(void);

int main(void) {
    pe_image fake = {0};
    // Code: f0: mov rax, gs:[0x30]; ret      f1: mov r11, gs:[0x10]; mov rax, r11; ret
    //       f2: mov r12, gs:[0x58]; mov rax, r12; ret   (r12 exercises the SIB-needed path)
    uint8_t code[] = {
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x30, 0, 0, 0, 0xC3,
        0x65, 0x4C, 0x8B, 0x1C, 0x25, 0x10, 0, 0, 0, 0x4C, 0x89, 0xD8, 0xC3,
        0x65, 0x4C, 0x8B, 0x24, 0x25, 0x58, 0, 0, 0, 0x4C, 0x89, 0xE0, 0xC3,
    };
    uint8_t *buf = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memcpy(buf, code, sizeof code);
    fake.base = buf;
    // teb_init_process would scan a real image; here set up the key + TEB directly.
    teb_init_process(&fake);          // no sections in a fake image: patches nothing
    int unhandled;
    int n = teb_patch_gs(buf, sizeof code, &unhandled);
    mprotect(buf, 4096, PROT_READ | PROT_EXEC);
    uint8_t *teb = teb_current();
    uint64_t self = ((fn0)buf)(), limit = ((fn0)(buf + 10))(), tls = ((fn0)(buf + 23))();
    int ok = n == 3 && self == (uint64_t)(uintptr_t)teb &&
             limit == *(uint64_t *)(teb + TEB_STACK_LIMIT) && tls == *(uint64_t *)(teb + TEB_TLS_POINTER);
    printf("patched %d sites\n  gs:[0x30] -> %#llx (TEB %p)\n  gs:[0x10] -> %#llx (stack limit %#llx)\n"
           "  gs:[0x58] -> %#llx (tls array %#llx)\n%s\n",
           n, (unsigned long long)self, (void *)teb, (unsigned long long)limit,
           (unsigned long long)*(uint64_t *)(teb + TEB_STACK_LIMIT), (unsigned long long)tls,
           (unsigned long long)*(uint64_t *)(teb + TEB_TLS_POINTER), ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

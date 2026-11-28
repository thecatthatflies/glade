// Differential test for lifted functions: each runs against the original machine code on the
// same random inputs, and registers and memory are compared afterwards.
//
// usage: difftest <GameAssembly.dll> [trials per function] [only va hex]
// The DLL's image is mapped at its preferred base without imports or relocations, so original
// code that reaches the OS crashes; such trials are skipped, not failed.
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "recomp.h"

#define SCRATCH_SIZE (64 * 1024)
#define STACK_SIZE (64 * 1024)

static uint8_t *image, *data_pristine;
static uint64_t data_va, data_size;
static uint8_t scratch[SCRATCH_SIZE] __attribute__((aligned(16)));
static uint8_t scratch0[SCRATCH_SIZE];
static uint8_t stack[STACK_SIZE] __attribute__((aligned(16)));
static uint8_t stack0[STACK_SIZE];
static sigjmp_buf jb;

static void on_fault(int sig) { siglongjmp(jb, sig); }

static void map_image(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); exit(2); }
    struct stat st; fstat(fd, &st);
    uint8_t *f = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    uint32_t nt = *(uint32_t *)(f + 0x3c);
    uint16_t nsec = *(uint16_t *)(f + nt + 6), optsize = *(uint16_t *)(f + nt + 20);
    uint8_t *opt = f + nt + 24;
    uint64_t base = *(uint64_t *)(opt + 24);
    uint32_t size = *(uint32_t *)(opt + 56), hdrs = *(uint32_t *)(opt + 60);
    image = mmap((void *)base, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (image != (void *)base) { perror("mmap image"); exit(2); }
    memcpy(image, f, hdrs);
    for (int i = 0; i < nsec; i++) {
        uint8_t *s = opt + optsize + 40 * i;
        uint32_t vsize = *(uint32_t *)(s + 8), va = *(uint32_t *)(s + 12), rsize = *(uint32_t *)(s + 16), rptr = *(uint32_t *)(s + 20);
        uint32_t chars = *(uint32_t *)(s + 36);
        memcpy(image + va, f + rptr, rsize < vsize ? rsize : vsize);
        if (chars & 0x20000000)              // IMAGE_SCN_MEM_EXECUTE
            mprotect(image + va, (vsize + 0xfff) & ~0xfffu, PROT_READ | PROT_EXEC);
        if (!strncmp((char *)s, ".data", 8)) { data_va = base + va; data_size = vsize; }
    }
    data_pristine = malloc(data_size);
    memcpy(data_pristine, (void *)data_va, data_size);
}

static uint64_t rng;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static uint64_t random_value(void) {
    switch (rnd() % 6) {
    case 0: return rnd() % 17;
    case 1: return rnd();
    case 2: return (uint32_t)rnd();
    default: return (uint64_t)(uintptr_t)(scratch + 4096 + (rnd() % (SCRATCH_SIZE - 8192)) / 8 * 8);
    }
}

static void fill(uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i += 8) { uint64_t v = random_value(); memcpy(p + i, &v, 8); }
}

static void setup(cpu_t *c, uint64_t seed) {
    rng = seed * 0x9e3779b97f4a7c15ull + 1;
    fill(scratch, SCRATCH_SIZE);
    fill(stack, STACK_SIZE);
    memcpy(scratch0, scratch, SCRATCH_SIZE);
    memcpy(stack0, stack, STACK_SIZE);
    for (int i = 0; i < 16; i++) c->gpr[i] = random_value();
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j += 8) { uint64_t v = rnd(); memcpy(&c->xmm[i][j], &v, 8); }
    c->gpr[RSP] = (uint64_t)(uintptr_t)(stack + STACK_SIZE * 3 / 4);
}

static void restore(void) {
    memcpy(scratch, scratch0, SCRATCH_SIZE);
    memcpy(stack, stack0, STACK_SIZE);
    memcpy((void *)data_va, data_pristine, data_size);
}

// 0: ran; else the signal it died of.
static int run(cpu_t *c, uint64_t va, lifted_fn f) {
    int sig = sigsetjmp(jb, 1);
    if (sig) return sig;
    if (f) {
        c->gpr[RSP] -= 8;
        ST64(c->gpr[RSP], 0x1234);           // the return address the lifted ret pops
        f(c);
    } else {
        call_native(c, va);
    }
    return 0;
}

static const char *regname[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                  "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};

// 1 when the two runs agree. Memory below the caller's stack pointer is the callee's dead frame.
static int compare(const cpu_t *a, const cpu_t *b, uint8_t *mem_a_scratch, uint8_t *mem_a_stack, uint8_t *mem_a_data,
                   uint64_t rsp0, uint64_t va, int trial) {
    int ok = 1;
    for (int i = 0; i < 16; i++)
        if (a->gpr[i] != b->gpr[i]) {
            if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial);
            printf(" %s %llx/%llx", regname[i], (unsigned long long)a->gpr[i], (unsigned long long)b->gpr[i]);
            ok = 0;
        }
    if (memcmp(a->xmm, b->xmm, sizeof a->xmm)) { if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial); printf(" xmm"); ok = 0; }
    if (memcmp(mem_a_scratch, scratch, SCRATCH_SIZE)) { if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial); printf(" scratch-memory"); ok = 0; }
    size_t live = (size_t)(rsp0 - (uint64_t)(uintptr_t)stack);
    if (memcmp(mem_a_stack + live, stack + live, STACK_SIZE - live)) { if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial); printf(" stack"); ok = 0; }
    if (memcmp(mem_a_data, (void *)data_va, data_size)) { if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial); printf(" globals"); ok = 0; }
    if (!ok) printf("\n");
    return ok;
}

static int test_function(uint64_t va, lifted_fn f, int trials) {
    static uint8_t a_scratch[SCRATCH_SIZE], a_stack[STACK_SIZE];
    uint8_t *a_data = malloc(data_size);
    int pass = 0, skip = 0, fail = 0;
    for (int t = 0; t < trials; t++) {
        cpu_t c0, a, b;
        setup(&c0, va ^ ((uint64_t)t << 40));
        uint64_t rsp0 = c0.gpr[RSP];
        a = c0;
        int sa = run(&a, va, NULL);
        if (sa) { skip++; restore(); continue; }
        memcpy(a_scratch, scratch, SCRATCH_SIZE); memcpy(a_stack, stack, STACK_SIZE); memcpy(a_data, (void *)data_va, data_size);
        restore();
        b = c0;
        int sb = run(&b, va, f);
        if (sb) { printf("  %llx trial %d: lifted code died of signal %d, the original ran\n", (unsigned long long)va, t, sb); fail++; restore(); continue; }
        if (compare(&a, &b, a_scratch, a_stack, a_data, rsp0, va, t)) pass++; else fail++;
        restore();
    }
    free(a_data);
    printf("%llx pass %d skip %d fail %d\n", (unsigned long long)va, pass, skip, fail);
    return fail ? 2 : pass ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <GameAssembly.dll> [trials] [va]\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    map_image(argv[1]);
    int trials = argc > 2 ? atoi(argv[2]) : 32;
    uint64_t only = argc > 3 ? strtoull(argv[3], NULL, 16) : 0;
    stack_t ss = {.ss_sp = malloc(1 << 16), .ss_size = 1 << 16};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {.sa_handler = on_fault, .sa_flags = SA_ONSTACK | SA_NODEFER};
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    int n[4] = {0};                          // passed, all skipped, failed, hung or crashed
    for (unsigned i = 0; i < lifted_count; i++) {
        if (only && lifted_table[i].va != only) continue;
        pid_t pid = fork();
        if (pid == 0) { alarm(10); _exit(test_function(lifted_table[i].va, lifted_table[i].fn, trials)); }
        int st; waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) <= 2) n[WEXITSTATUS(st)]++;
        else { n[3]++; printf("%llx hung or crashed the harness\n", (unsigned long long)lifted_table[i].va); }
    }
    printf("functions: %d pass, %d fail, %d never ran (the original crashed every trial), %d hung\n", n[0], n[2], n[1], n[3]);
    return n[2] || n[3];
}

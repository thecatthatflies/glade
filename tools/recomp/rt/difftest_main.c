// Differential test for lifted functions: each runs against the original machine code on the
// same random inputs, and registers and memory are compared afterwards.
//
// usage: difftest <GameAssembly.dll> [trials per function] [only va hex]
// or, built with -DDIFFTEST_MOD, a mod that runs the same test in a forked copy of the game.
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

static uint8_t *image;
static uint64_t data_va, data_size;
static uint8_t scratch[SCRATCH_SIZE] __attribute__((aligned(16)));
static uint8_t stack[STACK_SIZE] __attribute__((aligned(16)));
static sigjmp_buf jb;

static void on_fault(int sig) { siglongjmp(jb, sig); }

// Finds .data in an image already in memory at base.
static void attach_image(uint64_t base) {
    image = (uint8_t *)(uintptr_t)base;
    uint32_t nt = *(uint32_t *)(image + 0x3c);
    uint16_t nsec = *(uint16_t *)(image + nt + 6), optsize = *(uint16_t *)(image + nt + 20);
    uint8_t *opt = image + nt + 24;
    for (int i = 0; i < nsec; i++) {
        uint8_t *s = opt + optsize + 40 * i;
        if (!strncmp((char *)s, ".data", 8)) { data_va = base + *(uint32_t *)(s + 12); data_size = *(uint32_t *)(s + 8); }
    }
}

#ifndef DIFFTEST_MOD
// Maps the DLL at its preferred base, without imports or relocations.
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
    uint8_t *img = mmap((void *)base, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (img != (void *)base) { perror("mmap image"); exit(2); }
    memcpy(img, f, hdrs);
    for (int i = 0; i < nsec; i++) {
        uint8_t *s = opt + optsize + 40 * i;
        uint32_t vsize = *(uint32_t *)(s + 8), va = *(uint32_t *)(s + 12), rsize = *(uint32_t *)(s + 16), rptr = *(uint32_t *)(s + 20);
        memcpy(img + va, f + rptr, rsize < vsize ? rsize : vsize);
        if (*(uint32_t *)(s + 36) & 0x20000000)   // IMAGE_SCN_MEM_EXECUTE
            mprotect(img + va, (vsize + 0xfff) & ~0xfffu, PROT_READ | PROT_EXEC);
    }
    attach_image(base);
}
#endif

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
    for (int i = 0; i < 16; i++) c->gpr[i] = random_value();
    for (int i = 0; i < 16; i++) for (int j = 0; j < 16; j += 8) { uint64_t v = rnd(); memcpy(&c->xmm[i][j], &v, 8); }
    c->gpr[RSP] = (uint64_t)(uintptr_t)(stack + STACK_SIZE * 3 / 4);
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

typedef struct {
    int sig;                                 // 0: ran; else the signal it died of
    cpu_t cpu;
    uint64_t scratch, stack, globals;        // hashes of memory afterwards
    uint8_t scratch_bytes[SCRATCH_SIZE];     // for reporting where it differs
} outcome;

static uint64_t hash(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = (h ^ v) * 0x100000001b3ull; }
    return h;
}

// Runs one side of a trial in a fork of the current state, so whatever it changes (heap,
// allocator, statics) is gone afterwards and both sides start from exactly the same process.
static outcome run_forked(const cpu_t *c0, uint64_t va, lifted_fn f) {
    static outcome o;
    memset(&o, 0, sizeof o);
    int fd[2];
    if (pipe(fd)) { o.sig = -1; return o; }
    pid_t pid = fork();
    if (pid == 0) {
        close(fd[0]);
        alarm(5);
        static outcome r;
        r.cpu = *c0;
        uint64_t rsp0 = c0->gpr[RSP];
        r.sig = run(&r.cpu, va, f);
        size_t live = (size_t)(rsp0 - (uint64_t)(uintptr_t)stack);
        r.scratch = hash(scratch, SCRATCH_SIZE);
        memcpy(r.scratch_bytes, scratch, SCRATCH_SIZE);
        r.stack = hash(stack + live, STACK_SIZE - live);   // below the caller's rsp is a dead frame
        r.globals = hash((uint8_t *)(uintptr_t)data_va, data_size);
        write(fd[1], &r, sizeof r);
        _exit(0);
    }
    close(fd[1]);
    ssize_t got = 0;
    for (ssize_t n; got < (ssize_t)sizeof o && (n = read(fd[0], (uint8_t *)&o + got, sizeof o - got)) > 0;) got += n;
    close(fd[0]);
    int st; waitpid(pid, &st, 0);
    if (got != (ssize_t)sizeof o) { memset(&o, 0, sizeof o); o.sig = WIFSIGNALED(st) ? WTERMSIG(st) : -1; }
    return o;
}

extern const unsigned char lifted_writes_xmm0[];
static int check_xmm0;                       // whether the function under test writes xmm0 itself
static int compare(const outcome *a, const outcome *b, uint64_t va, int trial);
static int same(const outcome *a, const outcome *b) {
    int saved = dup(1), devnull = open("/dev/null", O_WRONLY);
    fflush(stdout); dup2(devnull, 1);
    int ok = compare(a, b, 0, 0);
    fflush(stdout); dup2(saved, 1); close(saved); close(devnull);
    return ok;
}

static int compare(const outcome *a, const outcome *b, uint64_t va, int trial) {
    int ok = 1;
#define MISMATCH() do { if (ok) printf("  %llx trial %d:", (unsigned long long)va, trial); ok = 0; } while (0)
    // What the Windows x64 calling convention promises: the return value, the stack pointer, the
    // callee-saved registers and memory. rcx, rdx, r8-r11 and the other xmm registers hold
    // whatever the callee's callees left there.
    static const int kept[] = {RAX, RBX, RSP, RBP, RSI, RDI, R12, R13, R14, R15};
    for (unsigned k = 0; k < sizeof kept / sizeof *kept; k++) {
        int i = kept[k];
        if (a->cpu.gpr[i] != b->cpu.gpr[i]) {
            MISMATCH();
            printf(" %s %llx/%llx", regname[i], (unsigned long long)a->cpu.gpr[i], (unsigned long long)b->cpu.gpr[i]);
        }
    }
    for (int i = 0; i < 16; i++)
        if (((i == 0 && check_xmm0) || i >= 6) && memcmp(a->cpu.xmm[i], b->cpu.xmm[i], 16)) {
            uint64_t x[2], y[2]; memcpy(x, a->cpu.xmm[i], 16); memcpy(y, b->cpu.xmm[i], 16);
            MISMATCH(); printf(" xmm%d %llx:%llx/%llx:%llx", i, (unsigned long long)x[1], (unsigned long long)x[0], (unsigned long long)y[1], (unsigned long long)y[0]);
        }
    if (a->scratch != b->scratch) {
        MISMATCH(); printf(" scratch-memory");
        int shown = 0;
        for (int i = 0; i < SCRATCH_SIZE && shown < 4; i += 8)
            if (memcmp(a->scratch_bytes + i, b->scratch_bytes + i, 8)) {
                uint64_t x, y; memcpy(&x, a->scratch_bytes + i, 8); memcpy(&y, b->scratch_bytes + i, 8);
                printf(" [+%x] %llx/%llx", i, (unsigned long long)x, (unsigned long long)y); shown++;
            }
    }
    if (a->stack != b->stack) { MISMATCH(); printf(" stack"); }
    if (a->globals != b->globals) { MISMATCH(); printf(" globals"); }
#undef MISMATCH
    if (!ok) printf("\n");
    return ok;
}

static int test_function(uint64_t va, lifted_fn f, int trials) {
    int pass = 0, skip = 0, fail = 0;
    for (int t = 0; t < trials; t++) {
        cpu_t c0;
        setup(&c0, va ^ ((uint64_t)t << 40));
        static outcome a, a2, b;
        a = run_forked(&c0, va, NULL);
        if (a.sig) { skip++; continue; }
        a2 = run_forked(&c0, va, NULL);     // the original against itself: timers, randomness
        if (a2.sig || !same(&a, &a2)) { skip++; continue; }
        b = run_forked(&c0, va, f);
        if (b.sig) { printf("  %llx trial %d: lifted code died of signal %d, the original ran\n", (unsigned long long)va, t, b.sig); fail++; continue; }
        if (compare(&a, &b, va, t)) pass++; else fail++;
    }
    printf("%llx pass %d skip %d fail %d\n", (unsigned long long)va, pass, skip, fail);
    return fail ? 2 : pass ? 0 : 1;
}

static int run_all(int trials, uint64_t only) {
    rt_set_table(lifted_table, lifted_count);
    rt_thread_init();                        // call_native needs this thread's state
    stack_t ss = {.ss_sp = malloc(1 << 16), .ss_size = 1 << 16};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {.sa_handler = on_fault, .sa_flags = SA_ONSTACK | SA_NODEFER};
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) sigaction(sigs[i], &sa, NULL);
    int n[4] = {0};                          // passed, all skipped, failed, hung or crashed
    for (unsigned i = 0; i < lifted_count; i++) {
        if (only && lifted_table[i].va != only) continue;
        pid_t pid = fork();
        if (pid == 0) { alarm(120); check_xmm0 = lifted_writes_xmm0[i]; _exit(test_function(lifted_table[i].va, lifted_table[i].fn, trials)); }
        int st; waitpid(pid, &st, 0);
        if (WIFEXITED(st) && WEXITSTATUS(st) <= 2) n[WEXITSTATUS(st)]++;
        else { n[3]++; printf("%llx hung or crashed the harness\n", (unsigned long long)lifted_table[i].va); }
    }
    printf("functions: %d pass, %d fail, %d never ran (the original crashed every trial), %d hung\n", n[0], n[2], n[1], n[3]);
    return n[2] || n[3];
}

#ifndef DIFFTEST_MOD
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <GameAssembly.dll> [trials] [va]\n", argv[0]); return 2; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    map_image(argv[1]);
    return run_all(argc > 2 ? atoi(argv[2]) : 32, argc > 3 ? strtoull(argv[3], NULL, 16) : 0);
}
#else
// In the game, as a mod: at frame DIFFTEST_FRAME, fork the game and test in the copy, where the
// IL2CPP runtime is set up. Results go to DIFFTEST_OUT; the game quits when the tests are done.
#include "glade_mod.h"
extern const uint64_t image_base;            // generated with the lifted code
static void (*say)(const char *, ...);

int glade_mod_init(const glade_mod_api *api) { say = api->log; return 0; }

void glade_mod_frame(int frame) {
    const char *at = getenv("DIFFTEST_FRAME");
    if (!at || frame != atoi(at)) return;
    const char *out = getenv("DIFFTEST_OUT");
    say("frame %d: differential test of %u lifted functions", frame, lifted_count);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (out) freopen(out, "w", stdout);
        setvbuf(stdout, NULL, _IOLBF, 0);
        attach_image(image_base);
        int trials = getenv("DIFFTEST_TRIALS") ? atoi(getenv("DIFFTEST_TRIALS")) : 32;
        uint64_t only = getenv("DIFFTEST_VA") ? strtoull(getenv("DIFFTEST_VA"), NULL, 16) : 0;
        _exit(run_all(trials, only));
    }
    int st; waitpid(pid, &st, 0);
    say("differential test done (status %d)", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
    fflush(NULL);
    _exit(0);
}
#endif

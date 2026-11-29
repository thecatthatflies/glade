#!/usr/bin/env python3
"""Instruction-level test of the lifter: each case below is assembled into a test library of our
own, lifted through the Mach-O front end, and run as the real CPU and as lifted C from the same
random registers and memory (rt/insn_main.c). No game code is involved.

usage: tools/recomp/insn_test.py [--arm64] [substring]      only the cases containing it
  --arm64: also build the lifted cases for arm64 and run them natively against what the CPU did
           (recorded by the x86 run: INSN_RECORD / INSN_REPLAY, 200 trials a case)
out:   build/recomp/insn_test/
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(ROOT, "build", "recomp", "insn_test")
sys.path.insert(0, HERE)

# Memory operands use [rdi] and [rsi] (random buffers). Several lines in one case run in order.
CASES = [
    # integer
    "bswap eax", "bswap rax", "bswap r9d", "bswap r15",
    "prefetcht0 [rdi]", "prefetchnta [rsi + 8]",
    # string instructions
    "rep movsb", "rep movsw", "rep movsd", "rep movsq", "movsb", "movsq",
    "rep stosb", "rep stosw", "rep stosd", "rep stosq", "stosb", "stosd",
    "lea rsi, [rdi + 3]\nrep movsb",                      # overlapping forward copy
    # unpacks and shuffles
    "punpcklbw xmm0, xmm1", "punpcklwd xmm2, xmm3", "punpckldq xmm4, xmm5", "punpcklqdq xmm6, xmm7",
    "punpckhbw xmm0, xmm1", "punpckhwd xmm2, xmm3", "punpckhdq xmm4, xmm5", "punpckhqdq xmm6, xmm7",
    "punpcklbw xmm0, [rdi]", "punpcklqdq xmm1, [rsi]",
    "movshdup xmm0, xmm1", "movsldup xmm2, xmm3", "movshdup xmm4, [rdi]", "movddup xmm5, xmm6", "movddup xmm5, [rsi]",
    "shufpd xmm0, xmm1, 0", "shufpd xmm0, xmm1, 1", "shufpd xmm0, xmm1, 2", "shufpd xmm0, xmm1, 3", "shufpd xmm2, [rdi], 1",
    "shufps xmm0, xmm1, 0x1b", "pshufd xmm2, xmm3, 0x4e", "unpcklps xmm0, xmm1", "unpcklpd xmm2, xmm3", "unpckhpd xmm4, xmm5",
    "movlps xmm0, [rdi]", "movhps xmm1, [rsi]", "movlpd xmm2, [rdi]", "movhpd xmm3, [rsi]",
    "movlps [rdi], xmm4", "movhps [rsi], xmm5", "movhlps xmm6, xmm7", "movlhps xmm8, xmm9",
    # compares
    *[f"cmp{p}{t} xmm0, xmm1" for p in ("eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord") for t in ("ss", "sd", "ps", "pd")],
    "cmpltss xmm2, [rdi]", "cmpleps xmm3, [rsi]", "cmpnltsd xmm4, [rdi]",
    # packed integers
    *[f"p{op}{k} xmm0, xmm1" for op in ("add", "sub") for k in "bwdq"], "paddd xmm2, [rdi]",
    *[f"pcmp{op}{k} xmm0, xmm1" for op in ("eq", "gt") for k in "bwd"],
    "pxor xmm0, xmm1", "pand xmm2, xmm3", "por xmm4, [rdi]", "pandn xmm5, xmm6",
    # arithmetic, conversions
    "haddps xmm0, xmm1", "haddpd xmm2, xmm3", "haddps xmm4, [rdi]",
    "addps xmm0, xmm1", "subsd xmm2, xmm3", "mulss xmm4, [rdi]", "divpd xmm5, xmm6", "minss xmm0, xmm1", "maxpd xmm2, xmm3",
    "sqrtss xmm0, xmm1", "sqrtpd xmm2, xmm3",
    "lddqu xmm3, [rdi + 1]", "cvtps2dq xmm0, xmm1", "cvttps2dq xmm2, xmm3", "cvtdq2ps xmm4, xmm5", "cvtpd2dq xmm6, xmm7", "cvttpd2dq xmm0, xmm2",
    "cvtss2si eax, xmm0", "cvtss2si rax, xmm1", "cvtsd2si ecx, xmm2", "cvtsd2si r8, xmm3",
    "cvttss2si eax, xmm0", "cvttsd2si rdx, xmm1", "cvtsi2ss xmm0, eax", "cvtsi2sd xmm1, rcx",
    "cvtss2sd xmm0, xmm1", "cvtsd2ss xmm2, xmm3", "cvtps2pd xmm4, xmm5", "cvtpd2ps xmm6, xmm7",
    "stmxcsr [rdi]",
    "stmxcsr [rdi]\nldmxcsr [rdi]",
    # moves
    "movd xmm0, eax", "movq xmm1, rcx", "movd edx, xmm2", "movq r8, xmm3", "movss xmm4, [rdi]", "movsd xmm5, [rsi]",
    "movss [rdi], xmm6", "movsd xmm7, xmm8", "movaps xmm9, xmm10", "movups xmm11, [rdi]", "movdqu [rsi], xmm12",
    "psrldq xmm0, 3", "pslldq xmm1, 5",
    # more sse
    "movntps [rdi], xmm1", "unpckhps xmm0, xmm1", "unpckhps xmm2, [rsi]",
    "movmskps eax, xmm0", "movmskpd ecx, xmm1", "pmovmskb edx, xmm2", "movmskps r9d, xmm9",
    *[f"{op} xmm0, {n}" for op in ("psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad") for n in (0, 3, 15, 40)],
    "pslld xmm0, xmm1", "psrlq xmm2, xmm3", "psrad xmm4, xmm5", "psllq xmm6, [rdi]",
    "movq xmm1, rcx\npslld xmm0, xmm1", "movq xmm1, rcx\npsrad xmm0, xmm1", "movq xmm1, rcx\npsrlw xmm0, xmm1",
    "pmuludq xmm0, xmm1", "pmuludq xmm2, [rsi]", "pmullw xmm0, xmm1", "pmulhw xmm2, xmm3", "pmulhuw xmm4, xmm5",
    "pshufb xmm0, xmm1", "pshufb xmm2, [rdi]", "addsubps xmm0, xmm1", "addsubpd xmm2, xmm3",
    "pinsrw xmm0, eax, 3", "pinsrw xmm1, word ptr [rdi], 7", "pextrw eax, xmm2, 5",
    "palignr xmm0, xmm1, 0", "palignr xmm0, xmm1, 5", "palignr xmm0, xmm1, 16", "palignr xmm0, xmm1, 20", "palignr xmm2, [rsi], 9",
    "phaddd xmm0, xmm1", "phaddw xmm2, xmm3", "pmaddubsw xmm0, xmm1", "pmaddubsw xmm2, [rdi]",
    "add rax, 1\nrep ret",
    "sahf\nsetz cl\nsetc dl\nsets r8b\nsetp r9b", "mov ah, 0xff\nsahf\nsetz cl\nsetc dl\nsets r8b\nsetp r9b",
    "cmp rcx, rdx\nrcr r8d\nsetc al", "stc\nrcl ebx, cl\nsetc al", "cmp rdx, rcx\nrcr bl, 3\nsetc al", "stc\nrcr rdx, cl\nsetc al", "cmp rcx, rdx\ncmc\nsetc al\nsetz dl", "clc\nsetc al",
    "cmp rcx, rdx\npushfq\npop rax\nand eax, 0x8d5", "add eax, ecx\npushfq\npop rax\nand eax, 0x8c5",
    "mov eax, 0x8c5\npush rax\npopfq\nsetz cl\nsetc dl\nsets r8b\nsetp r9b",
    "cmp rcx, rdx\nlahf", "add eax, ecx\nlahf", "test r8, r8\nlahf", "sub cl, dl\nlahf\nand eax, 0xc5ff",
    "mov eax, 0\ncpuid", "mov eax, 1\ncpuid\nand edx, 0x4000000",
    "and rdi, -16\nmov rax, qword ptr [rdi]\nmov rdx, qword ptr [rdi + 8]\nlock cmpxchg16b xmmword ptr [rdi]\nsetz r8b",
    "and rdi, -16\nlock cmpxchg16b xmmword ptr [rdi]\nsetz r8b",
    "pshuflw xmm0, xmm1, 0x1b", "pshufhw xmm2, xmm3, 0xb1", "pshuflw xmm4, [rdi], 0x55", "pabsb xmm0, xmm1", "pabsw xmm2, xmm3",
    "pabsd xmm4, [rsi]", "sfence", "mfence", "lfence",
    "movq mm0, rax\nmovq mm1, rcx\npaddw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsubusb mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npaddsb mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npaddsw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsubsw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsubsb mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpcklbw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpckhbw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpcklwd mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpckhwd mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpckldq mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpckhdq mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npxor mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npor mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npand mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsraw mm0, 3\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsrlq mm0, 9\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsrlw mm0, 4\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsrad mm0, 5\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsraw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npaddd mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npmullw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npmulhw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npmaddwd mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsadbw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npackuswb mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npacksswb mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npsubw mm0, mm1\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npshufw mm0, mm1, 0x1b\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npaddw mm0, qword ptr [rdi]\nmovq rax, mm0\nemms", "movq mm0, rax\nmovq mm1, rcx\npunpckhbw mm0, qword ptr [rsi]\nmovq rax, mm0\nemms",
    "movq mm2, qword ptr [rdi]\nmovq qword ptr [rsi], mm2\nemms", "movd mm3, ecx\nmovd eax, mm3\nemms", "movdq2q mm4, xmm1\nmovq rax, mm4\nemms",
    "movq mm5, rcx\nmovq2dq xmm2, mm5\nemms",
    "paddsb xmm0, xmm1", "paddusw xmm2, xmm3", "psubusb xmm4, xmm5", "psubsw xmm6, [rdi]", "pmaddwd xmm0, xmm1",
    "packuswb xmm0, xmm1", "packsswb xmm2, xmm3", "packssdw xmm4, xmm5", "psadbw xmm0, xmm1", "psadbw xmm2, [rsi]",
    "pavgb xmm0, xmm1", "pavgw xmm2, xmm3", "pminub xmm0, xmm1", "pmaxub xmm2, xmm3", "pminsw xmm4, xmm5", "pmaxsw xmm6, xmm7",
    "mov rax, qword ptr gs:[0]", "mov rcx, 1\nmov rax, qword ptr gs:[8*rcx]",
    "mul cl", "imul cl", "mul byte ptr [rdi]", "imul byte ptr [rsi]",
    "mov ax, 1000\nmov cl, 9\ndiv cl", "mov ax, -1000\nmov cl, 9\nidiv cl",
    "bsf eax, ecx", "bsr eax, ecx", "bsf rax, rdx", "bsr r8, r9", "bsf ax, cx", "mov rcx, 0\nbsf rax, rcx\nsetz dl",
    "bsr eax, dword ptr [rdi]\nsetz cl",
    "shld eax, ecx, 5", "shrd eax, ecx, 5", "shld rax, rdx, 33", "shrd r8, r9, 1", "shld eax, edx, cl", "shrd rax, rdx, cl",
    "mov ecx, 0\nshl eax, cl", "mov ecx, 32\nshr eax, cl", "mov ecx, 0\nrol eax, cl", "mov ecx, 0\nsar r9d, cl",
    "shld eax, ecx, 5\nsetc dl\nsetz bl\nsets r8b", "shrd rax, rcx, 7\nsetc dl\nsetz bl",

    # addresses: the library is slid by dyld, so these check the lifter's slide-relative addresses
    "lea rax, [rip + _data]", "mov rcx, qword ptr [rip + _data + 8]", "movups xmm0, [rip + _data]",
    "mov qword ptr [rip + _counter], rcx\nadd qword ptr [rip + _counter], 7\nmov rax, qword ptr [rip + _counter]",
    "call _helper", "mov rdx, r9\ncall _helper\nadd rax, rdx", "jmp _helper",
    "lea rax, [rip + _helper]\ncall rax",
    # a clang switch: the jump table sits in the code after the function's body
    "cmp rcx, 3\nja Lsw_d\nlea rdx, [rip + Lsw_t]\nmovsxd rax, dword ptr [rdx + 4*rcx]\nadd rax, rdx\njmp rax\n"
    "Lsw_0: mov eax, 10\nret\nLsw_1: mov eax, 20\nret\nLsw_2: lea rax, [r8 + 30]\nret\nLsw_3: mov eax, 40\nret\n"
    "Lsw_d: mov eax, 99\nret\n.p2align 2\nLsw_t: .long Lsw_0 - Lsw_t, Lsw_1 - Lsw_t, Lsw_2 - Lsw_t, Lsw_3 - Lsw_t",
]


def main():
    import lift
    import macho
    args = sys.argv[1:]
    arm64 = "--arm64" in args
    args = [x for x in args if x != "--arm64"]
    only = args[0] if args else None
    os.makedirs(OUT, exist_ok=True)
    asm = os.path.join(OUT, "tests.S")
    with open(asm, "w") as f:
        f.write(".intel_syntax noprefix\n.data\n.p2align 4\n_data: .quad 0x1122334455667788, 0x99aabbccddeeff00\n"
                "_counter: .quad 0\n.text\n.p2align 4\n_helper:\n  lea rax, [rcx + 42]\n  ret\n")
        for i, case in enumerate(CASES):
            body = "".join(f"  {x}\n" for x in case.split("\n"))
            f.write(f".globl _t_{i}\n.p2align 4\n_t_{i}:\n" + body + ("" if ".long" in case else "  ret\n"))
    lib = os.path.join(OUT, "tests.dylib")
    subprocess.run(["clang", "-arch", "x86_64", "-dynamiclib", asm, "-o", lib], check=True)
    m = macho.MachO(lib)
    addr = {name: va for va, name in m.names.items()}
    starts = sorted(addr[f"_t_{i}"] for i in range(len(CASES)))
    end = dict(zip(starts, starts[1:] + [m.text[1]]))
    lifted, entries = [], []
    for i, case in enumerate(CASES):
        va = addr[f"_t_{i}"]
        try:
            lifted.append(lift.lift_function(lib, va, end[va], slide="insn_slide", image=m).replace(f"f_{va:x}", f"lifted_{i}"))
            entries.append(f'  {{"t_{i}", lifted_{i}, "{case.replace(chr(10), "; ")}"}},\n')
        except lift.Unsupported as e:
            print(f"not lifted: {case.replace(chr(10), '; ')}: {e}")
    # _helper, lifted too and registered as a slid image's table (rt_add_image): lifted calls to it
    # then go lifted to lifted, through the runtime's lookup by unslid address.
    hva = addr["_helper"]
    lifted.append(lift.lift_function(lib, hva, min(x for x in starts + [m.text[1]] if x > hva), slide="insn_slide"))
    table = f"const lifted_entry insn_lifted[] = {{{{0x{hva:x}ull, f_{hva:x}}}}};\n"
    src = os.path.join(OUT, "lifted_tests.c")
    with open(src, "w") as f:
        f.write('#include "recomp.h"\nuint64_t insn_slide;\n' + f"const uint64_t insn_t0_va = 0x{addr['_t_0']:x}ull;\n" + "".join(lifted))
        f.write("typedef struct { const char *name; lifted_fn fn; const char *text; } insn_test;\n")
        f.write("const insn_test insn_tests[] = {\n" + "".join(entries) + "};\n")
        f.write(f"const unsigned insn_test_count = {len(entries)};\n" + table)
    rt = os.path.join(HERE, "rt")
    exe = os.path.join(OUT, "insn_test")
    subprocess.run(["clang", "-arch", "x86_64", "-O1", "-w", f"-I{rt}", src, os.path.join(rt, "insn_main.c"),
                    os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"), "-o", exe], check=True)
    env = dict(os.environ, INSN_LIB=lib)
    rec = os.path.join(OUT, "cpu_results.bin")
    if arm64:
        env.update(INSN_TRIALS=env.get("INSN_TRIALS", "200"), INSN_RECORD=rec)
    r = subprocess.run([exe] + ([only] if only else []), env=env)
    if not arm64 or r.returncode not in (0, 1):
        sys.exit(r.returncode)
    # Lifted C on arm64: exact float semantics, so no fused multiply-adds.
    exe64 = os.path.join(OUT, "insn_test_arm64")
    subprocess.run(["clang", "-arch", "arm64", "-O1", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{rt}", src,
                    os.path.join(rt, "insn_main.c"), os.path.join(rt, "rt_arm64.c"), "-o", exe64], check=True)
    print("arm64:", flush=True)
    env.pop("INSN_RECORD")
    r64 = subprocess.run([exe64] + ([only] if only else []), env=dict(env, INSN_REPLAY=rec))
    sys.exit(r.returncode or r64.returncode)


if __name__ == "__main__":
    main()

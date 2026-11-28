#!/usr/bin/env python3
"""Differential test of the lifter: lift a sample of GameAssembly.dll's functions, build them with
rt/difftest_main.c, and run each against the original code on random inputs.

usage: tools/recomp/difftest.py [--sample N] [--seed S] [--trials T] [--va HEX...] [dll]
out:   build/recomp/difftest/ (generated from the game: git-ignored)
"""
import argparse
import bisect
import collections
import os
import random
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402
import lift  # noqa: E402


def functions(dll, pe, wanted):
    """Instructions of the wanted functions ({start: end}), from one pass over the code."""
    starts = sorted(wanted)
    got = collections.defaultdict(list)
    for va, mn, ops in lift.disassemble_all(dll, pe):
        i = bisect.bisect_right(starts, va) - 1
        if i >= 0 and va < wanted[starts[i]]:
            got[starts[i]].append((va, mn, ops))
    return got


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll", nargs="?", default=os.path.join(ROOT, "build/WotW.app/Contents/Frameworks/GameAssembly.dll"))
    ap.add_argument("--sample", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--trials", type=int, default=32)
    ap.add_argument("--va", nargs="*", default=[])
    a = ap.parse_args()
    pe = fo.PE(a.dll)
    funcs = [(pe.base + s, pe.base + e) for s, e in pe.funcs]
    if a.va:
        want = {int(v, 16) for v in a.va}
        funcs = [f for f in funcs if f[0] in want]
    else:
        random.Random(a.seed).shuffle(funcs)
        funcs = funcs[:a.sample]
    insns = functions(a.dll, pe, dict(funcs))
    out = os.path.join(ROOT, "build/recomp/difftest")
    os.makedirs(out, exist_ok=True)
    lifted, why = [], collections.Counter()
    with open(os.path.join(out, "lifted.c"), "w") as f:
        f.write('#include "recomp.h"\n')
        for start, end in sorted(funcs):
            try:
                f.write(lift.lift_function(a.dll, start, end, insns[start]))
                lifted.append(start)
            except lift.Unsupported as e:
                why[str(e).split(" ")[0] + (" " + str(e).split(" ")[1] if str(e).startswith("operand") else "")] += 1
        f.write("const lifted_entry lifted_table[] = {\n")
        f.write("".join(f"  {{0x{v:x}ull, f_{v:x}}},\n" for v in lifted))
        f.write(f"}};\nconst unsigned lifted_count = {len(lifted)};\n")
    print(f"lifted {len(lifted)} of {len(funcs)} functions; not yet: {dict(why.most_common(8))}")
    rt = os.path.join(HERE, "rt")
    exe = os.path.join(out, "difftest")
    subprocess.run(["clang", "-arch", "x86_64", "-O1", "-w", f"-I{rt}", os.path.join(out, "lifted.c"),
                    os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"),
                    os.path.join(rt, "difftest_main.c"), "-o", exe], check=True)
    r = subprocess.run([exe, a.dll, str(a.trials)], capture_output=True, text=True)
    with open(os.path.join(out, "results.txt"), "w") as f:
        f.write(r.stdout)
    fails = [l for l in r.stdout.splitlines() if l.startswith("  ")]
    for l in fails[:30]:
        print(l)
    print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[-2000:])


if __name__ == "__main__":
    main()

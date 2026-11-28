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
import re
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
    ap.add_argument("--in-game", type=int, metavar="FRAME", help="run in a forked copy of the game at this frame")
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
                f.write(lift.lift_function(a.dll, start, end, insns[start], pe))
                lifted.append(start)
            except lift.Unsupported as e:
                why[str(e).split(" ")[0] + (" " + str(e).split(" ")[1] if str(e).startswith("operand") else "")] += 1
        # xmm0 is a result only if the function itself writes it; otherwise it is whatever a callee
        # left there, which can be stack garbage (struct padding) that differs between the runs.
        writes0 = [any(re.match(r"xmm0\b", ops) for _, mn, ops in insns[v]) for v in lifted]
        f.write("const unsigned char lifted_writes_xmm0[] = {" + ",".join("1" if w else "0" for w in writes0) + ",0};\n")
        f.write("const lifted_entry lifted_table[] = {\n")
        f.write("".join(f"  {{0x{v:x}ull, f_{v:x}}},\n" for v in lifted))
        f.write(f"}};\nconst unsigned lifted_count = {len(lifted)};\n")
        f.write(f"const uint64_t image_base = 0x{pe.base:x}ull;\n")
    print(f"lifted {len(lifted)} of {len(funcs)} functions; not yet: {dict(why.most_common(8))}")
    rt = os.path.join(HERE, "rt")
    srcs = [os.path.join(out, "lifted.c"), os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"),
            os.path.join(rt, "difftest_main.c")]
    if a.in_game is not None:
        mods = os.path.join(out, "mods")
        os.makedirs(mods, exist_ok=True)
        subprocess.run(["clang", "-arch", "x86_64", "-O1", "-w", "-dynamiclib", "-undefined", "dynamic_lookup",
                        "-DDIFFTEST_MOD", f"-I{rt}", f"-I{os.path.join(HERE, '..', 'mods')}", *srcs,
                        "-o", os.path.join(mods, "difftest.dylib")], check=True)
        res = os.path.join(out, "results.txt")
        # One malloc magazine and no nano zone: otherwise where an allocation lands depends on the
        # CPU core the forked copy happens to run on, and the two sides of a trial disagree.
        env = dict(os.environ, WISPS_MUTE="1", WISPS_MODS_DIR=mods, DIFFTEST_FRAME=str(a.in_game),
                   DIFFTEST_TRIALS=str(a.trials), DIFFTEST_OUT=res, MallocMaxMagazines="1", MallocNanoZone="0")
        player = os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer")
        subprocess.run([player, "-screen-fullscreen", "0", "-screen-width", "640", "-screen-height", "360",
                        "-logFile", os.path.join(out, "game.log")], env=env, timeout=3600)
        text = open(res).read() if os.path.exists(res) else ""
        fails = [l for l in text.splitlines() if l.startswith("  ")]
        for l in fails[:30]:
            print(l)
        print(text.strip().splitlines()[-1] if text.strip() else "no results (see build/recomp/difftest/game.log)")
        return
    exe = os.path.join(out, "difftest")
    subprocess.run(["clang", "-arch", "x86_64", "-O1", "-w", f"-I{rt}", *srcs, "-o", exe], check=True)
    r = subprocess.run([exe, a.dll, str(a.trials)], capture_output=True, text=True)
    with open(os.path.join(out, "results.txt"), "w") as f:
        f.write(r.stdout)
    fails = [l for l in r.stdout.splitlines() if l.startswith("  ")]
    for l in fails[:30]:
        print(l)
    print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else r.stderr[-2000:])


if __name__ == "__main__":
    main()

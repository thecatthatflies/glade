#!/usr/bin/env python3
"""Run the game with lifted functions patched over the originals (static recompiler, stage 1).

Lifts the functions (by default those that passed the last differential test), builds them into
a mod with rt/patchmod.c, and plays the intro, title, menus and the start of the prologue with
it. Patched: functions something calls directly, at least 23 bytes long, with no jump into their
first 23 bytes and no loop back to their start.

usage: tools/recomp/patchrun.py [--from-difftest | --sample N] [--seconds S] [dll]
out:   build/recomp/patchrun/ (generated from the game: git-ignored)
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

KEYS = "9000:36,9700:36,10400:36,11100:36,11800:36,16000:123:900"   # through the menus, then walk left


def patchable(start, insns, called):
    if start not in called or not insns:
        return False
    end = insns[-1][0] + 1
    if end - start < 23 + 1:
        return False
    for va, mn, ops in insns:
        t = re.match(r"0x([0-9a-f]+)", ops) if mn.startswith("j") else None
        if t and start <= int(t.group(1), 16) < start + 23:
            return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll", nargs="?", default=os.path.join(ROOT, "build/WotW.app/Contents/Frameworks/GameAssembly.dll"))
    ap.add_argument("--sample", type=int, help="lift a random sample of this many functions instead")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--seconds", type=int, default=150)
    a = ap.parse_args()
    pe = fo.PE(a.dll)
    bounds = {pe.base + s: pe.base + e for s, e in pe.funcs}
    if a.sample:
        want = list(bounds)
        random.Random(a.seed).shuffle(want)
        want = set(want[:a.sample])
    else:
        res = open(os.path.join(ROOT, "build/recomp/difftest/results.txt")).read()
        want = {int(m.group(1), 16) for m in re.finditer(r"^([0-9a-f]+) pass (\d+) skip \d+ fail 0$", res, re.M)
                if int(m.group(2)) > 0}
    starts = sorted(want)
    insns, called = collections.defaultdict(list), set()
    for va, mn, ops in lift.disassemble_all(a.dll, pe):
        if mn == "call":
            t = re.match(r"0x([0-9a-f]+)", ops)
            if t:
                called.add(int(t.group(1), 16))
        i = bisect.bisect_right(starts, va) - 1
        if i >= 0 and va < bounds[starts[i]]:
            insns[starts[i]].append((va, mn, ops))
    out = os.path.join(ROOT, "build/recomp/patchrun")
    os.makedirs(os.path.join(out, "mods"), exist_ok=True)
    lifted, patch = [], []
    with open(os.path.join(out, "lifted.c"), "w") as f:
        f.write('#include "recomp.h"\n')
        for start in starts:
            try:
                f.write(lift.lift_function(a.dll, start, bounds[start], insns[start], pe))
            except lift.Unsupported:
                continue
            lifted.append(start)
            if patchable(start, insns[start], called):
                patch.append(start)
        f.write("const lifted_entry lifted_table[] = {\n" + "".join(f"  {{0x{v:x}ull, f_{v:x}}},\n" for v in lifted))
        f.write(f"}};\nconst unsigned lifted_count = {len(lifted)};\n")
        f.write("const uint64_t patch_list[] = {\n" + "".join(f"  0x{v:x}ull,\n" for v in patch) + "  0};\n")
        f.write(f"const unsigned patch_count = {len(patch)};\n")
    print(f"{len(want)} functions, {len(lifted)} lifted, {len(patch)} to patch")
    rt = os.path.join(HERE, "rt")
    subprocess.run(["clang", "-arch", "x86_64", "-O1", "-w", "-dynamiclib", "-undefined", "dynamic_lookup",
                    f"-I{rt}", f"-I{os.path.join(HERE, '..', 'mods')}", os.path.join(out, "lifted.c"),
                    os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"), os.path.join(rt, "patchmod.c"),
                    "-o", os.path.join(out, "mods", "lifted.dylib")], check=True)
    env = dict(os.environ, WISPS_MUTE="1", WISPS_FPS="1", WISPS_MODS_DIR=os.path.join(out, "mods"), WISPS_PRESS_KEY=KEYS)
    log = os.path.join(out, "game.log")
    player = os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer")
    with open(log, "w") as f:
        try:
            p = subprocess.run([player, "-screen-fullscreen", "0", "-screen-width", "1280", "-screen-height", "720",
                                "-logFile", "-"], env=env, stdout=f, stderr=subprocess.STDOUT, timeout=a.seconds)
            print(f"the game exited by itself (status {p.returncode})")
        except subprocess.TimeoutExpired:
            print(f"the game ran for {a.seconds} s")
    text = open(log, errors="replace").read()
    for line in text.splitlines():
        if "[mod lifted" in line or "[keys]" in line:
            print(line)
    fps = [l for l in text.splitlines() if " fps" in l and l.startswith("[moon] frame")]
    print(fps[-1] if fps else "no frame rate lines")
    for marker in ("Crash!!!", "Segmentation", "unhandled exception", "EXCEPTION"):
        if marker in text:
            print(f"log has '{marker}'")


if __name__ == "__main__":
    main()

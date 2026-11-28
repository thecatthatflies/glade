#!/usr/bin/env python3
"""Shrink a set of patched functions that crashes the game to a minimal one (delta debugging,
Zeller's ddmin), for crashes that need several lifted functions together. Runs the game headless
and at low priority with PATCH_ONLY set to each candidate set.

usage: tools/recomp/minimize.py <lo> <hi> [--seconds S]     start from patch_list[lo:hi]
"""
import argparse
import os
import re
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(ROOT, "build/recomp/patchrun")
tests = 0


def crashes(subset, seconds):
    global tests
    tests += 1
    env = dict(os.environ, GLADE_MODS_DIR=os.path.join(OUT, "mods"), PATCH_ONLY=",".join(map(str, sorted(subset))))
    log = os.path.join(OUT, "minimize_last.log")
    with open(log, "w") as f:
        try:
            subprocess.run(["nice", "-n", "15", os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer"),
                            "-batchmode", "-nographics", "-logFile", "-"], env=env, stdout=f, stderr=subprocess.STDOUT,
                           timeout=seconds)
            bad = True
        except subprocess.TimeoutExpired:
            bad = False
    bad = bad or "[crash]" in open(log, errors="replace").read()
    print(f"  test {tests}: {len(subset)} functions: {'crashes' if bad else 'runs'}", flush=True)
    return bad


def ddmin(items, seconds):
    n = 2
    while len(items) >= 2:
        size = len(items) // n
        chunks = [items[i:i + size] for i in range(0, len(items), size)]
        reduced = False
        for c in chunks:                                  # a chunk alone
            if crashes(c, seconds):
                items, n, reduced = c, 2, True
                break
        if not reduced:
            for i in range(len(chunks)):                  # everything but a chunk
                rest = [x for j, c in enumerate(chunks) if j != i for x in c]
                if crashes(rest, seconds):
                    items, n, reduced = rest, max(n - 1, 2), True
                    break
        if not reduced:
            if n >= len(items):
                break
            n = min(len(items), 2 * n)
    return items


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("lo", type=int)
    ap.add_argument("hi", type=int)
    ap.add_argument("--seconds", type=int, default=45)
    a = ap.parse_args()
    src = open(os.path.join(OUT, "lifted_table.c")).read()
    patch = [int(x, 16) for x in re.findall(r"^  0x([0-9a-f]+)ull,$", src.split("patch_list[] = {")[1].split("};")[0], re.M)]
    items = list(range(a.lo, a.hi))
    if not crashes(items, a.seconds):
        print("the starting set doesn't crash")
        return
    found = ddmin(items, a.seconds)
    print(f"minimal set after {tests} runs: " + ", ".join(f"{i} ({patch[i]:#x})" for i in found))


if __name__ == "__main__":
    main()

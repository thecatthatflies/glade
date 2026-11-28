#!/usr/bin/env python3
"""Find a patched function that breaks the game: bisects the mod patchrun.py built (by index into
its patch list) for the smallest prefix whose patching crashes the game within the time limit.

usage: tools/recomp/find_culprit.py [--seconds S] [--skip i,j,...]
"""
import argparse
import os
import re
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(ROOT, "build/recomp/patchrun")
KEYS = "9000:36,9700:36,10400:36,11100:36,11800:36,16000:123:900"


HEADLESS = False


def crashes(lo, hi, skip, seconds):
    env = dict(os.environ, GLADE_MODS_DIR=os.path.join(OUT, "mods"), PATCH_RANGE=f"{lo}:{hi}", PATCH_SKIP=skip,
               GLADE_PRESS_KEY=KEYS)
    log = os.path.join(OUT, f"bisect_{lo}_{hi}.log")
    with open(log, "w") as f:
        try:
            args = (["-batchmode", "-nographics"] if HEADLESS else
                    ["-screen-fullscreen", "0", "-screen-width", "640", "-screen-height", "360"])
            p = subprocess.run(["nice", "-n", "15", os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer"), *args,
                                "-logFile", "-"],
                               env=env, stdout=f, stderr=subprocess.STDOUT, timeout=seconds)
            bad = True                       # it should still be running
        except subprocess.TimeoutExpired:
            bad = False
    text = open(log, errors="replace").read()
    bad = bad or "[crash]" in text
    print(f"  patch[{lo}:{hi}]: {'crashes' if bad else 'runs'}", flush=True)
    if not bad:
        os.remove(log)
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seconds", type=int, default=60)
    ap.add_argument("--skip", default="")
    ap.add_argument("--headless", action="store_true", help="no window (for crashes that happen without graphics)")
    a = ap.parse_args()
    global HEADLESS
    HEADLESS = a.headless
    src = open(os.path.join(OUT, "lifted_table.c")).read()
    patch = [int(x, 16) for x in re.findall(r"^  0x([0-9a-f]+)ull,$", src.split("patch_list[] = {")[1].split("};")[0], re.M)]
    if not crashes(0, len(patch), a.skip, a.seconds):
        print("no crash with everything patched")
        return
    lo, hi = 0, len(patch)                   # [0, hi) crashes; find the smallest such hi
    while hi - lo > 1:
        mid = (lo + hi) // 2
        if crashes(0, mid, a.skip, a.seconds):
            hi = mid
        else:
            lo = mid
    print(f"culprit: patch index {hi - 1}, function {patch[hi - 1]:#x}")


if __name__ == "__main__":
    main()

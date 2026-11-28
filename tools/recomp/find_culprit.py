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


def run_game(env_extra, seconds, log):
    """True if the game crashes. It only counts as running if the mod got to patch (its "functions
    now run lifted code" line; loading a big freshly built mod can take a minute) and the game then
    lived `seconds` more. A run that never got that far is retried with more time."""
    import time
    env = dict(os.environ, GLADE_MODS_DIR=os.path.join(OUT, "mods"), **env_extra)
    args = (["-batchmode", "-nographics"] if HEADLESS else
            ["-screen-fullscreen", "0", "-screen-width", "640", "-screen-height", "360"])
    if not HEADLESS:
        env["GLADE_PRESS_KEY"] = KEYS
    for attempt in range(3):
        with open(log, "w") as f:
            p = subprocess.Popen(["nice", "-n", "15", os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer"), *args,
                                  "-logFile", "-"], env=env, stdout=f, stderr=subprocess.STDOUT)
            patched_at, start = None, time.time()
            while p.poll() is None:
                time.sleep(1)
                if patched_at is None and "functions now run lifted code" in open(log, errors="replace").read():
                    patched_at = time.time()
                if patched_at is not None and time.time() - patched_at > seconds:
                    break
                if patched_at is None and time.time() - start > 180 * (attempt + 1):
                    break
            alive = p.poll() is None
            if alive:
                p.kill()
                p.wait()
        text = open(log, errors="replace").read()
        if "[crash]" in text or not alive:
            return True
        if patched_at is not None:
            return False
    raise RuntimeError("the mod never got to patch (see " + log + ")")


def crashes(lo, hi, skip, seconds):
    log = os.path.join(OUT, f"bisect_{lo}_{hi}.log")
    bad = run_game({"PATCH_RANGE": f"{lo}:{hi}", "PATCH_SKIP": skip}, seconds, log)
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

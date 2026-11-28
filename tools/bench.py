#!/usr/bin/env python3
"""Frame-time benchmark: runs the game from a given save for a set time and reports how it ran.

Each run uses a throwaway home folder holding a copy of the save, so your real saves are never
touched (the game keeps its settings, like resolution, as usual). Frame times come from the bridge
(GLADE_FRAMETIMES: every frame), or its 120-frame fps log with an older bridge.

usage: tools/bench.py [--app normal|test|recompiled|<path to .app>] [--save fresh|mine|<name>]
                      [--skip S] [--seconds S] [--manual] [--keep] [--label TEXT]
  --save fresh   a new profile: the game starts a new game, so you get the prologue
  --save mine    a copy of your own save
  --save <name>  a snapshot in build/bench/<name>/ (tools/bench.py --snapshot <name> makes one
                 from your current save)
  --skip         seconds after launch before measuring (loading, menus, intro); default 60
  --seconds      how long to measure; default 60
  --manual       don't press keys through the menus: you play, it measures
  --keep         leave the game running after the measurement (it reports when you quit)

results: build/bench/results/ (one file per run; each report compares with the previous run of
the same save)
"""
import argparse
import datetime
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCH = os.path.join(ROOT, "build", "bench")
SAVES = os.path.expanduser("~/Library/Application Support/Glade")
# Return through the title and the menus (continue a save, or new game on a fresh profile).
KEYS = "9000:36,9700:36,10400:36,11100:36,11800:36"
APPS = {"normal": "build/WotW.app", "test": "build/WotW-test.app", "recompiled": "build/WotW.app"}


def stats(ms):
    """avg fps, 1% low fps, worst frame (ms), and frame-time percentiles from frame times in ms."""
    if not ms:
        return None
    s = sorted(ms)
    total = sum(ms)
    worst1 = s[int(len(s) * 0.99):] or s[-1:]
    pct = lambda p: s[min(len(s) - 1, int(len(s) * p))]
    return {"frames": len(ms), "seconds": round(total / 1000, 1), "avg_fps": round(1000 * len(ms) / total, 1),
            "low1_fps": round(1000 / (sum(worst1) / len(worst1)), 1), "worst_ms": round(s[-1], 1),
            "p50_ms": round(pct(0.5), 2), "p95_ms": round(pct(0.95), 2), "p99_ms": round(pct(0.99), 2)}


def snapshot(name):
    dst = os.path.join(BENCH, name, "Glade")
    if os.path.exists(dst):
        shutil.rmtree(dst)
    shutil.copytree(SAVES, dst)
    print(f"saved your current save as the benchmark save '{name}' ({dst})")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--app", default="normal")
    ap.add_argument("--save", default="fresh")
    ap.add_argument("--skip", type=float, default=60)
    ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--manual", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--label", default="")
    ap.add_argument("--snapshot", metavar="NAME", help="save your current save as a benchmark save, then stop")
    a = ap.parse_args()
    if a.snapshot:
        snapshot(a.snapshot)
        return

    app = os.path.join(ROOT, APPS.get(a.app, a.app))
    player = os.path.join(app, "Contents", "MacOS", "UnityPlayer")
    if not os.path.exists(player):
        sys.exit(f"no app at {app}")
    home = tempfile.mkdtemp(prefix="glade-bench-")
    support = os.path.join(home, "Library", "Application Support")
    os.makedirs(support)
    if a.save == "mine":
        shutil.copytree(SAVES, os.path.join(support, "Glade"))
    elif a.save != "fresh":
        src = os.path.join(BENCH, a.save, "Glade")
        if not os.path.isdir(src):
            sys.exit(f"no benchmark save '{a.save}' (make one with --snapshot {a.save})")
        shutil.copytree(src, os.path.join(support, "Glade"))
    else:                                    # keep the settings (controls, options), drop the saves
        shutil.copytree(SAVES, os.path.join(support, "Glade"),
                        ignore=lambda d, names: [n for n in names if n.startswith("saveFile")])

    os.makedirs(os.path.join(BENCH, "results"), exist_ok=True)
    stamp = datetime.datetime.now().strftime("%Y-%m-%d_%H%M%S")
    frames = os.path.join(home, "frametimes.txt")
    log = os.path.join(BENCH, "results", f"{stamp}_{a.app if a.app in APPS else 'app'}_{a.save}.log")
    env = dict(os.environ, HOME=home, GLADE_FPS="1", GLADE_FRAMETIMES=frames)
    if a.app == "recompiled":
        env["GLADE_MODS_DIR"] = os.path.join(ROOT, "build", "recomp", "patchrun", "mods")
    if not a.manual:
        env["GLADE_PRESS_KEY"] = KEYS
    print(f"running {os.path.basename(app)} ({a.app}) from the '{a.save}' save: measuring {a.seconds:g} s "
          f"after {a.skip:g} s{'; play it yourself' if a.manual else ''}", flush=True)
    with open(log, "w") as f:
        p = subprocess.Popen([player, "-logFile", "-"], env=env, stdout=f, stderr=subprocess.STDOUT)
    start = time.time()
    try:
        while p.poll() is None and time.time() - start < a.skip + a.seconds:
            time.sleep(1)
        if a.keep and p.poll() is None:
            print("measured; the game stays open, quit it when you're done", flush=True)
            p.wait()
    except KeyboardInterrupt:
        pass
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(10)
        except subprocess.TimeoutExpired:
            p.kill()
    ran = time.time() - start

    # Frame times inside the measured window: from `skip` seconds after launch for `seconds`
    # (with --keep, until you quit), by the wall clock each frame was stamped with.
    ms = []
    if os.path.exists(frames):
        lo, hi = start + a.skip, (start + a.skip + a.seconds) if not a.keep else float("inf")
        for line in open(frames):
            parts = line.split()
            if len(parts) == 3 and lo <= float(parts[2]) <= hi:
                ms.append(float(parts[1]))
        source = "every frame"
    else:                                    # an older bridge: its 120-frame fps log
        for line in open(log, errors="replace"):
            if line.startswith("[moon] frame") and "fps" in line:
                fps = float(line.split(":")[-1].split()[0])
                ms += [1000 / fps] * 120
        ms = ms[-int(a.seconds * 60):]
        source = "120-frame averages (older bridge: no per-frame times)"
    s = stats(ms)
    shutil.rmtree(home, ignore_errors=True)
    if not s:
        n = sum(1 for _ in open(frames)) if os.path.exists(frames) else 0
        print(f"no frame times in the measured window ({n} frames recorded in all; log: {log})")
        return
    s.update({"app": a.app, "save": a.save, "label": a.label, "when": stamp, "source": source})
    out = log[:-4] + ".json"
    prev = sorted(x for x in os.listdir(os.path.join(BENCH, "results")) if x.endswith(f"_{a.save}.json") and x < os.path.basename(out))
    json.dump(s, open(out, "w"), indent=1)
    print(f"\n{s['avg_fps']} fps average, {s['low1_fps']} fps 1% low, worst frame {s['worst_ms']} ms "
          f"({s['frames']} frames over {s['seconds']} s; {source})")
    print(f"frame times: median {s['p50_ms']} ms, 95% under {s['p95_ms']} ms, 99% under {s['p99_ms']} ms")
    if prev:
        p0 = json.load(open(os.path.join(BENCH, "results", prev[-1])))
        print(f"last run of this save ({p0['when']}, {p0['app']}{', ' + p0['label'] if p0.get('label') else ''}): "
              f"{p0['avg_fps']} fps average, {p0['low1_fps']} fps 1% low")
    print(f"saved: {out}")


if __name__ == "__main__":
    main()

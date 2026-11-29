#!/usr/bin/env python3
"""Relifts some of GameAssembly.dll's functions into the main build's existing chunk files
(build/recomp/garun, patchrun.py --all --prefix g --slide ga_slide) and rebuilds just those
chunks for arm64: for a lifter fix that changes functions the main build already has, without
relifting the whole DLL (whose chunk boundaries would all move). Calls in the new bodies go
through rt_call (no direct calls), which is only a little slower.

usage: tools/recomp/gapatch.py [--unity | --bridge] [--obj DIR] [-j N] VA... | --file LIST   (hex addresses)
"""
import argparse
import glob
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402
import lift  # noqa: E402

DLL = os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/GameAssembly.dll")
SRC = os.path.join(ROOT, "build/recomp/garun")
BRIDGE = os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/GameAssembly.dylib")
UNITY = os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/UnityPlayer.dylib")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("va", nargs="*")
    ap.add_argument("--file", help="a file of hex addresses, one per line")
    ap.add_argument("--obj", default=os.path.join(ROOT, "build/recomp/a64/gobj"))
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--c-only", action="store_true", help="splice only; print the chunks to rebuild")
    ap.add_argument("--unity", action="store_true", help="UnityPlayer.dylib (build/recomp/unityrun, from its moon-patched copy)")
    ap.add_argument("--bridge", action="store_true", help="the bridge (GameAssembly.dylib, build/recomp/bridgerun) instead")
    a = ap.parse_args()
    vas = [int(x, 16) for x in a.va] + ([int(x, 16) for x in open(a.file).read().split()] if a.file else [])
    if a.unity:
        import macho
        import unityrun
        moon = unityrun.moon_patched(UNITY)
        img = macho.MachO(moon)
        src, prefix, slide = os.path.join(ROOT, "build/recomp/unityrun"), "f", "up_slide"
        bounds = dict(img.functions())
        print(f"{unityrun.setjmp_resume_points(moon, img.functions())} setjmp continuations", flush=True)
        if a.obj == ap.get_default("obj"):
            a.obj = os.path.join(ROOT, "build/recomp/a64/obj")
        lift.PREFIX[0], lift.GS[0], lift.SSSE3_ONLY[0] = prefix, "tsd", True

        def relift(va):
            return lift.lift_function(moon, va, bounds[va], None, slide=slide, image=img)
    elif a.bridge:
        import macho
        img = macho.MachO(BRIDGE)
        src, prefix, slide = os.path.join(ROOT, "build/recomp/bridgerun"), "b", "br_slide"
        bounds = dict(img.functions())
        if a.obj == ap.get_default("obj"):
            a.obj = os.path.join(ROOT, "build/recomp/a64/bobj")
        lift.PREFIX[0], lift.GS[0], lift.SSSE3_ONLY[0] = prefix, "tsd", True

        def relift(va):
            return lift.lift_function(BRIDGE, va, bounds[va], None, slide=slide, image=img)
    else:
        src, prefix = SRC, "g"
        lift.PREFIX[0], lift.GS[0], lift.SSSE3_ONLY[0] = "g", "teb", True
        pe = fo.PE(DLL)
        bounds = {pe.base + s: pe.base + e for s, e in pe.funcs}
        import patchrun
        patchrun.find_resume_points(DLL, pe, bounds)      # catch continuations, as the main build has

        def relift(va):
            return lift.lift_function(DLL, va, bounds[va], None, pe, slide="ga_slide")
    where = {}
    for path in sorted(glob.glob(os.path.join(src, "lifted_[0-9]*.c"))):
        for m in re.finditer(r"^void " + prefix + r"_([0-9a-f]+)\(cpu_t \*c\) \{$", open(path).read(), re.M):
            where[int(m.group(1), 16)] = path
    todo = {}
    for va in vas:
        if va not in where:
            print(f"{va:#x}: not in the main build (peextra.py lifts it)")
            continue
        try:
            code = relift(va)
        except lift.Unsupported as e:
            print(f"{va:#x}: {e}: left as it was")
            continue
        todo.setdefault(where[va], []).append((va, re.sub(r"/\*D:[0-9a-f]+\*/", "", code)))
    for path, items in todo.items():
        text = open(path).read()
        for va, code in items:
            head = f"\nvoid {prefix}_{va:x}(cpu_t *c) {{\n"
            i = text.index(head) + 1
            j = text.index("\n}\n", i) + 3
            text = text[:i] + code.lstrip("\n").rstrip("\n") + "\n" + text[j:]
        open(path, "w").write(text)
        print(f"{os.path.basename(path)}: {len(items)} functions relifted", flush=True)
    if a.c_only:
        open(os.path.join(src, "patched.txt"), "w").write("".join(os.path.basename(p) + "\n" for p in sorted(todo)))
        print(f"{len(todo)} chunks to rebuild: listed in {os.path.join(src, 'patched.txt')}")
        return
    rt = os.path.join(HERE, "rt")

    def cc(src):
        out = os.path.join(a.obj, os.path.basename(src) + ".o")
        args = ["-arch", "arm64", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{rt}", "-c", src, "-o", out]
        try:
            subprocess.run(["nice", "-n", "5", "clang", "-O1", *args], check=True, timeout=600)
        except subprocess.TimeoutExpired:
            print(f"{os.path.basename(src)}: -O1 is taking too long, -O0", flush=True)
            subprocess.run(["nice", "-n", "5", "clang", "-O0", *args], check=True)
    with ThreadPoolExecutor(a.j) as ex:
        list(ex.map(cc, sorted(todo)))
    print("rebuilt", len(todo), "chunks", flush=True)


if __name__ == "__main__":
    main()

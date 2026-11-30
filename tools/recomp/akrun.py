#!/usr/bin/env python3
"""Lifts the game's Wwise plug-in DLLs (AkSoundEngine.dll and its effect plug-ins Ak*.dll) for the
arm64 player, so its sound engine runs as lifted code like GameAssembly.dll does.

Each DLL gets its own name prefix and slide variable (<prefix>_slide): the bridge's PE loader maps
them all at run time, and the host only finds out which DLL a mapping holds when code there is
first called (they share one preferred base). For each DLL this lifts:
  - its .pdata functions (patchrun.py's job for GameAssembly.dll), with their catch continuations;
  - its leaf functions and functions pointed to from data (peextra.py's job);
  - code that other functions jump into the middle of (shared tails), as functions of their own
    from the jump target to the end of the function holding it, so those jumps are tail calls.
Writes <out>/<prefix>/lifted_*.c and table.c, compiles them for arm64, and writes <out>/ak_images.c:
the registry the host matches a mapped DLL against (by its PE header's TimeDateStamp and size).

usage: tools/recomp/akrun.py [--out DIR] [-j N] [plugins dir]
out:   build/recomp/ak/ (generated from the game: git-ignored)
"""
import argparse
import bisect
import glob
import os
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402
import lift  # noqa: E402
import patchrun  # noqa: E402
import peextra  # noqa: E402

PIECE = 8 << 20


def prefix_for(path):
    """AkSoundEngine.dll -> ak_soundengine"""
    name = os.path.basename(path)[:-4].lower()
    return "ak_" + re.sub(r"[^a-z0-9]", "", name[2:] if name.startswith("ak") else name)


def lift_dll(dll, prefix, out):
    lift.PREFIX[0], lift.GS[0], lift.SSSE3_ONLY[0] = prefix, "teb", True
    for cache in (lift.RESUME, lift.SWITCH_TABLES, lift.PDATA):   # by address: all these DLLs share
        cache.clear()                                             # one preferred base
    slide = f"{prefix}_slide"
    pe = fo.PE(dll)
    bounds = {pe.base + s: pe.base + e for s, e in pe.funcs}
    patchrun.find_resume_points(dll, pe, bounds)
    entries = lift.pdata_info(pe)[0]                     # (lift reads this same set)
    todo = {s: bounds[s] for s in entries if s in bounds}
    leaves = peextra.leaf_functions(dll, pe)
    entries.update(s for s, _ in leaves)
    todo.update(leaves)
    starts = sorted(set(bounds) | set(todo))
    for v in sorted(peextra.pointed_entries(pe, set(starts))):
        i = bisect.bisect_right(starts, v)
        todo[v] = starts[i] if i < len(starts) else v + 64
        entries.add(v)
    ranges = sorted(bounds.items())
    codes, failed = {}, {}
    while todo:                                          # rounds: new jump targets become entries
        new = {}
        for s, e in sorted(todo.items()):
            try:
                codes[s] = lift.lift_function(dll, s, e, None, pe, slide=slide)
                failed.pop(s, None)
            except lift.Unsupported as u:
                failed[s] = str(u)
                m = re.match(r"jump to 0x([0-9a-f]+), inside other code", str(u))
                if m:
                    t = int(m.group(1), 16)
                    i = bisect.bisect_right(ranges, (t, 1 << 64)) - 1
                    if t not in entries and i >= 0 and ranges[i][0] < t < ranges[i][1]:
                        new[t] = ranges[i][1]
                        entries.add(t)
        retry = {s: (todo.get(s) or bounds.get(s)) for s in failed if s in todo} if new else {}
        todo = {**new, **retry}
        if not new:
            break
    os.makedirs(out, exist_ok=True)
    for old in glob.glob(os.path.join(out, "*")):
        os.remove(old)
    head = f'#include "recomp.h"\nextern uint64_t {slide};\n'
    files, cur, size = [], [], 0
    for s in sorted(codes):
        cur.append(codes[s])
        size += len(codes[s])
        if size >= PIECE:
            files.append(cur)
            cur, size = [], 0
    if cur:
        files.append(cur)
    paths = []
    for i, part in enumerate(files):
        paths.append(os.path.join(out, f"lifted_{i:03d}.c"))
        open(paths[-1], "w").write(head + "".join(part))
    done = sorted(codes)
    with open(os.path.join(out, "table.c"), "w") as f:
        f.write('#include "recomp.h"\n' + "".join(f"void {prefix}_{v:x}(cpu_t *);\n" for v in done))
        f.write(f"const lifted_entry {prefix}_lifted_table[] = {{\n" + "".join(f"  {{0x{v:x}ull, {prefix}_{v:x}}},\n" for v in done))
        f.write(f"}};\nconst unsigned {prefix}_lifted_count = {len(done)};\nuint64_t {slide};\n")
    paths.append(os.path.join(out, "table.c"))
    reasons = {}
    for s, why in failed.items():
        reasons[why.split(":")[0][:50]] = reasons.get(why.split(":")[0][:50], 0) + 1
    real = {k: v for k, v in reasons.items() if not k.startswith("a later piece")}
    print(f"{os.path.basename(dll)}: {len(done)} functions lifted; not lifted: {real or 'none'}", flush=True)
    opt = struct.unpack_from("<I", pe.d, 0x3C)[0] + 24
    stamp = struct.unpack_from("<I", pe.d, opt - 24 + 8)[0]
    image_size = struct.unpack_from("<I", pe.d, opt + 56)[0]
    return paths, (prefix, stamp, image_size, os.path.basename(dll))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("plugins", nargs="?", default=os.path.join(ROOT, "build/WotW-test.app/Contents/Resources/Data/Plugins"))
    ap.add_argument("--out", default=os.path.join(ROOT, "build/recomp/ak"))
    ap.add_argument("-j", type=int, default=8)
    a = ap.parse_args()
    srcs, images = [], []
    for dll in sorted(glob.glob(os.path.join(a.plugins, "Ak*.dll"))):
        prefix = prefix_for(dll)
        paths, info = lift_dll(dll, prefix, os.path.join(a.out, prefix))
        srcs += paths
        images.append(info)
    reg = os.path.join(a.out, "ak_images.c")
    with open(reg, "w") as f:
        f.write('#include "recomp.h"\n')
        for p, _, _, _ in images:
            f.write(f"extern const lifted_entry {p}_lifted_table[]; extern const unsigned {p}_lifted_count; extern uint64_t {p}_slide;\n")
        f.write("typedef struct { const char *name; uint32_t stamp, size; const lifted_entry *table; const unsigned *count; uint64_t *slide; } ak_image;\n")
        f.write("const ak_image ak_images[] = {\n" + "".join(
            f'  {{"{n}", {s:#x}, {z:#x}, {p}_lifted_table, &{p}_lifted_count, &{p}_slide}},\n' for p, s, z, n in images) + "};\n")
        f.write(f"const unsigned ak_image_count = {len(images)};\n")
    srcs.append(reg)
    rt = os.path.join(HERE, "rt")
    obj = os.path.join(a.out, "obj")
    os.makedirs(obj, exist_ok=True)
    for old in glob.glob(os.path.join(obj, "*.o")):
        os.remove(old)

    def cc(src):
        o = os.path.join(obj, os.path.basename(os.path.dirname(src)) + "_" + os.path.basename(src) + ".o")
        args = ["-arch", "arm64", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{rt}", "-c", src, "-o", o]
        try:
            subprocess.run(["nice", "-n", "5", "clang", "-O1", *args], check=True, timeout=600)
        except subprocess.TimeoutExpired:
            subprocess.run(["nice", "-n", "5", "clang", "-O0", *args], check=True)
    with ThreadPoolExecutor(a.j) as ex:
        list(ex.map(cc, srcs))
    print(f"compiled {len(srcs)} files into {obj}", flush=True)


if __name__ == "__main__":
    main()

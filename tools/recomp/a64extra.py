#!/usr/bin/env python3
"""Lifts the UnityPlayer functions the lifter takes now that the given tables don't have, as one
more table for the same image (the runtime looks tables up in turn): a quick way to add what a
lifter change unlocked without relifting and rebuilding everything (roadmap step 5, stage 4).

Writes <out>/lifted_x*.c (pieces of about 12 MB) and <out>/<name>_table.c; compiles them for arm64
here when small, else leaves them for tools/recomp/cross/build.sh.

usage: tools/recomp/a64extra.py --have TABLE.c [--have TABLE2.c ...] --name NAME [--out DIR]
out:   build/recomp/a64/<name>/ (generated from the game: git-ignored)
"""
import argparse
import bisect
import collections
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import lift  # noqa: E402
import macho  # noqa: E402

UNITY = os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/UnityPlayer.dylib")
PIECE = 12 << 20
LOCAL_LIMIT = 24 << 20                       # compile here up to this much C


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--have", action="append", required=True, help="a table file whose functions are built already")
    ap.add_argument("--name", required=True)
    ap.add_argument("--out")
    a = ap.parse_args()
    out = a.out or os.path.join(ROOT, "build/recomp/a64", a.name)
    have = set()
    for t in a.have:
        have |= {int(x, 16) for x in re.findall(r"\{0x([0-9a-f]+)ull, f_", open(t).read())}
    m = macho.MachO(UNITY)
    funcs = m.functions()
    starts = [s for s, _ in funcs]
    insns = collections.defaultdict(list)
    for va, mn, ops in lift.disassemble_range(m.path, *m.text):
        i = bisect.bisect_right(starts, va) - 1
        if i >= 0:
            insns[starts[i]].append((va, mn, ops))
    codes, done = [], []
    for start, end in funcs:
        if start in have:
            continue
        try:
            codes.append(lift.lift_function(m.path, start, end, insns.get(start), slide="up_slide", image=m))
            done.append(start)
        except lift.Unsupported:
            pass
    os.makedirs(out, exist_ok=True)
    for old in os.listdir(out):
        os.remove(os.path.join(out, old))
    head = '#include "recomp.h"\nextern uint64_t up_slide;\n'
    pieces, cur, size = [], [], 0
    for code in codes:
        cur.append(code)
        size += len(code)
        if size >= PIECE:
            pieces.append(cur)
            cur, size = [], 0
    if cur:
        pieces.append(cur)
    files = []
    for i, p in enumerate(pieces):
        files.append(os.path.join(out, f"lifted_x{i:02d}.c"))
        open(files[-1], "w").write(head + "".join(p))
    table = os.path.join(out, f"{a.name}_table.c")
    with open(table, "w") as f:
        f.write('#include "recomp.h"\n' + "".join(f"void f_{v:x}(cpu_t *);\n" for v in done))
        f.write(f"const lifted_entry {a.name}_table[] = {{\n" + "".join(f"  {{0x{v:x}ull, f_{v:x}}},\n" for v in done) + "};\n")
        f.write(f"const unsigned {a.name}_count = {len(done)};\n")
    total = sum(os.path.getsize(x) for x in files)
    print(f"{len(done)} more functions, {len(files)} pieces, {total >> 20} MB of C in {out}")
    if total <= LOCAL_LIMIT:
        rt = os.path.join(HERE, "rt")
        for src in files + [table]:
            subprocess.run(["nice", "-n", "15", "clang", "-arch", "arm64", "-O1", "-w", "-ffp-contract=off", f"-I{rt}",
                            "-c", src, "-o", src + ".o"], check=True)
        print("compiled here")


if __name__ == "__main__":
    main()

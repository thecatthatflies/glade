#!/usr/bin/env python3
"""Compiles lifted chunk files for arm64 in pieces, so one giant function that stalls clang -O1 only
leaves its own piece at -O0 instead of the whole chunk (a chunk at -O0 runs several times slower).

Each chunk file is cut between functions into N pieces, each with the chunk's preamble (includes,
declarations), compiled with -O1 under a time limit, else -O0. The pieces' objects replace the
chunk's own object (<obj>/<chunk>.c.o is removed; <obj>/<chunk>.c.pK.o are written).

usage: tools/recomp/splitcc.py --obj DIR [--pieces N] [-j N] CHUNK.c...
"""
import argparse
import os
import re
import subprocess
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
FUNC = re.compile(r"^void [a-z0-9_]+\(cpu_t \*c\) \{$", re.M)


def split(path, pieces, tmp):
    text = open(path).read()
    starts = [m.start() for m in FUNC.finditer(text)]
    if not starts:
        return [path]
    head, bodies = text[:starts[0]], [text[a:b] for a, b in zip(starts, starts[1:] + [len(text)])]
    per = -(-len(bodies) // pieces)
    out = []
    for k in range(0, len(bodies), per):
        p = os.path.join(tmp, f"{os.path.basename(path)}.p{k // per}.c")
        open(p, "w").write(head + "".join(bodies[k:k + per]))
        out.append(p)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("chunks", nargs="+")
    ap.add_argument("--obj", required=True)
    ap.add_argument("--pieces", type=int, default=16)
    ap.add_argument("-j", type=int, default=8)
    ap.add_argument("--timeout", type=int, default=1500)   # (a giant function can take minutes under load)
    a = ap.parse_args()
    rt = os.path.join(HERE, "rt")
    tmp = os.path.join(a.obj, "split")
    os.makedirs(tmp, exist_ok=True)
    srcs = []
    for c in a.chunks:
        srcs += split(c, a.pieces, tmp)

    def cc(src):
        out = os.path.join(a.obj, os.path.basename(src)[:-2] + ".o")
        args = ["-arch", "arm64", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{rt}", "-c", src, "-o", out]
        p = subprocess.Popen(["clang", "-O1", *args], start_new_session=True)
        try:
            if p.wait(timeout=a.timeout):
                raise subprocess.CalledProcessError(p.returncode, "clang")
            return None
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, 9)                                    # the driver and its cc1
            p.wait()
            subprocess.run(["clang", "-O0", *args], check=True)
            return os.path.basename(src)
    with ThreadPoolExecutor(a.j) as ex:
        slow = [s for s in ex.map(cc, srcs) if s]
    for c in a.chunks:
        whole = os.path.join(a.obj, os.path.basename(c) + ".o")
        if os.path.exists(whole):
            os.remove(whole)
    print(f"{len(srcs)} pieces compiled; at -O0: {slow or 'none'}", flush=True)


if __name__ == "__main__":
    main()

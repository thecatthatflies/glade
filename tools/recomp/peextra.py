#!/usr/bin/env python3
"""Lifts GameAssembly.dll's leaf functions, the ones with no .pdata entry (a function that touches
neither the stack nor nonvolatile registers needs no unwind info), as one more table for the
arm64 player (roadmap step 5, stage 4). patchrun.py takes functions from .pdata only. Also lifts
the .pdata functions the main build's table lacks (ones a lifter change unlocked since).

Each gap between .pdata functions is disassembled; int3/nop padding separates functions in it, and
each run of code between paddings becomes a function. Writes <out>/lifted_x*.c and <out>/gx_table.c
(gx_lifted_table, registered with GameAssembly.dll's slide by a64/host.c) and compiles them for
arm64 here.

usage: tools/recomp/peextra.py [--have TABLE.c] [--out DIR] [-j N] [dll]
out:   build/recomp/a64/gx/ (generated from the game: git-ignored)
"""
import argparse
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402
import lift  # noqa: E402

PIECE = 12 << 20
PAD = ("int3", "nop")


def leaf_functions(dll, pe):
    """(start, end) VAs of the functions in the gaps between .pdata functions: runs of code between
    padding, also split after a ret or jmp that nothing earlier in the run jumps past (leaves can
    sit back to back with no padding between them). One objdump pass over the code."""
    import bisect
    import re
    funcs = sorted((pe.base + s, pe.base + e) for s, e in pe.funcs)
    starts = [s for s, _ in funcs]
    out = []                                         # [start, end]; end None until the next instruction
    cur, reach, lead, padded = None, 0, None, []
    for va, mn, ops in lift.disassemble_all(dll, pe):
        if out and out[-1][1] is None and (len(out) - 1) not in padded:
            out[-1][1] = va
        i = bisect.bisect_right(starts, va) - 1
        if cur is not None and mn.startswith("nop"):  # alignment inside a function (a loop's head)
            continue
        if cur is None and mn.startswith("nop") and not (i >= 0 and va < funcs[i][1]):
            lead = lead if lead is not None else va   # MSVC pads with int3: a nop here is a hot-patch
            continue                                   # pad at a function's start (both are entries)
        if (i >= 0 and va < funcs[i][1]) or mn in PAD or mn.startswith("nop") or mn in ("(bad)", "<unknown>"):
            if cur is not None:                      # inside a .pdata function, or padding
                out.append([cur, va])
                cur = None
            lead = None
            continue
        if cur is None:
            cur, reach = va, 0
            if lead is not None:
                out.append([lead, None])                 # from the pad: ends where this one does
                padded.append(len(out) - 1)
                lead = None
        if mn in ("ret", "jmp", "ud2") and reach <= va:  # (a jmp's own target is a tail call)
            out.append([cur, None])
            cur = None
            continue
        t = re.match(r"0x([0-9a-f]+)$", ops) if mn.startswith("j") else None
        nxt = starts[i + 1] if i + 1 < len(starts) else 1 << 64
        if t and va < int(t.group(1), 16) < nxt:     # forward, within the gap: the function goes on there
            reach = max(reach, int(t.group(1), 16))
    if cur is not None:
        out.append([cur, None])
    for k in padded:                                   # a padded entry ends where the next one does
        out[k][1] = out[k + 1][1] if k + 1 < len(out) and out[k + 1][1] is not None else out[k][0] + 16
    return [(s, e if e is not None else s + 16) for s, e in out]


def pointed_entries(pe, known):
    """Code addresses (in .text or il2cpp) stored in the DLL's data (vtables, IL2CPP's method pointer tables) that start
    no known function: functions too, such as a getter placed right after another function's
    jump table, which a linear sweep decodes as part of the table."""
    import struct
    code = [(pe.base + rva, pe.base + rva + vs) for name, rva, vs, _, _ in pe.secs if name in (".text", "il2cpp")]
    out = set()
    for name, rva, vs, off, rs in pe.secs:
        if name not in (".rdata", ".data"):
            continue
        blob = pe.d[off:off + min(vs, rs)]
        for k in range(0, len(blob) - 7, 8):
            v = struct.unpack_from("<Q", blob, k)[0]
            if v not in known and any(lo <= v < hi for lo, hi in code):
                out.add(v)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll", nargs="?", default=os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/GameAssembly.dll"))
    ap.add_argument("--out", default=os.path.join(ROOT, "build/recomp/a64/gx"))
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--have", default=os.path.join(ROOT, "build/recomp/garun/lifted_table.c"),
                    help="the main build's table: .pdata functions missing from it are lifted here too\n"
                         "(what a lifter change unlocked since, without relifting everything)")
    a = ap.parse_args()
    lift.PREFIX[0] = "g"
    lift.GS[0] = "teb"
    lift.SSSE3_ONLY[0] = True                         # arm64: rt_cpuid reports an SSSE3 CPU
    pe = fo.PE(a.dll)
    import patchrun
    patchrun.find_resume_points(a.dll, pe, {pe.base + s: pe.base + e for s, e in pe.funcs})   # catch continuations
    leaves = leaf_functions(a.dll, pe)
    entries = lift.pdata_info(pe)[0]
    have = set()
    if a.have and os.path.exists(a.have):
        import re
        have = {int(x, 16) for x in re.findall(r"\{0x([0-9a-f]+)ull, g_", open(a.have).read())}
    missing = sorted((pe.base + s, pe.base + e) for s, e in pe.funcs if pe.base + s in entries and pe.base + s not in have)
    print(f"{len(leaves)} leaf functions, {len(missing)} .pdata functions missing from the main build", flush=True)
    entries.update(s for s, _ in leaves)                 # entered like any function, though not in .pdata
    import bisect
    known = have | {pe.base + s for s, _ in pe.funcs} | {s for s, _ in leaves}
    starts = sorted(have | {pe.base + s for s, _ in pe.funcs})   # real starts (a leaf may be sweep junk)
    pointed = []
    for v in sorted(pointed_entries(pe, known)):
        i = bisect.bisect_right(starts, v)
        pointed.append((v, starts[i] if i < len(starts) else v + 64))
    entries.update(v for v, _ in pointed)
    # Leaves starting inside a pointed-to function were decoded out of step (after a jump table).
    inside = [(v, e) for v, e in pointed]
    leaves = [(s, e) for s, e in leaves if not any(v < s < pe_ for v, pe_ in inside)] + pointed
    print(f"{len(pointed)} more entries pointed to from data", flush=True)
    codes, done, failed = [], [], 0
    for s, e in sorted(leaves + missing):
        try:
            codes.append(lift.lift_function(a.dll, s, e, None, pe, slide="ga_slide"))
            done.append(s)
        except lift.Unsupported:
            failed += 1
    os.makedirs(a.out, exist_ok=True)
    for old in os.listdir(a.out):
        os.remove(os.path.join(a.out, old))
    head = '#include "recomp.h"\nextern uint64_t ga_slide;\n'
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
        files.append(os.path.join(a.out, f"lifted_x{i:02d}.c"))
        open(files[-1], "w").write(head + "".join(p))
    table = os.path.join(a.out, "gx_table.c")
    with open(table, "w") as f:
        f.write('#include "recomp.h"\n' + "".join(f"void g_{v:x}(cpu_t *);\n" for v in done))
        f.write("const lifted_entry gx_lifted_table[] = {\n" + "".join(f"  {{0x{v:x}ull, g_{v:x}}},\n" for v in done) + "};\n")
        f.write(f"const unsigned gx_lifted_count = {len(done)};\n")
    print(f"{len(done)} lifted ({failed} unsupported), {len(files)} pieces", flush=True)
    rt = os.path.join(HERE, "rt")

    def cc(src):                                      # -O1, or -O0 where a giant function stalls it
        args = ["-arch", "arm64", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{rt}", "-c", src, "-o", src + ".o"]
        try:
            subprocess.run(["nice", "-n", "5", "clang", "-O1", *args], check=True, timeout=300)
        except subprocess.TimeoutExpired:
            print(f"{os.path.basename(src)}: -O1 is taking too long, -O0", flush=True)
            subprocess.run(["nice", "-n", "5", "clang", "-O0", *args], check=True)
    with ThreadPoolExecutor(a.j) as ex:
        list(ex.map(cc, files + [table]))
    print("compiled", flush=True)


if __name__ == "__main__":
    main()

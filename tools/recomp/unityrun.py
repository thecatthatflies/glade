#!/usr/bin/env python3
"""Build a mod that runs lifted UnityPlayer.dylib code (static recompiler, roadmap step 5, stage 3).

Lifts the image's functions through the Mach-O front end (addresses relative to its slide), builds
them with rt/upmod.c into mods/unity.dylib, and leaves it for a run with GLADE_MODS_DIR pointing at
the mods folder. Patched: functions at least 24 bytes long with no jump into, and no call in, the
14 bytes the patch stub replaces (code already running when the patch goes in may return there).

usage: tools/recomp/unityrun.py [--sample N] [--seed S] [image]
out:   build/recomp/unityrun/ (generated from the player: git-ignored)
"""
import argparse
import bisect
import collections
import concurrent.futures
import os
import random
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import lift  # noqa: E402
import macho  # noqa: E402
import patchrun  # noqa: E402

OUT = os.path.join(ROOT, "build", "recomp", "unityrun")
STUB = 14
CHUNK_BYTES = 12 << 20


def patchable(start, insns):
    if not insns or insns[-1][0] + 1 - start < 24:
        return False
    for va, mn, ops in insns:
        if mn == "call" and va < start + STUB:
            return False
        t = re.match(r"0x([0-9a-f]+)", ops) if mn.startswith("j") else None
        if t and start <= int(t.group(1), 16) < start + STUB:
            return False
    return True


MOON_MAGIC = 0x7a7a6d6f6f6e0000             # a call target the arm64 runtime maps to the bridge's moon_generic_ok


def moon_patched(path):
    """A copy of UnityPlayer.dylib with bridge.c's serialization patches made in the file: the
    range check (cmpl $1 -> cmpl $4: generic instances get through), and the generic type check
    replaced with mov rdi, [r12 + 8]; movabs rax, MOON_MAGIC; call rax; jmp +0x58 (written over the
    first 22 bytes of the name check, as the bridge writes it)."""
    import struct
    data = bytearray(open(path, "rb").read())
    pat = bytes([0x83, 0xc0, 0xef, 0x83, 0xf8, 0x01])
    hits = [i for i in range(len(data)) if data.startswith(pat, i)]
    if len(hits) != 1:
        raise SystemExit(f"serialization patch 'generic fields': {len(hits)} matches")
    data[hits[0] + 5] = 0x04
    pat = bytes([0x8d, 0x48, 0xef, 0x83, 0xf9, 0x02, 0x72])
    hits = [i for i in range(len(data) - 0x60) if data.startswith(pat, i)]
    p = hits[0] if len(hits) == 1 else None
    if p is None or data[p + 0x08:p + 0x0d] != b"\x83\xf8\x15\x0f\x85" or data[p + 0x53] != 0xe8:
        raise SystemExit("serialization patch 'generic types': code not recognised")
    code = bytes([0x49, 0x8b, 0x7c, 0x24, 0x08, 0x48, 0xb8]) + struct.pack("<Q", MOON_MAGIC) + bytes([0xff, 0xd0, 0xe9])
    code += struct.pack("<i", 0x58 - (0x11 + len(code) + 4))
    data[p + 0x11:p + 0x11 + len(code)] = code   # only these bytes, as the bridge does: the stock
    # code's VALUETYPE/CLASS path jumps to +0x4e (the shared CanTransferTypeAsNestedObject call)
    out = os.path.join(OUT, "UnityPlayer.moon.dylib")
    os.makedirs(OUT, exist_ok=True)
    open(out, "wb").write(bytes(data))
    print(f"lifting a patched copy: {out}")
    return out


def setjmp_resume_points(path, funcs):
    """setjmp returns a second time when longjmp is called: the address after each call to the
    image's setjmp stub is a resume point of its function (the arm64 runtime's longjmp resumes
    there, as for an exception). Recorded in lift.RESUME; returns how many."""
    import bisect
    out = subprocess.run(["otool", "-arch", "x86_64", "-Iv", path], capture_output=True, text=True).stdout
    stubs = {int(ln.split()[0], 16) for ln in out.splitlines()
             if ln.split()[-1:] in (["_setjmp"], ["__setjmp"], ["_sigsetjmp"]) and ln.startswith("0x")}
    starts = sorted(s for s, _ in funcs)
    n = 0
    dis = subprocess.run(["objdump", "-d", "--no-show-raw-insn", "-M", "intel", path], capture_output=True, text=True).stdout
    prev = None
    for ln in dis.splitlines():
        m = re.match(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$", ln)
        if not m:
            continue
        va = int(m.group(1), 16)
        if prev is not None:
            i = bisect.bisect_right(starts, prev) - 1
            lift.RESUME.setdefault(starts[i], set()).add(va)
            n += 1
            prev = None
        t = re.match(r"0x([0-9a-f]+)", m.group(3)) if m.group(2) == "call" else None
        if t and int(t.group(1), 16) in stubs:
            prev = va
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image", nargs="?", default=os.path.join(ROOT, "build/WotW.app/Contents/Frameworks/UnityPlayer.dylib"))
    ap.add_argument("--sample", type=int, help="lift a random sample of this many functions")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--c-only", action="store_true", help="only lift (write the C and the table), for building elsewhere")
    ap.add_argument("--slide", default="up_slide", help="the variable holding the image's slide")
    ap.add_argument("--prefix", default="f", help="lifted functions' name prefix (one per image in a link)")
    ap.add_argument("--out", help="output folder (default build/recomp/unityrun)")
    ap.add_argument("--skip", action="append", default=[], help="a symbol not to lift (calls reach the runtime, which handles it)")
    ap.add_argument("--moon-patch", action="store_true", help="lift a copy with the bridge's serialization patches applied (arm64:\n"
                                                              "the bridge's runtime patching can't reach lifted code)")
    a = ap.parse_args()
    global OUT
    OUT = a.out or OUT
    lift.PREFIX[0] = a.prefix
    tname = "" if a.prefix == "f" else f"{a.prefix}_"   # tables: lifted_table, or <prefix>_lifted_table
    if a.moon_patch:
        a.image = moon_patched(a.image)
    m = macho.MachO(a.image)
    funcs = m.functions()
    if a.sample:
        keep = set(random.Random(a.seed).sample([s for s, _ in funcs], a.sample))
        funcs = [f for f in funcs if f[0] in keep]
    os.makedirs(OUT, exist_ok=True)
    for old in os.listdir(OUT):
        if old.startswith("lifted") and (old.endswith(".c") or old.endswith(".o")):
            os.remove(os.path.join(OUT, old))

    starts = [s for s, _ in m.functions()]
    insns = collections.defaultdict(list)
    for va, mn, ops in lift.disassemble_range(m.path, *m.text):
        i = bisect.bisect_right(starts, va) - 1
        if i >= 0:
            insns[starts[i]].append((va, mn, ops))

    if a.slide != "up_slide" or a.moon_patch:          # an arm64 build: longjmp resumes after setjmp
        print(f"{setjmp_resume_points(m.path, m.functions())} setjmp continuations", flush=True)
    skip = {va for va, n in m.names.items() if n in a.skip}
    lifted, patch, chunk_files, f, size = [], [], [], None, 0
    for start, end in funcs:
        if start in skip:
            continue
        try:
            code = lift.lift_function(m.path, start, end, insns.get(start), slide=a.slide, image=m)
        except lift.Unsupported:
            continue
        if f is None or size >= CHUNK_BYTES:
            if f:
                f.close()
            chunk_files.append(os.path.join(OUT, f"lifted_{len(chunk_files):03d}.c"))
            f, size = open(chunk_files[-1], "w"), 0
            f.write(f'#include "recomp.h"\nextern uint64_t {a.slide};\n')
        f.write(code)
        size += len(code)
        lifted.append(start)
        ins = insns.get(start)
        if not ins or ins[0][0] != start:
            ins = lift.disassemble(m.path, start, end)
        if patchable(start, ins):
            patch.append(start)
    if f:
        f.close()
    print(f"{lift.resolve_direct(chunk_files, lifted)} direct calls between lifted functions", flush=True)
    table = os.path.join(OUT, "lifted_table.c")
    with open(table, "w") as t:
        p = a.prefix
        t.write('#include "recomp.h"\n' + "".join(f"void {p}_{v:x}(cpu_t *);\n" for v in lifted))
        t.write(f"const lifted_entry {tname}lifted_table[] = {{\n" + "".join(f"  {{0x{v:x}ull, {p}_{v:x}}},\n" for v in lifted))
        t.write(f"}};\nconst unsigned {tname}lifted_count = {len(lifted)};\n")
        t.write(f"const uint64_t {tname}patch_list[] = {{\n" + "".join(f"  0x{v:x}ull,\n" for v in patch) + "  0};\n")
        t.write(f"const unsigned {tname}patch_count = {len(patch)};\n")
    print(f"{len(funcs)} functions, {len(lifted)} lifted, {len(patch)} to patch, {len(chunk_files)} C files", flush=True)

    if a.c_only:
        return
    rt = os.path.join(HERE, "rt")
    flags = ["-arch", "x86_64", "-O1", "-w", f"-I{rt}", f"-I{os.path.join(HERE, '..', 'mods')}"]
    srcs = chunk_files + [table, os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"), os.path.join(rt, "up_slide.c"), os.path.join(rt, "upmod.c")]
    objs = [os.path.join(OUT, os.path.basename(x) + ".o") for x in srcs]

    def cc(pair):
        subprocess.run(["nice", "-n", "15", "clang", *flags, "-c", pair[0], "-o", pair[1]], check=True)
    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) - 4)) as ex:
        list(ex.map(cc, zip(srcs, objs)))
    n = len(chunk_files)
    patchrun.link(OUT, objs[:n], objs[n], objs[n + 1:n + 4], objs[n + 4], name="unity")
    print(f"built {os.path.join(OUT, 'mods', 'unity.dylib')}")


if __name__ == "__main__":
    main()

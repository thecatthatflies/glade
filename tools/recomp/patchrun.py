#!/usr/bin/env python3
"""Run the game with lifted functions patched over the originals (static recompiler, stage 1).

Lifts the functions (by default those that passed the last differential test), builds them into
a mod with rt/patchmod.c, and plays the intro, title, menus and the start of the prologue with
it. Patched: whole functions (.pdata entries not chained to another), at least 23 bytes long,
with no jump into their first 23 bytes and no loop back to their start.

usage: tools/recomp/patchrun.py [--from-difftest | --sample N] [--seconds S] [dll]
out:   build/recomp/patchrun/ (generated from the game: git-ignored)
"""
import argparse
import bisect
import collections
import os
import random
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402
import lift  # noqa: E402

KEYS = "9000:36,9700:36,10400:36,11100:36,11800:36,16000:123:900"   # through the menus, then walk left


PART_BYTES = 300 << 20


def link(out, chunk_objs, table_obj, rt_objs, mod_obj, name="lifted"):
    """Links the patch mod. Rosetta's translation breaks for code more than a few GB into one
    image (suspending a thread there asserts), so the lifted code is split over libraries of
    about PART_BYTES of objects, beside a core library with the runtime they all link against:
    mods/<name>.dylib (table, patching) -> mods/<name>/<name>_N.dylib -> mods/<name>/core.dylib.
    The parts live in a subfolder so the mod loader doesn't take them for mods."""
    libs = os.path.join(out, "mods", name)
    os.makedirs(libs, exist_ok=True)
    for old in os.listdir(libs):
        os.remove(os.path.join(libs, old))
    dylib = ["clang", "-arch", "x86_64", "-dynamiclib", "-undefined", "dynamic_lookup"]
    core = os.path.join(libs, "core.dylib")
    subprocess.run([*dylib, *rt_objs, "-install_name", "@rpath/core.dylib", "-o", core], check=True)
    groups, size = [[]], 0
    for o in chunk_objs:
        if size >= PART_BYTES:
            groups.append([])
            size = 0
        groups[-1].append(o)
        size += os.path.getsize(o)
    parts = []
    for i, g in enumerate(groups):
        parts.append(os.path.join(libs, f"{name}_{i}.dylib"))
        subprocess.run([*dylib, *g, core, "-install_name", f"@rpath/{name}_{i}.dylib", "-Wl,-rpath,@loader_path", "-o", parts[-1]], check=True)
    subprocess.run([*dylib, table_obj, mod_obj, core, *parts, f"-Wl,-rpath,@loader_path/{name}",
                    "-o", os.path.join(out, "mods", f"{name}.dylib")], check=True)


def find_resume_points(dll, pe, bounds):
    """Catch continuations, where execution resumes after an exception is caught: an MSVC catch
    funclet returns its continuation, `lea rax, [rip + X]` then its epilogue and ret, X inside the
    parent function. Recorded in lift.RESUME for the lifted parents (arm64 build)."""
    import bisect
    starts = sorted(bounds)
    recent, n = [], 0
    for va, mn, ops in lift.disassemble_all(dll, pe):
        recent.append((va, mn, ops))
        if len(recent) > 6:
            recent.pop(0)
        # A funclet with several continuations: `lea rax, [rip + X]; jmp <its shared epilogue>`.
        if mn == "jmp" and len(recent) >= 2 and recent[-2][1] == "lea" and recent[-2][2].startswith("rax, [rip"):
            m = re.search(r"\[rip ([+-]) (0x[0-9a-f]+)\]", recent[-2][2])
            t = re.match(r"0x([0-9a-f]+)$", ops)
            if m and t:
                x = va + int(m.group(2), 16) * (1 if m.group(1) == "+" else -1)
                i = bisect.bisect_right(starts, x) - 1
                j = bisect.bisect_right(starts, va) - 1
                if (i >= 0 and starts[i] < x < bounds[starts[i]] and j >= 0 and i != j
                        and starts[j] <= int(t.group(1), 16) < bounds[starts[j]]):
                    lift.RESUME.setdefault(starts[i], set()).add(x)
                    n += 1
            continue
        if mn != "ret":
            continue
        for k in range(len(recent) - 2, -1, -1):
            pva, pmn, pops = recent[k]
            if pmn == "lea" and pops.startswith("rax, [rip"):
                m = re.search(r"## 0x([0-9a-f]+)|\[rip ([+-]) (0x[0-9a-f]+)\]", pops)
                if m and m.group(3):
                    x = recent[k + 1][0] + int(m.group(3), 16) * (1 if m.group(2) == "+" else -1)
                    i = bisect.bisect_right(starts, x) - 1
                    if i >= 0 and starts[i] < x < bounds[starts[i]] and not starts[i] <= va < bounds[starts[i]]:
                        lift.RESUME.setdefault(starts[i], set()).add(x)
                        n += 1
                break
            if not (pmn in ("add", "pop") or (pmn == "mov" and pops.startswith("rsp"))):
                break
    n += seh_jump_targets(pe, bounds)
    print(f"{n} catch continuations in {len(lift.RESUME)} functions", flush=True)


def seh_jump_targets(pe, bounds):
    """__try/__except continuations: a function whose language handler is __C_specific_handler
    has a scope table of {begin, end, handler, jump target}; execution resumes at the jump target
    after its filter accepts. That handler is told apart from the others by its data: a scope
    table that fits the function, for every function using it."""
    import struct
    opt = struct.unpack_from("<I", pe.d, 0x3C)[0] + 24
    rva, size = struct.unpack_from("<II", pe.d, opt + 112 + 8 * 3)
    users = {}
    for i in range(size // 12):
        b, e, u = struct.unpack_from("<III", pe.d, pe.rva_to_off(rva) + 12 * i)
        off = pe.rva_to_off(u & ~1)
        if (pe.d[off] >> 3) & 3:
            hoff = off + 4 + ((pe.d[off + 2] + 1) & ~1) * 2
            users.setdefault(struct.unpack_from("<I", pe.d, hoff)[0], []).append((b, e, hoff + 4))
    n = 0
    for h, fns in users.items():
        tables = []
        for b, e, doff in fns:
            cnt = struct.unpack_from("<I", pe.d, doff)[0]
            if not 0 < cnt <= 64:
                break
            recs = [struct.unpack_from("<IIII", pe.d, doff + 4 + 16 * k) for k in range(cnt)]
            start = pe.base + b
            parent = max((s for s in bounds if s <= start), default=None)
            if not all(r[0] < r[1] and (r[3] == 0 or r[3] > 1) for r in recs):
                break
            tables.append((start, recs))
        else:
            for start, recs in tables:
                for r in recs:
                    x = pe.base + r[3]
                    if r[3] and start <= x < bounds.get(start, start):
                        lift.RESUME.setdefault(start, set()).add(x)
                        n += 1
    return n


def function_entries(pe):
    """Starts of .pdata entries that are whole functions: not chained to another entry (a chained
    entry is a later part of a function, jumped into, never entered with a return address on top)."""
    import struct
    opt = struct.unpack_from("<I", pe.d, 0x3C)[0] + 24
    rva, size = struct.unpack_from("<II", pe.d, opt + 112 + 8 * 3)
    out = set()
    for i in range(size // 12):
        start, _, unwind = struct.unpack_from("<III", pe.d, pe.rva_to_off(rva) + 12 * i)
        if not (pe.d[pe.rva_to_off(unwind & ~1)] >> 3) & 4:      # UNW_FLAG_CHAININFO
            out.add(pe.base + start)
    return out


def patchable(start, insns, entries):
    """Entered with a return address on top (called directly or indirectly, or tail-jumped to),
    long enough for the stub, nothing jumping into the bytes it replaces."""
    if start not in entries or not insns:
        return False
    end = insns[-1][0] + 1
    if end - start < 23 + 1:
        return False
    for va, mn, ops in insns:
        t = re.match(r"0x([0-9a-f]+)", ops) if mn.startswith("j") else None
        if t and start <= int(t.group(1), 16) < start + 23:
            return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dll", nargs="?", default=os.path.join(ROOT, "build/WotW.app/Contents/Frameworks/GameAssembly.dll"))
    ap.add_argument("--sample", type=int, help="lift a random sample of this many functions instead")
    ap.add_argument("--all", action="store_true", help="lift every function in the DLL")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--seconds", type=int, default=150)
    ap.add_argument("--va", nargs="*", default=[], help="also lift and patch the functions containing these addresses")
    ap.add_argument("--build-only", action="store_true", help="build the mod, don't play")
    ap.add_argument("--only-va", action="store_true", help="lift only the --va functions")
    ap.add_argument("--c-only", action="store_true", help="only lift (write the C and the table), for building elsewhere")
    ap.add_argument("--prefix", default="f", help="lifted functions' name prefix (one per image in a link)")
    ap.add_argument("--slide", help="lift slide-relative, with this variable holding (actual base - preferred base)\n"
                                    "(arm64: the DLL can't have its preferred base, where the shared cache is)")
    ap.add_argument("--out", help="output folder (default build/recomp/patchrun)")
    a = ap.parse_args()
    lift.PREFIX[0] = a.prefix
    lift.SSSE3_ONLY[0] = bool(a.slide)       # arm64: rt_cpuid reports an SSSE3 CPU
    lift.GS[0] = "teb" if a.slide else None  # the arm64 build reads the TEB; the x86 one patches gs loads
    tname = "" if a.prefix == "f" else f"{a.prefix}_"   # tables: lifted_table, or <prefix>_lifted_table
    pe = fo.PE(a.dll)
    bounds = {pe.base + s: pe.base + e for s, e in pe.funcs}
    if a.all:
        want = set(bounds)
    elif a.sample:
        want = list(bounds)
        random.Random(a.seed).shuffle(want)
        want = set(want[:a.sample])
    elif a.only_va:
        want = set()
    else:
        res = open(os.path.join(ROOT, "build/recomp/difftest/results.txt")).read()
        want = {int(m.group(1), 16) for m in re.finditer(r"^([0-9a-f]+) pass (\d+) skip \d+ fail 0$", res, re.M)
                if int(m.group(2)) > 0}
    for v in a.va:
        f = pe.func_at(int(v, 16) - (pe.base if int(v, 16) >= pe.base else 0))
        if f:
            want.add(pe.base + f[0])
    starts = sorted(want)
    entries = function_entries(pe)
    if a.slide:
        find_resume_points(a.dll, pe, bounds)
    out = a.out or os.path.join(ROOT, "build/recomp/patchrun")
    os.makedirs(os.path.join(out, "mods"), exist_ok=True)
    for old in os.listdir(out):
        if old.startswith("lifted") and (old.endswith(".c") or old.endswith(".o")):
            os.remove(os.path.join(out, old))

    # One streaming pass: each wanted function is lifted as soon as the sweep leaves it and written
    # into chunk files of about CHUNK_BYTES of C, compiled in parallel below. By size, not by count:
    # functions vary a lot, and a 100 MB file needs several GB of memory in clang at -O1; ~12 MB
    # pieces peak around 2 GB.
    CHUNK_BYTES = 12 << 20
    lifted, patch, chunk_files = [], [], []
    state = {"f": None, "size": 0}

    def emit(start, ins):
        try:
            code = lift.lift_function(a.dll, start, bounds[start], ins, pe, slide=a.slide)
        except lift.Unsupported:
            return
        if state["f"] is None or state["size"] >= CHUNK_BYTES:
            if state["f"]:
                state["f"].close()
            chunk_files.append(os.path.join(out, f"lifted_{len(chunk_files):03d}.c"))
            state["f"], state["size"] = open(chunk_files[-1], "w"), 0
            state["f"].write('#include "recomp.h"\n' + (f"extern uint64_t {a.slide};\n" if a.slide else ""))
        state["f"].write(code)
        state["size"] += len(code)
        lifted.append(start)
        if patchable(start, ins or lift.disassemble(a.dll, start, bounds[start]), entries):
            patch.append(start)

    nxt, cur, cur_ins = 0, None, []
    for va, mn, ops in lift.disassemble_all(a.dll, pe):
        if cur is not None and va >= bounds[cur]:
            emit(cur, cur_ins)
            cur = None
        while nxt < len(starts) and starts[nxt] < va:        # a start the sweep stepped over
            if cur is None or starts[nxt] != cur:
                emit(starts[nxt], None)                       # lift_function re-disassembles it
            nxt += 1
        if nxt < len(starts) and starts[nxt] == va:
            cur, cur_ins = va, []
            nxt += 1
        if cur is not None:
            cur_ins.append((va, mn, ops))
    if cur is not None:
        emit(cur, cur_ins)
    if state["f"]:
        state["f"].close()
    lifted.sort()
    patch.sort()
    print(f"{lift.resolve_direct(chunk_files, lifted)} direct calls between lifted functions", flush=True)
    table = os.path.join(out, "lifted_table.c")
    with open(table, "w") as f:
        p = a.prefix
        f.write('#include "recomp.h"\n' + "".join(f"void {p}_{v:x}(cpu_t *);\n" for v in lifted))
        f.write(f"const lifted_entry {tname}lifted_table[] = {{\n" + "".join(f"  {{0x{v:x}ull, {p}_{v:x}}},\n" for v in lifted))
        f.write(f"}};\nconst unsigned {tname}lifted_count = {len(lifted)};\n")
        f.write(f"const uint64_t {tname}patch_list[] = {{\n" + "".join(f"  0x{v:x}ull,\n" for v in patch) + "  0};\n")
        f.write(f"const unsigned {tname}patch_count = {len(patch)};\n")
    print(f"{len(want)} functions, {len(lifted)} lifted, {len(patch)} to patch, {len(chunk_files)} C files", flush=True)
    for v in a.va:
        f = pe.func_at(int(v, 16) - pe.base)
        st = pe.base + f[0] if f else None
        print(f"  {v}: function {st:#x}, " + ("patched" if st in patch else "lifted, not patchable" if st in lifted else "not lifted"))

    if a.c_only:
        return
    # Compile in parallel at low priority (the Mac stays usable), then link.
    import concurrent.futures
    rt = os.path.join(HERE, "rt")
    flags = ["-arch", "x86_64", "-O1", "-w", f"-I{rt}", f"-I{os.path.join(HERE, '..', 'mods')}"]
    srcs = chunk_files + [table, os.path.join(rt, "rt.c"), os.path.join(rt, "call_native_x86.S"), os.path.join(rt, "patchmod.c")]
    objs = [os.path.join(out, os.path.basename(x) + ".o") for x in srcs]

    def cc(pair):
        subprocess.run(["nice", "-n", "15", "clang", *flags, "-c", pair[0], "-o", pair[1]], check=True)
    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) - 2)) as ex:
        list(ex.map(cc, zip(srcs, objs)))
    link(out, objs[:len(chunk_files)], objs[len(chunk_files)], objs[len(chunk_files) + 1:len(chunk_files) + 3],
         objs[len(chunk_files) + 3])
    if a.build_only:
        return
    env = dict(os.environ, GLADE_FPS="1", GLADE_MODS_DIR=os.path.join(out, "mods"), GLADE_PRESS_KEY=KEYS)
    log = os.path.join(out, "game.log")
    player = os.path.join(ROOT, "build/WotW.app/Contents/MacOS/UnityPlayer")
    with open(log, "w") as f:
        try:
            p = subprocess.run([player, "-screen-fullscreen", "0", "-screen-width", "1280", "-screen-height", "720",
                                "-logFile", "-"], env=env, stdout=f, stderr=subprocess.STDOUT, timeout=a.seconds)
            print(f"the game exited by itself (status {p.returncode})")
        except subprocess.TimeoutExpired:
            print(f"the game ran for {a.seconds} s")
    text = open(log, errors="replace").read()
    for line in text.splitlines():
        if "[mod lifted" in line or "[keys]" in line:
            print(line)
    fps = [l for l in text.splitlines() if " fps" in l and l.startswith("[moon] frame")]
    print(fps[-1] if fps else "no frame rate lines")
    for marker in ("Crash!!!", "Segmentation", "unhandled exception", "EXCEPTION"):
        if marker in text:
            print(f"log has '{marker}'")


if __name__ == "__main__":
    main()

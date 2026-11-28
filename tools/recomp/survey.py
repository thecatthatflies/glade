#!/usr/bin/env python3
"""Survey GameAssembly.dll's code for the static recompiler (roadmap step 5).

Disassembles the code sections with llvm-objdump and reports what the lifter has to handle:
functions (from .pdata, plus direct call targets that have no unwind entry: leaf functions),
the instruction mix (how many functions use each mnemonic), and indirect branches.

usage: tools/recomp/survey.py [GameAssembly.dll]
out:   build/recomp/survey.json (derived from the game: git-ignored, never commit it)
"""
import collections
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402

CODE_SECTIONS = (".text", "il2cpp")
LINE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")
TARGET = re.compile(r"^0x([0-9a-f]+)")


def disassemble(dll, pe):
    """Yields (va, mnemonic, operands) for every instruction in the code sections."""
    for name, va, vsize, _, _ in pe.secs:
        if name not in CODE_SECTIONS:
            continue
        cmd = [fo.OBJDUMP, "-d", "--no-show-raw-insn", "-M", "intel", f"--section={name}", dll]
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True, bufsize=1 << 20) as p:
            for line in p.stdout:
                m = LINE.match(line)
                if not m:
                    continue
                mn, ops = m.group(2), m.group(3).split("#")[0].split("<")[0].strip()
                if mn in ("rep", "lock", "repne", "repe") and ops:      # prefixes as part of the mnemonic
                    first, _, rest = ops.partition("\t") if "\t" in ops else ops.partition(" ")
                    mn, ops = f"{mn} {first}", rest.strip()
                yield int(m.group(1), 16), mn, ops


def main():
    dll = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/WotW.app/Contents/Frameworks/GameAssembly.dll")
    pe = fo.PE(dll)
    starts = {pe.base + s for s, _ in pe.funcs}
    call_targets, jump_targets = set(), set()
    uses = collections.Counter()           # mnemonic -> instructions
    funcs_using = collections.defaultdict(set)
    indirect_calls = indirect_jumps = instructions = 0
    func = None
    per_func = collections.defaultdict(set)    # function -> mnemonics it uses
    for va, mn, ops in disassemble(dll, pe):
        instructions += 1
        if va in starts:
            func = va
        if func is not None and mn != "int3":   # int3 is padding between functions
            per_func[func].add(mn)
        uses[mn] += 1
        if func is not None and len(funcs_using[mn]) < 2_000_000:
            funcs_using[mn].add(func)
        if mn in ("call", "jmp") or (mn.startswith("j") and mn != "jmp"):
            t = TARGET.match(ops)
            if t:
                (call_targets if mn == "call" else jump_targets).add(int(t.group(1), 16))
            elif mn == "call":
                indirect_calls += 1
            elif mn == "jmp":
                indirect_jumps += 1
    leaf = call_targets - starts
    # Coverage curve: functions whose every instruction is in the k most widely used mnemonics.
    order = sorted(uses, key=lambda m: -len(funcs_using[m]))
    rank = {m: i for i, m in enumerate(order)}
    need = collections.Counter(max(rank[m] for m in ms) + 1 for ms in per_func.values() if ms)
    curve, covered = {}, 0
    for k in range(1, len(order) + 1):
        covered += need.get(k, 0)
        if k in (10, 20, 30, 40, 50, 60, 80, 100, 150, 200) or k == len(order):
            curve[k] = covered
    report = {
        "instructions": instructions,
        "pdata_functions": len(starts),
        "call_targets_without_pdata": len(leaf),
        "indirect_calls": indirect_calls,
        "indirect_jumps": indirect_jumps,
        "coverage_by_top_k_mnemonics": curve,
        "mnemonic_order": order,
        "mnemonics": {mn: {"count": c, "functions": len(funcs_using[mn])} for mn, c in uses.most_common()},
    }
    os.makedirs(os.path.join(ROOT, "build/recomp"), exist_ok=True)
    out = os.path.join(ROOT, "build/recomp/survey.json")
    with open(out, "w") as f:
        json.dump(report, f, indent=1)
    print(f"{instructions:,} instructions, {len(starts):,} functions with unwind info, "
          f"{len(leaf):,} more called directly (leaf functions)")
    print(f"indirect: {indirect_calls:,} calls, {indirect_jumps:,} jumps; {len(uses)} distinct mnemonics")
    print("top mnemonics (instructions, functions using it):")
    for mn, c in uses.most_common(40):
        print(f"  {mn:12} {c:>10,} {len(funcs_using[mn]):>8,}")
    print("functions fully covered by the k most widely used mnemonics:")
    for k, n in curve.items():
        print(f"  top {k:3}: {n:>8,} of {len(per_func):,} ({100 * n / len(per_func):.1f}%)")
    print(f"wrote {out}")


if __name__ == "__main__":
    main()

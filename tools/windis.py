#!/usr/bin/env python3
"""Annotated disassembly of the Windows UnityPlayer.dll function containing an RVA: string
literals loaded by lea are shown inline. usage: windis.py <rva hex> [--mac SYMBOL]"""
import re
import subprocess
import sys
sys.path.insert(0, __file__.rsplit("/", 1)[0])
import fieldorder as fo  # noqa: E402


def win(rva):
    pe = fo.PE(fo.WIN_DLL)
    s, e = pe.func_at(rva)
    out = subprocess.run([fo.OBJDUMP, "-d", "--no-show-raw-insn", f"--start-address={pe.base + s:#x}",
                          f"--stop-address={pe.base + e:#x}", fo.WIN_DLL], capture_output=True, text=True).stdout
    for l in out.splitlines()[6:]:
        m = re.search(r"# (0x18[0-9a-f]+)", l)
        if m:
            off = pe.rva_to_off(int(m.group(1), 16) - pe.base)
            st = fo.read_cstring(pe.d, off) if off else None
            if st and st.isprintable() and 1 < len(st) < 60:
                l += f'   "{st}"'
        print(l)


def mac(sym):
    syms = fo.mac_symbols()
    for i, (a, n) in enumerate(syms):
        if n == sym:
            s, e = a, syms[i + 1][0]
            break
    else:
        sys.exit("no symbol")
    data = fo.macho_cstrings()
    out = subprocess.run([fo.OBJDUMP, "-d", "--no-show-raw-insn", f"--start-address={s:#x}", f"--stop-address={e:#x}",
                          fo.MAC_DYLIB], capture_output=True, text=True).stdout
    for l in out.splitlines()[6:]:
        m = re.search(r"## 0x([0-9a-f]+)", l)
        if m and "lea" in l:
            t = int(m.group(1), 16)
            st = fo.read_cstring(data, t) if t < len(data) else None
            if st and st.isprintable() and 1 < len(st) < 60:
                l += f'   "{st}"'
        print(l)


if __name__ == "__main__":
    if sys.argv[1] == "--mac":
        mac(sys.argv[2])
    else:
        win(int(sys.argv[1], 16))

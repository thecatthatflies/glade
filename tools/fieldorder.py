#!/usr/bin/env python3
"""Recover the serialized field order of a Unity class from both the Mac player (symbols) and
the Windows UnityPlayer.dll (no symbols), so the two data layouts can be compared.

Unity's Transfer<SafeBinaryRead> / Transfer<GenerateTypeTreeTransfer> functions pass every
field's name as a string literal, in serialization order. We disassemble that function and
collect the string literals it loads (rip-relative LEA), in order.

Mac:     function found by symbol (nm on the dSYM), strings from __TEXT,__cstring.
Windows: find code that loads one of the Mac field names, take the enclosing function from
         .pdata, and collect its string loads the same way.

usage: fieldorder.py <ClassName> [--transfer SafeBinaryRead]
"""
import argparse
import re
import struct
import subprocess
import sys

ROOT = __file__.rsplit("/tools/", 1)[0]
VAR = f"{ROOT}/tools/unity/mac-il2cpp/TargetSupport.pkg.tmp/Payload/Variations/macosx64_nondevelopment_il2cpp"
MAC_DYLIB = f"{VAR}/UnityPlayer.app/Contents/Frameworks/UnityPlayer.dylib"
MAC_DSYM = f"{VAR}/UnityPlayer.dSYM/Contents/Resources/DWARF/UnityPlayer.dylib"
WIN_DLL = f"{ROOT}/game-files/UnityPlayer.dll"
OBJDUMP = subprocess.run(["xcrun", "--find", "llvm-objdump"], capture_output=True, text=True).stdout.strip()

_nm_cache = None


def mac_symbols():
    global _nm_cache
    if _nm_cache is None:
        out = subprocess.run(["nm", "-n", "-C", MAC_DSYM], capture_output=True, text=True).stdout
        _nm_cache = [(int(l[:16], 16), l[19:]) for l in out.splitlines() if len(l) > 19 and l[:16].strip()]
    return _nm_cache


def read_cstring(data, off):
    end = data.index(b"\0", off)
    try:
        return data[off:end].decode("ascii")
    except UnicodeDecodeError:
        return None


def lea_targets(binary, start, stop):
    """(address, target) for each rip-relative lea in [start, stop)."""
    out = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", f"--start-address={start:#x}", f"--stop-address={stop:#x}", binary],
                         capture_output=True, text=True).stdout
    res = []
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+leaq\s+(-?0x[0-9a-f]+)\(%rip\)", line)
        if m:
            addr = int(m.group(1), 16)
            # target = next instruction address + disp; objdump prints "## 0x<target>" on Mach-O, compute anyway
            nxt = re.search(r"#\s*0x([0-9a-f]+)", line)
            if nxt:
                res.append((addr, int(nxt.group(1), 16)))
    return res


# ---- Mac --------------------------------------------------------------------------------
def macho_cstrings():
    data = open(MAC_DYLIB, "rb").read()
    # __TEXT segment is mapped at vmaddr 0 for dylibs, so file offset == address for __cstring
    return data


def mac_fields(cls, transfer):
    syms = mac_symbols()
    want = f"void {cls}::Transfer<{transfer}>({transfer}&)"
    for i, (a, n) in enumerate(syms):
        if n == want:
            start, stop = a, syms[i + 1][0]
            break
    else:
        sys.exit(f"no symbol {want}")
    data = macho_cstrings()
    names = []
    for _, t in lea_targets(MAC_DYLIB, start, stop):
        if t < len(data):
            s = read_cstring(data, t)
            if s and re.fullmatch(r"[A-Za-z_][\w.\[\]]{1,80}", s):
                names.append(s)
    return names


# ---- Windows ----------------------------------------------------------------------------
class PE:
    def __init__(self, path):
        self.d = open(path, "rb").read()
        nt = struct.unpack_from("<I", self.d, 0x3C)[0]
        nsec, optsize = struct.unpack_from("<HH", self.d, nt + 6)[0], struct.unpack_from("<H", self.d, nt + 20)[0]
        opt = nt + 24
        self.base = struct.unpack_from("<Q", self.d, opt + 24)[0]
        self.secs = []
        for i in range(nsec):
            o = opt + optsize + 40 * i
            name = self.d[o:o + 8].rstrip(b"\0").decode()
            vsize, va, rsize, rptr = struct.unpack_from("<IIII", self.d, o + 8)
            self.secs.append((name, va, vsize, rptr, rsize))
        pdata_rva, pdata_size = struct.unpack_from("<II", self.d, opt + 112 + 8 * 3)
        self.funcs = [struct.unpack_from("<III", self.d, self.rva_to_off(pdata_rva) + 12 * i)[:2]
                      for i in range(pdata_size // 12)]

    def rva_to_off(self, rva):
        for _, va, vs, rp, rs in self.secs:
            if va <= rva < va + max(vs, rs):
                return rp + (rva - va)
        return None

    def section(self, name):
        for s in self.secs:
            if s[0] == name:
                return s

    def func_at(self, rva):
        import bisect
        i = bisect.bisect_right(self.funcs, (rva, 1 << 32)) - 1
        if i >= 0 and self.funcs[i][0] <= rva < self.funcs[i][1]:
            return self.funcs[i]


def win_fields(mac_names):
    pe = PE(WIN_DLL)
    _, rva_rd, vs_rd, off_rd, rs_rd = pe.section(".rdata")
    rdata = pe.d[off_rd:off_rd + rs_rd]
    # VA of each Mac field name in .rdata (exact NUL-terminated match)
    string_rva = {}
    for n in set(mac_names):
        i = rdata.find(b"\0" + n.encode() + b"\0")
        if i >= 0:
            string_rva[rva_rd + i + 1] = n
    _, rva_tx, vs_tx, off_tx, rs_tx = pe.section(".text")
    text = pe.d[off_tx:off_tx + rs_tx]
    # rip-relative lea: REX(48/4C) 8D ModRM(mod=00, rm=101) disp32
    votes = {}
    for m in re.finditer(rb"[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]", text):
        at = m.start()
        disp = struct.unpack_from("<i", text, at + 3)[0]
        target = rva_tx + at + 7 + disp
        if target in string_rva:
            f = pe.func_at(rva_tx + at)
            if f:
                votes.setdefault(f, set()).add(string_rva[target])
    if not votes:
        return [], None
    best = max(votes, key=lambda f: len(votes[f]))
    # Collect every string literal the function loads, in order.
    names = []
    s, e = best
    for m in re.finditer(rb"[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]", text[s - rva_tx:e - rva_tx]):
        at = s - rva_tx + m.start()
        target = rva_tx + at + 7 + struct.unpack_from("<i", text, at + 3)[0]
        off = pe.rva_to_off(target)
        if off and rva_rd <= target < rva_rd + vs_rd:
            st = read_cstring(pe.d, off)
            if st and re.fullmatch(r"[A-Za-z_][\w.\[\]]{1,80}", st):
                names.append(st)
    return names, best


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cls")
    ap.add_argument("--transfer", default="SafeBinaryRead")
    a = ap.parse_args()
    mac = mac_fields(a.cls, a.transfer)
    win, func = win_fields(mac)
    print(f"Mac {a.cls}::Transfer<{a.transfer}>: {len(mac)} names")
    print(f"Windows candidate function {func and hex(func[0])}: {len(win)} names")
    import difflib
    for line in difflib.unified_diff(mac, win, "mac", "windows", lineterm="", n=2):
        print(line)


if __name__ == "__main__":
    main()

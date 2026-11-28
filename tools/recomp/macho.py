#!/usr/bin/env python3
"""Mach-O front end for the static recompiler (roadmap step 5, stage 3: UnityPlayer.dylib).

Reads an x86-64 Mach-O image: its sections, its functions (LC_FUNCTION_STARTS: every function
start, each one ending where the next begins) and its symbol names. Addresses are the image's
own (as linked, before the ASLR slide).

usage: tools/recomp/macho.py <image> [--survey]
  prints the image's layout; --survey also tries to lift every function and reports how many
  lift and why the rest don't. Output that names the game's functions goes to build/recomp/
  (git-ignored).
"""
import collections
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

LC_SEGMENT_64, LC_SYMTAB, LC_FUNCTION_STARTS, LC_DATA_IN_CODE = 0x19, 0x2, 0x26, 0x29


class MachO:
    def __init__(self, path):
        self.path = path
        self.d = open(path, "rb").read()
        magic, cpu, _, _, ncmds, _, _ = struct.unpack_from("<IiiIIII", self.d, 0)
        if magic != 0xFEEDFACF or cpu != 0x01000007:
            raise ValueError(f"{path}: not an x86-64 Mach-O image")
        self.secs = []                       # (segment, section, addr, size, file offset)
        self.segs = []                       # (name, vmaddr, vmsize, fileoff)
        starts_off = starts_size = None
        dic_off = dic_size = 0
        symoff = nsyms = stroff = None
        off = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", self.d, off)
            if cmd == LC_SEGMENT_64:
                seg = self.d[off + 8:off + 24].rstrip(b"\0").decode()
                vmaddr, vmsize, fileoff, _, _, _, nsects, _ = struct.unpack_from("<QQQQiiII", self.d, off + 24)
                self.segs.append((seg, vmaddr, vmsize, fileoff))
                for i in range(nsects):
                    s = off + 72 + 80 * i
                    sect = self.d[s:s + 16].rstrip(b"\0").decode()
                    addr, ssize, soff = struct.unpack_from("<QQI", self.d, s + 32)
                    self.secs.append((seg, sect, addr, ssize, soff))
            elif cmd == LC_FUNCTION_STARTS:
                starts_off, starts_size = struct.unpack_from("<II", self.d, off + 8)
            elif cmd == LC_DATA_IN_CODE:
                dic_off, dic_size = struct.unpack_from("<II", self.d, off + 8)
            elif cmd == LC_SYMTAB:
                symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", self.d, off + 8)
            off += size
        self.base = next(v for n, v, _, _ in self.segs if n == "__TEXT")
        text = self.section("__TEXT", "__text")
        self.text = (text[2], text[2] + text[3])
        # LC_FUNCTION_STARTS: ULEB128 deltas from the __TEXT segment's start.
        self.starts = []
        if starts_off is not None:
            p, end, addr = starts_off, starts_off + starts_size, self.base
            while p < end:
                v, shift = 0, 0
                while True:
                    b = self.d[p]
                    p += 1
                    v |= (b & 0x7F) << shift
                    shift += 7
                    if not b & 0x80:
                        break
                if v == 0:
                    break
                addr += v
                self.starts.append(addr)
        # Data in the code (jump tables): (start, end) by address, from LC_DATA_IN_CODE, whose
        # entries are file offsets.
        self.data = []
        for i in range(dic_size // 8):
            foff, length, _ = struct.unpack_from("<IHH", self.d, dic_off + 8 * i)
            a = self.off_to_addr(foff)
            if a is not None:
                self.data.append((a, a + length))
        self.data.sort()
        self.names = {}
        if symoff is not None:
            for i in range(nsyms):
                strx, ntype, sect, _, value = struct.unpack_from("<IBBHQ", self.d, symoff + 16 * i)
                if ntype & 0x0E == 0x0E and sect and not ntype & 0xE0:       # defined in a section, not stabs
                    e = self.d.index(b"\0", stroff + strx)
                    self.names.setdefault(value, self.d[stroff + strx:e].decode(errors="replace"))

    def section(self, seg, sect):
        return next(s for s in self.secs if s[0] == seg and s[1] == sect)

    def functions(self):
        """(start, end) of every function in __text, in address order."""
        s = sorted(x for x in self.starts if self.text[0] <= x < self.text[1])
        return list(zip(s, s[1:] + [self.text[1]]))

    def off_to_addr(self, off):
        for _, vmaddr, vmsize, fileoff in self.segs:
            if fileoff <= off < fileoff + vmsize and (fileoff or vmaddr == self.base):
                return vmaddr + off - fileoff
        return None

    def read32s(self, addr):
        return struct.unpack_from("<i", self.d, self.addr_to_off(addr))[0]

    def addr_to_off(self, addr):
        for _, vmaddr, vmsize, fileoff in self.segs:
            if vmaddr <= addr < vmaddr + vmsize:
                return fileoff + addr - vmaddr
        return None


def survey(m):
    sys.path.insert(0, HERE)
    import lift
    funcs = m.functions()
    insns = collections.defaultdict(list)
    bounds = dict(funcs)
    starts = [s for s, _ in funcs]
    import bisect
    for va, mn, ops in lift.disassemble_range(m.path, *m.text):
        i = bisect.bisect_right(starts, va) - 1
        if i >= 0:
            insns[starts[i]].append((va, mn, ops))
    ok, why = 0, collections.Counter()
    for start, end in funcs:
        try:
            lift.lift_function(m.path, start, end, insns.get(start), slide="slide", image=m)
            ok += 1
        except lift.Unsupported as e:
            reason = str(e)
            why[" ".join(reason.split()[:3]) if reason.startswith("can't decode") else reason] += 1
    out = os.path.join(ROOT, "build", "recomp", "macho_survey.json")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    json.dump({"functions": len(funcs), "lifted": ok, "reasons": why.most_common()}, open(out, "w"), indent=1)
    print(f"{len(funcs)} functions, {ok} lift ({100 * ok / max(1, len(funcs)):.1f}%); details in {out}")
    for reason, n in why.most_common(25):
        print(f"  {n:6d}  {reason}")


def main():
    m = MachO(sys.argv[1])
    print(f"{m.path}: base {m.base:#x}, __text {m.text[0]:#x}-{m.text[1]:#x} "
          f"({(m.text[1] - m.text[0]) >> 20} MB), {len(m.functions())} functions, {len(m.names)} named")
    if "--survey" in sys.argv:
        survey(m)


if __name__ == "__main__":
    main()

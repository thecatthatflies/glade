#!/usr/bin/env python3
"""Who calls a method in GameAssembly.dll? Direct call sites, named by Il2CppDumper's script.json.

usage: xref.py <GameAssembly.dll> <script.json> <method name or substring>...

Finds every `call rel32` (E8) into the named methods and reports the enclosing methods. IL2CPP
calls most managed methods directly, so this covers most uses; calls through vtables, delegates or
generic sharing are not seen. Reads the game's own files; prints names and offsets only.
"""
import bisect
import json
import struct
import sys


# IL2CPP puts most generated code in its own "il2cpp" section, not only in .text.
CODE_SECTIONS = (".text", "il2cpp")


def sections(d):
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    n = struct.unpack_from("<H", d, pe + 6)[0]
    opt = struct.unpack_from("<H", d, pe + 20)[0]
    out = []
    for i in range(n):
        o = pe + 24 + opt + 40 * i
        name = d[o:o + 8].rstrip(b"\0").decode()
        vsize, va, rsize, raw = struct.unpack_from("<IIII", d, o + 8)
        out.append((name, va, vsize, raw, rsize))
    return out


def main():
    dll, script, *names = sys.argv[1:]
    d = open(dll, "rb").read()
    methods = sorted((m["Address"], m["Name"]) for m in json.load(open(script))["ScriptMethod"])
    addrs = [a for a, _ in methods]
    targets = {a: n for a, n in methods if any(q in n for q in names)}
    if not targets:
        sys.exit("no method matches")
    for a, n in sorted(targets.items()):
        print(f"target {n} @ {a:#x}")
    hits = {}
    for _, va, vsize, raw, rsize in (s for s in sections(d) if s[0] in CODE_SECTIONS):
        body = d[raw:raw + min(vsize, rsize)]
        i = body.find(b"\xe8")
        while i != -1 and i + 5 <= len(body):
            rel = struct.unpack_from("<i", body, i + 1)[0]
            dest = va + i + 5 + rel
            if dest in targets:
                site = va + i
                k = bisect.bisect_right(addrs, site) - 1
                caller = methods[k][1] if k >= 0 else "?"
                hits.setdefault(targets[dest], []).append((site, caller))
            i = body.find(b"\xe8", i + 1)
    for t, sites in hits.items():
        print(f"\n{t}: {len(sites)} call sites")
        for site, caller in sites:
            print(f"  {site:#x}  {caller}")


if __name__ == "__main__":
    main()

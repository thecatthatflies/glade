#!/usr/bin/env python3
"""Extract Direct3D 11 (DXBC) shaders from a Unity 2018.4 serialized file.

Unity stores each Shader's compiled programs as one LZ4 block (Shader.compressedBlob),
prefixed by a 4-byte length. This finds those blocks by scanning back from each "DXBC"
literal for a length prefix whose LZ4 block decodes cleanly, then splits every DXBC
container out of the decompressed data.

Rough tool for the Wisps port smoke test; a proper SerializedFile parser replaces it later.
usage: extract_dxbc.py <unity data file> <out dir> [max blocks]
"""
import os
import struct
import sys


def lz4_block(src, start, clen, limit=64 << 20):
    out = bytearray()
    p, end = start, start + clen
    while p < end:
        tok = src[p]; p += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                x = src[p]; p += 1; lit += x
                if x != 255:
                    break
        if p + lit > end:
            return None
        out += src[p:p + lit]; p += lit
        if p == end:
            return bytes(out)
        if p + 2 > end:
            return None
        off = src[p] | (src[p + 1] << 8); p += 2
        ml = tok & 15
        if ml == 15:
            while True:
                if p >= end:
                    return None
                x = src[p]; p += 1; ml += x
                if x != 255:
                    break
        ml += 4
        if off == 0 or off > len(out) or len(out) + ml > limit:
            return None
        for _ in range(ml):
            out.append(out[-off])
    return None


def main():
    path, outdir = sys.argv[1], sys.argv[2]
    max_blocks = int(sys.argv[3]) if len(sys.argv) > 3 else 3
    b = open(path, "rb").read()
    os.makedirs(outdir, exist_ok=True)
    hits = []
    i = b.find(b"DXBC")
    while i != -1:
        hits.append(i)
        i = b.find(b"DXBC", i + 4)
    found, blobs = [], []
    for h in hits:
        if any(s <= h < s + l for s, l in found):
            continue
        for p in range(h, max(h - 200000, 4), -1):
            L = struct.unpack_from("<I", b, p - 4)[0]
            if L < h - p + 16 or L > 8 << 20 or p + L > len(b):
                continue
            out = lz4_block(b, p, L)
            if out and b"DXBC" in out:
                found.append((p, L)); blobs.append(out)
                print(f"block at {p}: {L} -> {len(out)} bytes, {out.count(b'DXBC')} DXBC")
                break
        if len(blobs) >= max_blocks:
            break
    n = 0
    kinds = {0: "ps", 1: "vs", 2: "gs", 3: "hs", 4: "ds", 5: "cs"}
    for out in blobs:
        j = out.find(b"DXBC")
        while j != -1:
            size, cnt = struct.unpack_from("<II", out, j + 24)
            d = out[j:j + size]
            offs = [struct.unpack_from("<I", d, 32 + 4 * k)[0] for k in range(cnt)]
            names = [d[o:o + 4] for o in offs if o + 4 <= len(d)]
            for tag in (b"SHEX", b"SHDR"):
                if tag in names:
                    o = offs[names.index(tag)]
                    kind = kinds.get(struct.unpack_from("<I", d, o + 8)[0] >> 16, "x")
                    open(os.path.join(outdir, f"shader_{n:04d}_{kind}.dxbc"), "wb").write(d)
                    n += 1
                    break
            j = out.find(b"DXBC", j + 4)
    print("extracted", n, "shaders")


if __name__ == "__main__":
    main()

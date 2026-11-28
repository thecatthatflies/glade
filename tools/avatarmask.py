"""Convert Wisps' (Moon Studios-modified) AvatarMask objects to stock Unity 2018.4 layout.

Windows TransformMaskElement: string m_Path (stripped to ""), f32 m_Weight, u32 m_PathHash.
Stock 2018.4:                 string m_Path, f32 m_Weight (the hash is computed from the path).
m_PathHash is crc32(m_Path), so the paths are recovered from every Avatar's m_TOS table
(hash -> transform path) in the game; unknown hashes keep an empty path.
"""
import os
import struct
import zlib

PATHS = {0: ""}


def _string(b, p):
    n = struct.unpack_from("<I", b, p)[0]
    return b[p + 4:p + 4 + n], (p + 4 + n + 3) & ~3


def add_avatar_tos(a):
    """Find an Avatar payload's m_TOS (map<u32, string>) and add it to PATHS."""
    for p in range(0, len(a) - 8, 4):
        n = struct.unpack_from("<I", a, p)[0]
        if not 1 <= n < 20000:
            continue
        q, tos = p + 4, {}
        try:
            for _ in range(n):
                h, ln = struct.unpack_from("<II", a, q)
                if ln > 1024:
                    break
                s = a[q + 8:q + 8 + ln]
                if zlib.crc32(s) != h:
                    break
                tos[h] = s.decode("utf-8", "replace"); q = (q + 8 + ln + 3) & ~3
        except struct.error:
            continue
        if len(tos) == n:
            PATHS.update(tos)
            return n
    return 0


def load_paths(serialized_files):
    from unityserialized import SerializedFile
    for path in serialized_files:
        f = SerializedFile(path)
        for o in f.find(90):
            add_avatar_tos(f.payload(o))


def convert(b):
    name, p = _string(b, 0)
    nmask = struct.unpack_from("<I", b, p)[0]
    p += 4 + 4 * nmask
    n = struct.unpack_from("<I", b, p)[0]
    out = bytearray(b[:p + 4]); q = p + 4
    missing = 0
    for _ in range(n):
        path, q = _string(b, q)
        w, h = struct.unpack_from("<fI", b, q); q += 8
        if not path:
            if h in PATHS:
                path = PATHS[h].encode()
            else:
                missing += 1
        out += struct.pack("<I", len(path)) + path + b"\0" * ((-len(path)) % 4) + struct.pack("<f", w)
    if q != len(b):
        raise ValueError(f"AvatarMask parse ended at {q}, size {len(b)}")
    if missing:
        print(f"  AvatarMask {name.decode()}: {missing}/{n} transform paths unknown")
    return bytes(out)

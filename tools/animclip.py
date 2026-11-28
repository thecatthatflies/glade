#!/usr/bin/env python3
"""Convert Wisps' (Moon Studios-modified) AnimationClip objects to stock Unity 2018.4 layout.

Moon changed mecanim::animation::DenseClip. Windows layout (from UnityPlayer.dll's transfer):
    u32 m_FrameCount, u32 m_CurveCount, u32 m_QuaternionCurveCount, u32 m_GenericCurveCount,
    f32 m_SampleRate, f32 m_BeginTime,
    u16[] m_QuaternionArray   (count-prefixed; FrameCount * QuaternionCurveCount values,
                               frame-major, unorm16: v / 65535 * 2 - 1)
    f32[] m_SampleArray       (count-prefixed; FrameCount * GenericCurveCount, frame-major)
Within a frame the dense curves are ordered [all quaternion curves][all generic curves]
(verified against m_ClipBindingConstant: rotation bindings come first in the dense range).

Stock layout: u32 m_FrameCount, u32 m_CurveCount, f32 m_SampleRate, f32 m_BeginTime,
    f32[] m_SampleArray (FrameCount * CurveCount, frame-major).

Everything else in the clip is unchanged. Moon also added a bool m_OptimizeForRandomSeeking
after m_UseHighQualityCurve, but it shares the aligned 4-byte block with the other bools, so the
stock reader just ignores that byte. m_MuscleClipSize (the runtime blob size the reader
allocates) is grown by the extra bytes the decoded floats need.
"""
import struct


class R:
    def __init__(self, b, p=0):
        self.b, self.p = b, p

    def u32(self):
        v = struct.unpack_from("<I", self.b, self.p)[0]; self.p += 4; return v

    def f32(self):
        v = struct.unpack_from("<f", self.b, self.p)[0]; self.p += 4; return v

    def skip(self, n):
        self.p += n

    def align(self):
        self.p = (self.p + 3) & ~3

    def string(self):
        n = self.u32()
        if n > len(self.b):
            raise ValueError("bad string")
        self.p += n; self.align()

    def arr(self, elem):
        n = self.u32()
        if n * elem > len(self.b):
            raise ValueError(f"bad array length {n} at {self.p - 4}")
        self.p += n * elem; self.align()
        return n


XFORM = 12 + 16 + 12


def hand_pose(r):
    r.skip(XFORM); r.arr(4); r.skip(16)


def human_pose(r):
    r.skip(XFORM); r.skip(12); r.skip(16)
    n = r.u32()
    for _ in range(n):
        r.skip(XFORM + 4 + 4 + 12 + 4)
    hand_pose(r); hand_pose(r)
    r.arr(4); r.arr(12)


def find_dense_clip(b):
    """Return (muscle_size_offset, dense_clip_offset) in an AnimationClip payload."""
    r = R(b)
    r.string()                       # m_Name
    r.skip(4)                        # m_Legacy, m_Compressed, m_UseHighQualityCurve, m_OptimizeForRandomSeeking
    for name in ("m_RotationCurves", "m_CompressedRotationCurves", "m_EulerCurves", "m_PositionCurves",
                 "m_ScaleCurves", "m_FloatCurves", "m_PPtrCurves"):
        if r.u32() != 0:
            raise ValueError(f"{name} not empty (legacy clip); not supported")
    r.f32(); r.u32()                 # m_SampleRate, m_WrapMode
    r.skip(24)                       # m_Bounds
    size_off = r.p; r.u32()          # m_MuscleClipSize
    human_pose(r)                    # m_DeltaPose
    r.skip(4 * XFORM)                # m_StartX, m_StopX, m_LeftFootStartX, m_RightFootStartX
    r.skip(12)                       # m_AverageSpeed
    r.arr(4); r.u32()                # StreamedClip: data, curveCount
    return size_off, r.p


def convert(b):
    """Windows AnimationClip payload -> stock payload (or None if it needs no change)."""
    size_off, p = find_dense_clip(b)
    fc, cc, qc, gc = struct.unpack_from("<IIII", b, p)
    sr, bt = struct.unpack_from("<ff", b, p + 16)
    nq = struct.unpack_from("<I", b, p + 24)[0]
    qend = (p + 28 + 2 * nq + 3) & ~3
    ns = struct.unpack_from("<I", b, qend)[0]
    end = qend + 4 + 4 * ns
    if qc + gc != cc or nq != fc * qc or ns != fc * gc:
        raise ValueError(f"unexpected DenseClip: frames {fc} curves {cc} = {qc}+{gc}, arrays {nq}/{ns}")
    q = struct.unpack_from(f"<{nq}H", b, p + 28)
    g = struct.unpack_from(f"<{ns}f", b, qend + 4)
    out = []
    for f in range(fc):
        out.extend(v / 65535.0 * 2.0 - 1.0 for v in q[f * qc:(f + 1) * qc])
        out.extend(g[f * gc:(f + 1) * gc])
    dense = struct.pack("<IIff", fc, cc, sr, bt) + struct.pack("<I", len(out)) + struct.pack(f"<{len(out)}f", *out)
    nb = bytearray(b[:p] + dense + b[end:])
    old = struct.unpack_from("<I", b, size_off)[0]
    struct.pack_into("<I", nb, size_off, old + 2 * nq + 64)
    return bytes(nb)


if __name__ == "__main__":
    import sys
    sys.path.insert(0, __file__.rsplit("/", 1)[0])
    from unityserialized import SerializedFile
    f = SerializedFile(sys.argv[1])
    ok = bad = 0
    for o in f.find(74):
        b = f.payload(o)
        try:
            convert(b); ok += 1
        except Exception as e:
            bad += 1; print(o["path_id"], e)
    print(f"{ok} converted, {bad} failed")

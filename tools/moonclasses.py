"""Fixers for builtin classes Moon Studios extended in Wisps' custom Unity 2018.4 engine.

Each takes a Windows object payload and returns the stock 2018.4 layout. Layouts come from the
Windows UnityPlayer.dll transfer functions (tools/windis.py) compared with the Mac player's
(tools/fieldorder.py), and were checked against real objects.

Values that only Moon's engine uses (m_MoonFlags, m_Hidden, ...) are recorded in STATS so the
runtime shims for Moon's extra scripting API (bridge/moon_icalls.c) can be sized; the data
itself is dropped, except m_Hidden which is folded into m_Enabled (a hidden renderer draws
nothing either way), and a renderer's m_CullingCategoryMask and m_OffsetZ, which are kept in its
unused dynamic lightmap scale/offset (see renderer()).
"""
import struct
from collections import Counter

STATS = Counter()
STASH_MARKER = 1234.5      # in m_LightmapTilingOffsetDynamic.w: the x/y fields carry Moon data


def _string_end(b, p):
    n = struct.unpack_from("<I", b, p)[0]
    return (p + 4 + n + 3) & ~3


def game_object(b):
    # m_Component (vector<PPtr<Component>>), m_Layer u32, [m_MoonFlags u32], m_Name, m_Tag u16, m_IsActive
    n = struct.unpack_from("<I", b, 0)[0]
    p = 4 + 12 * n + 4
    flags = struct.unpack_from("<I", b, p)[0]
    STATS[f"GameObject.m_MoonFlags={flags:#x}"] += 1
    return b[:p] + b[p + 4:]


def renderer(b):
    # Component m_GameObject (12), then Moon: 8 u8 flags [Enabled, CastShadows, ReceiveShadows,
    # DynamicOccludee, Hidden, MotionVectors, LightProbeUsage, ReflectionProbeUsage], align,
    # f32 m_OffsetZ, u32 m_RenderingLayerMask, i32 m_RendererPriority, u32 m_CullingCategoryMask.
    # Stock: 7 u8 flags (no Hidden) + pad, m_RenderingLayerMask, m_RendererPriority.
    f = bytearray(b[12:20])
    hidden = f[4]
    if hidden:
        STATS["Renderer.m_Hidden"] += 1
        f[0] = 0
    off_z, cull = struct.unpack_from("<f", b, 20)[0], struct.unpack_from("<I", b, 32)[0]
    if off_z:
        STATS["Renderer.m_OffsetZ!=0"] += 1
    if cull:
        STATS[f"Renderer.m_CullingCategoryMask={cull:#x}"] += 1
    flags = bytes(f[:4] + f[5:8]) + b"\0"
    out = bytearray(b[:12] + flags + b[24:32] + b[36:])
    # Stock has no room for m_CullingCategoryMask and m_OffsetZ, and Moon's runtime needs both
    # (culling categories, slice depth). Wisps uses no Unity realtime lightmaps, so they ride in
    # m_LightmapTilingOffsetDynamic (stock offset 48): x = mask bits, y = offset Z, w = marker.
    # The bridge reads them back with Renderer.GetLightmapST(Dynamic) (moon_icalls.c).
    if cull or off_z:
        struct.pack_into("<Ifff", out, 48, cull, off_z, 0.0, STASH_MARKER)
    return bytes(out)


def camera(b):
    # Moon adds BitField m_NoCullingMask after m_CullingMask. Counting from the end, stock has
    # m_RenderingPath(4) m_TargetTexture(12) m_TargetDisplay(4) m_TargetEye(4) 5 bools+pad(8)
    # m_StereoConvergence(4) m_StereoSeparation(4) = 40 bytes after it.
    p = len(b) - 44
    if struct.unpack_from("<I", b, p)[0]:
        STATS["Camera.m_NoCullingMask!=0"] += 1
    return b[:p] + b[p + 4:]


def rigidbody(b):
    # bools at 24: Windows [UseGravity, IsKinematic, SimulationDisabled, Interpolate]
    #              stock   [UseGravity, IsKinematic, Interpolate, pad]
    if len(b) != 36:
        raise ValueError(f"Rigidbody size {len(b)}")
    if b[26]:
        STATS["Rigidbody.m_SimulationDisabled"] += 1
    return b[:24] + bytes([b[24], b[25], b[27], 0]) + b[28:]


def animator(b):
    # Behaviour (16), m_Avatar (12), m_Controller (12), then Moon: PPtr m_PrecomputedData (12),
    # bool m_FilterJointsOptimizationEnabled + pad (4) -> drop those 16 bytes.
    if b[52]:
        STATS["Animator.m_FilterJointsOptimizationEnabled"] += 1
    return b[:40] + b[56:]


def mesh_renderer(b):
    # Renderer, m_AdditionalVertexStreams (PPtr), then Moon's AABB m_CustomBounds (24) at the end.
    b = renderer(b)
    if any(b[-24:]):
        STATS["MeshRenderer.m_CustomBounds set"] += 1
    return b[:-24]


RENDERERS = (23, 96, 120, 137, 199, 212, 227)
FIXERS = {1: game_object, 20: camera, 54: rigidbody, 95: animator}
FIXERS.update({cid: renderer for cid in RENDERERS})
FIXERS[23] = mesh_renderer

import particlesystem  # noqa: E402
FIXERS[198] = particlesystem.convert

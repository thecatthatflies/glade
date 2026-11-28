#!/usr/bin/env python3
"""Build a Mac-player data folder from Wisps' Windows data folder.

Unchanged files are APFS clones (no extra disk space); files whose serialized layout differs between the Windows
and Mac 2018.4 players get a converted copy. Layout differences come from diffing each
class's field order in both players (tools/fieldorder.py).

Known differences (class: Windows -> Mac):
  PlayerSettings (129): Windows writes D3DHDRBitDepth (int32) after useHDRDisplay; Mac
                        doesn't have it -> remove those 4 bytes. (Mac's extra
                        mobileMTRenderingBaked bool fits in existing alignment padding.)
  BuildSettings (141):  m_GraphicsAPIs lists D3D11 only -> Metal, or the Mac player uses its
                        null graphics device.
  GraphicsSettings (30): Moon Studios' custom engine adds 4 PPtrs (Xbox One S/X, Series S/X
                        render pipelines) after m_CustomRenderPipeline -> remove 48 bytes.
  AvatarMask (319):     elements carry an extra m_PathHash and stripped paths -> drop the hash,
                        restore paths from the Avatars' m_TOS tables (tools/avatarmask.py).
  GameObject, Renderers, Camera, Rigidbody, Animator: Moon's extra fields are removed
                        (tools/moonclasses.py).
  AnimationClip (74):   Moon's DenseClip stores quaternion curves as unorm16 in a separate
                        array -> decode back to one float sample array (tools/animclip.py).

usage: convert_data.py <windows _Data dir> <out dir>
"""
import os
import struct
import subprocess
import sys

sys.path.insert(0, os.path.dirname(__file__))
from unityserialized import SerializedFile  # noqa: E402
import animclip  # noqa: E402
import avatarmask  # noqa: E402
import moonclasses  # noqa: E402

PLATFORM_OSX = 2


def fix_player_settings(b):
    # Walk back from the end: 4 bools, organizationId, projectName (strings), framebuffer
    # mode (int), cloudProjectId (string), max aspect (float), supported aspect (int),
    # scaling mode (int), pixel density (int), m_ColorGamuts (vector<int>), D3DHDRBitDepth.
    p = len(b) - 4                      # the 4 trailing bools

    def back_string(p):
        # strings are int32 length + bytes + pad to 4; walk back by trying lengths.
        for n in range(0, 256):
            start = p - ((n + 3) & ~3) - 4
            if start >= 0 and struct.unpack_from("<i", b, start)[0] == n:
                return start
        raise ValueError("could not walk back over a string")

    p = back_string(p)                  # organizationId
    p = back_string(p)                  # projectName
    p -= 4                              # framebufferDepthMemorylessMode
    p = back_string(p)                  # cloudProjectId
    p -= 4 * 4                          # max aspect, supported aspect, scaling mode, pixel density
    # m_ColorGamuts: count + count*int32. Try non-empty lists first: a gamut value of 0 (sRGB)
    # also looks like "count 0", and every real build lists at least one gamut.
    for n in list(range(1, 16)) + [0]:
        start = p - 4 * n - 4
        if struct.unpack_from("<i", b, start)[0] == n:
            p = start
            break
    else:
        raise ValueError("m_ColorGamuts not found")
    hdr = p - 4                         # D3DHDRBitDepth
    return b[:hdr] + b[p:]


def fix_graphics_settings(b):
    # 8 BuiltinShaderSettings (mode int32 + PPtr 12) = 128 bytes, then m_AlwaysIncludedShaders and
    # m_PreloadedShaders (vector<PPtr>), m_SpritesDefaultMaterial and m_CustomRenderPipeline (PPtr).
    # Moon Studios' engine then writes 4 more PPtrs (m_CustomRenderPipelineXboxOneS/OneX/SeriesS/
    # SeriesX) that stock 2018.4 doesn't have: remove those 48 bytes.
    p = 128
    for _ in range(2):
        n = struct.unpack_from("<i", b, p)[0]
        p += 4 + 12 * n
    p += 24
    extra = b[p:p + 48]
    if any(extra):
        print("  warning: Xbox render pipeline references are not empty; dropping them anyway")
    return b[:p] + b[p + 48:]


GFX_METAL = 16   # GfxDeviceRenderer


def fix_build_settings(b):
    # m_GraphicsAPIs (vector<GfxDeviceRenderer>) is BuildSettings' last field: the renderers the
    # data was built for. Windows lists D3D11 (2) only, so the Mac player refuses Metal ("not
    # built from editor") and falls back to the null device. The Metal programs are added to the
    # shaders by tools/unityshader/addmetal_all.sh: list Metal alone.
    for n in range(1, 8):
        p = len(b) - 4 - 4 * n
        if p >= 0 and struct.unpack_from("<i", b, p)[0] == n:
            return b[:p] + struct.pack("<ii", 1, GFX_METAL)
    raise ValueError("BuildSettings: m_GraphicsAPIs not found at the end of the object")


FIXERS = {129: fix_player_settings, 30: fix_graphics_settings, 141: fix_build_settings,
          74: animclip.convert, 319: avatarmask.convert}
FIXERS.update(moonclasses.FIXERS)


def class_ids(path):
    """Class IDs used by a SerializedFile, from its header only (None if it isn't one)."""
    try:
        with open(path, "rb") as fh:
            head = fh.read(20)
            if len(head) < 20:
                return None
            msize, fsize, ver, doff = struct.unpack_from(">IIII", head, 0)
            if ver != 17 or fsize != os.path.getsize(path):
                return None
            d = head + fh.read(msize + 64)
        p = d.index(b"\0", 20) + 1 + 4
        if d[p]:
            return None
        p += 1
        n = struct.unpack_from("<i", d, p)[0]; p += 4
        ids = set()
        for _ in range(n):
            cid = struct.unpack_from("<i", d, p)[0]; p += 7
            p += 16 + (16 if cid == 114 else 0)
            ids.add(cid)
        return ids
    except (OSError, ValueError, struct.error):
        return None


def convert_file(src, dst):
    f = SerializedFile(src)
    repl, counts = {}, {}
    for o in f.objects:
        fix = FIXERS.get(o["class_id"])
        if fix:
            old = f.payload(o)
            new = fix(old)
            if new is None or new == old:
                continue
            repl[o["path_id"]] = new
            counts[o["class_id"]] = counts.get(o["class_id"], 0) + 1
    for cid, n in sorted(counts.items()):
        print(f"  {os.path.basename(src)}: converted {n} object(s) of class {cid}")
    if not repl:
        return False
    # (keep the original platform tag; see docs/ARCHITECTURE.md)
    f.save(dst, repl)
    return True


def place(src, dst, rel):
    """Put one data file (or folder) into the Mac data folder: converted if it needs it, else an
    APFS clone, a real file to Unity (it doesn't follow symlinks when sizing files) that shares
    storage with the original, so 12 GB of data costs no extra disk space."""
    # Shader files with Metal programs added (tools/unityshader/addmetal_all.sh) win over originals.
    metal = os.path.join(os.path.dirname(__file__), "..", "build", "metal-data", rel)
    if os.path.isfile(metal):
        src = metal
    ids = class_ids(src) if os.path.isfile(src) else None
    if ids and ids & set(FIXERS):
        if convert_file(src, dst):
            return
    # APFS clone where possible (same volume); a plain copy otherwise (game on another drive).
    clone = ["cp", "-cR", src, dst] if os.path.isdir(src) else ["cp", "-c", src, dst]
    if subprocess.run(clone, stderr=subprocess.DEVNULL).returncode:
        subprocess.run(["cp", "-R", src, dst] if os.path.isdir(src) else ["cp", src, dst], check=True)


def main():
    src_dir, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)
    # Avatar path tables, needed to restore AvatarMask paths.
    avatar_files = [os.path.join(src_dir, n) for n in sorted(os.listdir(src_dir))
                    if 90 in (class_ids(os.path.join(src_dir, n)) or ())]
    avatarmask.load_paths(avatar_files)
    for name in sorted(os.listdir(src_dir)):
        src, dst = os.path.join(src_dir, name), os.path.join(out_dir, name)
        if os.path.lexists(dst):
            if os.path.isdir(dst) and not os.path.islink(dst):
                subprocess.run(["rm", "-rf", dst], check=True)
            else:
                os.remove(dst)
        if name == "Resources" and os.path.isdir(src):
            # unity_builtin_extra holds Unity's built-in shaders (Sprites/Default, ...), Windows-only
            # like the game's own: convert its files one by one too.
            os.makedirs(dst)
            for sub in sorted(os.listdir(src)):
                place(os.path.join(src, sub), os.path.join(dst, sub), f"Resources/{sub}")
            continue
        place(src, dst, name)
    for k, v in sorted(moonclasses.STATS.items()):
        print(f"  dropped Moon data: {k} x{v}")
    print(f"Mac data folder ready: {out_dir}")


if __name__ == "__main__":
    main()

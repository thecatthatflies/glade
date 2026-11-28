"""Locate the compiled-program tables inside a Unity 2018.4 Shader object (class 48).

Shader layout ends with:
    vector<uint32> platforms            (ShaderCompilerPlatform per blob section)
    vector<uint32> offsets              (byte offset of each platform's data in the blob)
    vector<uint32> compressedLengths
    vector<uint32> decompressedLengths
    vector<uint8>  compressedBlob       (LZ4, all platforms back to back)
    vector<PPtr<Shader>> m_Dependencies
    bool m_ShaderIsBaked (+ align)
The big m_ParsedForm before it is skipped by searching for a self-consistent tail.

ShaderCompilerPlatform: 4 = D3D11, 14 = Metal, 15 = OpenGLCore, 18 = Vulkan.
"""
import struct

PLATFORM_NAMES = {0: "GL", 4: "D3D11", 5: "GLES20", 9: "GLES3+", 14: "Metal", 15: "OpenGLCore", 18: "Vulkan"}


def find_program_tables(b):
    """Return dict with platforms/offsets/lengths and blob position, or None."""
    for p in range(len(b) - 20, 0, -4):
        n = struct.unpack_from("<I", b, p)[0]
        if not 1 <= n <= 16:
            continue
        try:
            q = p
            vecs = []
            for _ in range(4):
                cnt = struct.unpack_from("<I", b, q)[0]
                if cnt != n:
                    raise ValueError
                vecs.append(list(struct.unpack_from(f"<{n}I", b, q + 4)))
                q += 4 + 4 * n
            blob_len = struct.unpack_from("<I", b, q)[0]
            plats, offs, clen, dlen = vecs
            if blob_len != sum(clen) or q + 4 + blob_len > len(b):
                continue
            if any(x > 64 for x in plats) or offs[0] != 0:
                continue
            return {"platforms": plats, "offsets": offs, "compressed": clen, "decompressed": dlen,
                    "blob_at": q + 4, "blob_len": blob_len, "tables_at": p}
        except (ValueError, struct.error):
            continue
    return None

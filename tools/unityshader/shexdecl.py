"""Resource declarations of a DXBC shader (SM 5.0), read from its SHEX/SHDR chunk.

Unity strips the reflection chunk, so this is where the kinds of a compute kernel's resources
(typed / raw / structured, SRV or UAV, dimension, return type) come from.

decls(dxbc) -> {("t"|"u"|"s"|"cb", register): {"op": name, "dim": d, "ret": r, "stride": s, ...}}
(a UAV used with imm_atomic_alloc / imm_atomic_consume also gets "append": "append" | "consume")
"""
import struct

from rdef import dxbc_chunks

OPS = {0x58: "resource", 0x5A: "sampler", 0x59: "cbuffer", 0x9C: "uav_typed", 0x9D: "uav_raw",
       0x9E: "uav_structured", 0xA1: "resource_raw", 0xA2: "resource_structured"}
REG = {"resource": "t", "resource_raw": "t", "resource_structured": "t", "sampler": "s",
       "cbuffer": "cb", "uav_typed": "u", "uav_raw": "u", "uav_structured": "u"}


def decls(dxbc):
    body = next(b for t, b in dxbc_chunks(dxbc) if t in (b"SHEX", b"SHDR"))
    words = struct.unpack_from(f"<{len(body) // 4}I", body)
    out = {}
    appends = {}
    i = 2                                    # version token, length token
    while i < len(words):
        tok = words[i]
        op = tok & 0x7FF
        n = words[i + 1] if op == 0x35 else (tok >> 24) & 0x7F   # customdata carries its length
        if n == 0:
            break
        if op in (0xB2, 0xB3):               # imm_atomic_alloc / imm_atomic_consume on a UAV
            operand = words[i + 2] if not tok >> 31 else words[i + 3]
            j = i + 3 if not tok >> 31 else i + 4
            if operand >> 31:
                j += 1
            appends[words[j]] = "append" if op == 0xB2 else "consume"
        name = OPS.get(op)
        if name:
            j = i + 1
            ext = tok >> 31
            while ext:                       # extended opcode tokens
                ext = words[j] >> 31
                j += 1
            operand = words[j]
            j += 1
            if operand >> 31:                # extended operand
                j += 1
            reg = words[j]
            j += 1
            d = {"op": name, "dim": (tok >> 11) & 0x1F, "ret": None, "stride": None, "counter": bool(tok & (1 << 23))}
            if name in ("resource", "uav_typed"):
                d["ret"] = words[j] & 0xF    # x component: 1 unorm 2 snorm 3 sint 4 uint 5 float
            elif name in ("uav_structured", "resource_structured"):
                d["stride"] = words[j]
            out[(REG[name], reg)] = d
        i += n
    for reg, how in appends.items():         # Append/ConsumeStructuredBuffer
        if ("u", reg) in out:
            out[("u", reg)]["append"] = how
    return out

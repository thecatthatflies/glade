"""Rebuild the RDEF (resource definition) chunk Unity strips from its D3D11 shaders,
and splice it back into the DXBC container, so DXBC translators such as HLSLcc
know the constant-buffer layouts and resource bindings.

Layout follows D3D11 reflection (what HLSLcc's reflect.cpp reads):
  header: cbCount, cbOffset, resCount, resOffset, target, flags, creatorOffset
  resource binding (8 dwords): name, type, returnType, dimension, numSamples, bindPoint, bindCount, flags
  constant buffer (6 dwords): name, varCount, varOffset, size, flags, type
  variable (6 dwords; SM5 adds 4): name, startOffset, size, flags, typeOffset, defaultOffset,
                             [startTexture, textureSize, startSampler, samplerSize]
  type (4 dwords): uint16 class, type, rows, columns, elements, memberCount; uint32 memberOffset
"""
import struct

from subprogram import ConstantBuffer, Var

# D3D_SHADER_INPUT_TYPE
SIT_CBUFFER, SIT_TEXTURE, SIT_SAMPLER, SIT_STRUCTURED = 0, 2, 3, 5
RETURN_MIXED, SRV_DIM_BUFFER = 6, 1
# D3D_SRV_DIMENSION, keyed by Unity TextureDimension
SRV_DIM = {2: 4, 3: 8, 4: 9, 5: 5, 6: 10}   # 2D, 3D, Cube, 2DArray, CubeArray
SRV_DIM_MS = {2: 6, 5: 7}                    # 2DMS, 2DMSArray
RETURN_FLOAT = 5
SIF_TEXTURE_COMPONENTS = 0xC
# D3D_SHADER_VARIABLE_CLASS / TYPE
SVC_SCALAR, SVC_VECTOR, SVC_MATRIX_COLUMNS = 0, 1, 3
SVT_TYPE = {0: 3, 1: 2, 2: 1, 3: 3, 5: 19}  # Unity param type -> float/int/bool/float/uint
SVF_USED = 0x2
CT_RESOURCE_BIND_INFO = 3


def _var_size(v):
    regs = v.cols if v.is_matrix else 1
    elem = (16 * (v.cols - 1) + 4 * v.rows) if v.is_matrix else 4 * v.cols
    n = max(v.array_size, 1)
    return 16 * regs * (n - 1) + elem


PAD_PREFIX = "_wisps_pad"


def padded(cb):
    """The buffer's variables with padding variables in the gaps.

    Unity's reflection lists only the variables a program uses, at their real offsets in a buffer
    that also holds unused ones. HLSLcc declares Metal structs member by member without honouring
    offsets, so without padding every variable after a gap would be read from the wrong place.
    Gaps are filled with floats up to the next 16-byte register and float4 arrays for whole
    registers. A float3 takes 16 bytes in Metal, so it counts as a full register when the next
    variable starts in a later one."""
    out, cur = [], 0

    def pad(at, end):
        while at < end and at % 16:
            out.append(Var(f"{PAD_PREFIX}{at}", 0, 1, 1, False, 0, at)); at += 4
        if end - at >= 16:
            n = (end - at) // 16
            out.append(Var(f"{PAD_PREFIX}{at}", 0, 1, 4, False, n if n > 1 else 0, at)); at += 16 * n
        while at < end:
            out.append(Var(f"{PAD_PREFIX}{at}", 0, 1, 1, False, 0, at)); at += 4

    vs = sorted(cb.vars, key=lambda v: v.offset)
    for k, v in enumerate(vs):
        if v.offset > cur:
            pad(cur, v.offset)
        out.append(v)
        end = v.offset + (getattr(v, "size", None) or _var_size(v))
        nxt = vs[k + 1].offset if k + 1 < len(vs) else cb.size
        if not v.is_matrix and v.cols == 3 and not v.array_size and nxt >= v.offset + 16:
            end = v.offset + 16
        cur = max(cur, end)
    return out


def build_rdef(sub, shader_version, extra_bindings=(), bind_info=(), texture_returns=None):
    """shader_version: the SHDR/SHEX version token (program type and model).
    extra_bindings: more resource bindings as (name, type, return, dim, samples, bind, count,
    flags) tuples, for what Unity's parameter tables don't describe (compute shaders' UAVs).
    bind_info: (name, stride) of structured buffers; each gets the D3D_CT_RESOURCE_BIND_INFO
    constant buffer reflection describes its element with ("$Element", a uint array), which
    HLSLcc needs to declare the buffer.
    texture_returns: {bind point: D3D return type} from the shader's declarations; textures
    default to float, which makes HLSLcc declare integer textures with the wrong data type."""
    textures = [r for r in sub.resources if r.kind == "texture"]
    cbs = {cb.name: cb for cb in sub.cbuffers}
    cb_res = [r for r in sub.resources if r.kind == "cbuffer"]

    # Samplers: one per sampler slot, named after the first texture using it (Unity convention).
    samplers = {}
    for t in textures:
        if t.sampler >= 0 and t.sampler not in samplers:
            samplers[t.sampler] = "sampler" + t.name

    bindings = []  # (name, type, return, dim, samples, bind, count, flags)
    for r in sub.resources:   # standalone samplers (kind 4) own their slot
        if r.kind == "sampler" and r.bind_point not in samplers:
            samplers[r.bind_point] = r.name
    for s in sorted(samplers):
        bindings.append((samplers[s], SIT_SAMPLER, 0, 0, 0, s, 1, 0))
    for t in textures:
        dim = (SRV_DIM_MS if t.multisampled else SRV_DIM).get(t.dimension, 4)
        ret = (texture_returns or {}).get(t.bind_point) or RETURN_FLOAT
        bindings.append((t.name, SIT_TEXTURE, ret, dim, 0xFFFFFFFF, t.bind_point, 1, SIF_TEXTURE_COMPONENTS))
    for r in sub.resources:
        if r.kind == "buffer":   # StructuredBuffer SRV; stride comes from the dcl in SHDR
            bindings.append((r.name, SIT_STRUCTURED, RETURN_MIXED, SRV_DIM_BUFFER, 0, r.bind_point, 1, 0))
    bindings += list(extra_bindings)
    for r in cb_res:
        bindings.append((r.name, SIT_CBUFFER, 0, 0, 0, r.bind_point, 1, 0))

    # Only buffers that have a binding are visible to the shader; keep RDEF order = binding order.
    cb_list = [ConstantBuffer(cbs[r.name].name, cbs[r.name].size, padded(cbs[r.name])) for r in cb_res if r.name in cbs]
    cb_types = [0] * len(cb_list)
    for name, stride in bind_info:
        el = Var("$Element", 5, 1, 1, False, stride // 4, 0)
        el.size = stride
        cb_list.append(ConstantBuffer(name, stride, [el]))
        cb_types.append(CT_RESOURCE_BIND_INFO)

    strings = bytearray()
    string_at = {}
    types = bytearray()
    type_at = {}

    sm5 = ((shader_version >> 4) & 0xF) >= 5
    VAR = 40 if sm5 else 24
    HEADER = 7 * 4
    res_off = HEADER
    cb_off = res_off + 32 * len(bindings)
    var_off = cb_off + 24 * len(cb_list)
    nvars = sum(len(cb.vars) for cb in cb_list)
    type_off = var_off + VAR * nvars

    def type_key(v):
        cls = SVC_MATRIX_COLUMNS if v.is_matrix else (SVC_VECTOR if v.cols > 1 else SVC_SCALAR)
        return (cls, SVT_TYPE.get(v.type, 3), v.rows, v.cols, v.array_size)

    for cb in cb_list:
        for v in cb.vars:
            k = type_key(v)
            if k not in type_at:
                type_at[k] = len(types)
                types += struct.pack("<6HI", *k, 0, 0)
    str_off = type_off + len(types)

    def sref(s):
        if s not in string_at:
            string_at[s] = str_off + len(strings)
            strings.extend(s.encode() + b"\0")
        return string_at[s]

    out = bytearray(struct.pack("<7I", len(cb_list), cb_off, len(bindings), res_off,
                                shader_version, 0, sref("wisps-port rdef")))
    for name, typ, ret, dim, samples, bind, count, flags in bindings:
        out += struct.pack("<8I", sref(name), typ, ret, dim, samples, bind, count, flags)
    vi = 0
    for cb, cb_type in zip(cb_list, cb_types):
        out += struct.pack("<6I", sref(cb.name), len(cb.vars), var_off + VAR * vi, cb.size, 0, cb_type)
        vi += len(cb.vars)
    for cb in cb_list:
        for v in cb.vars:
            out += struct.pack("<6I", sref(v.name), v.offset, getattr(v, "size", None) or _var_size(v), SVF_USED,
                               type_off + type_at[type_key(v)], 0)
            if sm5:
                out += struct.pack("<4I", 0xFFFFFFFF, 0, 0xFFFFFFFF, 0)
    out += types + strings
    while len(out) % 4:
        out += b"\xab"
    return bytes(out)


def dxbc_chunks(dxbc):
    count = struct.unpack_from("<I", dxbc, 28)[0]
    offs = struct.unpack_from(f"<{count}I", dxbc, 32)
    chunks = []
    for o in offs:
        tag, size = struct.unpack_from("<4sI", dxbc, o)
        chunks.append((tag, dxbc[o + 8:o + 8 + size]))
    return chunks


def shader_version_token(dxbc):
    for tag, body in dxbc_chunks(dxbc):
        if tag in (b"SHDR", b"SHEX"):
            return struct.unpack_from("<I", body, 0)[0]
    raise ValueError("no SHDR/SHEX chunk")


def with_rdef(dxbc, rdef):
    """New DXBC container with RDEF first (replacing any existing one). Checksum left zero:
    translators don't check it, and the result never goes back to Direct3D."""
    chunks = [(b"RDEF", rdef)] + [(t, b) for t, b in dxbc_chunks(dxbc) if t != b"RDEF"]
    header = 32 + 4 * len(chunks)
    body = bytearray()
    offsets = []
    for tag, data in chunks:
        offsets.append(header + len(body))
        body += struct.pack("<4sI", tag, len(data)) + data
    total = header + len(body)
    return (b"DXBC" + b"\0" * 16 + struct.pack("<III", 1, total, len(chunks))
            + struct.pack(f"<{len(chunks)}I", *offsets) + bytes(body))

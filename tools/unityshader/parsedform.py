"""Reader for a Unity 2018.4 Shader object (class 48): m_Name + m_ParsedForm (SerializedShader)
+ the compiled-program tables. Field order from the Mac player's Transfer functions
(tools/fieldorder.py) and DWARF debug info; validated by consuming whole objects exactly.

parse_shader(bytes) -> dict with the tree, plus for every SerializedProgram the byte span of its
m_SubPrograms vector and each SerializedSubProgram (so a writer can splice in Metal entries).
"""
import struct


class R:
    def __init__(self, b, p=0):
        self.b, self.p = b, p

    def i32(self):
        v = struct.unpack_from("<i", self.b, self.p)[0]; self.p += 4; return v

    def u32(self):
        v = struct.unpack_from("<I", self.b, self.p)[0]; self.p += 4; return v

    def f32(self):
        v = struct.unpack_from("<f", self.b, self.p)[0]; self.p += 4; return v

    def i8(self):
        v = struct.unpack_from("<b", self.b, self.p)[0]; self.p += 1; return v

    def u8(self):
        v = self.b[self.p]; self.p += 1; return v

    def u16(self):
        v = struct.unpack_from("<H", self.b, self.p)[0]; self.p += 2; return v

    def align(self):
        self.p = (self.p + 3) & ~3

    def string(self):
        n = self.i32()
        if n < 0 or self.p + n > len(self.b):
            raise ValueError(f"bad string length {n} at {self.p - 4}")
        s = self.b[self.p:self.p + n].decode("utf-8", "replace"); self.p += n; self.align(); return s

    def vec(self, fn):
        n = self.i32()
        if n < 0 or n > 1_000_000:
            raise ValueError(f"bad vector length {n} at {self.p - 4}")
        return [fn() for _ in range(n)]


def float_value(r):
    return {"val": r.f32(), "name": r.string()}


def stencil_op(r):
    return {k: float_value(r) for k in ("pass", "fail", "zFail", "comp")}


def shader_state(r):
    st = {"name": r.string()}
    st["rtBlend"] = [{k: float_value(r) for k in ("srcBlend", "destBlend", "srcBlendAlpha", "destBlendAlpha",
                                                   "blendOp", "blendOpAlpha", "colMask")} for _ in range(8)]
    st["rtSeparateBlend"] = r.u8(); r.align()
    for k in ("zClip", "zTest", "zWrite", "culling", "offsetFactor", "offsetUnits", "alphaToMask"):
        st[k] = float_value(r)
    for k in ("stencilOp", "stencilOpFront", "stencilOpBack"):
        st[k] = stencil_op(r)
    for k in ("stencilReadMask", "stencilWriteMask", "stencilRef", "fogStart", "fogEnd", "fogDensity"):
        st[k] = float_value(r)
    st["fogColor"] = {"x": float_value(r), "y": float_value(r), "z": float_value(r), "w": float_value(r), "name": r.string()}
    st["fogMode"] = r.i32(); st["gpuProgramID"] = r.i32()
    st["tags"] = tag_map(r); st["lod"] = r.i32(); st["lighting"] = r.u8(); r.align()
    return st


def tag_map(r):
    return r.vec(lambda: (r.string(), r.string()))


def vector_param(r):
    v = {"nameIndex": r.i32(), "index": r.i32(), "arraySize": r.i32(), "type": r.i8(), "dim": r.i8()}; r.align(); return v


def matrix_param(r):
    v = {"nameIndex": r.i32(), "index": r.i32(), "arraySize": r.i32(), "type": r.i8(), "rows": r.i8()}; r.align(); return v


def struct_param(r):
    return {"nameIndex": r.i32(), "index": r.i32(), "arraySize": r.i32(), "structSize": r.i32(),
            "vectors": r.vec(lambda: vector_param(r)), "matrices": r.vec(lambda: matrix_param(r))}


def sub_program(r):
    start = r.p
    sp = {"blobIndex": r.u32()}
    sp["channels"] = r.vec(lambda: (r.i8(), r.i8())); r.align()
    sp["sourceMap"] = r.i32()
    sp["keywordIndices"] = r.vec(lambda: r.u16()); r.align()
    sp["tier"] = r.i8(); sp["gpuProgramType"] = r.i8(); r.align()
    sp["vectorParams"] = r.vec(lambda: vector_param(r))
    sp["matrixParams"] = r.vec(lambda: matrix_param(r))

    def tex():
        t = {"nameIndex": r.i32(), "index": r.i32(), "samplerIndex": r.i32(), "multiSampled": r.u8(), "dim": r.i8()}
        r.align(); return t
    sp["textureParams"] = r.vec(tex)
    sp["bufferParams"] = r.vec(lambda: {"nameIndex": r.i32(), "index": r.i32()})

    def cb():
        return {"nameIndex": r.i32(), "matrices": r.vec(lambda: matrix_param(r)), "vectors": r.vec(lambda: vector_param(r)),
                "structs": r.vec(lambda: struct_param(r)), "size": r.i32()}
    sp["constantBuffers"] = r.vec(cb)
    sp["constantBufferBindings"] = r.vec(lambda: {"nameIndex": r.i32(), "index": r.i32()})
    sp["uavParams"] = r.vec(lambda: {"nameIndex": r.i32(), "index": r.i32(), "originalIndex": r.i32()})
    sp["samplers"] = r.vec(lambda: {"sampler": r.u32(), "bindPoint": r.i32()})
    sp["shaderRequirements"] = r.i32()
    sp["_span"] = (start, r.p)
    return sp


def program(r):
    start = r.p
    subs = r.vec(lambda: sub_program(r))
    return {"subPrograms": subs, "_span": (start, r.p)}


def pass_(r):
    p = {"nameIndices": r.vec(lambda: (r.string(), r.i32())), "type": r.i32(), "state": shader_state(r),
         "programMask": r.u32()}
    for k in ("progVertex", "progFragment", "progGeometry", "progHull", "progDomain"):
        p[k] = program(r)
    p["hasInstancing"] = r.u8(); p["hasProceduralInstancing"] = r.u8(); r.align()
    p["useName"] = r.string(); p["name"] = r.string(); p["textureName"] = r.string(); p["tags"] = tag_map(r)
    return p


def prop(r):
    p = {"name": r.string(), "description": r.string(), "attributes": r.vec(lambda: r.string()), "type": r.i32(),
         "flags": r.u32(), "defValue": [r.f32() for _ in range(4)], "defTexture": {"name": r.string(), "dim": r.i32()}}
    return p


def parse_shader(b):
    r = R(b)
    sh = {"name": r.string()}
    sh["props"] = r.vec(lambda: prop(r))
    sh["subShaders"] = r.vec(lambda: {"passes": r.vec(lambda: pass_(r)), "tags": tag_map(r), "lod": r.i32()})
    sh["parsedName"] = r.string(); sh["customEditor"] = r.string(); sh["fallback"] = r.string()
    sh["dependencies"] = r.vec(lambda: (r.string(), r.string()))
    sh["disableNoSubshadersMessage"] = r.u8(); r.align()
    sh["_parsed_form_end"] = r.p
    for k in ("platforms", "offsets", "compressedLengths", "decompressedLengths"):
        sh[k] = r.vec(lambda: r.u32())
    n = r.i32(); sh["_blob"] = (r.p, r.p + n); r.p += n; r.align()
    def pptr():
        fid = r.i32(); pid = struct.unpack_from("<q", b, r.p)[0]; r.p += 8
        return (fid, pid)
    sh["shaderDependencies"] = r.vec(pptr)                                  # m_Dependencies
    sh["nonModifiableTextures"] = r.vec(lambda: (r.string(), pptr()))       # m_NonModifiableTextures
    sh["shaderIsBaked"] = r.u8(); r.align()
    sh["_end"] = r.p
    return sh

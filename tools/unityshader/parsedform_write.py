"""Writer for the tree produced by parsedform.parse_shader (exact mirror of the reader).
write_shader(tree, blob_bytes) -> Shader object payload. Round-trip tested on every shader
in the game: write(parse(b)) == b.
"""
import struct


class W:
    def __init__(self):
        self.b = bytearray()

    def i32(self, v): self.b += struct.pack("<i", v)
    def u32(self, v): self.b += struct.pack("<I", v)
    def f32(self, v): self.b += struct.pack("<f", v)
    def i8(self, v): self.b += struct.pack("<b", v)
    def u8(self, v): self.b += struct.pack("<B", v)
    def u16(self, v): self.b += struct.pack("<H", v)
    def i64(self, v): self.b += struct.pack("<q", v)

    def align(self):
        while len(self.b) % 4:
            self.b.append(0)

    def string(self, s):
        e = s.encode("utf-8")
        self.i32(len(e)); self.b += e; self.align()

    def vec(self, items, fn):
        self.i32(len(items))
        for it in items:
            fn(it)


def w_float_value(w, v): w.f32(v["val"]); w.string(v["name"])


def w_state(w, st):
    w.string(st["name"])
    for rb in st["rtBlend"]:
        for k in ("srcBlend", "destBlend", "srcBlendAlpha", "destBlendAlpha", "blendOp", "blendOpAlpha", "colMask"):
            w_float_value(w, rb[k])
    w.u8(st["rtSeparateBlend"]); w.align()
    for k in ("zClip", "zTest", "zWrite", "culling", "offsetFactor", "offsetUnits", "alphaToMask"):
        w_float_value(w, st[k])
    for k in ("stencilOp", "stencilOpFront", "stencilOpBack"):
        for kk in ("pass", "fail", "zFail", "comp"):
            w_float_value(w, st[k][kk])
    for k in ("stencilReadMask", "stencilWriteMask", "stencilRef", "fogStart", "fogEnd", "fogDensity"):
        w_float_value(w, st[k])
    for k in ("x", "y", "z", "w"):
        w_float_value(w, st["fogColor"][k])
    w.string(st["fogColor"]["name"])
    w.i32(st["fogMode"]); w.i32(st["gpuProgramID"])
    w_tags(w, st["tags"]); w.i32(st["lod"]); w.u8(st["lighting"]); w.align()


def w_tags(w, tags):
    w.vec(tags, lambda kv: (w.string(kv[0]), w.string(kv[1])))


def w_vector_param(w, v):
    w.i32(v["nameIndex"]); w.i32(v["index"]); w.i32(v["arraySize"]); w.i8(v["type"]); w.i8(v["dim"]); w.align()


def w_matrix_param(w, v):
    w.i32(v["nameIndex"]); w.i32(v["index"]); w.i32(v["arraySize"]); w.i8(v["type"]); w.i8(v["rows"]); w.align()


def w_struct_param(w, s):
    w.i32(s["nameIndex"]); w.i32(s["index"]); w.i32(s["arraySize"]); w.i32(s["structSize"])
    w.vec(s["vectors"], lambda v: w_vector_param(w, v)); w.vec(s["matrices"], lambda v: w_matrix_param(w, v))


def w_sub_program(w, sp):
    w.u32(sp["blobIndex"])
    w.vec(sp["channels"], lambda c: (w.i8(c[0]), w.i8(c[1]))); w.align()
    w.i32(sp["sourceMap"])
    w.vec(sp["keywordIndices"], w.u16); w.align()
    w.i8(sp["tier"]); w.i8(sp["gpuProgramType"]); w.align()
    w.vec(sp["vectorParams"], lambda v: w_vector_param(w, v))
    w.vec(sp["matrixParams"], lambda v: w_matrix_param(w, v))

    def tex(t):
        w.i32(t["nameIndex"]); w.i32(t["index"]); w.i32(t["samplerIndex"]); w.u8(t["multiSampled"]); w.i8(t["dim"]); w.align()
    w.vec(sp["textureParams"], tex)
    w.vec(sp["bufferParams"], lambda b: (w.i32(b["nameIndex"]), w.i32(b["index"])))

    def cb(c):
        w.i32(c["nameIndex"]); w.vec(c["matrices"], lambda v: w_matrix_param(w, v))
        w.vec(c["vectors"], lambda v: w_vector_param(w, v)); w.vec(c["structs"], lambda s: w_struct_param(w, s))
        w.i32(c["size"])
    w.vec(sp["constantBuffers"], cb)
    w.vec(sp["constantBufferBindings"], lambda b: (w.i32(b["nameIndex"]), w.i32(b["index"])))
    w.vec(sp["uavParams"], lambda u: (w.i32(u["nameIndex"]), w.i32(u["index"]), w.i32(u["originalIndex"])))
    w.vec(sp["samplers"], lambda s: (w.u32(s["sampler"]), w.i32(s["bindPoint"])))
    w.i32(sp["shaderRequirements"])


def w_pass(w, p):
    w.vec(p["nameIndices"], lambda kv: (w.string(kv[0]), w.i32(kv[1])))
    w.i32(p["type"]); w_state(w, p["state"]); w.u32(p["programMask"])
    for k in ("progVertex", "progFragment", "progGeometry", "progHull", "progDomain"):
        w.vec(p[k]["subPrograms"], lambda sp: w_sub_program(w, sp))
    w.u8(p["hasInstancing"]); w.u8(p["hasProceduralInstancing"]); w.align()
    w.string(p["useName"]); w.string(p["name"]); w.string(p["textureName"]); w_tags(w, p["tags"])


def w_prop(w, pr):
    w.string(pr["name"]); w.string(pr["description"]); w.vec(pr["attributes"], w.string)
    w.i32(pr["type"]); w.u32(pr["flags"])
    for x in pr["defValue"]:
        w.f32(x)
    w.string(pr["defTexture"]["name"]); w.i32(pr["defTexture"]["dim"])


def write_shader(sh, blob):
    w = W()
    w.string(sh["name"])
    w.vec(sh["props"], lambda pr: w_prop(w, pr))

    def subshader(ss):
        w.vec(ss["passes"], lambda p: w_pass(w, p)); w_tags(w, ss["tags"]); w.i32(ss["lod"])
    w.vec(sh["subShaders"], subshader)
    w.string(sh["parsedName"]); w.string(sh["customEditor"]); w.string(sh["fallback"])
    w.vec(sh["dependencies"], lambda kv: (w.string(kv[0]), w.string(kv[1])))
    w.u8(sh["disableNoSubshadersMessage"]); w.align()
    for k in ("platforms", "offsets", "compressedLengths", "decompressedLengths"):
        w.vec(sh[k], w.u32)
    w.i32(len(blob)); w.b += blob; w.align()
    w.vec(sh["shaderDependencies"], lambda pp: (w.i32(pp[0]), w.i64(pp[1])))
    w.vec(sh["nonModifiableTextures"], lambda kv: (w.string(kv[0]), w.i32(kv[1][0]), w.i64(kv[1][1])))
    w.u8(sh["shaderIsBaked"]); w.align()
    return bytes(w.b)

"""Read and write Unity 2018.4 ComputeShader objects (class 72), player data without type trees.

ComputeShader
  m_Name                      string
  variants                    vector<ComputeShaderPlatformVariant>
    targetRenderer            int32   (GfxDeviceRenderer: 2 = D3D11, 16 = Metal, 17 = OpenGLCore)
    targetLevel               int32
    kernels                   vector<ComputeShaderKernel>
      name                    string
      cbs, textures           vector<ComputeShaderResource>
      builtinSamplers         vector<{int32 sampler; int32 bindPoint}>
      inBuffers, outBuffers   vector<ComputeShaderResource>
      code                    vector<uint8> (D3D11: DXBC; Metal: MSL source text), aligned
      threadGroupSize         vector<uint32>
    constantBuffers           vector<ComputeShaderCB>
      name                    string
      byteSize                int32
      params                  vector<ComputeShaderParam>
        name                  string
        type                  int32
        offset, arraySize, rowCount, colCount   int32
    resourcesResolved         bool, aligned
ComputeShaderResource: name, generatedName (strings), bindPoint, samplerBindPoint, texDimension.

Layout checked against the Mac player's own "unity default resources" and the game's files:
read() followed by write() reproduces every object byte for byte (see __main__).
"""
import struct


class Reader:
    def __init__(self, b, p=0):
        self.b, self.p = b, p

    def i32(self):
        v = struct.unpack_from("<i", self.b, self.p)[0]
        self.p += 4
        return v

    def align(self):
        self.p = (self.p + 3) & ~3

    def string(self):
        n = self.i32()
        s = bytes(self.b[self.p:self.p + n])
        self.p += n
        self.align()
        return s

    def vec(self, item):
        return [item() for _ in range(self.i32())]


class Writer:
    def __init__(self):
        self.b = bytearray()

    def i32(self, v):
        self.b += struct.pack("<i", v)

    def align(self):
        self.b += b"\0" * (-len(self.b) & 3)

    def string(self, s):
        self.i32(len(s))
        self.b += s
        self.align()

    def vec(self, items, put):
        self.i32(len(items))
        for x in items:
            put(x)


def _resource(r):
    return {"name": r.string(), "generatedName": r.string(), "bindPoint": r.i32(),
            "samplerBindPoint": r.i32(), "texDimension": r.i32()}


def _kernel(r):
    k = {"name": r.string()}
    k["cbs"] = r.vec(lambda: _resource(r))
    k["textures"] = r.vec(lambda: _resource(r))
    k["builtinSamplers"] = r.vec(lambda: (r.i32(), r.i32()))
    k["inBuffers"] = r.vec(lambda: _resource(r))
    k["outBuffers"] = r.vec(lambda: _resource(r))
    n = r.i32()
    k["code"] = bytes(r.b[r.p:r.p + n])
    r.p += n
    r.align()
    k["threadGroupSize"] = r.vec(r.i32)
    return k


def _param(r):
    return {"name": r.string(), "type": r.i32(), "offset": r.i32(), "arraySize": r.i32(),
            "rowCount": r.i32(), "colCount": r.i32()}


def _cb(r):
    return {"name": r.string(), "byteSize": r.i32(), "params": r.vec(lambda: _param(r))}


def _variant(r):
    v = {"targetRenderer": r.i32(), "targetLevel": r.i32()}
    v["kernels"] = r.vec(lambda: _kernel(r))
    v["constantBuffers"] = r.vec(lambda: _cb(r))
    v["resourcesResolved"] = r.b[r.p]
    r.p += 1
    r.align()
    return v


def read(b):
    r = Reader(b)
    cs = {"name": r.string(), "variants": r.vec(lambda: _variant(r))}
    cs["tail"] = bytes(b[r.p:])        # anything after variants (expected empty)
    return cs


def write(cs):
    w = Writer()

    def res(x):
        w.string(x["name"]); w.string(x["generatedName"])
        w.i32(x["bindPoint"]); w.i32(x["samplerBindPoint"]); w.i32(x["texDimension"])

    def kernel(k):
        w.string(k["name"])
        for key in ("cbs", "textures"):
            w.vec(k[key], res)
        w.vec(k["builtinSamplers"], lambda s: (w.i32(s[0]), w.i32(s[1])))
        for key in ("inBuffers", "outBuffers"):
            w.vec(k[key], res)
        w.i32(len(k["code"])); w.b += k["code"]; w.align()
        w.vec(k["threadGroupSize"], w.i32)

    def param(p):
        w.string(p["name"])
        for key in ("type", "offset", "arraySize", "rowCount", "colCount"):
            w.i32(p[key])

    def cb(c):
        w.string(c["name"]); w.i32(c["byteSize"]); w.vec(c["params"], param)

    def variant(v):
        w.i32(v["targetRenderer"]); w.i32(v["targetLevel"])
        w.vec(v["kernels"], kernel)
        w.vec(v["constantBuffers"], cb)
        w.b.append(v["resourcesResolved"]); w.align()

    w.string(cs["name"])
    w.vec(cs["variants"], variant)
    w.b += cs["tail"]
    return bytes(w.b)


if __name__ == "__main__":
    # Round-trip check: python3 tools/unityshader/computeshader.py <SerializedFile>...
    import os
    import sys
    sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
    from unityserialized import SerializedFile
    ok = bad = 0
    for path in sys.argv[1:]:
        f = SerializedFile(path)
        for o in f.find(72):
            b = bytes(f.payload(o))
            try:
                cs = read(b)
                same = write(cs) == b and not cs["tail"]
            except Exception as e:      # noqa: BLE001
                same = False
                print(f"{os.path.basename(path)} {o['path_id']}: {e}")
            ok += same
            bad += not same
            if same and len(sys.argv) == 2:
                print(cs["name"].decode(), [(v["targetRenderer"], len(v["kernels"])) for v in cs["variants"]])
    print(f"{ok} round-trip exactly, {bad} differ")

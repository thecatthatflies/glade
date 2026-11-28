#!/usr/bin/env python3
"""Add Metal kernels to the D3D11-only ComputeShader objects (class 72) of a Unity data file.

usage: addmetal_compute.py <SerializedFile in> <SerializedFile out>
       addmetal_compute.py --data <game _Data dir> <out dir>
         every data file (and Resources/*) with compute shaders; reads <out dir>/<file> when an
         earlier pass (addmetal.py) already wrote one, and writes the result there.

For each compute shader with a D3D11 variant (targetRenderer 2) and no Metal one (16):
  1. rebuild each kernel's stripped RDEF chunk from Unity's tables (constant buffers, textures,
     buffers) and the SHEX declarations (resource kinds, UAVs, strides),
  2. translate it to Metal with HLSLcc (tools/dxbc2metal) and check it with `xcrun metal`,
  3. append a Metal variant laid out like the Mac player's own compute shaders: MSL source text,
     a NUL, then the thread-group size as 3 x uint32; resources bound at the [[buffer(n)]],
     [[texture(n)]] and [[sampler(n)]] slots HLSLcc chose; constant buffers with Metal offsets.
Kernels that fail to translate keep only their D3D11 code (reported; the file still converts).
"""
import json
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))
import computeshader as C  # noqa: E402
import rdef  # noqa: E402
import shexdecl  # noqa: E402
from subprogram import ConstantBuffer, Resource, Var, inline_sampler_name  # noqa: E402
from unityserialized import SerializedFile  # noqa: E402

DXBC2METAL = os.path.join(os.path.dirname(HERE), "dxbc2metal", "dxbc2metal")
D3D11, METAL = 2, 16

# D3D_SHADER_INPUT_TYPE
SIT_TEXTURE, SIT_SAMPLER, SIT_UAV_RWTYPED, SIT_STRUCTURED = 2, 3, 4, 5
SIT_UAV_RWSTRUCTURED, SIT_BYTEADDRESS, SIT_UAV_RWBYTEADDRESS, SIT_UAV_RWSTRUCTURED_COUNTER = 6, 7, 8, 11
SIT_UAV_APPEND, SIT_UAV_CONSUME = 9, 10
RET_MIXED = 6
# D3D10_SB resource dimension -> D3D_SRV_DIMENSION / D3D_UAV_DIMENSION
SRV_DIM = {1: 1, 2: 2, 3: 4, 4: 6, 5: 8, 6: 9, 7: 3, 8: 5, 9: 7, 10: 10}
UAV_DIM = {1: 1, 2: 2, 3: 4, 5: 8, 7: 3, 8: 5}


def res(name, bind, sampler=-1, dim=-1):
    return {"name": name, "generatedName": b"<noninit>", "bindPoint": bind, "samplerBindPoint": sampler,
            "texDimension": dim}


def kernel_rdef(kernel, variant):
    """RDEF for one D3D11 kernel, from Unity's tables and the shader's own declarations."""
    decls = shexdecl.decls(kernel["code"])
    by_bind = lambda lst, n: next((r for r in lst if r["bindPoint"] == n), None)  # noqa: E731
    extra = []
    textures = {t["samplerBindPoint"]: t for t in kernel["textures"] if t["samplerBindPoint"] >= 0}
    for (reg, n), d in sorted(decls.items()):
        if reg == "s":
            t = textures.get(n)
            state = next((st for st, bp in kernel["builtinSamplers"] if bp == n), 0)
            name = "sampler" + t["name"].decode() if t else inline_sampler_name(state, n)
            extra.append((name, SIT_SAMPLER, 0, 0, 0, n, 1, 0))
        elif reg == "t":
            r = by_bind(kernel["textures"], n) or by_bind(kernel["inBuffers"], n)
            name = r["name"].decode() if r else f"t{n}"
            if d["op"] == "resource_structured":
                extra.append((name, SIT_STRUCTURED, RET_MIXED, 1, d["stride"], n, 1, 0))
            elif d["op"] == "resource_raw":
                extra.append((name, SIT_BYTEADDRESS, RET_MIXED, 11, 0, n, 1, 0))
            else:
                extra.append((name, SIT_TEXTURE, d["ret"], SRV_DIM.get(d["dim"], 4), 0xFFFFFFFF, n, 1, 0xC))
        elif reg == "u":
            r = by_bind(kernel["outBuffers"], n)
            name = r["name"].decode() if r else f"u{n}"
            if d["op"] == "uav_structured":
                typ = {"append": SIT_UAV_APPEND, "consume": SIT_UAV_CONSUME}.get(d.get("append"))
                typ = typ or (SIT_UAV_RWSTRUCTURED_COUNTER if d["counter"] else SIT_UAV_RWSTRUCTURED)
                extra.append((name, typ, RET_MIXED, 1, d["stride"], n, 1, 0))
            elif d["op"] == "uav_raw":
                extra.append((name, SIT_UAV_RWBYTEADDRESS, RET_MIXED, 1, 0, n, 1, 0))
            else:
                extra.append((name, SIT_UAV_RWTYPED, d["ret"], UAV_DIM.get(d["dim"], 4), 0xFFFFFFFF, n, 1, 0))

    class Sub:
        pass
    sub = Sub()
    cbs = {c["name"]: c for c in variant["constantBuffers"]}
    sub.cbuffers, sub.resources = [], []
    for cb in kernel["cbs"]:
        c = cbs.get(cb["name"])
        if not c:
            continue
        vars_ = [Var(p["name"].decode(), p["type"], p["rowCount"], p["colCount"], p["rowCount"] > 1,
                     p["arraySize"], p["offset"]) for p in c["params"]]
        sub.cbuffers.append(ConstantBuffer(c["name"].decode(), c["byteSize"], sorted(vars_, key=lambda v: v.offset)))
        sub.resources.append(Resource(c["name"].decode(), "cbuffer", cb["bindPoint"]))
    bind_info = [(e[0], e[4]) for e in extra if e[1] in (SIT_STRUCTURED, SIT_UAV_RWSTRUCTURED,
                                                          SIT_UAV_RWSTRUCTURED_COUNTER, SIT_UAV_APPEND,
                                                          SIT_UAV_CONSUME)]
    code = kernel["code"]
    return rdef.with_rdef(code, rdef.build_rdef(sub, rdef.shader_version_token(code), extra, bind_info))


def translate(dxbc, tmp):
    src = os.path.join(tmp, "k.dxbc")
    out = os.path.join(tmp, "k.metal")
    open(src, "wb").write(dxbc)
    p = subprocess.run([DXBC2METAL, src, out], capture_output=True, text=True)
    if p.returncode:
        raise RuntimeError(f"HLSLcc failed: {p.stderr.strip()[:300]}")
    msl = open(out).read()
    refl = json.load(open(out + ".json"))
    c = subprocess.run(["xcrun", "-sdk", "macosx", "metal", "-c", out, "-o", os.path.join(tmp, "k.air")],
                       capture_output=True, text=True)
    if c.returncode:
        raise RuntimeError(f"Metal compile failed: {c.stderr.strip()[:300]}")
    return msl, refl


def metal_kernel(kernel, variant, msl, refl):
    tex = {t["name"]: t for t in refl["textures"]}
    buf = {b["name"]: b for b in refl["buffers"]}
    slot = lambda name: (buf.get(name) or tex.get(name) or {}).get("index", -1)  # noqa: E731
    k = {"name": kernel["name"]}
    k["cbs"] = [res(b["name"].encode(), b["index"]) for b in refl["cbuffer_bindings"]]
    k["textures"] = []
    samplers = {}
    for t in kernel["textures"]:
        m = tex.get(t["name"].decode())
        if not m:
            continue
        own = m["sampler"] if t["samplerBindPoint"] >= 0 else -1
        k["textures"].append(res(t["name"], m["index"], own, t["texDimension"]))
        if t["samplerBindPoint"] < 0 and m["sampler"] >= 0:
            samplers.setdefault("builtin", m["sampler"])
    k["builtinSamplers"] = [(s, samplers.get("builtin", b)) for s, b in kernel["builtinSamplers"]]
    k["inBuffers"] = [res(r["name"], slot(r["name"].decode())) for r in kernel["inBuffers"]]
    k["outBuffers"] = [res(r["name"], slot(r["name"].decode())) for r in kernel["outBuffers"]]
    tg = (kernel["threadGroupSize"] + [1, 1, 1])[:3]
    k["code"] = msl.encode() + b"\0" + struct.pack("<3I", *tg)
    k["threadGroupSize"] = list(kernel["threadGroupSize"])
    return k


def metal_cbuffers(variant, refls):
    """Constant buffers as the Metal code lays them out (HLSLcc may repack), with Unity's types."""
    unity = {c["name"].decode(): c for c in variant["constantBuffers"]}
    out = {}
    for refl in refls:
        for cb in refl["cbuffers"]:
            if cb["name"] in out:
                continue
            src = unity.get(cb["name"]) or unity.get("$" + cb["name"])
            types = {p["name"].decode(): p["type"] for p in src["params"]} if src else {}
            params = [{"name": v["name"].encode(), "type": types.get(v["name"], 0), "offset": v["offset"],
                       "arraySize": v["array"], "rowCount": v["rows"], "colCount": v["cols"]}
                      for v in cb["vars"] if not v["name"].startswith(rdef.PAD_PREFIX)]
            out[cb["name"]] = {"name": cb["name"].encode(), "byteSize": cb["size"], "params": params}
    return list(out.values())


def convert(cs, report):
    if any(v["targetRenderer"] == METAL for v in cs["variants"]):
        return False
    d3d = next((v for v in cs["variants"] if v["targetRenderer"] == D3D11), None)
    if not d3d:
        return False
    kernels, refls = [], []
    with tempfile.TemporaryDirectory() as tmp:
        for k in d3d["kernels"]:
            try:
                msl, refl = translate(kernel_rdef(k, d3d), tmp)
            except Exception as e:  # noqa: BLE001
                report.append(f"{cs['name'].decode()}.{k['name'].decode()}: {e}")
                continue
            kernels.append(metal_kernel(k, d3d, msl, refl))
            refls.append(refl)
    if not kernels:
        return False
    cs["variants"].append({"targetRenderer": METAL, "targetLevel": 0, "kernels": kernels,
                           "constantBuffers": metal_cbuffers(d3d, refls),
                           "resourcesResolved": d3d["resourcesResolved"]})
    report.append(f"{cs['name'].decode()}: {len(kernels)}/{len(d3d['kernels'])} kernels")
    return True


def has_compute(path):
    from convert_data import class_ids   # reads only the file's header
    return 72 in (class_ids(path) or ())


def convert_folder(data, out):
    names = sorted(os.listdir(data))
    names += [f"Resources/{n}" for n in sorted(os.listdir(os.path.join(data, "Resources")))] \
        if os.path.isdir(os.path.join(data, "Resources")) else []
    for rel in names:
        src = os.path.join(data, rel)
        if not os.path.isfile(src) or rel.endswith((".resS", ".resource")):
            continue
        done = os.path.join(out, rel)
        if os.path.isfile(done):
            src = done
        if not has_compute(src):
            continue
        os.makedirs(os.path.dirname(done), exist_ok=True)
        if convert_file(src, done + ".tmp"):
            os.replace(done + ".tmp", done)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--data":
        return convert_folder(sys.argv[2], sys.argv[3])
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    convert_file(sys.argv[1], sys.argv[2])


def convert_file(src, dst):
    f = SerializedFile(src)
    repl, report = {}, []
    for o in f.find(72):
        cs = C.read(bytes(f.payload(o)))
        if convert(cs, report):
            repl[o["path_id"]] = C.write(cs)
    for line in report:
        print(f"  {line}")
    if repl:
        f.save(dst, repl)
    print(f"{os.path.basename(src)}: {len(repl)} compute shader(s) given Metal kernels")
    return bool(repl)


if __name__ == "__main__":
    main()

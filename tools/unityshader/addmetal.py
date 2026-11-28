#!/usr/bin/env python3
"""Add Metal programs to every Shader in a Unity 2018.4 data file, next to its D3D11 ones.

For each Shader (class 48): every D3D11 vertex/pixel subprogram (GPU program types 15-18)
is converted once (rebuilt RDEF -> HLSLcc -> Metal source + reflection), packed into a
Metal (platform 14) blob section in the Mac player's format, and matching SerializedSubProgram
entries (GPU types 23 = Metal VS, 24 = Metal FS) are added to m_ParsedForm.
Geometry/hull/domain programs are skipped (Metal has none).

usage: addmetal.py <in data file> <out data file> [--workers N]
"""
import argparse
import json
import re
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)
import extract_dxbc  # noqa: E402
from parsedform import parse_shader  # noqa: E402
from parsedform_write import write_shader  # noqa: E402
from rdef import PAD_PREFIX, build_rdef, shader_version_token, with_rdef  # noqa: E402
from shexdecl import decls  # noqa: E402
from subprogram import parse_entry  # noqa: E402
from unityserialized import SerializedFile  # noqa: E402

DXBC2METAL = os.path.join(os.path.dirname(HERE), "dxbc2metal", "dxbc2metal")
PLATFORM_D3D11, PLATFORM_METAL = 4, 14
METAL_TYPE = {15: 23, 16: 23, 17: 24, 18: 24}          # D3D11 VS/PS SM4/5 -> Metal VS/FS
SEMANTIC_OF_SOURCE = {0: "POSITION0", 1: "NORMAL0", 2: "TANGENT0", 3: "COLOR0"}
UNITY_TYPE = {3: 0, 2: 1, 1: 2, 19: 1}                  # SHADER_VARIABLE_TYPE -> Unity param type


def lz4_literal_block(data):
    """A valid LZ4 block holding `data` as one literal run (no compression; always decodable)."""
    n = len(data)
    out = bytearray([min(n, 15) << 4])
    if n >= 15:
        r = n - 15
        while r >= 255:
            out.append(255); r -= 255
        out.append(r)
    return bytes(out) + data


def metal_code(src):
    header = struct.pack("<IIII", 0xF00DCAFE, 36, 2, 48) + b"\0" * 20 + b"xlatMtlMain\0"
    return header + src.encode("utf-8")


def pstr(s):
    e = s.encode()
    return struct.pack("<i", len(e)) + e + b"\0" * ((-len(e)) % 4)


def convert_entry(dxbc_entry_bytes):
    """D3D blob entry -> (metal source, reflection dict) or None."""
    sub = dxbc_entry_bytes
    ver = shader_version_token(sub.dxbc)
    # Structured buffers need their element size (RESOURCE_BIND_INFO) or HLSLcc guesses one.
    dcl = decls(sub.dxbc)
    bind_info = [(r.name, dcl[("t", r.bind_point)]["stride"]) for r in sub.resources
                 if r.kind == "buffer" and dcl.get(("t", r.bind_point), {}).get("stride")]
    returns = {reg: d["ret"] for (kind, reg), d in dcl.items() if kind == "t" and d["op"] == "resource" and d["ret"]}
    patched = with_rdef(sub.dxbc, build_rdef(sub, ver, bind_info=bind_info, texture_returns=returns))
    with tempfile.TemporaryDirectory() as d:
        i, o = os.path.join(d, "s.dxbc"), os.path.join(d, "s.metal")
        open(i, "wb").write(patched)
        r = subprocess.run([DXBC2METAL, i, o], capture_output=True)
        if r.returncode != 0:
            return None
        src, refl = open(o).read(), json.load(open(o + ".json"))
    # Texture dimensions as Unity's own reflection has them (TextureDimension); HLSLcc's numbering
    # differs for arrays (it reports a 2D array as 6, Unity's cube array).
    dims = {r.name: r.dimension for r in sub.resources if r.kind == "texture"}
    for t in refl["textures"]:
        if t["name"] in dims:
            t["dim"] = dims[t["name"]]
    for cb in refl["cbuffers"]:       # padding (rdef.padded) is only for the struct layout
        cb["vars"] = [v for v in cb["vars"] if not v["name"].startswith(PAD_PREFIX)]
    # Standalone samplers (Unity's inline sampler states, kind 4) have no reflection callback: find
    # the Metal slot HLSLcc gave each one in the source, and keep its packed sampler state.
    slots = {m.group(1): int(m.group(2)) for m in re.finditer(r"sampler\s+(\w+)\s*\[\[\s*sampler\s*\((\d+)\)\s*\]\]", src)}
    refl["samplers"] = [{"name": r.name, "index": slots[r.name], "state": r.dimension, "d3d": r.bind_point}
                        for r in sub.resources if r.kind == "sampler" and r.name in slots]
    return src, refl


def metal_blob_entry(d3d_raw, program_type, src, refl, channels, source_map):
    """Metal subprogram in blob format (same grammar subprogram.py reads)."""
    # header: version, type, 4 stats copied from the D3D entry, keywords copied
    out = bytearray(struct.pack("<ii", 201802150, program_type)) + d3d_raw[8:24]
    p = 24
    nk = struct.unpack_from("<i", d3d_raw, p)[0]; p += 4
    kw_start = p - 4
    for _ in range(nk):
        n = struct.unpack_from("<i", d3d_raw, p)[0]; p = (p + 4 + n + 3) & ~3
    out += d3d_raw[kw_start:p]
    code = metal_code(src)
    out += struct.pack("<i", len(code)) + code + b"\0" * ((-len(code)) % 4)
    out += struct.pack("<i", source_map) + struct.pack("<i", len(channels))
    for s, t in channels:
        out += struct.pack("<ii", s, t)
    cbs = refl["cbuffers"]
    out += struct.pack("<i", len(cbs) + 1) + pstr("") + struct.pack("<iii", 0, 0, 0)   # placeholder buffer
    for cb in cbs:
        out += pstr(cb["name"]) + struct.pack("<ii", cb["size"], len(cb["vars"]))
        for v in cb["vars"]:
            out += pstr(v["name"]) + struct.pack("<iiiiii", UNITY_TYPE.get(v["type"], 0), v["rows"], v["cols"],
                                                 int(v["matrix"]), v["array"], v["offset"])
        out += struct.pack("<i", 0)
    res = []
    for t in refl["textures"]:
        if not t["uav"]:
            res.append(pstr(t["name"]) + struct.pack("<iiii", 0, t["index"], t["sampler"], (t["dim"] << 1) | int(t["multisampled"])))
    for b in refl["cbuffer_bindings"]:
        res.append(pstr(b["name"]) + struct.pack("<iii", 1, b["index"], 0))
    for b in refl["buffers"]:
        if not b["uav"]:
            res.append(pstr(b["name"]) + struct.pack("<iii", 2, b["index"], 0))
    for smp in refl.get("samplers", []):
        res.append(pstr(smp["name"]) + struct.pack("<iii", 4, smp["index"], smp["state"]))
    out += struct.pack("<i", len(res)) + b"".join(res)
    return bytes(out)


def name_index(pass_, name):
    for n, i in pass_["nameIndices"]:
        if n == name:
            return i
    i = max([i for _, i in pass_["nameIndices"]] + [-1]) + 1
    pass_["nameIndices"].append((name, i))
    return i


def metal_sub_program(d3d_sp, pass_, blob_index, refl):
    sp = dict(d3d_sp)
    sp["blobIndex"] = blob_index
    sp["gpuProgramType"] = METAL_TYPE[d3d_sp["gpuProgramType"]]
    attr = {i["name"]: i["index"] for i in refl["inputs"]}
    chans = []
    for src, _tgt in d3d_sp["channels"]:
        sem = SEMANTIC_OF_SOURCE.get(src, f"TEXCOORD{src - 4}" if 4 <= src <= 11 else None)
        if sem in attr:
            chans.append((src, 13 + attr[sem]))
    sp["channels"] = chans
    # The engine treats every sourceMap bit as a vertex input the program reads and looks up its
    # Metal attribute; a channel HLSLcc dropped (unused input) would get attribute -1, which
    # Metal rejects. Keep exactly the channels that have an attribute.
    sp["sourceMap"] = sum(1 << src for src, _ in chans)
    sp["vectorParams"], sp["matrixParams"], sp["structs"] = [], [], None
    sp.pop("structs")
    ni = lambda n: name_index(pass_, n)  # noqa: E731
    sp["constantBuffers"] = []
    for cb in refl["cbuffers"]:
        vecs, mats = [], []
        for v in cb["vars"]:
            t = UNITY_TYPE.get(v["type"], 0)
            if v["matrix"]:
                mats.append({"nameIndex": ni(v["name"]), "index": v["offset"], "arraySize": v["array"], "type": t, "rows": v["rows"]})
            else:
                vecs.append({"nameIndex": ni(v["name"]), "index": v["offset"], "arraySize": v["array"], "type": t, "dim": v["cols"]})
        sp["constantBuffers"].append({"nameIndex": ni(cb["name"]), "matrices": mats, "vectors": vecs, "structs": [], "size": cb["size"]})
    sp["constantBufferBindings"] = [{"nameIndex": ni(b["name"]), "index": b["index"]} for b in refl["cbuffer_bindings"]]
    sp["textureParams"] = [{"nameIndex": ni(t["name"]), "index": t["index"], "samplerIndex": t["sampler"],
                            "multiSampled": int(t["multisampled"]), "dim": t["dim"]} for t in refl["textures"] if not t["uav"]]
    sp["bufferParams"] = [{"nameIndex": ni(b["name"]), "index": b["index"]} for b in refl["buffers"] if not b["uav"]]
    sp["uavParams"] = [{"nameIndex": ni(u["name"]), "index": u["index"], "originalIndex": u["index"]}
                       for u in refl["buffers"] + refl["textures"] if u["uav"]]
    # Inline sampler states, now at their Metal slots (the engine binds these itself).
    sp["samplers"] = [{"sampler": smp["state"] & 0xFFFFFFFF, "bindPoint": smp["index"]} for smp in refl.get("samplers", [])]
    sp.pop("_span", None)
    return sp, chans


def add_metal(sh, b, workers):
    if PLATFORM_METAL in sh["platforms"] or PLATFORM_D3D11 not in sh["platforms"]:
        return None, {}
    i = sh["platforms"].index(PLATFORM_D3D11)
    bs, _ = sh["_blob"]
    start = bs + sh["offsets"][i]
    d3d_blob = extract_dxbc.lz4_block(b, start, sh["compressedLengths"][i])
    n = struct.unpack_from("<I", d3d_blob, 0)[0]
    table = [struct.unpack_from("<II", d3d_blob, 4 + 8 * k) for k in range(n)]
    # Which D3D entries are used by VS/PS subprograms
    wanted = sorted({sp["blobIndex"] for ss in sh["subShaders"] for p in ss["passes"]
                     for k in ("progVertex", "progFragment") for sp in p[k]["subPrograms"] if sp["gpuProgramType"] in METAL_TYPE})

    def conv(idx):
        off, ln = table[idx]
        try:
            entry = parse_entry(d3d_blob, off, ln)
        except Exception:
            return idx, None
        return idx, convert_entry(entry)
    with ThreadPoolExecutor(max(1, workers)) as ex:
        converted = dict(ex.map(conv, wanted))
    stats = {"converted": sum(1 for v in converted.values() if v), "failed": sum(1 for v in converted.values() if not v)}
    metal_entries, metal_index = [], {}
    for ss in sh["subShaders"]:
        for p in ss["passes"]:
            for k in ("progVertex", "progFragment"):
                new = []
                for sp in p[k]["subPrograms"]:
                    if sp["gpuProgramType"] not in METAL_TYPE or not converted.get(sp["blobIndex"]):
                        continue
                    src, refl = converted[sp["blobIndex"]]
                    msp, chans = metal_sub_program(sp, p, 0, refl)
                    key = (sp["blobIndex"], msp["gpuProgramType"])
                    if key not in metal_index:
                        off, ln = table[sp["blobIndex"]]
                        metal_index[key] = len(metal_entries)
                        metal_entries.append(metal_blob_entry(d3d_blob[off:off + ln], msp["gpuProgramType"], src, refl,
                                                              chans, msp["sourceMap"]))
                    msp["blobIndex"] = metal_index[key]
                    new.append(msp)
                p[k]["subPrograms"] = p[k]["subPrograms"] + new
    if not metal_entries:
        return None, stats
    # Metal blob: count, (offset, length) table, 4-aligned entries
    hdr = 4 + 8 * len(metal_entries)
    body, offs = bytearray(), []
    for e in metal_entries:
        while (hdr + len(body)) % 4:
            body.append(0)
        offs.append((hdr + len(body), len(e)))
        body += e
    raw = struct.pack("<I", len(metal_entries)) + b"".join(struct.pack("<II", o, l) for o, l in offs) + bytes(body)
    comp = lz4_literal_block(raw)
    old_blob = b[sh["_blob"][0]:sh["_blob"][1]]
    sh["platforms"] = sh["platforms"] + [PLATFORM_METAL]
    sh["offsets"] = sh["offsets"] + [len(old_blob)]
    sh["compressedLengths"] = sh["compressedLengths"] + [len(comp)]
    sh["decompressedLengths"] = sh["decompressedLengths"] + [len(raw)]
    stats["metal_programs"] = len(metal_entries)
    return write_shader(sh, old_blob + comp), stats


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--workers", type=int, default=2)
    a = ap.parse_args()
    f = SerializedFile(a.src)
    repl, total = {}, {"shaders": 0, "converted": 0, "failed": 0, "metal_programs": 0}
    for o in f.find(48):
        b = f.payload(o)
        sh = parse_shader(b)
        new, st = add_metal(sh, b, a.workers)
        total["shaders"] += 1
        for k in ("converted", "failed", "metal_programs"):
            total[k] += st.get(k, 0)
        if new:
            repl[o["path_id"]] = new
    f.save(a.dst, repl)
    print(f"{os.path.basename(a.src)}: {total}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Convert the D3D11 shaders in a Unity 2018.4 data file to Metal and check each one with
Apple's Metal compiler.

usage: python3 -m tools.unityshader.convert <data file> <out dir> [--max-blocks N]

For each Shader blob: parse every subprogram, rebuild its RDEF chunk, translate the patched
DXBC with HLSLcc (tools/dxbc2metal), then compile the .metal with `xcrun metal`.
Writes <out dir>/report.json with per-subprogram results.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import extract_dxbc  # noqa: E402  (LZ4 block decoder + blob scan)
from unityshader.rdef import build_rdef, shader_version_token, with_rdef  # noqa: E402
from unityshader.subprogram import parse_blob  # noqa: E402

DXBC2METAL = os.path.join(os.path.dirname(HERE), "dxbc2metal", "dxbc2metal")
STAGES = {0: "ps", 1: "vs", 2: "gs", 3: "hs", 4: "ds", 5: "cs"}


def find_blobs(data, max_blocks):
    """(file offset, decompressed blob) for each Shader compressedBlob containing DXBC."""
    hits, i = [], data.find(b"DXBC")
    while i != -1:
        hits.append(i)
        i = data.find(b"DXBC", i + 4)
    found = []
    for h in hits:
        if any(s <= h < s + l for s, l, _ in found):
            continue
        for p in range(h, max(h - 200000, 4), -1):
            L = struct.unpack_from("<I", data, p - 4)[0]
            if L < h - p + 16 or L > 8 << 20 or p + L > len(data):
                continue
            out = extract_dxbc.lz4_block(data, p, L)
            if out and b"DXBC" in out:
                found.append((p, L, out))
                break
        if max_blocks and len(found) >= max_blocks:
            break
    return [(p, out) for p, _, out in found]


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    return r.returncode, (r.stderr or r.stdout).strip()


def convert_one(job):
    name, dxbc_path, out_dir = job
    metal = os.path.join(out_dir, name + ".metal")
    rc, msg = run([DXBC2METAL, dxbc_path, metal])
    if rc != 0:
        return name, "hlslcc_failed", msg[-400:] or f"exit {rc}"
    rc, msg = run(["xcrun", "-sdk", "macosx", "metal", "-c", metal, "-o", os.devnull])
    if rc != 0:
        errs = [l for l in msg.splitlines() if "error:" in l]
        return name, "metal_failed", "\n".join(errs[:3])
    if not KEEP_OK:  # successes can be regenerated; keep the file count (and indexing) down
        for p in (dxbc_path, metal):
            os.remove(p)
    return name, "ok", ""


KEEP_OK = False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("data")
    ap.add_argument("out")
    ap.add_argument("--max-blocks", type=int, default=0)
    ap.add_argument("--workers", type=int, default=2,
                    help="parallel HLSLcc + Metal compiles (keep low: the Metal compiler is heavy)")
    ap.add_argument("--keep-ok", action="store_true", help="keep .dxbc/.metal files that converted fine")
    a = ap.parse_args()
    global KEEP_OK
    KEEP_OK = a.keep_ok
    os.makedirs(a.out, exist_ok=True)
    data = open(a.data, "rb").read()
    blobs = find_blobs(data, a.max_blocks)
    jobs, results = [], {}
    for bi, (pos, blob) in enumerate(blobs):
        try:
            subs = parse_blob(blob)
        except ValueError as e:
            results[f"b{bi:03d}"] = ("blob_layout_unknown", f"file offset {pos}: {e}")
            continue
        for si, sub in subs:
            name = f"b{bi:03d}_s{si:04d}"
            if isinstance(sub, Exception):
                results[name] = ("parse_failed", str(sub))
                continue
            ver = shader_version_token(sub.dxbc)
            name += "_" + STAGES.get(ver >> 16, "x")
            patched = with_rdef(sub.dxbc, build_rdef(sub, ver))
            path = os.path.join(a.out, name + ".dxbc")
            open(path, "wb").write(patched)
            jobs.append((name, path, a.out))
    with ThreadPoolExecutor(max(1, a.workers)) as ex:
        for name, status, msg in ex.map(convert_one, jobs):
            results[name] = (status, msg)
    counts = {}
    for status, _ in results.values():
        counts[status] = counts.get(status, 0) + 1
    report = {"data": a.data, "blocks": len(blobs), "subprograms": len(results), "counts": counts,
              "results": {k: {"status": s, "message": m} for k, (s, m) in sorted(results.items())}}
    json.dump(report, open(os.path.join(a.out, "report.json"), "w"), indent=1)
    print(f"{len(blobs)} shader blobs, {len(results)} subprograms: {counts}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Summarise convert.py reports: totals, and the most common failures with an example each.
usage: summarise.py <out dir>   (writes <out dir>/summary.json too)"""
import collections
import glob
import json
import os
import sys

out = sys.argv[1]
totals, fails, examples = collections.Counter(), collections.Counter(), {}
files = subs = 0
for p in sorted(glob.glob(os.path.join(out, "*", "report.json"))):
    r = json.load(open(p))
    files += 1
    subs += r["subprograms"]
    totals.update(r["counts"])
    for k, v in r["results"].items():
        if v["status"] != "ok":
            msg = v["message"].split("error:")[-1].strip()[:100] if v["message"] else ""
            key = f'{v["status"]}: {msg}'
            fails[key] += 1
            examples.setdefault(key, os.path.basename(os.path.dirname(p)) + ":" + k)
crashes = [os.path.basename(p)[:-4] for p in glob.glob(os.path.join(out, "*.log"))
           if "Traceback" in open(p, errors="replace").read()]
print(f"files {files}, subprograms {subs}: {dict(totals)}")
if crashes:
    print(f"converter crashed on {len(crashes)} files, e.g. {crashes[:3]}")
for k, c in fails.most_common(12):
    print(f"  {c:5d}  {k}   (e.g. {examples[k]})")
json.dump({"files": files, "subprograms": subs, "counts": totals, "crashed_files": crashes,
           "failures": [{"count": c, "kind": k, "example": examples[k]} for k, c in fails.most_common()]},
          open(os.path.join(out, "summary.json"), "w"), indent=1)

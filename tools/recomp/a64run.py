#!/usr/bin/env python3
"""Lifted UnityPlayer code on arm64 (roadmap step 5, stage 4): links unityrun.py's lifted C, built
for arm64, with the x86 image loader and import thunks (a64/), and runs a64/bn_test.c: n! through
Unity's own OpenSSL bignum code, checked against Python.

The chunk objects come from tools/recomp/cross/build.sh with TARGET=arm64-apple-macos11 (on another
machine: --remote user@host:dir fetches them), or are compiled here when missing.

usage: tools/recomp/a64run.py [--remote HOST:OBJDIR] [--ssh "ssh options"] [--n N]
       tools/recomp/a64run.py --host [--run PLAYER ARGS...]   the arm64 player (a64/host.c) in the test app
out:   build/recomp/a64/ (generated from the game: git-ignored)
"""
import argparse
import concurrent.futures
import glob
import math
import os
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SRC = os.path.join(ROOT, "build/recomp/unityrun")
OUT = os.path.join(ROOT, "build/recomp/a64")
UNITY = os.path.join(ROOT, "build/WotW-test.app/Contents/Frameworks/UnityPlayer.dylib")
CFLAGS = ["-arch", "arm64", "-O1", "-w", "-ffp-contract=off", "-DRT_TSO", f"-I{os.path.join(HERE, 'rt')}", f"-I{os.path.join(HERE, 'a64')}"]


def symbol(name):
    for line in subprocess.run(["nm", UNITY], capture_output=True, text=True, check=True).stdout.splitlines():
        p = line.split()
        if len(p) == 3 and p[2] == name:
            return p[0].lstrip("0") or "0"
    raise SystemExit(f"{name} not in UnityPlayer.dylib")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--remote", help="user@host:objdir with arm64 chunk objects")
    ap.add_argument("--ssh", default="ssh")
    ap.add_argument("--n", type=int, default=50)
    ap.add_argument("--host", action="store_true", help="build the player host (a64/host.c) into the test app instead of the bignum test")
    ap.add_argument("--run", nargs=argparse.REMAINDER, help="with --host: run it with these player arguments")
    ap.add_argument("--extra-remote", help="user@host:objdir with objects of build/recomp/a64/extra (functions the lifter takes now that\n"
                                          "the unityrun build didn't: a second table)")
    a = ap.parse_args()
    obj = os.path.join(OUT, "obj")
    os.makedirs(obj, exist_ok=True)
    if a.remote:
        subprocess.run(["rsync", "-az", "-e", a.ssh, a.remote.rstrip("/") + "/", obj + "/"], check=True)
    chunks = sorted(glob.glob(os.path.join(SRC, "lifted_[0-9]*.c")))
    todo = [c for c in chunks if not os.path.exists(os.path.join(obj, os.path.basename(c) + ".o"))]
    rt, a64 = os.path.join(HERE, "rt"), os.path.join(HERE, "a64")
    srcs = [(c, os.path.join(obj, os.path.basename(c) + ".o")) for c in todo]
    srcs += [(os.path.join(SRC, "lifted_table.c"), os.path.join(OUT, "lifted_table.o"))]
    srcs += [(os.path.join(d, f), os.path.join(OUT, f + ".o")) for d, f in
             [(rt, "rt_arm64.c"), (a64, "xload.c"), (a64, "thunk.c"), (a64, "a64call.S"), (a64, "reverse.c"),
              (a64, "tramp.S"), (a64, "marshal.c"), (a64, "objc.c"), (a64, "unwind.c"), (a64, "host.c" if a.host else "bn_test.c")]]
    if todo:
        print(f"compiling {len(todo)} chunks here", flush=True)

    def cc(pair):
        subprocess.run(["nice", "-n", "15", "clang", *CFLAGS, "-c", pair[0], "-o", pair[1]], check=True)
    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) - 4)) as ex:
        list(ex.map(cc, srcs))
    exe = os.path.join(OUT, "bn_test")
    objs = [os.path.join(obj, os.path.basename(c) + ".o") for c in chunks] + [o for _, o in srcs[len(todo):]]
    extra = os.path.join(OUT, "extra")
    if a.extra_remote:
        xobj = os.path.join(OUT, "xobj")
        os.makedirs(xobj, exist_ok=True)
        subprocess.run(["rsync", "-az", "-e", a.ssh, a.extra_remote.rstrip("/") + "/", xobj + "/"], check=True)
        cc((os.path.join(extra, "extra_table.c"), os.path.join(OUT, "extra_table.o")))
        objs += sorted(glob.glob(os.path.join(xobj, "*.o"))) + [os.path.join(OUT, "extra_table.o")]
    link = []
    if a.host:
        exe = os.path.join(os.path.dirname(UNITY), "..", "MacOS", "UnityPlayer-arm64")
        # The bridge (unityrun.py bridge/GameAssembly.dylib --prefix b --slide br_slide --out
        # build/recomp/bridgerun) and GameAssembly.dll (patchrun.py --all --prefix g --slide ga_slide
        # --out build/recomp/garun), when their arm64 objects are in build/recomp/a64/{bobj,gobj}.
        for name, run in (("b", "bridgerun"), ("g", "garun")):
            odir = os.path.join(OUT, f"{name}obj")
            if glob.glob(os.path.join(odir, "*.o")):
                table = (os.path.join(ROOT, "build/recomp", run, "lifted_table.c"), os.path.join(OUT, f"{name}_table.o"))
                cc(table)
                objs += sorted(glob.glob(os.path.join(odir, "*.o"))) + [table[1]]
                print(f"linking {run}", flush=True)
        if not a.extra_remote:                                   # more of UnityPlayer (a64extra.py --name extra)
            objs += sorted(glob.glob(os.path.join(OUT, "extra", "*.o")))
        bx = sorted(glob.glob(os.path.join(OUT, "bx", "*.o")))   # more of the bridge (a64extra.py --name bx)
        if bx and glob.glob(os.path.join(OUT, "bobj", "*.o")):
            objs += bx
        ak = sorted(glob.glob(os.path.join(ROOT, "build/recomp/ak/obj", "*.o")))   # Wwise's DLLs (akrun.py)
        if ak:
            objs += ak
            print(f"linking {len(ak)} objects of Wwise's DLLs", flush=True)
        gx = sorted(glob.glob(os.path.join(OUT, "gx", "*.o")))   # GameAssembly.dll's leaf functions (peextra.py)
        if gx:
            objs += gx
            print(f"linking {len(gx)} objects of leaf functions", flush=True)
        # A big main thread stack: the main guest stack lives on it (host.c).
        link += ["-Wl,-stack_size,0x20000000"]
    weak = [f"-Wl,-U,_{n}_{k}" for n in ("extra", "extra2", "extra3", "extra4", "bx") for k in ("table", "count")]   # tables a64extra.py may add
    weak += [f"-Wl,-U,_{n}_lifted_{k}" for n in ("b", "g", "gx") for k in ("table", "count")]
    weak += ["-Wl,-U,_ak_images", "-Wl,-U,_ak_image_count"]
    subprocess.run(["clang", "-arch", "arm64", *objs, "-lobjc", "-framework", "Foundation", *weak, *link, "-o", exe], check=True)
    if a.host:
        print(f"built {os.path.normpath(exe)}")
        if a.run is not None:
            raise SystemExit(subprocess.run([exe, *a.run]).returncode)
        return
    args = [UNITY, str(a.n)] + [symbol(s) for s in ("_BN_new", "_BN_set_word", "_BN_mul_word", "_BN_bn2dec")]
    r = subprocess.run([exe, *args], capture_output=True, text=True)
    print(r.stderr.strip())
    got = r.stdout.strip()
    want = str(math.factorial(a.n))
    print(f"{a.n}! = {got}")
    print("matches python" if got == want else f"WRONG (python: {want})")
    raise SystemExit(0 if got == want else 1)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Generate bridge/typed_icalls.c: exact Windows->Mac thunks for engine icalls whose
signatures involve float/double (the generic thunks only move integer registers).

Signatures come from Il2CppDumper's dump.cs (extern methods). Icall names are
"Namespace.Class::Method" (nested classes joined with '/'), which is how Unity registers them.
Instance methods get an implicit `this` pointer first. ref/out/in, classes, strings, arrays,
pointers, enums and bool/ints are integer-class; float -> float, double -> double.
Value structs passed or returned by value are listed as unsupported (reported, not bridged).

Only names in the icall list (what Unity actually registers; capture it with
GLADE_ICALL_LOG=<file> when running the player) are generated. Il2CppDumper does not mark
icalls as extern, so every method in the dump is a candidate signature.

usage: gen_typed_icalls.py <dump.cs> <icall names file> <out.c>
       gen_typed_icalls.py <icall signatures file> <out.c>   (GLADE_ICALL_SIGS output; what the
       installer uses, no decompiler needed)
"""
import re
import sys

PRIMS_INT = {"bool": "uint8_t", "byte": "uint8_t", "sbyte": "int8_t", "short": "int16_t", "ushort": "uint16_t",
             "int": "int32_t", "uint": "uint32_t", "long": "int64_t", "ulong": "uint64_t", "char": "uint16_t",
             "IntPtr": "intptr_t", "UIntPtr": "uintptr_t"}
FP = {"float": "float", "double": "double"}


KIND_C = {"I": ("void *", "I"), "F": ("float", "F"), "D": ("double", "F"), "S": (None, "S"), "V": ("void", "V")}


def from_sigs(sigs_path):
    """Entries from the bridge's own signature dump (GLADE_ICALL_SIGS): no decompiler needed."""
    entries, unsupported = [], []
    for line in open(sigs_path):
        parts = line.rstrip("\n").split("\t")
        if len(parts) != 4:
            continue
        name, static, ret, params = parts
        args = [] if static == "1" else [("void *", "I")]
        args += [KIND_C[k] for k in params.split(",") if k]
        rc, rk = KIND_C[ret]
        if rk == "S" or any(k == "S" for _, k in args):
            unsupported.append(name)
        elif rk == "F" or any(k == "F" for _, k in args):
            entries.append((name, rc, [c for c, _ in args]))
    return entries, unsupported


def main():
    if len(sys.argv) == 3:                     # gen_typed_icalls.py <signatures file> <out.c>
        entries, unsupported = from_sigs(sys.argv[1])
        write(entries, unsupported, sys.argv[2], "the bridge's icall signature dump")
        return
    src, names_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    wanted = set(l.strip() for l in open(names_path) if l.strip())
    lines = open(src, encoding="utf-8", errors="replace").read().splitlines()
    structs, enums, classes = set(), set(), set()
    for l in lines:
        m = re.match(r"^\S.*?\b(struct|enum|class|interface) ([\w.<>`]+)", l)
        if m:
            {"struct": structs, "enum": enums}.get(m.group(1), classes).add(m.group(2).split(".")[-1].split("<")[0])
    structs -= classes          # a name that is also a class (Object, Type...) is passed as a pointer
    ns, cls = "", ""
    entries, unsupported = [], []
    seen = set()
    for l in lines:
        if l.startswith("// Namespace: "):
            ns = l[len("// Namespace: "):].strip()
            continue
        m = re.match(r"^[\w\s]*?\b(class|struct|interface|enum) ([\w.<>`,]+)", l)
        if m and not l.startswith("\t"):
            cls = m.group(2)
            continue
        if not l.startswith("\t") or "(" not in l or l.lstrip().startswith(("//", "[")):
            continue
        m = re.match(r"^\t([\w\s]*?)\b([\w.<>\[\],*`]+) (\w+)\((.*)\) \{ \}", l)
        if not m:
            continue
        mods, ret, meth, params = m.groups()
        is_static = "static" in mods
        name = f"{ns + '.' if ns else ''}{cls.replace('.', '/')}::{meth}"
        if name not in wanted or name in seen:
            continue
        seen.add(name)
        args = [] if is_static else [("void *", "I")]
        ok = True

        def ctype(t, is_ret=False):
            t = re.sub(r"\[(In|Out)\]\s*", "", t).strip()
            if t.startswith(("ref ", "out ", "in ")) or t.endswith("*") or t.endswith("[]"):
                return "void *", "I"
            if t in FP:
                return FP[t], "F"
            if t in PRIMS_INT:
                return PRIMS_INT[t], "I"
            base = t.split(".")[-1]
            if base in enums:
                return "int32_t", "I"
            if base in structs:
                return None, "S"
            return "void *", "I"      # classes, strings, delegates
        for p in [p.strip() for p in re.split(r",(?![^<]*>)", params) if p.strip()]:
            p = re.sub(r"\s*=\s*.*$", "", p)              # default values
            t = p.rsplit(" ", 1)[0] if " " in p else p
            c, k = ctype(t)
            if k == "S":
                ok = False
            args.append((c, k))
        rc, rk = ("void", "V") if ret == "void" else ctype(ret, True)
        if rk == "S":
            ok = False
        has_fp = rk == "F" or any(k == "F" for _, k in args)
        if not ok:
            unsupported.append(name)
        elif has_fp:
            entries.append((name, rc, [c for c, _ in args]))
    write(entries, unsupported, out_path, "Il2CppDumper's dump.cs")


def write(entries, unsupported, out_path, source):
    out = [f"// GENERATED by bridge/gen_typed_icalls.py from {source}. Do not edit.",
           "#include <stdint.h>", "#include <stddef.h>", "#define WINAPI __attribute__((ms_abi))",
           "typedef struct { const char *name; void *thunk; void **target; } typed_icall;", ""]
    for i, (name, rc, args) in enumerate(entries):
        plist = ", ".join(f"{c} a{j}" for j, c in enumerate(args)) or "void"
        types = ", ".join(args) or "void"
        call = ", ".join(f"a{j}" for j in range(len(args)))
        ret = "" if rc == "void" else "return "
        out.append(f"static void *tg{i}; // {name}")
        out.append(f"static WINAPI {rc} th{i}({plist}) {{ {ret}(({rc} (*)({types}))tg{i})({call}); }}")
    out.append("const typed_icall typed_icalls[] = {")
    out += [f'    {{"{n}", (void *)th{i}, &tg{i}}},' for i, (n, _, _) in enumerate(entries)]
    out.append("    {0}\n};")
    out.append("const char *const unsupported_icalls[] = {")
    out += [f'    "{n}",' for n in unsupported]
    out.append("    0\n};")
    open(out_path, "w").write("\n".join(out) + "\n")
    print(f"{len(entries)} typed float/double icall thunks, {len(unsupported)} icalls with by-value structs (not bridged)")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Lift x86-64 functions to C (static recompiler, roadmap step 5, stage 1).

Each function becomes `void f_<va>(cpu_t *c)` over tools/recomp/rt/recomp.h: registers live in
C locals (loaded from and stored back to the cpu struct), memory is accessed at the original
addresses, flags are recorded lazily and folded by the compiler.

This first stage handles the integer core and functions without calls. Anything else raises
Unsupported, and the function stays on the original code.

usage: tools/recomp/lift.py <dll> <va hex>...      prints C to stdout
"""
import re
import subprocess
import sys
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import fieldorder as fo  # noqa: E402


class Unsupported(Exception):
    pass


# ---- registers ---------------------------------------------------------------------------------
GPR = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + [f"r{i}" for i in range(8, 16)]
REGS = {}                                    # name -> (index, size in bytes, high byte)
for i, q in enumerate(GPR):
    REGS[q] = (i, 8, False)
    if i < 8:
        b = q[1:]                            # ax, cx, dx, bx, sp, bp, si, di
        REGS["e" + b] = (i, 4, False)
        REGS[b] = (i, 2, False)
        REGS[{"ax": "al", "cx": "cl", "dx": "dl", "bx": "bl"}.get(b, b + "l")] = (i, 1, False)
        if i < 4:
            REGS[b[0] + "h"] = (i, 1, True)
    else:
        REGS[q + "d"], REGS[q + "w"], REGS[q + "b"] = (i, 4, False), (i, 2, False), (i, 1, False)
SIZES = {"byte": 1, "word": 2, "dword": 4, "qword": 8}
MASK = {1: "0xffull", 2: "0xffffull", 4: "0xffffffffull", 8: "~0ull"}
CTYPE = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
STYPE = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
CONDS = {"o": "O", "no": "NO", "b": "B", "c": "B", "nae": "B", "ae": "AE", "nb": "AE", "nc": "AE",
         "e": "E", "z": "E", "ne": "NE", "nz": "NE", "be": "BE", "na": "BE", "a": "A", "nbe": "A",
         "s": "S", "ns": "NS", "p": "P", "pe": "P", "np": "NP", "po": "NP", "l": "L", "nge": "L",
         "ge": "GE", "nl": "GE", "le": "LE", "ng": "LE", "g": "G", "nle": "G"}


SPILL = " ".join(f"c->gpr[{i}] = r{i}_;" for i in range(16))
RELOAD = " ".join(f"r{i}_ = c->gpr[{i}];" for i in range(16))


def r(i):
    return f"r{i}_"


class Operand:
    def __init__(self, kind, size, **kw):
        self.kind, self.size = kind, size      # kind: reg, imm, mem
        self.__dict__.update(kw)


MEM = re.compile(r"^(?:(byte|word|dword|qword|xmmword) ptr )?(?:([a-z]s):)?\[(.*)\]$")


def parse_operand(text, next_va):
    t = text.strip()
    if t in REGS:
        i, sz, high = REGS[t]
        return Operand("reg", sz, reg=i, high=high)
    if re.fullmatch(r"-?0x[0-9a-f]+|-?\d+", t):
        return Operand("imm", 0, value=int(t, 0))
    m = MEM.match(t)
    if m:
        size = SIZES.get(m.group(1), 0) if m.group(1) != "xmmword" else 16
        if m.group(2) in ("fs", "gs"):
            raise Unsupported(f"segment {m.group(2)}")
        terms, disp = [], 0
        for part in re.split(r"\s*([+-])\s*", m.group(3)):
            terms.append(part)
        base = index = None
        scale, sign, rip = 1, 1, False
        for part in terms:
            if part == "+":
                sign = 1
            elif part == "-":
                sign = -1
            elif part == "rip":
                rip = True
            elif "*" in part:
                s, reg = part.split("*")
                index, scale = REGS[reg][0], int(s)
            elif part in REGS:
                if base is None:
                    base = REGS[part][0]
                else:
                    index = REGS[part][0]
            else:
                disp += sign * int(part, 0)
        if rip:
            return Operand("mem", size, addr=f"0x{(next_va + disp) & (2**64 - 1):x}ull")
        parts = []
        if base is not None:
            parts.append(r(base))
        if index is not None:
            parts.append(f"{r(index)} * {scale}" if scale != 1 else r(index))
        if disp:
            parts.append(f"0x{disp & (2**64 - 1):x}ull")
        return Operand("mem", size, addr=" + ".join(parts) or "0")
    raise Unsupported(f"operand {t!r}")


def read(op, size=None):
    """C expression for an operand's value, zero-extended to uint64_t."""
    size = size or op.size
    if op.kind == "imm":
        return f"0x{op.value & ((1 << ((size or 8) * 8)) - 1):x}ull"
    if op.kind == "reg":
        if op.high:
            return f"(({r(op.reg)} >> 8) & 0xff)"
        return r(op.reg) if size == 8 else f"({r(op.reg)} & {MASK[size]})"
    return f"(uint64_t)LD{size * 8}({op.addr})"


def write(op, value, size=None):
    size = size or op.size
    if op.kind == "reg":
        x = r(op.reg)
        if op.high:
            return f"{x} = ({x} & ~0xff00ull) | (((uint64_t)({value}) & 0xff) << 8);"
        if size == 8:
            return f"{x} = (uint64_t)({value});"
        if size == 4:
            return f"{x} = (uint32_t)({value});"           # 32-bit writes clear the upper half
        return f"{x} = ({x} & ~{MASK[size]}) | ((uint64_t)({value}) & {MASK[size]});"
    if op.kind == "mem":
        return f"ST{size * 8}({op.addr}, {value});"
    raise Unsupported("write to immediate")


def sext(expr, frm):
    return f"(uint64_t)(int64_t)({STYPE[frm]})({expr})"


def imm_for(op, size):
    """Immediates sign-extend to the operand size."""
    if op.kind == "imm":
        return f"0x{op.value & ((1 << (size * 8)) - 1):x}ull"
    return read(op, size)


# ---- instructions --------------------------------------------------------------------------
def flags(kind, a, b, res, size):
    return f"fk = {kind}; fa = {a}; fb = {b}; fr = {res}; fsz = {size};"


def lift_insn(va, mn, ops, next_va, labels):
    o = [parse_operand(x, next_va) for x in split_ops(ops)] if ops and not mn.startswith("nop") else []
    if mn == "rep stosb" or mn.startswith("rep ") or mn.startswith("lock "):
        raise Unsupported(mn)
    size = next((x.size for x in o if x.kind != "imm" and x.size), 8)

    def two():
        if len(o) != 2:
            raise Unsupported(f"{mn} with {len(o)} operands")
        return o[0], o[1]

    if mn in ("nop", "int3") or mn.startswith("nop"):
        return "" if mn != "int3" else "__builtin_trap();"
    if mn in ("mov", "movabs"):
        d, s = two()
        return write(d, imm_for(s, d.size) if s.kind == "imm" else read(s, d.size))
    if mn in ("movzx",):
        d, s = two()
        return write(d, read(s))
    if mn in ("movsx", "movsxd"):
        d, s = two()
        return write(d, sext(read(s), s.size))
    if mn == "lea":
        d, s = two()
        return write(d, f"({s.addr})")
    if mn in ("add", "sub", "and", "or", "xor", "cmp", "test", "adc", "sbb"):
        d, s = two()
        a, b = read(d), imm_for(s, d.size)
        if s.kind == "imm" and d.size == 8:
            b = f"0x{s.value & (2**64 - 1):x}ull"
        op = {"add": "+", "sub": "-", "and": "&", "or": "|", "xor": "^", "cmp": "-", "test": "&",
              "adc": "+", "sbb": "-"}[mn]
        if mn in ("adc", "sbb"):
            return (f"{{ uint64_t a_ = {a}, b_ = {b}, cf_ = CC_B; uint64_t r_ = (a_ {op} b_ {op} cf_) & {MASK[size]}; "
                    f"{write(d, 'r_') if mn else ''} fk = FK_CF; fa = a_; fr = r_; fsz = {size}; "
                    f"fb = {'(r_ < a_) || (cf_ && r_ == a_)' if mn == 'adc' else '(a_ < b_) || (cf_ && a_ == b_)'}; }}")
        if mn == "xor" and d.kind == "reg" and s.kind == "reg" and d.reg == s.reg and not d.high:
            return f"{write(d, '0')} {flags('FK_LOGIC', '0', '0', '0', size)}"
        kind = {"add": "FK_ADD", "sub": "FK_SUB", "cmp": "FK_SUB"}.get(mn, "FK_LOGIC")
        res = f"(({a} {op} {b}) & {MASK[size]})"
        code = f"{{ uint64_t a_ = {a}, b_ = {b}, r_ = (a_ {op} b_) & {MASK[size]}; "
        if mn not in ("cmp", "test"):
            code += write(d, "r_") + " "
        _ = res
        return code + flags(kind, "a_", "b_", "r_", size) + " }"
    if mn in ("inc", "dec", "neg", "not"):
        (d,) = o
        a = read(d)
        if mn == "not":
            return write(d, f"~{a}")
        expr = {"inc": "a_ + 1", "dec": "a_ - 1", "neg": "-a_"}[mn]
        kind = {"inc": "FK_INC", "dec": "FK_DEC", "neg": "FK_NEG"}[mn]
        keep_cf = "CC_B" if mn != "neg" else "0"
        return (f"{{ uint64_t cf_ = {keep_cf}, a_ = {a}, r_ = ({expr}) & {MASK[size]}; {write(d, 'r_')} "
                f"{flags(kind, 'a_', 'cf_', 'r_', size)} }}")
    if mn in ("shl", "sal", "shr", "sar"):
        d = o[0]
        cnt = read(o[1], 1) if len(o) > 1 else "1"
        bits = d.size * 8
        a = read(d)
        expr = {"shl": "a_ << n_", "sal": "a_ << n_", "shr": "a_ >> n_",
                "sar": f"(uint64_t)(({STYPE[d.size]})a_ >> n_)"}[mn]
        kind = {"shl": "FK_SHL", "sal": "FK_SHL", "shr": "FK_SHR", "sar": "FK_SAR"}[mn]
        return (f"{{ uint64_t n_ = ({cnt}) & {63 if bits == 64 else 31}, a_ = {a}; if (n_) {{ uint64_t r_ = ({expr}) & {MASK[d.size]}; "
                f"{write(d, 'r_')} {flags(kind, 'a_', 'n_', 'r_', d.size)} }} }}")
    if mn in ("rol", "ror"):
        d = o[0]
        cnt = read(o[1], 1) if len(o) > 1 else "1"
        bits = d.size * 8
        a = read(d)
        expr = (f"(a_ << n_) | (a_ >> ({bits} - n_))" if mn == "rol" else f"(a_ >> n_) | (a_ << ({bits} - n_))")
        cf = "r_ & 1" if mn == "rol" else f"(r_ >> {bits - 1}) & 1"
        return (f"{{ uint64_t n_ = (({cnt}) & {63 if bits == 64 else 31}) % {bits}, a_ = {a}; if (n_) {{ uint64_t r_ = ({expr}) & {MASK[d.size]}; "
                f"{write(d, 'r_')} uint64_t c_ = {cf}; {flags('FK_CF', 'a_', 'c_', 'r_', d.size)} }} }}")
    if mn == "imul":
        if len(o) == 1:
            raise Unsupported("one-operand imul")
        d = o[0]
        a, b = (read(o[1]), imm_for(o[2], d.size)) if len(o) == 3 else (read(d), read(o[1]))
        st = STYPE[d.size]
        return (f"{{ int64_t a_ = ({st}){a}, b_ = ({st}){b}; __int128 p_ = (__int128)a_ * b_; uint64_t r_ = (uint64_t)p_ & {MASK[d.size]}; "
                f"{write(d, 'r_')} uint64_t o_ = p_ != ({st})r_; {flags('FK_MUL', 'a_', 'o_', 'r_', d.size)} }}")
    if mn.startswith("cmov"):
        d, s = two()
        cc = CONDS[mn[4:]]
        return f"if (CC_{cc}) {{ {write(d, read(s))} }} else {{ {write(d, read(d))} }}"
    if mn.startswith("set") and mn[3:] in CONDS:
        (d,) = o
        return write(d, f"CC_{CONDS[mn[3:]]}")
    if mn == "cdqe":
        return write(parse_operand("rax", 0), sext("r0_", 4))
    if mn == "cwde":
        return write(parse_operand("eax", 0), sext("r0_", 2))
    if mn == "cdq":
        return "r2_ = (uint32_t)((int32_t)r0_ >> 31);"
    if mn == "cqo":
        return "r2_ = (uint64_t)((int64_t)r0_ >> 63);"
    if mn == "push":
        (s,) = o
        v = imm_for(s, 8) if s.kind == "imm" else read(s, 8)
        return f"{{ uint64_t v_ = {v}; r4_ -= 8; ST64(r4_, v_); }}"
    if mn == "pop":
        (d,) = o
        return f"{{ uint64_t v_ = LD64(r4_); r4_ += 8; {write(d, 'v_')} }}"
    if mn == "xchg":
        d, s = two()
        return f"{{ uint64_t x_ = {read(d)}, y_ = {read(s)}; {write(d, 'y_')} {write(s, 'x_')} }}"
    if mn == "bt":
        d, s = two()
        return f"{{ uint64_t c_ = ({read(d)} >> ({read(s, d.size)} & {d.size * 8 - 1})) & 1; fk = FK_CF; fb = c_; }}"
    if mn == "ret":
        if o:
            raise Unsupported("ret imm")
        return "r4_ += 8; goto out;"
    if mn == "call":
        # The target is computed before the return address is pushed ([rsp+x] sees the old rsp).
        (t,) = o if o else (None,)
        tgt = re.match(r"0x([0-9a-f]+)", ops.strip())
        texpr = f"0x{int(tgt.group(1), 16):x}ull" if tgt else read(t, 8)
        return (f"{{ uint64_t t_ = {texpr}; r4_ -= 8; ST64(r4_, 0x{next_va:x}ull); {SPILL} "
                f"rt_call(c, t_); {RELOAD} }}")
    if mn == "jmp" or (mn.startswith("j") and mn[1:] in CONDS):
        t = re.match(r"0x([0-9a-f]+)", ops.strip())
        if not t:
            if mn != "jmp" or not o or o[0].kind != "mem":
                raise Unsupported("indirect jump")   # through a register: a switch, needs its table
            # Through memory: a tail call (import thunk, vtable). The callee returns for us.
            return f"{{ uint64_t t_ = {read(o[0], 8)}; {SPILL} rt_call(c, t_); {RELOAD} goto out; }}"
        target = int(t.group(1), 16)
        if target not in labels:                 # a tail call to another function
            tail = f"{{ {SPILL} rt_call(c, 0x{target:x}ull); {RELOAD} goto out; }}"
            return tail if mn == "jmp" else f"if (CC_{CONDS[mn[1:]]}) {tail}"
        go = f"goto L_{target:x};"
        return go if mn == "jmp" else f"if (CC_{CONDS[mn[1:]]}) {go}"
    raise Unsupported(mn)


def split_ops(ops):
    out, depth, cur = [], 0, ""
    for ch in ops:
        if ch == "[":
            depth += 1
        elif ch == "]":
            depth -= 1
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return [x.strip() for x in out]


# ---- functions -----------------------------------------------------------------------------
LINE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*(.*)$")


def disassemble(dll, start, end):
    out = subprocess.run([fo.OBJDUMP, "-d", "--no-show-raw-insn", "-M", "intel", f"--start-address={start:#x}",
                          f"--stop-address={end:#x}", dll], capture_output=True, text=True).stdout
    insns = []
    for line in out.splitlines():
        m = LINE.match(line)
        if m:
            ops = m.group(3).split("#")[0]
            ops = re.sub(r"\s*<[^>]*>", "", ops).strip()
            insns.append((int(m.group(1), 16), m.group(2), ops))
    return insns


def disassemble_all(dll, pe, sections=(".text", "il2cpp")):
    """Every instruction in the code sections, as (va, mnemonic, operands), in one objdump run."""
    for name, *_ in pe.secs:
        if name not in sections:
            continue
        cmd = [fo.OBJDUMP, "-d", "--no-show-raw-insn", "-M", "intel", f"--section={name}", dll]
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True, bufsize=1 << 20) as p:
            for line in p.stdout:
                m = LINE.match(line)
                if m:
                    ops = re.sub(r"\s*<[^>]*>", "", m.group(3).split("#")[0]).strip()
                    yield int(m.group(1), 16), m.group(2), ops


def lift_function(dll, start, end, insns=None):
    if insns is None:
        insns = disassemble(dll, start, end)
    insns = list(insns)
    while insns and insns[-1][1] == "int3":
        insns.pop()
    if not insns:
        raise Unsupported("empty")
    labels = {va for va, _, _ in insns}
    targets = set()
    for va, mn, ops in insns:
        if mn.startswith("j"):
            t = re.match(r"0x([0-9a-f]+)", ops)
            if t:
                targets.add(int(t.group(1), 16))
    body = []
    for k, (va, mn, ops) in enumerate(insns):
        next_va = insns[k + 1][0] if k + 1 < len(insns) else end
        stmt = lift_insn(va, mn, ops, next_va, labels)
        label = f"L_{va:x}: ;" if va in targets else ""
        body.append(f"  {label}{stmt}  // {mn} {ops}".rstrip())
    last = insns[-1][1]
    if last == "call":                       # a call that never returns (IL2CPP's throw helpers)
        body.append("  __builtin_trap();  // the call above does not return")
    elif last not in ("ret", "jmp", "int3"):
        raise Unsupported("falls off the end")
    regs = ", ".join(f"r{i}_ = c->gpr[{i}]" for i in range(16))
    store = " ".join(f"c->gpr[{i}] = r{i}_;" for i in range(16))
    return (f"void f_{start:x}(cpu_t *c) {{\n"
            f"  uint64_t {regs};\n"
            f"  int fk = FK_LOGIC, fsz = 8; uint64_t fa = 0, fb = 0, fr = 0;\n"
            + "\n".join(body) +
            f"\nout:\n  {store}\n  (void)fk; (void)fsz; (void)fa; (void)fb; (void)fr;\n}}\n")


def main():
    dll = sys.argv[1]
    pe = fo.PE(dll)
    print('#include "recomp.h"')
    for a in sys.argv[2:]:
        va = int(a, 16)
        f = pe.func_at(va - pe.base)
        if not f:
            sys.exit(f"no function at {va:#x}")
        print(lift_function(dll, pe.base + f[0], pe.base + f[1]))


if __name__ == "__main__":
    main()

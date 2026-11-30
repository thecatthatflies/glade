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


def spill_code(gprs, xmms):
    return (" ".join(f"c->gpr[{i}] = r{i}_;" for i in gprs) + " "
            + " ".join(f"memcpy(c->xmm[{i}], &x{i}_, 16);" for i in xmms))


def reload_code(gprs, xmms):
    return (" ".join(f"r{i}_ = c->gpr[{i}];" for i in gprs) + " "
            + " ".join(f"memcpy(&x{i}_, c->xmm[{i}], 16);" for i in xmms))


SPILL_FULL = spill_code(range(16), range(16))
RELOAD_FULL = reload_code(range(16), range(16))
# Around a call, what the ABI lets the callee read and change: the callee reads its arguments
# (and rsp, and rbp for frame walks) and returns in rax/rdx, xmm0/xmm1; it keeps the callee-saved
# registers, and the caller-saved ones are garbage after it. So the caller's callee-saved values
# stay in its locals (not stored), and only the results come back. Functions with resume points
# (catch / setjmp continuations) store and reload everything: resuming there rebuilds their
# registers from memory. (cpu_t order: rax rcx rdx rbx rsp rbp rsi rdi r8-r15.)
CALL_SPILL = {"tsd": spill_code([0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11], range(8)),        # System V
              "teb": spill_code([0, 1, 2, 4, 5, 8, 9, 10, 11], range(6))}               # Windows x64
CALL_RELOAD = {"tsd": reload_code([0, 2, 4], [0, 1]), "teb": reload_code([0, 2, 4], [0, 1])}
SPILL, RELOAD = SPILL_FULL, RELOAD_FULL      # (set per function by lift_function)


def r(i):
    return f"r{i}_"


class Operand:
    def __init__(self, kind, size, **kw):
        self.kind, self.size = kind, size      # kind: reg, imm, mem
        self.__dict__.update(kw)


MEM = re.compile(r"^(?:(byte|word|dword|qword|xmmword) ptr )?(?:([a-z]s):)?\[(.*)\]$")


CLANG_LOAD = re.compile(r"dword ptr \[(\w+) \+ 4\*(\w+)\]$")
RIP_LEA = re.compile(r"\[rip ([+-]) (0x[0-9a-f]+)\]$")


def find_switches_clang(insns, image, start, end):
    """clang's switch: cmp idx, N; ja default; ...; lea base, [rip + table]; movsxd r,
    dword ptr [base + 4*idx]; add r, base; jmp r. Table entries are offsets from the table. The
    lea can be hoisted far above (out of a loop), and base or index can arrive through register
    copies (mov rdx, rcx), so the search goes back a long way following copies; every target
    landing inside the function is what makes a match believable. Returns {jmp va: [targets]}."""
    def dest(ops):
        d = ops.partition(", ")[0]
        return REGS[d][0] if d in REGS else None

    def source_reg(ops):
        s_ = ops.partition(", ")[2]
        return REGS[s_][0] if s_ in REGS else None

    out = {}
    for k, (va, mn, ops) in enumerate(insns):
        if mn != "jmp" or ops not in REGS or k < 3:
            continue
        r = REGS[ops][0]
        ka, load = k - 1, None               # the add, maybe before a register restore or two
        while ka > k - 9 and insns[ka][1] != "add" and not insns[ka][1].startswith(("j", "call", "ret", "push", "pop")) \
                and dest(insns[ka][2]) != r:
            ka -= 1                          # (setting up the case code's registers, xmm ones too)
        add = insns[ka]
        if add[1] != "add":
            continue
        a, _, base = add[2].partition(", ")
        if a not in REGS or REGS[a][0] != r or base not in REGS:
            continue
        idx = None
        for j in range(ka - 1, max(-1, ka - 9), -1):
            pmn, pops = insns[j][1], insns[j][2]
            m = CLANG_LOAD.search(pops) if pmn == "movsxd" else None
            if m and REGS.get(m.group(1), (None,))[0] == REGS[base][0]:
                load, idx = j, m.group(2)
                break
        if load is None:
            continue
        table, tracked = None, REGS[base][0]
        for j in range(load - 1, max(-1, load - 400), -1):
            pmn, pops = insns[j][1], insns[j][2]
            if dest(pops) != tracked:
                continue
            if pmn == "mov" and source_reg(pops) is not None:
                tracked = source_reg(pops)   # base came through a copy: follow it
                continue
            lm = RIP_LEA.search(pops.partition(", ")[2]) if pmn == "lea" else None
            if lm:
                disp = int(lm.group(2), 16) * (1 if lm.group(1) == "+" else -1)
                table = insns[j + 1][0] + disp
            break                            # written some other way: no table here
        if table is None:
            continue
        aliases, tracked = {REGS[idx][0]}, REGS[idx][0]   # the index and registers it was copied from
        for j in range(load - 1, max(-1, load - 24), -1):
            pmn, pops = insns[j][1], insns[j][2]
            if pmn != "cmp" and dest(pops) == tracked:
                if pmn in ("mov", "movsxd", "movzx") and source_reg(pops) is not None:
                    tracked = source_reg(pops)
                    aliases.add(tracked)
                    continue
                break
        bound = None
        for j in range(load - 1, max(-1, load - 24), -1):
            pmn, pops = insns[j][1], insns[j][2]
            if pmn == "cmp":
                a, _, b = pops.partition(", ")
                if a in REGS and REGS[a][0] in aliases and re.fullmatch(r"0x[0-9a-f]+|\d+", b):
                    bound = int(b, 0)
                break
        if bound is not None and bound > 4096:
            continue
        try:
            if bound is not None:
                targets = [table + image.read32s(table + 4 * i) for i in range(bound + 1)]
            else:                            # the bounds check is in another block: a table at the
                targets = []                 # end of the function runs until an entry leaves its code
                if not start <= table < end:
                    continue
                for i in range((end - table) // 4):
                    t = table + image.read32s(table + 4 * i)
                    if not start <= t < table:
                        break
                    targets.append(t)
                if len(targets) < 2:
                    continue
        except (TypeError, Exception):
            continue
        if all(start <= x < end for x in targets):
            out[va] = targets
            SWITCH_TABLES[va] = table
    return out


SWITCH_TABLES = {}  # jmp va -> its table's address (clang)


def parse_operand(text, next_va):
    t = text.strip()
    if t in REGS:
        i, sz, high = REGS[t]
        return Operand("reg", sz, reg=i, high=high)
    if re.fullmatch(r"xmm\d+", t):
        return Operand("xmm", 16, reg=int(t[3:]))
    if re.fullmatch(r"mm[0-7]", t):          # MMX: the low half of locals x16_-x23_ (no MMX value
        return Operand("xmm", 8, reg=16 + int(t[2:]), mmx=True)   # lives across a call, by the ABI)
    if re.fullmatch(r"-?0x[0-9a-f]+|-?\d+", t):
        return Operand("imm", 0, value=int(t, 0))
    m = MEM.match(t)
    if m:
        size = SIZES.get(m.group(1), 0) if m.group(1) != "xmmword" else 16
        if m.group(2) == "fs":
            raise Unsupported("segment fs")
        gs = m.group(2) == "gs"
        if gs and not GS[0]:
            raise Unsupported("segment gs")
        terms, disp = [], 0
        for part in re.split(r"\s*([+-])\s*", m.group(3)):
            terms.append(part)
        base = index = None
        scale, sign, rip = 1, 1, False
        for part in terms:
            if part == "":                   # a leading sign: "[-0x40 + rax]"
                continue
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
                try:
                    disp += sign * int(part, 0)
                except ValueError:
                    raise Unsupported(f"operand {t!r}")    # data decoded as code (e.g. "r18")
        if rip:
            if gs:
                raise Unsupported("gs with rip")
            return Operand("mem", size, addr=absolute(next_va + disp))
        parts = [{"tsd": "rt_gs_base()", "teb": "rt_teb_base()"}[GS[0]]] if gs else []
        if base is not None:
            parts.append(r(base))
        if index is not None:
            parts.append(f"{r(index)} * {scale}" if scale != 1 else r(index))
        if disp:
            parts.append(f"0x{disp & (2**64 - 1):x}ull")
        # rsp-relative: the thread's own stack, which no other thread reads under it, so these
        # need no x86 memory-order treatment (recomp.h's LDS/STS).
        return Operand("mem", size, addr=" + ".join(parts) or "0", stack=(base == 4 and index is None and not gs))
    raise Unsupported(f"operand {t!r}")


def sfx(op):
    """LD/ST, or LDS/STS for a stack operand."""
    return "S" if getattr(op, "stack", False) else ""


def read(op, size=None):
    """C expression for an operand's value, zero-extended to uint64_t."""
    size = size or op.size
    if op.kind == "imm":
        return f"0x{op.value & ((1 << ((size or 8) * 8)) - 1):x}ull"
    if op.kind == "reg":
        if op.high:
            return f"(({r(op.reg)} >> 8) & 0xff)"
        return r(op.reg) if size == 8 else f"({r(op.reg)} & {MASK[size]})"
    return f"(uint64_t)LD{sfx(op)}{size * 8}({op.addr})"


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
        return f"ST{sfx(op)}{size * 8}({op.addr}, {value});"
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


STRING_OPS = {"movsb": 1, "movsw": 2, "movsd": 4, "movsq": 8, "stosb": 1, "stosw": 2, "stosd": 4, "stosq": 8}


def lift_string(op, rep):
    """movs/stos, alone or with rep (the direction flag is clear, as both ABIs require at calls)."""
    n = STRING_OPS[op]
    step = (f"memcpy((void *)(uintptr_t)r7_, (const void *)(uintptr_t)r6_, {n}); r6_ += {n}; r7_ += {n};" if op.startswith("movs")
            else f"{{ {CTYPE[n]} v_ = ({CTYPE[n]})r0_; memcpy((void *)(uintptr_t)r7_, &v_, {n}); }} r7_ += {n};")
    if not rep:
        return step
    # Element by element, as the hardware does: an overlapping forward copy repeats a pattern.
    return f"for (; r1_; r1_--) {{ {step} }}"


def lift_insn(va, mn, ops, next_va, labels, locked=False):
    if mn in ("rep", "repne", "repe") or mn.startswith("rep "):
        inner = ops.split()[0] if ops else ""
        if mn == "rep" and inner in STRING_OPS:
            return lift_string(inner, True)
        if inner == "ret" or mn == "rep ret":    # `rep ret`: AMD's two-byte return
            return "r4_ += 8; goto out;"
        raise Unsupported(f"{mn} {inner}".strip())
    if mn in STRING_OPS and "es:" in ops:    # movsd is also the SSE move; the string one names es:[rdi]
        return lift_string(mn, False)
    if mn == "<unknown>":
        raise Unsupported(mn)
    if mn.startswith("prefetch"):
        return ""
    o = [parse_operand(x, next_va) for x in split_ops(ops)] if ops and not mn.startswith("nop") else []
    v = lift_vector(mn, o)
    if v is not None:
        return v
    a = lift_atomic(mn, o, locked)
    if a is not None:
        return a
    if locked:
        raise Unsupported(f"lock {mn}")
    size = next((x.size for x in o if x.kind != "imm" and x.size), 8)

    def two():
        if len(o) != 2:
            raise Unsupported(f"{mn} with {len(o)} operands")
        return o[0], o[1]

    if mn in ("fnstcw", "fstcw"):             # the x87 control word: the default (no x87 math is lifted)
        (d,) = o
        return write(d, "0x27f")
    if mn == "fldcw":
        return ""
    if mn == "bswap":
        (d,) = o
        return write(d, f"__builtin_bswap{d.size * 8}({read(d)})")
    if mn in ("nop", "int3") or mn.startswith("nop"):
        return "" if mn != "int3" else "__builtin_trap();"
    if mn in ("pushfq", "pushf"):             # RtlCaptureContext-style: EFLAGS from the lazy flags (IF set)
        return ("{ uint64_t f_ = 0x202 | f_cf(fk, fa, fb, fr, fsz) | (f_pf(fk, fa, fb, fr, fsz) << 2) | "
                "(f_af(fk, fa, fb, fr, fsz) << 4) | (f_zf(fk, fa, fb, fr, fsz) << 6) | (f_sf(fk, fa, fb, fr, fsz) << 7) | "
                "((uint64_t)f_of(fk, fa, fb, fr, fsz) << 11); r4_ -= 8; STS64(r4_, f_); }")
    if mn in ("popfq", "popf"):               # back into lazy flags (OF and AF aren't kept)
        return ("{ uint64_t f_ = LDS64(r4_); r4_ += 8; fk = FK_RAW; "
                "fb = ((f_ >> 6) & 1) | (((f_ >> 2) & 1) << 1) | ((f_ & 1) << 2) | (((f_ >> 7) & 1) << 3); }")
    if mn == "lahf":                          # ah = SF ZF 0 AF 0 PF 1 CF
        return ("r0_ = (r0_ & ~0xff00ull) | ((uint64_t)((f_sf(fk, fa, fb, fr, fsz) << 7) | (f_zf(fk, fa, fb, fr, fsz) << 6) | "
                "(f_af(fk, fa, fb, fr, fsz) << 4) | "
                "(f_pf(fk, fa, fb, fr, fsz) << 2) | 2 | f_cf(fk, fa, fb, fr, fsz)) << 8);")
    if mn == "sahf":                          # SF ZF AF PF CF from ah (AF isn't kept)
        return "{ uint64_t h_ = r0_ >> 8; fk = FK_RAW; fb = ((h_ >> 6) & 1) | (((h_ >> 2) & 1) << 1) | ((h_ & 1) << 2) | (((h_ >> 7) & 1) << 3); }"
    if mn == "cpuid":
        return "{ uint32_t o_[4]; rt_cpuid((uint32_t)r0_, (uint32_t)r1_, o_); r0_ = o_[0]; r3_ = o_[1]; r1_ = o_[2]; r2_ = o_[3]; }"
    if mn == "xgetbv":                        # arm64 reports no OSXSAVE, so no extended state
        return "{ uint64_t v_ = rt_xgetbv((uint32_t)r1_); r0_ = (uint32_t)v_; r2_ = v_ >> 32; }"
    if mn in ("rdtsc", "rdtscp"):
        return "{ uint64_t t_ = rt_rdtsc(); r0_ = (uint32_t)t_; r2_ = t_ >> 32; }"
    if mn in ("ud2", "hlt"):
        return "__builtin_trap();"
    if mn == "int" and ops.strip() == "0x29":  # __fastfail(code in ecx): ends the process
        return "__builtin_trap();"
    if mn in ("wait", "fwait"):               # x87 exceptions are masked: nothing to wait for
        return ""
    if mn in ("sfence", "lfence", "mfence"):
        return "__atomic_thread_fence(__ATOMIC_SEQ_CST);"
    if mn in ("vzeroupper", "cld"):          # no ymm state here; the direction flag is always clear
        return ""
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
                f"{write(d, 'r_')} {flags(kind, 'a_', 'n_', 'r_', d.size)} }}{zero_count(d)} }}")
    if mn in ("rol", "ror"):
        d = o[0]
        cnt = read(o[1], 1) if len(o) > 1 else "1"
        bits = d.size * 8
        a = read(d)
        expr = (f"(a_ << n_) | (a_ >> ({bits} - n_))" if mn == "rol" else f"(a_ >> n_) | (a_ << ({bits} - n_))")
        cf = "r_ & 1" if mn == "rol" else f"(r_ >> {bits - 1}) & 1"
        return (f"{{ uint64_t n_ = (({cnt}) & {63 if bits == 64 else 31}) % {bits}, a_ = {a}; if (n_) {{ uint64_t r_ = ({expr}) & {MASK[d.size]}; "
                f"{write(d, 'r_')} uint64_t c_ = {cf}; {flags('FK_CF', 'a_', 'c_', 'r_', d.size)} }}{zero_count(d)} }}")
    if mn in ("stc", "clc", "cmc"):            # CF set/cleared/flipped, the rest kept (OF and AF aren't)
        c = {"stc": "1", "clc": "0", "cmc": "!f_cf(fk, fa, fb, fr, fsz)"}[mn]
        return ("{ uint64_t z_ = f_zf(fk, fa, fb, fr, fsz), p_ = f_pf(fk, fa, fb, fr, fsz), s_ = f_sf(fk, fa, fb, fr, fsz), "
                f"c_ = {c}; fk = FK_RAW; fb = z_ | (p_ << 1) | (c_ << 2) | (s_ << 3); }}")
    if mn in ("rcl", "rcr"):                   # rotate through the carry, a bit at a time
        d = o[0]
        cnt = read(o[1], 1) if len(o) > 1 else "1"
        bits = d.size * 8
        step = (f"uint64_t nc_ = (a_ >> {bits - 1}) & 1; a_ = ((a_ << 1) | c_) & {MASK[d.size]}; c_ = nc_;" if mn == "rcl"
                else f"uint64_t nc_ = a_ & 1; a_ = (a_ >> 1) | (c_ << {bits - 1}); c_ = nc_;")
        return (f"{{ uint64_t n_ = (({cnt}) & {63 if bits == 64 else 31}) % {bits + 1}, a_ = {read(d)}, c_ = CC_B, o_ = a_; "
                f"if (n_) {{ for (uint64_t k_ = 0; k_ < n_; k_++) {{ {step} }} {write(d, 'a_')} "
                f"{flags('FK_CF', 'o_', 'c_', 'a_', d.size)} }}{zero_count(d)} }}")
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
        return f"{{ uint64_t v_ = {v}; r4_ -= 8; STS64(r4_, v_); }}"
    if mn == "pop":
        (d,) = o
        return f"{{ uint64_t v_ = LDS64(r4_); r4_ += 8; {write(d, 'v_')} }}"
    if mn == "xchg":
        d, s = two()
        return f"{{ uint64_t x_ = {read(d)}, y_ = {read(s)}; {write(d, 'y_')} {write(s, 'x_')} }}"
    if mn == "bt":
        d, s = two()
        return f"{{ uint64_t c_ = ({read(d)} >> ({read(s, d.size)} & {d.size * 8 - 1})) & 1; fk = FK_CF; fb = c_; }}"
    if mn == "ret":                           # ret imm16 pops that many more bytes (`ret 0` from MSVC)
        if o and (o[0].kind != "imm" or o[0].value):
            raise Unsupported("ret imm")
        return "r4_ += 8; goto out;"
    if mn == "call":
        # The target is computed before the return address is pushed ([rsp+x] sees the old rsp).
        (t,) = o if o else (None,)
        tgt = re.match(r"0x([0-9a-f]+)", ops.strip())
        texpr = absolute(int(tgt.group(1), 16)) if tgt else read(t, 8)
        mark = f"/*D:{int(tgt.group(1), 16) & (2**64 - 1):x}*/" if tgt else ""    # see resolve_direct
        if tgt:
            go = f"{mark}rt_call(c, t_);"
        else:                                # computed target: the site remembers its last one (a
            sl = "S_" if SLIDE[0] else "0"   # lifted function of this image) and calls it directly
            go = (f"{{ static const lifted_entry *e_; const lifted_entry *ce_ = e_; "
                  f"if (ce_ && ce_->va == t_ - {sl}) ce_->fn(c); else rt_call_site(c, t_, {sl}, &e_); }}")
        return (f"{{ uint64_t t_ = {texpr}; r4_ -= 8; STS64(r4_, {absolute(next_va)}); {SPILL} "
                f"{go} {RELOAD} }}")
    if mn == "leave":                        # mov rsp, rbp; pop rbp
        return "r4_ = r5_; r5_ = LDS64(r4_); r4_ += 8;"
    # rcx-counted branches: no flags change. jrcxz/jecxz test rcx/ecx; loop* count rcx down.
    rcx_branch = {"jrcxz": ("", "(r1_ == 0)"), "jecxz": ("", "((uint32_t)r1_ == 0)"),
                  "loop": ("r1_ -= 1; ", "(r1_ != 0)"), "loope": ("r1_ -= 1; ", "(r1_ != 0 && CC_E)"),
                  "loopne": ("r1_ -= 1; ", "(r1_ != 0 && !CC_E)")}
    if mn in rcx_branch:
        pre, cond = rcx_branch[mn]
        t = re.match(r"0x([0-9a-f]+)", ops.strip())
        if not t:
            raise Unsupported(mn)
        target = int(t.group(1), 16)
        if target not in labels:
            raise Unsupported(f"{mn} out of the function")
        return f"{pre}if {cond} goto L_{target:x};"
    if mn == "jmp" or (mn.startswith("j") and mn[1:] in CONDS):
        t = re.match(r"0x([0-9a-f]+)", ops.strip())
        if not t:
            if mn != "jmp" or not o:
                raise Unsupported("indirect conditional jump")
            if o[0].kind == "reg" and va in SWITCHES:
                # A switch: every table entry is a label here. The bounds check before the table
                # keeps the index in range, so any other target is unreachable.
                cases = " ".join(f"case 0x{x:x}ull: goto L_{x:x};" for x in sorted(set(SWITCHES[va])))
                idx = f"{read(o[0], 8)} - S_" if SLIDE[0] else read(o[0], 8)
                return f"switch ({idx}) {{ {cases} default: __builtin_trap(); }}"
            # Through memory or a register: a tail call (import thunk, vtable, a cached target).
            # The callee returns for us.
            return f"{{ uint64_t t_ = {read(o[0], 8)}; {SPILL_FULL} rt_call(c, t_); {RELOAD_FULL} goto out; }}"
        target = int(t.group(1), 16)
        if target not in labels and any(a <= target < b for a, b in FUNC):
            raise Unsupported(f"jump to {target:#x}, between decoded instructions (data in the code?)")
        if target not in labels and ENTRIES[0] and target not in ENTRIES[0]:
            # Not a function's entry: code that continues this function's frame (MSVC shares and
            # splits code), not a tail call. Running it through rt_call would break the frame.
            raise Unsupported(f"jump to {target:#x}, inside other code")
        if target not in labels:                 # a tail call to another function
            tail = f"{{ {SPILL_FULL} /*D:{target:x}*/rt_call(c, {absolute(target)}); {RELOAD_FULL} goto out; }}"
            return tail if mn == "jmp" else f"if (CC_{CONDS[mn[1:]]}) {tail}"
        go = f"goto L_{target:x};"
        return go if mn == "jmp" else f"if (CC_{CONDS[mn[1:]]}) {go}"
    raise Unsupported(mn)


# ---- vector (SSE) --------------------------------------------------------------------------
def zero_count(d):
    """A shift by zero changes nothing, except that a 32-bit register is still written (and so
    zero-extended), as for any 32-bit destination."""
    return f" else {{ {write(d, 'a_ & 0xffffffffull')} }}" if d.kind == "reg" and d.size == 4 else ""


def is_rep_ret(insn):
    return insn[1] == "rep ret" or (insn[1] == "rep" and (insn[2] or "").split()[:1] == ["ret"])


def xget(op, scalar=0):
    """An operand as an xmm_t expression. Memory loads 16 bytes, or `scalar` bytes zero-extended."""
    if op.kind == "xmm":
        return f"x{op.reg}_"
    if op.kind == "mem":
        n = scalar or (8 if getattr(op, "mmx8", False) else 16)
        return f"LDX({op.addr}, {n})"
    if op.kind == "reg":                     # movd/movq/cvtsi2ss from a gpr
        return f"XQ({read(op)})"
    raise Unsupported("vector operand")


def xset(op, expr):
    if op.kind == "xmm":
        return f"x{op.reg}_ = {expr};"
    if op.kind == "mem":
        return f"{{ xmm_t v_ = {expr}; memcpy((void *)(uintptr_t)({op.addr}), &v_, 16); }}"
    raise Unsupported("vector destination")


SCALAR = {"ss": ("f", 4, "float"), "sd": ("d", 8, "double")}
PACKED = {"ps": ("f", 4), "pd": ("d", 2)}
BITWISE = {"xorps": "^", "xorpd": "^", "pxor": "^", "andps": "&", "andpd": "&", "pand": "&",
           "orps": "|", "orpd": "|", "por": "|"}


def lift_vector(mn, o):
    if mn == "emms":
        return ""
    if any(getattr(x, "mmx", False) for x in o):
        for x in o:
            if x.kind == "mem":
                x.mmx8 = True
        v = lift_mmx(mn, o)
        if v is not None:
            return v
    if mn in ("movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "lddqu"):
        d, s_ = o
        return xset(d, xget(s_))
    if mn in ("movss", "movsd") and len(o) == 2 and (o[0].kind == "xmm" or o[1].kind == "xmm"):
        lane, n, _ = SCALAR[mn[-2:]]
        d, s_ = o
        if d.kind == "mem":
            return f"ST{sfx(d)}{n * 8}({d.addr}, x{s_.reg}_.{'u' if n == 4 else 'q'}[0]);"
        if s_.kind == "mem":
            return f"x{d.reg}_ = LDX({s_.addr}, {n});"
        return f"x{d.reg}_.{'u' if n == 4 else 'q'}[0] = x{s_.reg}_.{'u' if n == 4 else 'q'}[0];"
    if mn in ("movd", "movq"):
        n = 4 if mn == "movd" else 8
        d, s_ = o
        if d.kind == "xmm":
            if s_.kind == "xmm":
                return f"x{d.reg}_ = XQ(x{s_.reg}_.q[0]);"
            return f"x{d.reg}_ = {xget(s_, n) if s_.kind == 'mem' else f'XQ({read(s_, n)})'};"
        lanes = f"x{s_.reg}_.{'u' if n == 4 else 'q'}[0]"
        return f"ST{sfx(d)}{n * 8}({d.addr}, {lanes});" if d.kind == "mem" else write(d, lanes, n)
    if mn in BITWISE:
        d, s_ = o
        op = BITWISE[mn]
        return f"{{ xmm_t s_ = {xget(s_)}; x{d.reg}_.q[0] {op}= s_.q[0]; x{d.reg}_.q[1] {op}= s_.q[1]; }}"
    if mn in ("andnps", "andnpd", "pandn"):
        d, s_ = o
        return f"{{ xmm_t s_ = {xget(s_)}; x{d.reg}_.q[0] = ~x{d.reg}_.q[0] & s_.q[0]; x{d.reg}_.q[1] = ~x{d.reg}_.q[1] & s_.q[1]; }}"
    m = re.fullmatch(r"(add|sub|mul|div|min|max|sqrt)(ss|sd|ps|pd)", mn)
    if m:
        op, ty = m.groups()
        d, s_ = o
        if ty in SCALAR:
            lane, n, ct = SCALAR[ty]
            lanes = [0]
        else:
            lane, cnt = PACKED[ty]
            n, ct, lanes = (4, "float", range(4)) if ty == "ps" else (8, "double", range(2))
        src = xget(s_, n if ty in SCALAR else 0)
        out = [f"{{ xmm_t s_ = {src};"]
        for i in lanes:
            a, b = f"x{d.reg}_.{lane}[{i}]", f"s_.{lane}[{i}]"
            expr = {"add": f"{a} + {b}", "sub": f"{a} - {b}", "mul": f"{a} * {b}", "div": f"{a} / {b}",
                    "min": f"({a} < {b}) ? {a} : {b}", "max": f"({a} > {b}) ? {a} : {b}",
                    "sqrt": f"__builtin_sqrt{'f' if ct == 'float' else ''}({b})"}[op]
            out.append(f"{a} = {expr};")
        return " ".join(out) + " }"
    if mn in ("comiss", "ucomiss", "comisd", "ucomisd"):
        lane, n, _ = SCALAR[mn[-2:]]
        d, s_ = o
        return (f"{{ xmm_t s_ = {xget(s_, n)}; __typeof__(s_.{lane}[0]) a_ = x{d.reg}_.{lane}[0], b_ = s_.{lane}[0]; "
                f"int un_ = a_ != a_ || b_ != b_; fk = FK_RAW; fb = un_ ? 7 : (a_ == b_) | ((a_ < b_) << 2); }}")
    if mn == "unpcklps":
        d, s_ = o
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.u[0] = a_.u[0]; x{d.reg}_.u[1] = b_.u[0]; x{d.reg}_.u[2] = a_.u[1]; x{d.reg}_.u[3] = b_.u[1]; }}"
    if mn == "unpcklpd":
        d, s_ = o
        return f"{{ xmm_t b_ = {xget(s_)}; x{d.reg}_.q[1] = b_.q[0]; }}"
    if mn == "unpckhpd":
        d, s_ = o
        return f"{{ xmm_t b_ = {xget(s_)}; x{d.reg}_.q[0] = x{d.reg}_.q[1]; x{d.reg}_.q[1] = b_.q[1]; }}"
    if mn == "shufps":
        d, s_, imm = o
        k = imm.value
        return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.u[0] = a_.u[{k & 3}]; x{d.reg}_.u[1] = a_.u[{(k >> 2) & 3}]; "
                f"x{d.reg}_.u[2] = b_.u[{(k >> 4) & 3}]; x{d.reg}_.u[3] = b_.u[{(k >> 6) & 3}]; }}")
    if mn == "pshufd":
        d, s_, imm = o
        k = imm.value
        return "{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.u[{i}] = a_.u[{(k >> (2 * i)) & 3}];" for i in range(4)) + " }"
    if mn == "psrldq":
        d, imm = o
        n = min(imm.value, 16)
        return f"{{ xmm_t a_ = x{d.reg}_; memset(&x{d.reg}_, 0, 16); memcpy(&x{d.reg}_, a_.b + {n}, {16 - n}); }}"
    if mn == "pslldq":
        d, imm = o
        n = min(imm.value, 16)
        return f"{{ xmm_t a_ = x{d.reg}_; memset(&x{d.reg}_, 0, 16); memcpy(x{d.reg}_.b + {n}, &a_, {16 - n}); }}"
    if mn == "cvtdq2ps":
        d, s_ = o
        return "{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.f[{i}] = (float)a_.i[{i}];" for i in range(4)) + " }"
    if mn == "cvtdq2pd":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_, 8)}; x{d.reg}_.d[0] = (double)a_.i[0]; x{d.reg}_.d[1] = (double)a_.i[1]; }}"
    if mn == "cvtpd2ps":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_)}; x{d.reg}_.f[0] = (float)a_.d[0]; x{d.reg}_.f[1] = (float)a_.d[1]; x{d.reg}_.q[1] = 0; }}"
    if mn == "cvtps2pd":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_, 8)}; x{d.reg}_.d[0] = (double)a_.f[0]; x{d.reg}_.d[1] = (double)a_.f[1]; }}"
    if mn == "cvtss2sd":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_, 4)}; x{d.reg}_.d[0] = (double)a_.f[0]; }}"
    if mn == "cvtsd2ss":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_, 8)}; x{d.reg}_.f[0] = (float)a_.d[0]; }}"
    if mn in ("cvtsi2ss", "cvtsi2sd"):
        d, s_ = o
        n = s_.size or 4
        val = sext(read(s_, n), n) if n != 8 else read(s_, 8)
        lane, ct = ("f", "float") if mn.endswith("ss") else ("d", "double")
        return f"x{d.reg}_.{lane}[0] = ({ct})(int64_t)({val});"
    if mn in ("cvttss2si", "cvttsd2si"):
        d, s_ = o
        lane, n = ("f", 4) if mn == "cvttss2si" else ("d", 8)
        return write(d, f"cvtt_{d.size * 8}(({xget(s_, n)}).{lane}[0])")
    v = lift_vector_more(mn, o)
    if v is not None:
        return v
    if any(x.kind == "xmm" for x in o):
        raise Unsupported(mn)
    return None


# Integer lanes by element size: the xmm_t view (unsigned, signed) and the lane count.
LANES = {"b": ("b", "c", 16), "w": ("w", "h", 8), "d": ("u", "i", 4), "q": ("q", "l", 2)}
# cmpXXss/sd/ps/pd predicates as C on a_, b_ (lanes of the same type). The ordered ones are false
# when either is NaN, the negated ones true, as on x86.
CMP_PRED = {"eq": "a_ == b_", "lt": "a_ < b_", "le": "a_ <= b_", "unord": "a_ != a_ || b_ != b_",
            "neq": "!(a_ == b_)", "nlt": "!(a_ < b_)", "nle": "!(a_ <= b_)", "ord": "a_ == a_ && b_ == b_"}


def lift_vector_more(mn, o):
    m = re.fullmatch(r"punpck([lh])(bw|wd|dq|qdq)", mn)
    if m:                                    # interleave the low (or high) halves of d and s
        half, kind = m.groups()
        lane, _, n = LANES[{"bw": "b", "wd": "w", "dq": "d", "qdq": "q"}[kind]]
        d, s_ = o
        off = 0 if half == "l" else n // 2
        sets = " ".join(f"x{d.reg}_.{lane}[{2 * i}] = a_.{lane}[{off + i}]; x{d.reg}_.{lane}[{2 * i + 1}] = b_.{lane}[{off + i}];"
                        for i in range(n // 2))
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; {sets} }}"
    if mn in ("movshdup", "movsldup"):
        d, s_ = o
        k = 1 if mn == "movshdup" else 0
        return (f"{{ xmm_t a_ = {xget(s_)}; x{d.reg}_.u[0] = a_.u[{k}]; x{d.reg}_.u[1] = a_.u[{k}]; "
                f"x{d.reg}_.u[2] = a_.u[{2 + k}]; x{d.reg}_.u[3] = a_.u[{2 + k}]; }}")
    if mn == "movddup":
        d, s_ = o
        return f"{{ xmm_t a_ = {xget(s_, 8)}; x{d.reg}_.q[0] = a_.q[0]; x{d.reg}_.q[1] = a_.q[0]; }}"
    if mn == "shufpd":
        d, s_, imm = o
        k = imm.value
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.q[0] = a_.q[{k & 1}]; x{d.reg}_.q[1] = b_.q[{(k >> 1) & 1}]; }}"
    if mn in ("movlps", "movlpd", "movhps", "movhpd"):
        d, s_ = o
        q = 0 if mn[3] == "l" else 1
        if d.kind == "mem":
            return f"ST{sfx(d)}64({d.addr}, x{s_.reg}_.q[{q}]);"
        return f"x{d.reg}_.q[{q}] = {read(s_, 8)};"
    if mn in ("movhlps", "movlhps"):
        d, s_ = o
        return (f"x{d.reg}_.q[0] = x{s_.reg}_.q[1];" if mn == "movhlps" else f"x{d.reg}_.q[1] = x{s_.reg}_.q[0];")
    m = re.fullmatch(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ss|sd|ps|pd)", mn)
    if m:
        pred, ty = m.groups()
        d, s_ = o
        fl, il, n = ("f", "u", 4) if ty in ("ss", "ps") else ("d", "q", 2)
        lanes = [0] if ty in ("ss", "sd") else range(n)
        src = xget(s_, 4 if ty == "ss" else 8) if ty in ("ss", "sd") else xget(s_)
        body = " ".join(f"{{ __typeof__(x{d.reg}_.{fl}[0]) a_ = x{d.reg}_.{fl}[{i}], b_ = s_.{fl}[{i}]; "
                        f"x{d.reg}_.{il}[{i}] = ({CMP_PRED[pred]}) ? ~(__typeof__(x{d.reg}_.{il}[0]))0 : 0; }}" for i in lanes)
        return f"{{ xmm_t s_ = {src}; {body} }}"
    m = re.fullmatch(r"p(add|sub)([bwdq])", mn)
    if m:
        op, k = m.groups()
        lane, _, n = LANES[k]
        d, s_ = o
        sign = "+" if op == "add" else "-"
        return f"{{ xmm_t s_ = {xget(s_)}; " + " ".join(f"x{d.reg}_.{lane}[{i}] {sign}= s_.{lane}[{i}];" for i in range(n)) + " }"
    m = re.fullmatch(r"pcmp(eq|gt)([bwdq])", mn)
    if m:
        op, k = m.groups()
        lane, slane, n = LANES[k]
        d, s_ = o
        v = lane if op == "eq" else slane
        rel = "==" if op == "eq" else ">"
        return (f"{{ xmm_t s_ = {xget(s_)}; " + " ".join(
            f"x{d.reg}_.{lane}[{i}] = x{d.reg}_.{v}[{i}] {rel} s_.{v}[{i}] ? ~(__typeof__(x{d.reg}_.{lane}[0]))0 : 0;"
            for i in range(n)) + " }")
    if mn in ("haddps", "haddpd"):
        d, s_ = o
        if mn == "haddps":
            return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.f[0] = a_.f[0] + a_.f[1]; x{d.reg}_.f[1] = a_.f[2] + a_.f[3]; "
                    f"x{d.reg}_.f[2] = b_.f[0] + b_.f[1]; x{d.reg}_.f[3] = b_.f[2] + b_.f[3]; }}")
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.d[0] = a_.d[0] + a_.d[1]; x{d.reg}_.d[1] = b_.d[0] + b_.d[1]; }}"
    if mn in ("cvtps2dq", "cvttps2dq"):
        d, s_ = o
        fn = "cvtr_32" if mn == "cvtps2dq" else "cvtt_32"
        return "{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.u[{i}] = (uint32_t){fn}(a_.f[{i}]);" for i in range(4)) + " }"
    if mn in ("cvtpd2dq", "cvttpd2dq"):        # two doubles to two int32s, the upper half zeroed
        d, s_ = o
        fn = "cvtr_32" if mn == "cvtpd2dq" else "cvtt_32"
        return ("{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.u[{i}] = (uint32_t){fn}(a_.d[{i}]);" for i in range(2))
                + f" x{d.reg}_.u[2] = 0; x{d.reg}_.u[3] = 0; }}")
    if mn in ("cvtss2si", "cvtsd2si"):
        d, s_ = o
        lane, n = ("f", 4) if mn == "cvtss2si" else ("d", 8)
        return write(d, f"cvtr_{d.size * 8}(({xget(s_, n)}).{lane}[0])")
    # Reciprocal approximations: x86 gives about 12 bits; this gives the exact value, which every
    # use of them (a Newton step after, or a rough scale) is fine with.
    if mn in ("rcpps", "rsqrtps"):
        d, s_ = o
        e = "1.0f / a_.f[{i}]" if mn == "rcpps" else "1.0f / __builtin_sqrtf(a_.f[{i}])"
        return "{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.f[{i}] = " + e.format(i=i) + ";" for i in range(4)) + " }"
    if mn in ("rcpss", "rsqrtss"):
        d, s_ = o
        e = "1.0f / a_.f[0]" if mn == "rcpss" else "1.0f / __builtin_sqrtf(a_.f[0])"
        return f"{{ xmm_t a_ = {xget(s_, 4)}; x{d.reg}_.f[0] = {e}; }}"
    v = lift_vector_extra(mn, o)
    if v is not None:
        return v
    v = lift_vector_sat(mn, o)
    if v is not None:
        return v
    if mn == "stmxcsr":
        (d,) = o
        return f"ST32({d.addr}, rt_stmxcsr());"
    if mn == "ldmxcsr":
        (s_,) = o
        return f"rt_ldmxcsr(LD32({s_.addr}));"
    return None


# Shifts of packed integers: the element kind, and whether it shifts right arithmetically.
PSHIFT = {"psllw": ("w", "l"), "pslld": ("d", "l"), "psllq": ("q", "l"), "psrlw": ("w", "r"), "psrld": ("d", "r"),
          "psrlq": ("q", "r"), "psraw": ("w", "a"), "psrad": ("d", "a")}


def lift_vector_extra(mn, o):
    if mn in ("pshuflw", "pshufhw"):
        d, s_, imm = o
        k, base = imm.value, (0 if mn == "pshuflw" else 4)
        keep = "q[1]" if mn == "pshuflw" else "q[0]"
        sets = " ".join(f"x{d.reg}_.w[{base + i}] = a_.w[{base + ((k >> (2 * i)) & 3)}];" for i in range(4))
        return f"{{ xmm_t a_ = {xget(s_)}; x{d.reg}_.{keep} = a_.{keep}; {sets} }}"
    m = re.fullmatch(r"pabs([bwd])", mn)
    if m:
        lane, slane, n = LANES[m.group(1)]
        d, s_ = o
        return (f"{{ xmm_t a_ = {xget(s_)}; " + " ".join(
            f"x{d.reg}_.{lane}[{i}] = a_.{slane}[{i}] < 0 ? -a_.{slane}[{i}] : a_.{slane}[{i}];" for i in range(n)) + " }")
    if mn in ("movntps", "movntpd", "movntdq"):          # non-temporal stores: plain stores here
        d, s_ = o
        return xset(d, xget(s_))
    if mn == "unpckhps":
        d, s_ = o
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.u[0] = a_.u[2]; x{d.reg}_.u[1] = b_.u[2]; x{d.reg}_.u[2] = a_.u[3]; x{d.reg}_.u[3] = b_.u[3]; }}"
    if mn in ("movmskps", "movmskpd", "pmovmskb"):
        d, s_ = o
        lane, n, top = {"movmskps": ("u", 4, 31), "movmskpd": ("q", 2, 63), "pmovmskb": ("b", 16, 7)}[mn]
        bits = " | ".join(f"((uint64_t)((x{s_.reg}_.{lane}[{i}] >> {top}) & 1) << {i})" for i in range(n))
        return write(d, f"({bits})", 4 if d.size != 8 else 8)
    if mn in PSHIFT:
        k, how = PSHIFT[mn]
        lane, slane, n = LANES[k]
        bits = {"w": 16, "d": 32, "q": 64}[k]
        d, s_ = o
        cnt = str(s_.value) if s_.kind == "imm" else f"({xget(s_)}).q[0]"
        if how == "a":                       # past the width: every bit is the sign
            body = " ".join(f"x{d.reg}_.{slane}[{i}] >>= c_;" for i in range(n))
            return f"{{ uint64_t c_ = {cnt}; if (c_ > {bits - 1}) c_ = {bits - 1}; {body} }}"
        op = "<<" if how == "l" else ">>"
        body = " ".join(f"x{d.reg}_.{lane}[{i}] = c_ > {bits - 1} ? 0 : x{d.reg}_.{lane}[{i}] {op} c_;" for i in range(n))
        return f"{{ uint64_t c_ = {cnt}; {body} }}"
    if mn == "pmuludq":
        d, s_ = o
        return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; x{d.reg}_.q[0] = (uint64_t)a_.u[0] * b_.u[0]; "
                f"x{d.reg}_.q[1] = (uint64_t)a_.u[2] * b_.u[2]; }}")
    if mn == "pmullw":
        d, s_ = o
        return f"{{ xmm_t b_ = {xget(s_)}; " + " ".join(f"x{d.reg}_.w[{i}] = (uint16_t)(x{d.reg}_.h[{i}] * b_.h[{i}]);" for i in range(8)) + " }"
    if mn in ("pmulhw", "pmulhuw"):
        d, s_ = o
        l = "h" if mn == "pmulhw" else "w"
        t = "int32_t" if mn == "pmulhw" else "uint32_t"
        return f"{{ xmm_t b_ = {xget(s_)}; " + " ".join(f"x{d.reg}_.w[{i}] = (uint16_t)(((({t})x{d.reg}_.{l}[{i}] * b_.{l}[{i}])) >> 16);" for i in range(8)) + " }"
    if mn == "pshufb":
        d, s_ = o
        return (f"{{ xmm_t a_ = x{d.reg}_, m_ = {xget(s_)}; for (int i_ = 0; i_ < 16; i_++) "
                f"x{d.reg}_.b[i_] = (m_.b[i_] & 0x80) ? 0 : a_.b[m_.b[i_] & 15]; }}")
    if mn in ("addsubps", "addsubpd"):
        d, s_ = o
        if mn == "addsubps":
            return (f"{{ xmm_t b_ = {xget(s_)}; x{d.reg}_.f[0] -= b_.f[0]; x{d.reg}_.f[1] += b_.f[1]; "
                    f"x{d.reg}_.f[2] -= b_.f[2]; x{d.reg}_.f[3] += b_.f[3]; }}")
        return f"{{ xmm_t b_ = {xget(s_)}; x{d.reg}_.d[0] -= b_.d[0]; x{d.reg}_.d[1] += b_.d[1]; }}"
    if mn == "pinsrw":
        d, s_, imm = o
        return f"x{d.reg}_.w[{imm.value & 7}] = (uint16_t)({read(s_, 2) if s_.kind == 'mem' else read(s_)});"
    if mn == "pextrw" and o[1].kind == "xmm":
        d, s_, imm = o
        return write(d, f"(uint64_t)x{s_.reg}_.w[{imm.value & 7}]", 4 if d.size != 8 else 8)
    if mn == "palignr":
        d, s_, imm = o
        k = imm.value
        return (f"{{ uint8_t t_[32]; xmm_t b_ = {xget(s_)}; memcpy(t_, &b_, 16); memcpy(t_ + 16, &x{d.reg}_, 16); "
                f"for (int i_ = 0; i_ < 16; i_++) x{d.reg}_.b[i_] = i_ + {k} < 32 ? t_[i_ + {k}] : 0; }}")
    if mn in ("phaddd", "phaddw"):
        d, s_ = o
        lane, n = ("u", 4) if mn == "phaddd" else ("w", 8)
        h = n // 2
        sets = " ".join(f"x{d.reg}_.{lane}[{i}] = a_.{lane}[{2 * i}] + a_.{lane}[{2 * i + 1}];" for i in range(h))
        sets += " " + " ".join(f"x{d.reg}_.{lane}[{h + i}] = b_.{lane}[{2 * i}] + b_.{lane}[{2 * i + 1}];" for i in range(h))
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; {sets} }}"
    if mn == "pmaddubsw":                    # unsigned bytes of d times signed bytes of s, pairs summed, saturated
        d, s_ = o
        return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; for (int i_ = 0; i_ < 8; i_++) {{ "
                f"int v_ = a_.b[2 * i_] * b_.c[2 * i_] + a_.b[2 * i_ + 1] * b_.c[2 * i_ + 1]; "
                f"x{d.reg}_.h[i_] = (int16_t)(v_ > 32767 ? 32767 : v_ < -32768 ? -32768 : v_); }} }}")
    return None


def lift_mmx(mn, o):
    """MMX operations whose result isn't the low half of the SSE one (the rest are)."""
    m = re.fullmatch(r"punpckh(bw|wd|dq)", mn)
    if m:                                    # the high halves of 8 bytes
        lane, _, n = LANES[{"bw": "b", "wd": "w", "dq": "d"}[m.group(1)]]
        n //= 2
        d, s_ = o
        sets = " ".join(f"x{d.reg}_.{lane}[{2 * i}] = a_.{lane}[{n // 2 + i}]; x{d.reg}_.{lane}[{2 * i + 1}] = b_.{lane}[{n // 2 + i}];"
                        for i in range(n // 2))
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; {sets} }}"
    if mn in ("packuswb", "packsswb", "packssdw"):
        d, s_ = o
        src, n = ("h", 4) if mn != "packssdw" else ("i", 2)
        dl, sat = {"packuswb": ("b", "SAT_U8"), "packsswb": ("c", "SAT_S8"), "packssdw": ("h", "SAT_S16")}[mn]
        sets = " ".join(f"x{d.reg}_.{dl}[{i}] = {sat}(a_.{src}[{i}]); x{d.reg}_.{dl}[{n + i}] = {sat}(b_.{src}[{i}]);" for i in range(n))
        return f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; {sets} x{d.reg}_.q[1] = 0; }}"
    if mn == "psadbw":
        d, s_ = o
        return (f"{{ xmm_t b_ = {xget(s_)}; uint64_t t_ = 0; for (int i_ = 0; i_ < 8; i_++) "
                f"t_ += x{d.reg}_.b[i_] > b_.b[i_] ? x{d.reg}_.b[i_] - b_.b[i_] : b_.b[i_] - x{d.reg}_.b[i_]; x{d.reg}_.q[0] = t_; }}")
    if mn == "movdq2q":
        d, s_ = o
        return f"x{d.reg}_.q[0] = x{s_.reg}_.q[0];"
    if mn == "movq2dq":
        d, s_ = o
        return f"x{d.reg}_ = XQ(x{s_.reg}_.q[0]);"
    if mn == "pshufw":
        d, s_, imm = o
        k = imm.value
        return "{ xmm_t a_ = " + xget(s_) + "; " + " ".join(f"x{d.reg}_.w[{i}] = a_.w[{(k >> (2 * i)) & 3}];" for i in range(4)) + " }"
    return None


# Saturating packed adds and subtracts: lane view, C type of the wide sum, saturation.
PSAT = {"paddsb": ("c", "SAT_S8", "+"), "paddsw": ("h", "SAT_S16", "+"), "psubsb": ("c", "SAT_S8", "-"), "psubsw": ("h", "SAT_S16", "-"),
        "paddusb": ("b", "SAT_U8", "+"), "paddusw": ("w", "SAT_U16", "+"), "psubusb": ("b", "SAT_U8", "-"), "psubusw": ("w", "SAT_U16", "-")}


def lift_vector_sat(mn, o):
    if mn in PSAT:
        lane, sat, op = PSAT[mn]
        n = 16 if lane in "bc" else 8
        d, s_ = o
        return (f"{{ xmm_t b_ = {xget(s_)}; for (int i_ = 0; i_ < {n}; i_++) "
                f"x{d.reg}_.{lane}[i_] = {sat}((int32_t)x{d.reg}_.{lane}[i_] {op} (int32_t)b_.{lane}[i_]); }}")
    if mn == "pmaddwd":
        d, s_ = o
        return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; for (int i_ = 0; i_ < 4; i_++) "
                f"x{d.reg}_.u[i_] = (uint32_t)((int32_t)a_.h[2 * i_] * b_.h[2 * i_] + (int32_t)a_.h[2 * i_ + 1] * b_.h[2 * i_ + 1]); }}")
    if mn in ("packuswb", "packsswb", "packssdw"):
        d, s_ = o
        src, n = ("h", 8) if mn != "packssdw" else ("i", 4)
        dl, sat = {"packuswb": ("b", "SAT_U8"), "packsswb": ("c", "SAT_S8"), "packssdw": ("h", "SAT_S16")}[mn]
        return (f"{{ xmm_t a_ = x{d.reg}_, b_ = {xget(s_)}; for (int i_ = 0; i_ < {n}; i_++) {{ "
                f"x{d.reg}_.{dl}[i_] = {sat}(a_.{src}[i_]); x{d.reg}_.{dl}[{n} + i_] = {sat}(b_.{src}[i_]); }} }}")
    if mn == "psadbw":
        d, s_ = o
        return (f"{{ xmm_t b_ = {xget(s_)}; for (int h_ = 0; h_ < 2; h_++) {{ uint64_t t_ = 0; for (int i_ = 0; i_ < 8; i_++) {{ "
                f"int a1_ = x{d.reg}_.b[8 * h_ + i_], b1_ = b_.b[8 * h_ + i_]; t_ += a1_ > b1_ ? a1_ - b1_ : b1_ - a1_; }} "
                f"x{d.reg}_.q[h_] = t_; }} }}")
    m = re.fullmatch(r"p(avg|min|max)(ub|uw|sw|b|w)", mn)
    if m and (m.group(1) == "avg" and m.group(2) in ("b", "w") or m.group(1) != "avg" and m.group(2) in ("ub", "sw")):
        kind, k = m.groups()
        lane, n = {"b": ("b", 16), "w": ("w", 8), "ub": ("b", 16), "sw": ("h", 8)}[k]
        d, s_ = o
        e = {"avg": "(a_ + b1_ + 1) >> 1", "min": "a_ < b1_ ? a_ : b1_", "max": "a_ > b1_ ? a_ : b1_"}[kind]
        return (f"{{ xmm_t b_ = {xget(s_)}; for (int i_ = 0; i_ < {n}; i_++) {{ int32_t a_ = x{d.reg}_.{lane}[i_], b1_ = b_.{lane}[i_]; "
                f"x{d.reg}_.{lane}[i_] = {e}; }} }}")
    return None

# ---- atomics, divide, multiply, bit tests -------------------------------------------------
def lift_atomic(mn, o, locked):
    if mn == "cmpxchg16b":                   # rdx:rax against [m]: equal -> store rcx:rbx, else load
        (d,) = o
        return ("{ unsigned __int128 exp_ = ((unsigned __int128)r2_ << 64) | r0_, new_ = ((unsigned __int128)r1_ << 64) | r3_; "
                f"int ok_ = __atomic_compare_exchange_n((unsigned __int128 *)(uintptr_t)({d.addr}), &exp_, new_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); "
                "if (!ok_) { r0_ = (uint64_t)exp_; r2_ = (uint64_t)(exp_ >> 64); } fk = FK_RAW; fb = ok_; }")
    if mn == "cmpxchg":
        d, s_ = o
        n = d.size
        if d.kind != "mem":
            raise Unsupported("cmpxchg to a register")
        t = CTYPE[n]
        return (f"{{ {t} exp_ = ({t})r0_, old_; old_ = exp_; "
                f"int ok_ = __atomic_compare_exchange_n(({t} *)(uintptr_t)({d.addr}), &old_, ({t}){read(s_)}, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); "
                f"(void)ok_; {write(parse_operand({1: 'al', 2: 'ax', 4: 'eax', 8: 'rax'}[n], 0), 'old_')} "
                f"{flags('FK_SUB', '(uint64_t)exp_', '(uint64_t)old_', f'((uint64_t)exp_ - (uint64_t)old_) & {MASK[n]}', n)} }}")
    if mn == "xadd":
        d, s_ = o
        n = d.size
        t = CTYPE[n]
        if d.kind != "mem":
            raise Unsupported("xadd to a register")
        return (f"{{ {t} b_ = ({t}){read(s_)}; {t} a_ = __atomic_fetch_add(({t} *)(uintptr_t)({d.addr}), b_, __ATOMIC_SEQ_CST); "
                f"{write(s_, 'a_')} {flags('FK_ADD', '(uint64_t)a_', '(uint64_t)b_', f'((uint64_t)a_ + b_) & {MASK[n]}', n)} }}")
    if mn == "xchg" and len(o) == 2 and "mem" in (o[0].kind, o[1].kind):
        m_, r_ = (o[0], o[1]) if o[0].kind == "mem" else (o[1], o[0])
        t = CTYPE[m_.size]
        return f"{{ {t} old_ = __atomic_exchange_n(({t} *)(uintptr_t)({m_.addr}), ({t}){read(r_)}, __ATOMIC_SEQ_CST); {write(r_, 'old_')} }}"
    if locked and mn in ("add", "sub", "and", "or", "xor", "inc", "dec") and o[0].kind == "mem":
        d = o[0]
        n, t = d.size, CTYPE[d.size]
        b = "1" if mn in ("inc", "dec") else imm_for(o[1], n)
        fn = {"add": "add", "inc": "add", "sub": "sub", "dec": "sub", "and": "and", "or": "or", "xor": "xor"}[mn]
        op = {"add": "+", "sub": "-", "and": "&", "or": "|", "xor": "^"}[fn]
        kind = {"add": "FK_ADD", "sub": "FK_SUB", "inc": "FK_INC", "dec": "FK_DEC"}.get(mn, "FK_LOGIC")
        fb = "cf_" if mn in ("inc", "dec") else "b_"
        return (f"{{ uint64_t cf_ = CC_B, b_ = {b}; uint64_t a_ = __atomic_fetch_{fn}(({t} *)(uintptr_t)({d.addr}), ({t})b_, __ATOMIC_SEQ_CST); "
                f"(void)cf_; {flags(kind, 'a_', fb, f'(a_ {op} b_) & {MASK[n]}', n)} }}")
    if mn in ("div", "idiv", "mul") or (mn == "imul" and len(o) == 1):
        (s_,) = o
        n = s_.size
        bits = n * 8
        signed = mn in ("idiv", "imul")
        if n == 1:                           # al * src -> ax; ax / src -> al, remainder ah
            ax = parse_operand("ax", 0)
            if mn in ("mul", "imul"):
                cast = "(int16_t)(int8_t)" if signed else "(uint16_t)(uint8_t)"
                over = "p_ != (int16_t)(int8_t)p_" if signed else "(p_ >> 8) != 0"
                return (f"{{ int32_t p_ = (int32_t)({cast}r0_) * (int32_t)({cast}{read(s_)}); p_ &= 0xffff; "
                        f"{'if (p_ & 0x8000) p_ -= 0x10000; ' if signed else ''}{write(ax, '(uint64_t)(p_ & 0xffff)')} "
                        f"uint64_t o_ = {over}; {flags('FK_MUL', '0', 'o_', '(uint64_t)p_', 1)} }}")
            if signed:
                return (f"{{ int32_t num_ = (int16_t)r0_, den_ = (int8_t){read(s_)}; if (!den_) __builtin_trap(); "
                        f"int32_t q_ = num_ / den_, r_ = num_ % den_; if (q_ != (int8_t)q_) __builtin_trap(); "
                        f"{write(ax, '((uint64_t)(uint8_t)r_ << 8) | (uint8_t)q_')} }}")
            return (f"{{ uint32_t num_ = (uint16_t)r0_, den_ = (uint8_t){read(s_)}; if (!den_) __builtin_trap(); "
                    f"uint32_t q_ = num_ / den_, r_ = num_ % den_; if (q_ > 0xff) __builtin_trap(); "
                    f"{write(ax, '((uint64_t)r_ << 8) | q_')} }}")
        lo, hi = (f"(r0_ & {MASK[n]})", f"(r2_ & {MASK[n]})")
        wide = "__int128" if n == 8 else "int64_t"
        uwide = "unsigned __int128" if n == 8 else "uint64_t"
        st, ut = STYPE[n], CTYPE[n]
        ra, rd = parse_operand({2: "ax", 4: "eax", 8: "rax"}[n], 0), parse_operand({2: "dx", 4: "edx", 8: "rdx"}[n], 0)
        if mn in ("div", "idiv"):
            if signed:
                return (f"{{ {wide} num_ = ({wide})(((({uwide}){hi}) << {bits}) | {lo}); {st} den_ = ({st}){read(s_)}; "
                        f"if (!den_) __builtin_trap(); {wide} q_ = num_ / den_, r_ = num_ % den_; "
                        f"if (q_ != ({st})q_) __builtin_trap(); {write(ra, '(uint64_t)q_')} {write(rd, '(uint64_t)r_')} }}")
            return (f"{{ {uwide} num_ = ((({uwide}){hi}) << {bits}) | {lo}; {ut} den_ = ({ut}){read(s_)}; "
                    f"if (!den_) __builtin_trap(); {uwide} q_ = num_ / den_, r_ = num_ % den_; "
                    f"if (q_ != ({ut})q_) __builtin_trap(); {write(ra, '(uint64_t)q_')} {write(rd, '(uint64_t)r_')} }}")
        if signed:
            return (f"{{ {wide} p_ = ({wide})({st}){lo} * ({wide})({st}){read(s_)}; {write(ra, '(uint64_t)p_')} "
                    f"{write(rd, f'(uint64_t)(p_ >> {bits})')} uint64_t o_ = p_ != ({st})p_; {flags('FK_MUL', '0', 'o_', '(uint64_t)p_', n)} }}")
        return (f"{{ {uwide} p_ = ({uwide}){lo} * ({uwide})({ut}){read(s_)}; {write(ra, '(uint64_t)p_')} "
                f"{write(rd, f'(uint64_t)(p_ >> {bits})')} uint64_t o_ = (p_ >> {bits}) != 0; {flags('FK_MUL', '0', 'o_', '(uint64_t)p_', n)} }}")
    if mn in ("bsf", "bsr"):                 # a zero source sets ZF and leaves the destination
        d, s_ = o
        n = d.size
        idx = "__builtin_ctzll(v_)" if mn == "bsf" else "(63 - __builtin_clzll(v_))"
        return (f"{{ uint64_t v_ = {read(s_)} & {MASK[n]}; if (v_) {{ {write(d, idx)} }} "
                f"fk = FK_RAW; fb = v_ == 0; }}")
    if mn in ("tzcnt", "lzcnt", "popcnt"):
        d, s_ = o
        n = d.size
        bits = n * 8
        expr = {"tzcnt": f"v_ ? (uint64_t)__builtin_ctzll(v_) : {bits}",
                "lzcnt": f"v_ ? (uint64_t)(__builtin_clzll(v_) - {64 - bits}) : {bits}",
                "popcnt": "(uint64_t)__builtin_popcountll(v_)"}[mn]
        cf = "0" if mn == "popcnt" else ("(v_ == 0)" if mn == "tzcnt" else "(v_ == 0)")
        zf = "(v_ == 0)" if mn == "popcnt" else "(r_ == 0)"
        return (f"{{ uint64_t v_ = {read(s_)} & {MASK[n]}, r_ = {expr}; {write(d, 'r_')} "
                f"fk = FK_RAW; fb = {zf} | ({cf} << 2); }}")
    if mn in ("shld", "shrd"):
        d, s_, c_ = o
        n = d.size
        bits = n * 8
        cnt = str(c_.value) if c_.kind == "imm" else read(c_, 1)
        if mn == "shld":
            expr = f"(a_ << k_) | (b_ >> ({bits} - k_))"
            return (f"{{ uint64_t k_ = ({cnt}) & {63 if bits == 64 else 31}, a_ = {read(d)}, b_ = {read(s_)} & {MASK[n]}; "
                    f"if (k_) {{ uint64_t r_ = ({expr}) & {MASK[n]}; {write(d, 'r_')} {flags('FK_SHL', 'a_', 'k_', 'r_', n)} }}{zero_count(d)} }}")
        expr = f"(a_ >> k_) | (b_ << ({bits} - k_))"
        return (f"{{ uint64_t k_ = ({cnt}) & {63 if bits == 64 else 31}, a_ = {read(d)} & {MASK[n]}, b_ = {read(s_)}; "
                f"if (k_) {{ uint64_t r_ = ({expr}) & {MASK[n]}; {write(d, 'r_')} uint64_t c_ = (a_ >> (k_ - 1)) & 1; "
                f"{flags('FK_CF', 'a_', 'c_', 'r_', n)} }}{zero_count(d)} }}")
    if mn in ("bts", "btr", "btc"):
        d, s_ = o
        if d.kind == "mem" and s_.kind != "imm":
            raise Unsupported(f"{mn} memory with a register bit index")
        n = d.size
        bit = f"({read(s_, n) if s_.kind != 'imm' else s_.value} & {n * 8 - 1})"
        newv = {"bts": "a_ | m_", "btr": "a_ & ~m_", "btc": "a_ ^ m_"}[mn]
        return f"{{ uint64_t a_ = {read(d)}, m_ = 1ull << {bit}; uint64_t c_ = (a_ & m_) != 0; {write(d, newv)} fk = FK_CF; fb = c_; }}"
    return None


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
BRANCH = re.compile(r"^(j[a-z]+|call|ret)\b\s*(.*)$")


def unprefix(mn, ops):
    """MPX's bnd prefix (f2 on a branch: MSVC's /guard and CRT code) changes nothing without MPX;
    objdump shows it as `repne` before the branch."""
    if mn in ("repne", "bnd"):
        m = BRANCH.match(ops)
        if m:
            return m.group(1), m.group(2).strip()
    return mn, ops


def disassemble(dll, start, end):
    out = subprocess.run([fo.OBJDUMP, "-d", "--no-show-raw-insn", "-M", "intel", f"--start-address={start:#x}",
                          f"--stop-address={end:#x}", dll], capture_output=True, text=True).stdout
    insns = []
    for line in out.splitlines():
        m = LINE.match(line)
        if m:
            ops = m.group(3).split("#")[0]
            ops = re.sub(r"\s*<[^>]*>", "", ops).strip()
            insns.append((int(m.group(1), 16), *unprefix(m.group(2), ops)))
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
                    yield (int(m.group(1), 16), *unprefix(m.group(2), ops))


def disassemble_range(path, start, end):
    """Every instruction in [start, end) of an image, as (va, mnemonic, operands), in one run."""
    cmd = [fo.OBJDUMP, "-d", "--no-show-raw-insn", "-M", "intel", f"--start-address={start:#x}",
           f"--stop-address={end:#x}", path]
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True, bufsize=1 << 20) as p:
        for line in p.stdout:
            m = LINE.match(line)
            if m:
                ops = re.sub(r"\s*<[^>]*>", "", m.group(3).split("#")[0]).strip()
                yield (int(m.group(1), 16), *unprefix(m.group(2), ops))


PADDING = ("int3", "nop", "data16")
# An image that dyld slides (Mach-O): the name of the variable holding its slide, which every
# absolute address in its lifted code is relative to. None for GameAssembly, which the loader
# maps at its preferred base.
SLIDE = [None]


PREFIX = ["f"]      # lifted functions are named <prefix>_<address> (one prefix per image in a link)
# What gs: points at: "tsd" (macOS: the thread's pthread TSD array), "teb" (Windows code: the
# thread's TEB, which the loader keeps under a pthread key), or None (not lifted).
GS = ["tsd"]
# Resume points: function start -> addresses inside it where execution can resume after an
# exception (catch continuations). Such a function keeps a frame record (rt_frame) so the runtime
# can longjmp back into it (rt_resume).
RESUME = {}
NO_PARTIAL_SPILL = [False]                    # (debugging: every call stores and reloads everything)
CUT_SAVED = []                               # functions whose tail the trailing cut would have dropped


def resolve_direct(chunk_files, lifted):
    """Calls to a known address are lifted as `/*D:target*/rt_call(c, ...)`. Once the whole image
    is lifted, those whose target was lifted too call it directly, skipping the runtime's lookup,
    unless the runtime disabled that function (a subset run, or code rewritten at startup): the
    index is the target's in the sorted lifted table, the same one rt_direct_en is indexed by."""
    idx = {v: i for i, v in enumerate(sorted(lifted))}
    pat = re.compile(r"/\*D:([0-9a-f]+)\*/rt_call\(c, (.*?)\);")
    direct = 0
    for path in chunk_files:
        text = open(path).read()
        used = set()

        def repl(m):
            nonlocal direct
            t = int(m.group(1), 16)
            if t not in idx:
                return f"rt_call(c, {m.group(2)});"
            used.add(t)
            direct += 1
            return f"if (DIRECT_OK({idx[t]})) {PREFIX[0]}_{t:x}(c); else rt_call(c, {m.group(2)});"
        text = pat.sub(repl, text)
        head, _, rest = text.partition("\n")
        decls = "".join(f"void {PREFIX[0]}_{t:x}(cpu_t *);\n" for t in sorted(used))
        with open(path, "w") as f:
            f.write(head + "\n" + decls + rest)
    return direct


def absolute(a):
    """An address in the image as C: the address itself, or slide + address."""
    a &= 2**64 - 1
    return f"(S_ + 0x{a:x}ull)" if SLIDE[0] else f"0x{a:x}ull"


SWITCHES = {}       # va of a `jmp reg` -> the targets of its jump table (set per function)
ENTRIES = [set()]   # starts of whole functions (empty: unknown, every outside jump is a tail call)
FUNC = []           # the function being lifted: its [start, end) ranges (the primary piece first)
PDATA = {}          # id(pe) -> (entries, pieces): see pdata_info


def pdata_info(pe):
    """MSVC splits some functions into several .pdata pieces; a later piece's unwind info has
    UNW_FLAG_CHAININFO and points back at the previous one. Returns (entries, pieces): the starts
    of whole functions (pieces that chain to nothing), and for each of those that has more pieces,
    their [start, end) ranges."""
    if id(pe) in PDATA:
        return PDATA[id(pe)]
    import struct
    opt = struct.unpack_from("<I", pe.d, 0x3C)[0] + 24
    rva, size = struct.unpack_from("<II", pe.d, opt + 112 + 8 * 3)
    parent, ends = {}, {}
    for i in range(size // 12):
        b, e, u = struct.unpack_from("<III", pe.d, pe.rva_to_off(rva) + 12 * i)
        ends[b] = e
        off = pe.rva_to_off(u & ~1)
        if (pe.d[off] >> 3) & 4:                                   # UNW_FLAG_CHAININFO
            parent[b] = struct.unpack_from("<I", pe.d, off + 4 + ((pe.d[off + 2] + 1) & ~1) * 2)[0]

    def root(x):
        for _ in range(64):
            if x not in parent:
                return x
            x = parent[x]
        return x
    pieces = {}
    for b in parent:
        pieces.setdefault(pe.base + root(b), []).append((pe.base + b, pe.base + ends[b]))
    entries = {pe.base + b for b in ends if b not in parent}
    PDATA[id(pe)] = (entries, pieces)
    return PDATA[id(pe)]
BYTE_LOAD = re.compile(r"^(e\w+|r\w+d), byte ptr \[(\w+) \+ (\w+) \+ (0x[0-9a-f]+)\]$")
TABLE_LOAD = re.compile(r"^(e\w+|r\w+d), dword ptr \[(\w+) \+ 4\*(\w+) \+ (0x[0-9a-f]+)\]$")


TABLES = []                                  # find_switches: the [lo, hi) of each table it read
# The arm64 runtime reports an SSSE3 CPU (rt_cpuid), so code behind a check for AVX or SSE4 never
# runs there: with SSSE3_ONLY set, such instructions are lifted as traps rather than failing the
# function (the x86 build leaves it clear: Rosetta reports newer CPUs).
SSSE3_ONLY = [False]
SSE4 = {"aesenc", "aesenclast", "aesdec", "aesdeclast", "aesimc", "aeskeygenassist", "pclmulqdq",   # AES-NI,
        "mulx", "rorx", "sarx", "shlx", "shrx", "andn", "bzhi", "pdep", "pext", "adcx", "adox",          # BMI, ADX,
        "sha1rnds4", "sha1nexte", "sha1msg1", "sha1msg2", "sha256rnds2", "sha256msg1", "sha256msg2",    # SHA
        "ptest", "blendps", "blendpd", "blendvps", "blendvpd", "pblendvb", "pblendw", "pcmpistri", "pcmpestri",
        "pcmpistrm", "pcmpestrm", "pminsb", "pminsd", "pminuw", "pminud", "pmaxsb", "pmaxsd", "pmaxuw", "pmaxud",
        "pmulld", "pmuldq", "pcmpeqq", "pcmpgtq", "packusdw", "phminposuw", "pmovsxbw", "pmovsxbd", "pmovsxbq",
        "pmovsxwd", "pmovsxwq", "pmovsxdq", "pmovzxbw", "pmovzxbd", "pmovzxbq", "pmovzxwd", "pmovzxwq", "pmovzxdq",
        "pextrb", "pextrd", "pextrq", "pinsrb", "pinsrd", "pinsrq", "extractps", "insertps", "roundss", "roundsd",
        "roundps", "roundpd", "dpps", "dppd", "mpsadbw", "movntdqa", "crc32"}


def past_isa(mn):
    return SSSE3_ONLY[0] and ((mn.startswith("v") and mn != "vzeroupper") or mn in SSE4)


def find_switches(insns, pe, start, end):
    """MSVC's switch: cmp idx, N; ja default; lea base, [__ImageBase]; mov r32, [base + 4*idx +
    table rva]; add r, base; jmp r. Returns {jmp va: [targets]}."""
    out = {}
    if pe is None:
        return out
    for k, (va, mn, ops) in enumerate(insns):
        if mn != "jmp" or ops not in REGS:
            continue
        load = bound = btable = None
        for j in range(k - 1, max(-1, k - 14), -1):
            pmn, pops = insns[j][1], insns[j][2]
            m = TABLE_LOAD.match(pops) if pmn == "mov" else None
            if m and load is None:
                load = m
                idx = m.group(3)
                continue
            bm = BYTE_LOAD.match(pops) if pmn == "movzx" and load is not None and btable is None else None
            if bm and REGS.get(bm.group(1), (None,))[0] == REGS[idx][0]:
                btable = int(bm.group(4), 16)    # two levels: a byte table indexes the dword table
                idx = bm.group(3)
            elif load is not None and pmn in ("movsxd", "mov", "movzx") and pops.partition(", ")[0] in REGS \
                    and REGS[pops.partition(", ")[0]][0] == REGS[idx][0] and pops.partition(", ")[2] in REGS:
                idx = pops.partition(", ")[2]    # the index was copied (sign-extended) from another register
            elif load is not None and pmn == "cmp":
                a, _, b = pops.partition(", ")
                if a in REGS and REGS[a][0] == REGS[idx][0] and re.fullmatch(r"0x[0-9a-f]+|\d+", b):
                    bound = int(b, 0)
                    break
        if btable is not None and bound is not None:
            boff = pe.rva_to_off(btable)
            if boff is None:
                continue
            TABLES.append((pe.base + btable, pe.base + btable + bound + 1))
            bound = max(pe.d[boff:boff + bound + 1])
        if load is not None and bound is None:   # no bounds check (__assume'd): the table runs while
            off0 = pe.rva_to_off(int(load.group(4), 16))   # its entries land in the function
            if off0 is not None:
                import struct
                n_ = 0
                while n_ < 1024 and pe.base + int(load.group(4), 16) + 4 * n_ < end:
                    t_ = pe.base + struct.unpack_from("<I", pe.d, off0 + 4 * n_)[0]
                    if not (start <= t_ < end or any(a <= t_ < b for a, b in FUNC)):
                        break
                    n_ += 1
                if n_:
                    bound = n_ - 1
        if load is None or bound is None or bound > 4096:
            continue
        TABLES.append((pe.base + int(load.group(4), 16), pe.base + int(load.group(4), 16) + 4 * (bound + 1)))
        table = pe.rva_to_off(int(load.group(4), 16))
        if table is None:
            continue
        import struct
        targets = [pe.base + struct.unpack_from("<I", pe.d, table + 4 * i)[0] for i in range(bound + 1)]
        if all(any(a <= x < b for a, b in FUNC) or start <= x < end for x in targets):
            out[va] = targets
    return out


def is_function_start(image, va):
    """Is va where one of the image's functions starts (LC_FUNCTION_STARTS)?"""
    import bisect
    st = getattr(image, "_starts", None)
    if st is None:
        st = image._starts = [s for s, _ in image.functions()]
    i = bisect.bisect_left(st, va)
    return i < len(st) and st[i] == va


def lift_function(dll, start, end, insns=None, pe=None, slide=None, image=None):
    """image: a macho.MachO for a Mach-O image (its data in code and jump tables)."""
    SLIDE[0] = slide
    # A linear sweep over a whole section (disassemble_all) can run out of step after data in the
    # code, such as the previous function's jump table, and swallow this function's first bytes.
    # Disassembling from the function's own start fixes the start; lift_insn rejects jumps that
    # land between decoded instructions, which is what a misstep later on looks like.
    if insns is None or not insns or insns[0][0] != start:
        insns = disassemble(dll, start, end)
    insns = list(insns)
    if image is not None and image.data:     # jump tables in the code are data, not instructions
        import bisect
        ds = [a for a, _ in image.data]
        def in_data(va):
            i = bisect.bisect_right(ds, va) - 1
            return i >= 0 and va < image.data[i][1]
        insns = [x for x in insns if not in_data(x[0])]
    clang_switches = {}
    if image is not None:                    # clang puts jump tables in the code, after the function's
        clang_switches = find_switches_clang(insns, image, start, end)   # code: drop what the
        tables = [(SWITCH_TABLES[v], SWITCH_TABLES[v] + 4 * len(t)) for v, t in clang_switches.items()]  # sweep made of them
        insns = [x for x in insns if not any(a <= x[0] < b for a, b in tables)]
        inside = [a for a, _ in tables if start < a < end]
        if inside:                           # nothing jumps past the last table: what follows it is
            lo = max(inside)                 # padding the sweep decoded, not code
            tgts = {int(t.group(1), 16) for _, mn, ops in insns if mn.startswith("j")
                    for t in [re.match(r"0x([0-9a-f]+)", ops)] if t}
            tgts |= {x for ts in clang_switches.values() for x in ts}
            if not any(lo <= x < end for x in tgts):
                insns = [x for x in insns if x[0] < lo]
    ranges = [(start, end)]
    entries = set()
    if pe is not None:
        entries, pieces = pdata_info(pe)
        if start not in entries:
            raise Unsupported("a later piece of another function (lifted with it)")
        # The function's other pieces, lifted into the same C function: jumps between them are
        # gotos. A piece that starts where the previous one ends is reached by falling through.
        for ps, pend in sorted(pieces.get(start, [])):
            ranges.append((ps, pend))
            insns += disassemble(dll, ps, pend)
        insns.sort()
    # MSVC can put a switch's jump table inside the function's range, after its code: the sweep
    # decoded the table as instructions. Those go, and the code after a table is decoded afresh.
    msvc_switches = {}
    if pe is not None:
        TABLES.clear()
        FUNC[:] = sorted(ranges)              # (find_switches checks targets against the pieces)
        msvc_switches = find_switches(insns, pe, start, end)
        for lo, hi in sorted(set(TABLES)):
            for a0, a1 in ranges:
                if a0 <= lo < a1:                     # (a table can fill a piece from its start)
                    insns = [x for x in insns if not lo <= x[0] < a1] + (disassemble(dll, hi, a1) if hi < a1 else [])
                    insns.sort()
    # Where each instruction ends (the return address of a call): the next instruction in the same
    # piece, else the piece's end. Taken before the trailing int3 padding is dropped: a function
    # ending in a call that never returns has its return address on the int3 after it, and the
    # unwinder must find that address inside the function.
    ends = {}
    for a0, a1 in ranges:
        vas = [x[0] for x in insns if a0 <= x[0] < a1]
        for v, nv in zip(vas, vas[1:] + [a1]):
            ends[v] = nv
    # Zero padding after the last return decodes as `add byte ptr [rax], al` and the like: when
    # nothing jumps past the last ret or jmp, what follows it isn't code.
    term = [k for k, x in enumerate(insns) if x[1] in ("ret", "jmp", "ud2", "hlt") or is_rep_ret(x)]
    if term and term[-1] < len(insns) - 1:
        cut = insns[term[-1] + 1][0]
        tg = {int(t.group(1), 16) for _, mn, ops in insns if mn.startswith("j") or mn == "call"
              for t in [re.match(r"0x([0-9a-f]+)", ops)] if t}
        # Also reached without a direct jump: catch continuations (a funclet returns their address),
        # setjmp continuations, and switch targets.
        direct = set(tg)
        tg |= set(RESUME.get(start, ()))
        tg |= {x for ts in list(msvc_switches.values()) + list(clang_switches.values()) for x in ts}
        if len(ranges) == 1 and not any(cut <= x < end for x in direct) and any(cut <= x < end for x in tg):
            CUT_SAVED.append(start)              # (relifts: functions an older lifter cut short)
        if len(ranges) == 1 and not any(cut <= x < end for x in tg):
            insns = insns[:term[-1] + 1]
    while insns and (insns[-1][1] in PADDING or (insns[-1][1], insns[-1][2]) == ("add", "byte ptr [rax], al")):
        # MSVC pads with int3, clang with multi-byte nops; zeros decode as add byte ptr [rax], al
        insns.pop()
    if not insns:
        raise Unsupported("empty")
    labels = {va for va, _, _ in insns}
    FUNC[:] = sorted(ranges)
    ENTRIES[0] = entries
    for (a0, a1), (b0, _) in zip(FUNC, FUNC[1:]):              # a piece must end in a jump or return,
        if a1 != b0:                                            # unless the next one follows it directly
            last = [x for x in insns if a0 <= x[0] < a1]
            while last and last[-1][1] == "int3":
                last.pop()
            if last and last[-1][1] not in ("ret", "jmp", "int3", "call", "ud2", "hlt") and not is_rep_ret(last[-1]):
                raise Unsupported("a piece falls off its end")
    SWITCHES.clear()
    SWITCHES.update(find_switches(insns, pe, start, end) if image is None else clang_switches)
    targets = {x for ts in SWITCHES.values() for x in ts}
    if not targets <= labels:
        raise Unsupported("switch target between instructions")
    for va, mn, ops in insns:
        if mn.startswith("j") or mn.startswith("loop"):
            t = re.match(r"0x([0-9a-f]+)", ops)
            if t:
                targets.add(int(t.group(1), 16))
    resume = sorted(x for x in RESUME.get(start, ()) if x in labels)
    global SPILL, RELOAD
    if resume or GS[0] not in CALL_SPILL or NO_PARTIAL_SPILL[0]:
        SPILL, RELOAD = SPILL_FULL, RELOAD_FULL
    else:
        SPILL, RELOAD = CALL_SPILL[GS[0]], CALL_RELOAD[GS[0]]
    targets |= set(resume)
    body = []
    locked = False
    for k, (va, mn, ops) in enumerate(insns):
        next_va = ends.get(va, insns[k + 1][0] if k + 1 < len(insns) else end)
        if mn == "lock":                     # objdump prints the prefix as its own line
            if va in targets:
                body.append(f"  L_{va:x}: ;")
            locked = True
            continue
        try:
            stmt = lift_insn(va, mn, ops, next_va, labels, locked)
        except (KeyError, ValueError, IndexError, AttributeError) as e:
            if not past_isa(mn):
                raise Unsupported(f"can't decode {mn} {ops} ({type(e).__name__})")
            stmt = "__builtin_trap();"
        except Unsupported:
            if not past_isa(mn):
                raise
            stmt = "__builtin_trap();"           # on a path for a CPU newer than the one reported
        if locked and va in targets:
            raise Unsupported("jump into a locked instruction")
        locked = False
        label = f"L_{va:x}: ;" if va in targets else ""
        body.append(f"  {label}{stmt}  // {mn} {ops}".rstrip())
    last = insns[-1][1]
    if last == "call" and image is not None and insns[-1][0] < end and is_function_start(image, end):
        # Falls through into the next function once the call returns (a label with a symbol of
        # its own, such as the bridge's seh_handler_ret): go on there, as a tail jump would.
        body.append("  " + lift_insn(end, "jmp", f"{end:#x}", end, labels) + f"  // (falls into {end:#x})")
    elif last == "call":                     # a call that never returns (IL2CPP's throw helpers)
        body.append("  __builtin_trap();  // the call above does not return")
    elif last not in ("ret", "jmp", "int3", "ud2", "hlt") and not is_rep_ret(insns[-1]):
        raise Unsupported("falls off the end")
    regs = ", ".join(f"r{i}_ = c->gpr[{i}]" for i in range(16))
    store = SPILL_FULL
    xmm = "; ".join(f"memcpy(&x{i}_, c->xmm[{i}], 16)" for i in range(16))
    return (f"void {PREFIX[0]}_{start:x}(cpu_t *c) {{\n"
            + (f"  const uint64_t S_ = {slide};\n" if slide else "") +
            f"  uint64_t {regs};\n"
            f"  xmm_t {', '.join(f'x{i}_' for i in range(16))}; {xmm};\n"
            + (f"  xmm_t {', '.join(f'x{i}_ = {{{{0}}}}' for i in range(16, 24))};\n" if any(f"x{i}_" in b for b in body for i in range(16, 24)) else "") +
            f"  int fk = FK_LOGIC, fsz = 8; uint64_t fa = 0, fb = 0, fr = 0;\n"
            + resume_prologue(start, resume, slide)
            + "\n".join(body) +
            f"\nout:\n  {'rt_frame_pop(&fr_); ' if resume else ''}{store}\n  (void)fk; (void)fsz; (void)fa; (void)fb; (void)fr;\n}}\n")


def resume_prologue(start, resume, slide):
    """For a function with resume points: its frame record, and the way back in after rt_resume
    longjmps here (every register reloaded from the resume context, then on at the address)."""
    if not resume:
        return ""
    s_ = "S_ + " if slide else ""
    pts = ", ".join(f"{s_}0x{x:x}ull" for x in resume)
    cases = " ".join(f"case 0x{x:x}ull: goto L_{x:x};" for x in resume)
    regs = " ".join(f"r{i}_ = fr_.ctx.gpr[{i}];" for i in range(16))
    xmm = " ".join(f"memcpy(&x{i}_, fr_.ctx.xmm[{i}], 16);" for i in range(16))
    return (f"  uint64_t pts_[] = {{{pts}}};\n"
            f"  rt_frame fr_; rt_frame_push(&fr_, c, r4_, pts_, {len(resume)});\n"
            f"  if (_setjmp(fr_.jb)) {{ c = fr_.c; {regs} {xmm} fk = FK_LOGIC;\n"
            f"    switch (fr_.rip{' - S_' if slide else ''}) {{ {cases} default: __builtin_trap(); }} }}\n")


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

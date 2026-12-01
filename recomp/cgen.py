"""C code for individual (non-control-flow) A64 instructions.

emit(insn) -> list of C statements operating on `CPU *c` and the function-local `Flags F`.
Control flow (b, bl, br, blr, ret, b.cond, cb(n)z, tb(n)z) is handled by recomp.emitter.
Raises Unsupported for anything not implemented, so gaps are loud.
"""
from __future__ import annotations

from recomp.a64 import COND, Insn

COND_MACRO = [f"C_{c.upper()}(F)" for c in COND]


class Unsupported(Exception):
    pass


# ---- register access --------------------------------------------------------------

def T(sf: int) -> str:
    return "uint64_t" if sf else "uint32_t"


def ST(sf: int) -> str:
    return "int64_t" if sf else "int32_t"


def X(n: int, sf: int = 1) -> str:
    """Read general register, 31 = zero."""
    if n == 31:
        return "0ull" if sf else "0u"
    return f"c->x[{n}]" if sf else f"(uint32_t)c->x[{n}]"


def XS(n: int, sf: int = 1) -> str:
    """Read general register, 31 = SP."""
    r = "c->sp" if n == 31 else f"c->x[{n}]"
    return r if sf else f"(uint32_t){r}"


def setX(n: int, sf: int, expr: str) -> list[str]:
    if n == 31:
        return []
    return [f"c->x[{n}] = {expr};" if sf else f"c->x[{n}] = (uint32_t)({expr});"]


def setXS(n: int, sf: int, expr: str) -> list[str]:
    tgt = "c->sp" if n == 31 else f"c->x[{n}]"
    return [f"{tgt} = {expr};" if sf else f"{tgt} = (uint32_t)({expr});"]


def lit(v: int, sf: int) -> str:
    return f"0x{v & 0xFFFFFFFFFFFFFFFF:x}ull" if sf else f"0x{v & 0xFFFFFFFF:x}u"


def mask(n: int) -> int:
    return (1 << n) - 1


def shifted(expr: str, kind: int, amt: int, sf: int) -> str:
    if amt == 0 and kind != 3:
        return expr
    if kind == 0:
        return f"(({T(sf)})({expr}) << {amt})"
    if kind == 1:
        return f"(({T(sf)})({expr}) >> {amt})"
    if kind == 2:
        return f"({T(sf)})(({ST(sf)})({expr}) >> {amt})"
    return f"ror{64 if sf else 32}({expr}, {amt})"


def extended(n: int, option: int, amt: int, sf: int) -> str:
    src = X(n, 1)
    base = {
        0: f"(uint64_t)(uint8_t){src}", 1: f"(uint64_t)(uint16_t){src}", 2: f"(uint64_t)(uint32_t){src}",
        3: f"(uint64_t){src}", 4: f"(uint64_t)(int64_t)(int8_t){src}", 5: f"(uint64_t)(int64_t)(int16_t){src}",
        6: f"(uint64_t)(int64_t)(int32_t){src}", 7: f"(uint64_t){src}",
    }[option]
    e = f"({base} << {amt})" if amt else base
    return e if sf else f"(uint32_t)({e})"


# ---- vector helpers -----------------------------------------------------------------

ELEM_U = {0: "b", 1: "h", 2: "s", 3: "d"}
ELEM_S = {0: "sb", 1: "sh", 2: "ss", 3: "sd"}
ELEM_UT = {0: "uint8_t", 1: "uint16_t", 2: "uint32_t", 3: "uint64_t"}
ELEM_ST = {0: "int8_t", 1: "int16_t", 2: "int32_t", 3: "int64_t"}


def lanes(size: int, q: int) -> int:
    return (16 if q else 8) >> size


def vloop(rd: int, n: int, body: str, init_from: int | None = None) -> list[str]:
    """Compute into a temporary V128 t (zeroed or copied from v[init_from]) then store to v[rd]."""
    init = f"c->v[{init_from}]" if init_from is not None else "(V128){0}"
    return [f"{{ V128 t = {init}; for (int i = 0; i < {n}; i++) {{ {body} }} c->v[{rd}] = t; }}"]


def fp_t(sz: int) -> tuple[str, str]:
    """(lane field, C type) for float lanes."""
    return ("fd", "double") if sz else ("f", "float")


# ---- main dispatch ---------------------------------------------------------------------

def emit(ins: Insn) -> list[str]:
    fn = _HANDLERS.get(ins.op)
    if fn is None:
        raise Unsupported(f"{ins.op}: {ins.text}")
    return fn(ins.f, ins)


def _addsub(f: dict, a: str, b: str, sf: int, dst_sp: bool) -> list[str]:
    sub, s = f["sub"], f["setflags"]
    if s:
        fn = ("sub" if sub else "add") + ("64f" if sf else "32f")
        expr = f"{fn}({a}, {b}, &F)" if sub else f"{fn}({a}, {b}, 0, &F)"
        out = setX(f["rd"], sf, expr)
        return out or [f"(void){expr};"]
    expr = f"{a} {'-' if sub else '+'} {b}"
    return (setXS if dst_sp else setX)(f["rd"], sf, expr)


def h_addsub_imm(f, ins):
    sf = f["sf"]
    return _addsub(f, XS(f["rn"], sf), lit(f["imm"], sf), sf, dst_sp=not f["setflags"])


def h_addsub_reg(f, ins):
    sf = f["sf"]
    b = shifted(X(f["rm"], sf), f["shift"], f["amount"], sf)
    return _addsub(f, X(f["rn"], sf), b, sf, dst_sp=False)


def h_addsub_ext(f, ins):
    sf = f["sf"]
    b = extended(f["rm"], f["option"], f["amount"], sf)
    return _addsub(f, XS(f["rn"], sf), b, sf, dst_sp=not f["setflags"])


def h_adcsbc(f, ins):
    sf = f["sf"]
    b = X(f["rm"], sf)
    if f["sub"]:
        b = f"~{b}" if sf else f"(uint32_t)~{b}"
    if f["setflags"]:
        expr = f"add{64 if sf else 32}f({X(f['rn'], sf)}, {b}, F.c, &F)"
        return setX(f["rd"], sf, expr) or [f"(void){expr};"]
    return setX(f["rd"], sf, f"{X(f['rn'], sf)} + {b} + F.c")


LOGIC_OP = {"and": "&", "orr": "|", "eor": "^", "ands": "&", "bic": "&", "orn": "|", "eon": "^", "bics": "&"}


def _logic(f, a: str, b: str, sf: int, dst_sp: bool) -> list[str]:
    opc = f["opc"]
    if opc in ("bic", "orn", "eon", "bics"):
        b = f"~{b}" if sf else f"(uint32_t)~{b}"
    expr = f"{a} {LOGIC_OP[opc]} {b}"
    if opc in ("ands", "bics"):
        out = [f"{{ {T(sf)} r = {expr}; logic{64 if sf else 32}f(r, &F);"] + [s for s in setX(f["rd"], sf, "r")] + ["}"]
        return [" ".join(out)]
    return (setXS if dst_sp else setX)(f["rd"], sf, expr)


def h_logic_imm(f, ins):
    sf = f["sf"]
    return _logic(f, X(f["rn"], sf), lit(f["imm"], sf), sf, dst_sp=f["opc"] != "ands")


def h_logic_reg(f, ins):
    sf = f["sf"]
    if f["opc"] == "orr" and f["rn"] == 31 and f["amount"] == 0:
        return setX(f["rd"], sf, X(f["rm"], sf))
    b = shifted(X(f["rm"], sf), f["shift"], f["amount"], sf)
    return _logic(f, X(f["rn"], sf), b, sf, dst_sp=False)


def h_movw(f, ins):
    sf, rd, sh, imm = f["sf"], f["rd"], f["shift"], f["imm16"]
    if f["opc"] == "movz":
        return setX(rd, sf, lit(imm << sh, sf))
    if f["opc"] == "movn":
        return setX(rd, sf, lit(~(imm << sh), sf))
    keep = ~(0xFFFF << sh) & mask(64 if sf else 32)
    return setX(rd, sf, f"({X(rd, sf)} & {lit(keep, sf)}) | {lit(imm << sh, sf)}")


def h_adr(f, ins):
    return setX(f["rd"], 1, f"G(0x{f['target']:x})")


def h_bitfield(f, ins):
    sf, rd, rn, immr, imms = f["sf"], f["rd"], f["rn"], f["immr"], f["imms"]
    size = 64 if sf else 32
    src = X(rn, sf)
    t, st = T(sf), ST(sf)
    if ins.op == "ubfm":
        if imms >= immr:
            w = imms - immr + 1
            e = f"(({src} >> {immr}) & {lit(mask(w), sf)})"
        else:
            e = f"(({t})({src} & {lit(mask(imms + 1), sf)}) << {size - immr})"
        return setX(rd, sf, e)
    if ins.op == "sbfm":
        if imms >= immr:
            w = imms - immr + 1
            # move field to the top, then arithmetic shift down
            e = f"({t})((({st})({t})({src} << {size - 1 - imms})) >> {size - w})"
        else:
            w = imms + 1
            lsb = size - immr
            e = f"({t})((({st})({t})({src} << {size - w})) >> {size - w - lsb})"
        return setX(rd, sf, e)
    # bfm
    dst = X(rd, sf)
    if imms >= immr:
        w = imms - immr + 1
        m = mask(w)
        e = f"({dst} & {lit(~m, sf)}) | (({src} >> {immr}) & {lit(m, sf)})"
    else:
        w, lsb = imms + 1, size - immr
        m = mask(w) << lsb
        e = f"({dst} & {lit(~m, sf)}) | ((({t})({src}) << {lsb}) & {lit(m, sf)})"
    return setX(rd, sf, e)


def h_extr(f, ins):
    sf, lsb = f["sf"], f["lsb"]
    size = 64 if sf else 32
    hi, lo = X(f["rn"], sf), X(f["rm"], sf)
    if lsb == 0:
        return setX(f["rd"], sf, lo)
    return setX(f["rd"], sf, f"(({T(sf)})({lo}) >> {lsb}) | (({T(sf)})({hi}) << {size - lsb})")


def h_dp1(f, ins):
    sf, opc = f["sf"], f["opc"]
    a = X(f["rn"], sf)
    n = 64 if sf else 32
    expr = {
        "rbit": f"rbit{n}({a})", "clz": f"clz{n}({a})", "cls": f"(clz{n}(({a}) ^ ({T(sf)})(({ST(sf)})({a}) >> 1) ) - 1)",
        "rev16": f"rev16_{n}({a})",
        "rev": f"__builtin_bswap{n}({a})",
        "rev32": f"rev32_64({a})",
    }[opc]
    return setX(f["rd"], sf, expr)


def h_dp2(f, ins):
    sf, opc = f["sf"], f["opc"]
    a, b = X(f["rn"], sf), X(f["rm"], sf)
    n = 64 if sf else 32
    m = n - 1
    expr = {
        "udiv": f"udiv{n}({a}, {b})",
        "sdiv": f"({T(sf)})sdiv{n}(({ST(sf)}){a}, ({ST(sf)}){b})",
        "lsl": f"({T(sf)})({a} << ({b} & {m}))",
        "lsr": f"({T(sf)})({a} >> ({b} & {m}))",
        "asr": f"({T(sf)})(({ST(sf)}){a} >> ({b} & {m}))",
        "ror": f"ror{n}({a}, (unsigned)({b} & {m}))",
    }[opc]
    return setX(f["rd"], sf, expr)


def h_dp3(f, ins):
    sf, opc = f["sf"], f["opc"]
    rd, rn, rm, ra = f["rd"], f["rn"], f["rm"], f["ra"]
    if opc in ("madd", "msub"):
        a, b, acc = X(rn, sf), X(rm, sf), X(ra, sf)
        op = "+" if opc == "madd" else "-"
        return setX(rd, sf, f"{acc} {op} ({T(sf)})({a} * {b})")
    if opc in ("smaddl", "smsubl"):
        p = f"(uint64_t)((int64_t)(int32_t){X(rn, 0)} * (int64_t)(int32_t){X(rm, 0)})"
        return setX(rd, 1, f"{X(ra, 1)} {'+' if opc == 'smaddl' else '-'} {p}")
    if opc in ("umaddl", "umsubl"):
        p = f"((uint64_t){X(rn, 0)} * (uint64_t){X(rm, 0)})"
        return setX(rd, 1, f"{X(ra, 1)} {'+' if opc == 'umaddl' else '-'} {p}")
    if opc == "smulh":
        return setX(rd, 1, f"smulh64((int64_t){X(rn)}, (int64_t){X(rm)})")
    if opc == "umulh":
        return setX(rd, 1, f"umulh64({X(rn)}, {X(rm)})")
    raise Unsupported(opc)


def h_csel(f, ins):
    sf, opc, cond = f["sf"], f["opc"], f["cond"]
    a, b = X(f["rn"], sf), X(f["rm"], sf)
    alt = {"csel": b, "csinc": f"({T(sf)})({b} + 1)", "csinv": f"({T(sf)})~{b}", "csneg": f"({T(sf)})(0 - {b})"}[opc]
    return setX(f["rd"], sf, f"{COND_MACRO[cond]} ? {a} : {alt}")


def h_ccmp(f, ins):
    sf = f["sf"]
    a = X(f["rn"], sf)
    b = lit(f["rm"], sf) if f["imm_form"] else X(f["rm"], sf)
    cmp = f"sub{64 if sf else 32}f({a}, {b}, &F)" if f["sub"] else f"add{64 if sf else 32}f({a}, {b}, 0, &F)"
    return [f"if ({COND_MACRO[f['cond']]}) (void){cmp}; else setnzcv(&F, {f['nzcv']});"]


# ---- loads / stores ----

def _int_load(kind, addr: str) -> tuple[str, int]:
    _, size, mn, sf = kind
    if mn in ("ldrsb", "ldrsh", "ldrsw"):
        st = {0: "int8_t", 1: "int16_t", 2: "int32_t"}[size]
        return f"({T(sf)})({ST(sf)})({st})L{8 << size}({addr})", sf
    return f"({T(sf)})L{8 << size}({addr})", sf


def _access(kind, rt: int, addr: str, load: bool) -> list[str]:
    if kind[0] == "int":
        _, size, mn, sf = kind
        if load:
            e, sf = _int_load(kind, addr)
            return setX(rt, sf, e) or [f"(void){e};"]
        return [f"S{8 << size}({addr}, ({ELEM_UT[size]}){X(rt, 1)});"]
    _, scale, is_load = kind
    if load:
        if scale == 4:
            return [f"c->v[{rt}] = L128({addr});"]
        return [f"{{ V128 t = {{0}}; t.{ELEM_U[scale]}[0] = L{8 << scale}({addr}); c->v[{rt}] = t; }}"]
    if scale == 4:
        return [f"S128({addr}, c->v[{rt}]);"]
    return [f"S{8 << scale}({addr}, c->v[{rt}].{ELEM_U[scale]}[0]);"]


def h_ldst(f, ins):
    kind, rt, rn, mode = f["kind"], f["rt"], f["rn"], f["mode"]
    load = (kind[0] == "int" and kind[2].startswith("ldr")) or (kind[0] == "fp" and kind[2])
    base = XS(rn, 1)
    if mode in ("uimm", "unscaled"):
        off = f["off"]
        a = base if off == 0 else f"{base} + {lit(off, 1)}" if off > 0 else f"{base} - {lit(-off, 1)}"
        return _access(kind, rt, a, load)
    if mode == "reg":
        a = f"{base} + {extended(f['rm'], f['option'], f['amount'], 1)}"
        return _access(kind, rt, a, load)
    off = f["off"]
    offs = f"{lit(off, 1)}" if off >= 0 else f"(uint64_t)-{lit(-off, 1)}"
    if mode == "pre":
        return [f"{{ uint64_t a = {base} + {offs};"] + _access(kind, rt, "a", load) + setXS(rn, 1, "a") + ["}"]
    if mode == "post":
        return [f"{{ uint64_t a = {base};"] + _access(kind, rt, "a", load) + setXS(rn, 1, f"a + {offs}") + ["}"]
    raise Unsupported(mode)


def h_prfm(f, ins):
    return []


def h_ldstp(f, ins):
    kind, rt, rt2, rn, off, mode, load = f["kind"], f["rt"], f["rt2"], f["rn"], f["off"], f["mode"], f["load"]
    base = XS(rn, 1)
    offs = f"{lit(off, 1)}" if off >= 0 else f"(uint64_t)-{lit(-off, 1)}"
    if mode == 1:
        a, wb = base, f"a + {offs}"
    elif mode == 3:
        a, wb = f"{base} + {offs}", "a"
    else:
        a, wb = f"{base} + {offs}", None
    out = [f"{{ uint64_t a = {a};"]
    if kind[0] == "int":
        scale = kind[1]
        signed = len(kind) > 2 and kind[2]
        n = 8 << scale
        sf = 1 if (scale == 3 or signed) else 0
        if load:
            cast = "(uint64_t)(int64_t)(int32_t)" if signed else ""
            out.append(f"uint64_t v1 = {cast}L{n}(a), v2 = {cast}L{n}(a + {1 << scale});")
            out += setX(rt, sf, "v1") + setX(rt2, sf, "v2")
        else:
            out.append(f"S{n}(a, ({ELEM_UT[scale]}){X(rt, 1)}); S{n}(a + {1 << scale}, ({ELEM_UT[scale]}){X(rt2, 1)});")
    else:
        scale = kind[1]
        step = 1 << scale
        if load:
            if scale == 4:
                out.append(f"V128 v1 = L128(a), v2 = L128(a + 16); c->v[{rt}] = v1; c->v[{rt2}] = v2;")
            else:
                e = ELEM_U[scale]
                out.append(f"V128 v1 = {{0}}, v2 = {{0}}; v1.{e}[0] = L{8 << scale}(a); v2.{e}[0] = L{8 << scale}(a + {step}); "
                           f"c->v[{rt}] = v1; c->v[{rt2}] = v2;")
        else:
            if scale == 4:
                out.append(f"S128(a, c->v[{rt}]); S128(a + 16, c->v[{rt2}]);")
            else:
                e = ELEM_U[scale]
                out.append(f"S{8 << scale}(a, c->v[{rt}].{e}[0]); S{8 << scale}(a + {step}, c->v[{rt2}].{e}[0]);")
    if wb:
        out += setXS(rn, 1, wb)
    out.append("}")
    return [" ".join(out)]


def h_ldr_lit(f, ins):
    a = f"G(0x{f['target']:x})"
    opc, v, rt = f["opc"], f["v"], f["rt"]
    if v:
        scale = 2 + opc
        if scale == 4:
            return [f"c->v[{rt}] = L128({a});"]
        return [f"{{ V128 t = {{0}}; t.{ELEM_U[scale]}[0] = L{8 << scale}({a}); c->v[{rt}] = t; }}"]
    if opc == 2:
        return setX(rt, 1, f"(uint64_t)(int64_t)(int32_t)L32({a})")
    return setX(rt, opc, f"L{64 if opc else 32}({a})")


def h_ldxr(f, ins):
    size, rt, rn = f["size"], f["rt"], f["rn"]
    if f["pair"]:
        raise Unsupported("ldxp")
    e = f"ldx{8 << size}(c, {XS(rn)})"
    return setX(rt, 1 if size == 3 else 0, e) or [f"(void){e};"]


def h_stxr(f, ins):
    size, rt, rn, rs = f["size"], f["rt"], f["rn"], f["rs"]
    if f["pair"]:
        raise Unsupported("stxp")
    e = f"stx{8 << size}(c, {XS(rn)}, ({ELEM_UT[size]}){X(rt, 1)})"
    return setX(rs, 0, e) or [f"(void){e};"]


def h_ldar(f, ins):
    size, rt, rn = f["size"], f["rt"], f["rn"]
    e = f"__atomic_load_n(({ELEM_UT[size]} *){XS(rn)}, __ATOMIC_ACQUIRE)"
    return setX(rt, 1 if size == 3 else 0, e) or [f"(void){e};"]


def h_stlr(f, ins):
    size, rt, rn = f["size"], f["rt"], f["rn"]
    return [f"__atomic_store_n(({ELEM_UT[size]} *){XS(rn)}, ({ELEM_UT[size]}){X(rt, 1)}, __ATOMIC_RELEASE);"]


def h_clrex(f, ins):
    return ["c->excl_addr = ~0ull;"]


def h_barrier(f, ins):
    return ["__atomic_thread_fence(__ATOMIC_SEQ_CST);"]


def h_hint(f, ins):
    return []


def _sysreg_key(t) -> int:
    op0, op1, crn, crm, op2 = t
    return (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2


def h_mrs(f, ins):
    key = f["sysreg"]
    if key == (3, 3, 13, 0, 2):
        return setX(f["rt"], 1, "c->tpidr")
    if key == (3, 3, 4, 4, 0):
        return setX(f["rt"], 1, "c->fpcr")
    if key == (3, 3, 4, 4, 1):
        return setX(f["rt"], 1, "c->fpsr")
    return setX(f["rt"], 1, f"bdr_read_sysreg(c, 0x{_sysreg_key(key):x})")


def h_msr(f, ins):
    key = f["sysreg"]
    if key == (3, 3, 4, 4, 0):
        return [f"c->fpcr = {X(f['rt'])};"]
    if key == (3, 3, 4, 4, 1):
        return [f"c->fpsr = {X(f['rt'])};"]
    return [f"bdr_write_sysreg(c, 0x{_sysreg_key(key):x}, {X(f['rt'])});"]


def h_brk(f, ins):
    return [f"bdr_brk(c, 0x{f['imm']:x}, G(0x{ins.addr:x})); return;"]


# ---- scalar floating point ----

def _ft(ftype: int) -> tuple[str, str, str]:
    """(getter, setter, C type) for ftype 0=s 1=d."""
    if ftype == 0:
        return "getS", "setS", "float"
    if ftype == 1:
        return "getD", "setD", "double"
    raise Unsupported("half-precision")


def h_fp2(f, ins):
    g, s, ty = _ft(f["ftype"])
    a, b = f"{g}(c, {f['rn']})", f"{g}(c, {f['rm']})"
    sfx = "_s" if f["ftype"] == 0 else "_d"
    fb = "f" if f["ftype"] == 0 else ""
    expr = {
        "fmul": f"{a} * {b}", "fdiv": f"{a} / {b}", "fadd": f"{a} + {b}", "fsub": f"{a} - {b}",
        "fmax": f"fmax{sfx}({a}, {b})", "fmin": f"fmin{sfx}({a}, {b})",
        "fmaxnm": f"__builtin_fmax{fb}({a}, {b})", "fminnm": f"__builtin_fmin{fb}({a}, {b})",
        "fnmul": f"-({a} * {b})",
    }[f["opc"]]
    return [f"{s}(c, {f['rd']}, {expr});"]


def h_fp1(f, ins):
    opc = f["opc"]
    if opc == "fcvt":
        dst = ins.text.split("\t")[1].split(",")[0][0]
        g, _, _ = _ft(f["ftype"])
        if dst == "d":
            return [f"setD(c, {f['rd']}, (double){g}(c, {f['rn']}));"]
        if dst == "s":
            return [f"setS(c, {f['rd']}, (float){g}(c, {f['rn']}));"]
        raise Unsupported("fcvt to half")
    g, s, ty = _ft(f["ftype"])
    a = f"{g}(c, {f['rn']})"
    fb = "f" if f["ftype"] == 0 else ""
    expr = {
        "fmov": a, "fabs": f"__builtin_fabs{fb}({a})", "fneg": f"-{a}", "fsqrt": f"__builtin_sqrt{fb}({a})",
        "frintn": f"__builtin_roundeven{fb}({a})", "frintp": f"__builtin_ceil{fb}({a})",
        "frintm": f"__builtin_floor{fb}({a})", "frintz": f"__builtin_trunc{fb}({a})",
        "frinta": f"__builtin_round{fb}({a})", "frintx": f"__builtin_rint{fb}({a})", "frinti": f"__builtin_rint{fb}({a})",
    }[opc]
    return [f"{s}(c, {f['rd']}, {expr});"]


def h_fp3(f, ins):
    g, s, ty = _ft(f["ftype"])
    fb = "f" if f["ftype"] == 0 else ""
    n, m, a = f"{g}(c, {f['rn']})", f"{g}(c, {f['rm']})", f"{g}(c, {f['ra']})"
    expr = {
        "fmadd": f"__builtin_fma{fb}({n}, {m}, {a})", "fmsub": f"__builtin_fma{fb}(-{n}, {m}, {a})",
        "fnmadd": f"__builtin_fma{fb}(-{n}, {m}, -{a})", "fnmsub": f"__builtin_fma{fb}({n}, {m}, -{a})",
    }[f["opc"]]
    return [f"{s}(c, {f['rd']}, {expr});"]


def h_fcmp(f, ins):
    g, _, _ = _ft(f["ftype"])
    b = "0.0" if f["zero"] else f"(double){g}(c, {f['rm']})"
    return [f"fcmp_d((double){g}(c, {f['rn']}), {b}, &F);"]


def h_fccmp(f, ins):
    g, _, _ = _ft(f["ftype"])
    return [f"if ({COND_MACRO[f['cond']]}) fcmp_d((double){g}(c, {f['rn']}), (double){g}(c, {f['rm']}), &F); "
            f"else setnzcv(&F, {f['nzcv']});"]


def h_fcsel(f, ins):
    g, s, _ = _ft(f["ftype"])
    return [f"{s}(c, {f['rd']}, {COND_MACRO[f['cond']]} ? {g}(c, {f['rn']}) : {g}(c, {f['rm']}));"]


def h_fmov_imm(f, ins):
    _, s, ty = _ft(f["ftype"])
    return [f"{s}(c, {f['rd']}, {f['value']!r});"]


def h_fmov_gen(f, ins):
    sf, ftype, rd, rn, opcode = f["sf"], f["ftype"], f["rd"], f["rn"], f["opcode"]
    if ftype == 2:  # top half of a 128-bit register
        if opcode == 6:
            return setX(rd, 1, f"c->v[{rn}].d[1]")
        return [f"c->v[{rd}].d[1] = {X(rn, 1)};"]
    if opcode == 6:  # to general
        return setX(rd, sf, f"c->v[{rn}].{'d' if sf else 's'}[0]")
    if sf:
        return [f"setV64(c, {rd}, {X(rn, 1)});"]
    return [f"{{ V128 t = {{0}}; t.s[0] = {X(rn, 0)}; c->v[{rd}] = t; }}"]


RND = {0: "rnd_n", 1: "rnd_p", 2: "rnd_m", 3: "rnd_z"}


def h_fcvt_int(f, ins):
    sf, ftype, rd, rn, rmode, opcode = f["sf"], f["ftype"], f["rd"], f["rn"], f["rmode"], f["opcode"]
    g, s, ty = _ft(ftype)
    if opcode in (2, 3) and rmode == 0:  # int -> float
        src = f"({ST(sf)}){X(rn, sf)}" if opcode == 2 else X(rn, sf)
        return [f"{s}(c, {rd}, ({ty}){src});"]
    rnd = "rnd_a" if opcode in (4, 5) else RND[rmode]
    signed = opcode in (0, 4)
    cv = ("cvt_s" if signed else "cvt_u") + ("64" if sf else "32")
    return setX(rd, sf, f"({T(sf)}){cv}({rnd}((double){g}(c, {rn})))")


def h_fcvt_fixed(f, ins):
    sf, ftype, rd, rn, fbits, rmode = f["sf"], f["ftype"], f["rd"], f["rn"], f["fbits"], f["rmode"]
    g, s, ty = _ft(ftype)
    scale = f"{float(1 << fbits)!r}"
    if rmode == 0:
        src = f"({ST(sf)}){X(rn, sf)}" if f["opcode"] == 2 else X(rn, sf)
        return [f"{s}(c, {rd}, ({ty})((double){src} / {scale}));"]
    cv = ("cvt_s" if f["opcode"] == 0 else "cvt_u") + ("64" if sf else "32")
    return setX(rd, sf, f"({T(sf)}){cv}(rnd_z((double){g}(c, {rn}) * {scale}))")


# ---- SIMD ----

def h_simd_logic(f, ins):
    q, opc, rd, rn, rm = f["q"], f["opc"], f["rd"], f["rn"], f["rm"]
    n = 2 if q else 1
    a, b, d = f"c->v[{rn}].d[i]", f"c->v[{rm}].d[i]", f"c->v[{rd}].d[i]"
    body = {
        "and": f"{a} & {b}", "bic": f"{a} & ~{b}", "orr": f"{a} | {b}", "orn": f"{a} | ~{b}",
        "eor": f"{a} ^ {b}", "bsl": f"({d} & {a}) | (~{d} & {b})",
        "bit": f"({a} & {b}) | ({d} & ~{b})", "bif": f"({a} & ~{b}) | ({d} & {b})",
    }[opc]
    return vloop(rd, n, f"t.d[i] = {body};")


def h_simd_modimm(f, ins):
    q, op, cmode, imm8, rd, opc = f["q"], f["op"], f["cmode"], f["imm8"], f["rd"], f["opc"]
    import struct as _s
    if opc == "fmov":
        if f["esize"] == 64:
            bitsv = _s.unpack("<Q", _s.pack("<d", f["value"]))[0]
            lanes64 = [bitsv, bitsv]
        else:
            b32 = _s.unpack("<I", _s.pack("<f", f["value"]))[0]
            lanes64 = [b32 | (b32 << 32)] * 2
        if not q:
            lanes64[1] = 0
        return [f"{{ V128 t; t.d[0] = 0x{lanes64[0]:x}ull; t.d[1] = 0x{lanes64[1]:x}ull; c->v[{rd}] = t; }}"]
    esize = f["esize"]
    if esize == 64:
        v = f["value"]
        return [f"{{ V128 t; t.d[0] = 0x{v:x}ull; t.d[1] = {f'0x{v:x}ull' if q else '0'}; c->v[{rd}] = t; }}"]
    if esize == 8:
        e = imm8 * 0x0101010101010101
    elif esize == 16:
        e = (imm8 << f["shift"]) & 0xFFFF
        e = e * 0x0001000100010001
    else:
        if "msl" in f:
            e = ((imm8 << f["msl"]) | mask(f["msl"])) & 0xFFFFFFFF
        else:
            e = (imm8 << f["shift"]) & 0xFFFFFFFF
        e = e * 0x0000000100000001
    if opc == "mvni":
        e = ~e & mask(64)
    if opc in ("movi", "mvni"):
        return [f"{{ V128 t; t.d[0] = 0x{e:x}ull; t.d[1] = {f'0x{e:x}ull' if q else '0'}; c->v[{rd}] = t; }}"]
    # orr / bic modify the destination in place
    n = 2 if q else 1
    expr = f"c->v[{rd}].d[i] | 0x{e:x}ull" if opc == "orr" else f"c->v[{rd}].d[i] & 0x{~e & mask(64):x}ull"
    return vloop(rd, n, f"t.d[i] = {expr};")


def h_simd_fp3(f, ins):
    q, sz, rd, rn, rm, opc = f["q"], f["sz"], f["rd"], f["rn"], f["rm"], f["opc"]
    fld, ty = fp_t(sz)
    ut = "d" if sz else "s"
    n = 1 if f["scalar"] else ((2 if q else 1) if sz else (4 if q else 2))
    a, b, d = f"c->v[{rn}].{fld}[i]", f"c->v[{rm}].{fld}[i]", f"c->v[{rd}].{fld}[i]"
    sfx = "_d" if sz else "_s"
    fb = "" if sz else "f"
    allones = "~0ull" if sz else "~0u"
    body = {
        "fadd": f"t.{fld}[i] = {a} + {b};", "fsub": f"t.{fld}[i] = {a} - {b};",
        "fmul": f"t.{fld}[i] = {a} * {b};", "fdiv": f"t.{fld}[i] = {a} / {b};",
        "fabd": f"t.{fld}[i] = __builtin_fabs{fb}({a} - {b});",
        "fmax": f"t.{fld}[i] = fmax{sfx}({a}, {b});", "fmin": f"t.{fld}[i] = fmin{sfx}({a}, {b});",
        "fmaxnm": f"t.{fld}[i] = __builtin_fmax{fb}({a}, {b});", "fminnm": f"t.{fld}[i] = __builtin_fmin{fb}({a}, {b});",
        "fmla": f"t.{fld}[i] = __builtin_fma{fb}({a}, {b}, {d});", "fmls": f"t.{fld}[i] = __builtin_fma{fb}(-{a}, {b}, {d});",
        "fcmeq": f"t.{ut}[i] = ({a} == {b}) ? {allones} : 0;", "fcmge": f"t.{ut}[i] = ({a} >= {b}) ? {allones} : 0;",
        "fcmgt": f"t.{ut}[i] = ({a} > {b}) ? {allones} : 0;",
        "facge": f"t.{ut}[i] = (__builtin_fabs{fb}({a}) >= __builtin_fabs{fb}({b})) ? {allones} : 0;",
        "facgt": f"t.{ut}[i] = (__builtin_fabs{fb}({a}) > __builtin_fabs{fb}({b})) ? {allones} : 0;",
    }.get(opc)
    if body is None:
        if opc == "faddp":
            half = n // 2
            pair = (f"t.{fld}[i] = (i < {half}) ? c->v[{rn}].{fld}[2*i] + c->v[{rn}].{fld}[2*i+1] "
                    f": c->v[{rm}].{fld}[2*(i-{half})] + c->v[{rm}].{fld}[2*(i-{half})+1];")
            return vloop(rd, n, pair)
        raise Unsupported(f"simd fp3 {opc}")
    return vloop(rd, n, body)


def h_simd_fp_elem(f, ins):
    q, sz, rd, rn, rm, idx, opc = f["q"], f["sz"], f["rd"], f["rn"], f["rm"], f["index"], f["opc"]
    fld, ty = fp_t(sz)
    fb = "" if sz else "f"
    n = 1 if f["scalar"] else ((2 if q else 1) if sz else (4 if q else 2))
    a, e, d = f"c->v[{rn}].{fld}[i]", f"c->v[{rm}].{fld}[{idx}]", f"c->v[{rd}].{fld}[i]"
    body = {"fmul": f"{a} * e", "fmla": f"__builtin_fma{fb}({a}, e, {d})",
            "fmls": f"__builtin_fma{fb}(-{a}, e, {d})"}.get(opc)
    if body is None:
        raise Unsupported(f"simd fp elem {opc}")
    return [f"{{ {ty} e = {e}; V128 t = {{0}}; for (int i = 0; i < {n}; i++) t.{fld}[i] = {body}; c->v[{rd}] = t; }}"]


def h_ins_gen(f, ins):
    size, rd, rn, idx = f["size"], f["rd"], f["rn"], f["index"]
    return [f"c->v[{rd}].{ELEM_U[size]}[{idx}] = ({ELEM_UT[size]}){X(rn, 1)};"]


def h_ins_elem(f, ins):
    size, rd, rn = f["size"], f["rd"], f["rn"]
    return [f"c->v[{rd}].{ELEM_U[size]}[{f['index']}] = c->v[{rn}].{ELEM_U[size]}[{f['index2']}];"]


def h_dup_gen(f, ins):
    size, q, rd, rn = f["size"], f["q"], f["rd"], f["rn"]
    return vloop(rd, lanes(size, q), f"t.{ELEM_U[size]}[i] = ({ELEM_UT[size]}){X(rn, 1)};")


def h_dup_elem(f, ins):
    size, q, rd, rn, idx = f["size"], f["q"], f["rd"], f["rn"], f["index"]
    e = ELEM_U[size]
    return [f"{{ {ELEM_UT[size]} e = c->v[{rn}].{e}[{idx}]; V128 t = {{0}}; "
            f"for (int i = 0; i < {lanes(size, q)}; i++) t.{e}[i] = e; c->v[{rd}] = t; }}"]


def h_dup_elem_scalar(f, ins):
    size, rd, rn, idx = f["size"], f["rd"], f["rn"], f["index"]
    e = ELEM_U[size]
    return [f"{{ V128 t = {{0}}; t.{e}[0] = c->v[{rn}].{e}[{idx}]; c->v[{rd}] = t; }}"]


def h_mov_to_gen(f, ins):
    size, q, rd, rn, idx = f["size"], f["q"], f["rd"], f["rn"], f["index"]
    if f["signed"]:
        return setX(rd, q, f"({T(q)})({ST(q)})c->v[{rn}].{ELEM_S[size]}[{idx}]")
    return setX(rd, q, f"c->v[{rn}].{ELEM_U[size]}[{idx}]")


def h_simd_misc(f, ins):
    q, size, rd, rn, opc, scalar = f["q"], f["size"], f["rd"], f["rn"], f["opc"], f["scalar"]
    if opc == "not":
        return vloop(rd, 2 if q else 1, f"t.d[i] = ~c->v[{rn}].d[i];")
    if opc == "rev64":
        e = ELEM_U[size]
        per = 8 >> size
        return vloop(rd, lanes(size, q), f"t.{e}[i] = c->v[{rn}].{e}[(i / {per}) * {per} + ({per} - 1 - i % {per})];")
    if opc in ("neg", "abs"):
        n = 1 if scalar else lanes(size, q)
        e, se = ELEM_U[size], ELEM_S[size]
        body = f"t.{e}[i] = ({ELEM_UT[size]})(0 - c->v[{rn}].{e}[i]);" if opc == "neg" else \
            f"t.{e}[i] = ({ELEM_UT[size]})(c->v[{rn}].{se}[i] < 0 ? -c->v[{rn}].{se}[i] : c->v[{rn}].{se}[i]);"
        return vloop(rd, n, body)
    if opc == "xtn":
        e, ew = ELEM_U[size], ELEM_U[size + 1]
        n = lanes(size + 1, 1)
        off = n if q else 0
        init = rd if q else None
        return vloop(rd, n, f"t.{e}[{off} + i] = ({ELEM_UT[size]})c->v[{rn}].{ew}[i];", init_from=init)
    if opc in ("cmgt", "cmge", "cmeq", "cmle", "cmlt"):
        n = 1 if scalar else lanes(size, q)
        e, se = ELEM_U[size], ELEM_S[size]
        op = {"cmgt": ">", "cmge": ">=", "cmeq": "==", "cmle": "<=", "cmlt": "<"}[opc]
        return vloop(rd, n, f"t.{e}[i] = (c->v[{rn}].{se}[i] {op} 0) ? ({ELEM_UT[size]})~0ull : 0;")
    # float forms
    sz = f.get("sz", size & 1)
    fld, ty = fp_t(sz)
    ut, it, st = ("d", "uint64_t", "int64_t") if sz else ("s", "uint32_t", "int32_t")
    fb = "" if sz else "f"
    n = 1 if scalar else ((2 if q else 1) if sz else (4 if q else 2))
    a = f"c->v[{rn}].{fld}[i]"
    allones = "~0ull" if sz else "~0u"
    simple = {
        "fneg": f"t.{fld}[i] = -{a};", "fabs": f"t.{fld}[i] = __builtin_fabs{fb}({a});",
        "fsqrt": f"t.{fld}[i] = __builtin_sqrt{fb}({a});",
        "frintm": f"t.{fld}[i] = __builtin_floor{fb}({a});", "frintp": f"t.{fld}[i] = __builtin_ceil{fb}({a});",
        "frintz": f"t.{fld}[i] = __builtin_trunc{fb}({a});", "frinta": f"t.{fld}[i] = __builtin_round{fb}({a});",
        "frintn": f"t.{fld}[i] = __builtin_roundeven{fb}({a});",
        "frintx": f"t.{fld}[i] = __builtin_rint{fb}({a});", "frinti": f"t.{fld}[i] = __builtin_rint{fb}({a});",
        "scvtf": f"t.{fld}[i] = ({ty})c->v[{rn}].{'sd' if sz else 'ss'}[i];",
        "ucvtf": f"t.{fld}[i] = ({ty})c->v[{rn}].{ut}[i];",
        "fcmgt": f"t.{ut}[i] = ({a} > 0) ? {allones} : 0;", "fcmge": f"t.{ut}[i] = ({a} >= 0) ? {allones} : 0;",
        "fcmeq": f"t.{ut}[i] = ({a} == 0) ? {allones} : 0;", "fcmle": f"t.{ut}[i] = ({a} <= 0) ? {allones} : 0;",
        "fcmlt": f"t.{ut}[i] = ({a} < 0) ? {allones} : 0;",
        "fcvtzs": f"t.{ut}[i] = ({it})cvt_s{64 if sz else 32}(rnd_z({a}));",
        "fcvtzu": f"t.{ut}[i] = ({it})cvt_u{64 if sz else 32}(rnd_z({a}));",
        "fcvtms": f"t.{ut}[i] = ({it})cvt_s{64 if sz else 32}(rnd_m({a}));",
        "fcvtps": f"t.{ut}[i] = ({it})cvt_s{64 if sz else 32}(rnd_p({a}));",
        "fcvtns": f"t.{ut}[i] = ({it})cvt_s{64 if sz else 32}(rnd_n({a}));",
        "fcvtas": f"t.{ut}[i] = ({it})cvt_s{64 if sz else 32}(rnd_a({a}));",
    }
    if opc in simple:
        return vloop(rd, n, simple[opc])
    if opc == "fcvtn":
        if not sz:
            raise Unsupported("fcvtn to half")
        off = 2 if q else 0
        return vloop(rd, 2, f"t.f[{off} + i] = (float)c->v[{rn}].fd[i];", init_from=rd if q else None)
    if opc == "fcvtl":
        if not sz:
            raise Unsupported("fcvtl from half")
        off = 2 if q else 0
        return vloop(rd, 2, f"t.fd[i] = (double)c->v[{rn}].f[{off} + i];")
    raise Unsupported(f"simd misc {opc}")


def h_simd_int3(f, ins):
    q, size, rd, rn, rm, opc, scalar = f["q"], f["size"], f["rd"], f["rn"], f["rm"], f["opc"], f["scalar"]
    e, se, ut = ELEM_U[size], ELEM_S[size], ELEM_UT[size]
    n = 1 if scalar else lanes(size, q)
    a, b, d = f"c->v[{rn}].{e}[i]", f"c->v[{rm}].{e}[i]", f"c->v[{rd}].{e}[i]"
    sa, sb = f"c->v[{rn}].{se}[i]", f"c->v[{rm}].{se}[i]"
    bitsz = 8 << size
    ones = f"({ut})~0ull"
    body = {
        "add": f"({ut})({a} + {b})", "sub": f"({ut})({a} - {b})", "mul": f"({ut})({a} * {b})",
        "mla": f"({ut})({d} + {a} * {b})", "mls": f"({ut})({d} - {a} * {b})",
        "cmhi": f"({a} > {b}) ? {ones} : 0", "cmhs": f"({a} >= {b}) ? {ones} : 0",
        "cmgt": f"({sa} > {sb}) ? {ones} : 0", "cmge": f"({sa} >= {sb}) ? {ones} : 0",
        "cmeq": f"({a} == {b}) ? {ones} : 0", "cmtst": f"({a} & {b}) ? {ones} : 0",
        "umax": f"{a} > {b} ? {a} : {b}", "umin": f"{a} < {b} ? {a} : {b}",
        "smax": f"({ut})({sa} > {sb} ? {sa} : {sb})", "smin": f"({ut})({sa} < {sb} ? {sa} : {sb})",
        # ushl/sshl: shift by signed low byte of the second operand
        "ushl": (f"({ut})((int8_t){b} >= 0 ? ((int8_t){b} >= {bitsz} ? 0 : {a} << (int8_t){b}) "
                 f": (-(int8_t){b} >= {bitsz} ? 0 : {a} >> -(int8_t){b}))"),
        "sshl": (f"({ut})((int8_t){b} >= 0 ? ((int8_t){b} >= {bitsz} ? 0 : {a} << (int8_t){b}) "
                 f": (-(int8_t){b} >= {bitsz} ? ({sa} < 0 ? -1 : 0) : {sa} >> -(int8_t){b}))"),
    }.get(opc)
    if body is None:
        raise Unsupported(f"simd int3 {opc}")
    return vloop(rd, n, f"t.{e}[i] = {body};")


def h_simd_pair_scalar(f, ins):
    rd, rn, opc = f["rd"], f["rn"], f["opc"]
    if opc == "addp":
        return [f"{{ V128 t = {{0}}; t.d[0] = c->v[{rn}].d[0] + c->v[{rn}].d[1]; c->v[{rd}] = t; }}"]
    sz = f["sz"]
    fld, _ = fp_t(sz)
    sfx = "_d" if sz else "_s"
    fb = "" if sz else "f"
    a, b = f"c->v[{rn}].{fld}[0]", f"c->v[{rn}].{fld}[1]"
    expr = {"faddp": f"{a} + {b}", "fmaxp": f"fmax{sfx}({a}, {b})", "fminp": f"fmin{sfx}({a}, {b})",
            "fmaxnmp": f"__builtin_fmax{fb}({a}, {b})", "fminnmp": f"__builtin_fmin{fb}({a}, {b})"}[opc]
    return [f"{{ V128 t = {{0}}; t.{fld}[0] = {expr}; c->v[{rd}] = t; }}"]


def h_simd_shift(f, ins):
    q, size, rd, rn, amt, opc, scalar = f["q"], f["size"], f["rd"], f["rn"], f["amount"], f["opc"], f["scalar"]
    if opc in ("scvtf", "ucvtf", "fcvtzs", "fcvtzu"):
        sz = size - 2
        fld, ty = fp_t(sz)
        ut, it = ("d", "uint64_t") if sz else ("s", "uint32_t")
        n = 1 if scalar else ((2 if q else 1) if sz else (4 if q else 2))
        scale = f"{float(1 << amt)!r}"
        if opc == "scvtf":
            body = f"t.{fld}[i] = ({ty})((double)c->v[{rn}].{'sd' if sz else 'ss'}[i] / {scale});"
        elif opc == "ucvtf":
            body = f"t.{fld}[i] = ({ty})((double)c->v[{rn}].{ut}[i] / {scale});"
        else:
            cv = ("cvt_s" if opc == "fcvtzs" else "cvt_u") + ("64" if sz else "32")
            body = f"t.{ut}[i] = ({it}){cv}(rnd_z((double)c->v[{rn}].{fld}[i] * {scale}));"
        return vloop(rd, n, body)
    e, se, ut = ELEM_U[size], ELEM_S[size], ELEM_UT[size]
    n = 1 if scalar else lanes(size, q)
    a, sa, d = f"c->v[{rn}].{e}[i]", f"c->v[{rn}].{se}[i]", f"c->v[{rd}].{e}[i]"
    bitsz = 8 << size
    if opc in ("sshll", "ushll"):
        ew, uw = ELEM_U[size + 1], ELEM_UT[size + 1]
        src = f"c->v[{rn}].{se if opc == 'sshll' else e}[{(8 >> size) if q else 0} + i]"
        cast = f"({uw})({ELEM_ST[size + 1]})" if opc == "sshll" else f"({uw})"
        return vloop(rd, lanes(size + 1, 1), f"t.{ew}[i] = ({uw})({cast}{src} << {amt});")
    ushr = f"({amt} >= {bitsz} ? 0 : {a} >> {amt})"
    sshr = f"({ut})({amt} >= {bitsz} ? ({sa} < 0 ? -1 : 0) : {sa} >> {amt})"
    body = {
        "shl": f"({ut})({a} << {amt})",
        "ushr": f"({ut}){ushr}", "sshr": sshr,
        "usra": f"({ut})({d} + {ushr})", "ssra": f"({ut})({d} + {sshr})",
    }.get(opc)
    if body is None:
        raise Unsupported(f"simd shift {opc}")
    return vloop(rd, n, f"t.{e}[i] = {body};", init_from=None)


def h_simd_diff(f, ins):
    q, size, rd, rn, rm, opc = f["q"], f["size"], f["rd"], f["rn"], f["rm"], f["opc"]
    if opc not in ("uaddw", "saddw", "usubw", "ssubw", "uaddl", "saddl", "usubl", "ssubl", "umull", "smull"):
        raise Unsupported(f"simd diff {opc}")
    ew, uw = ELEM_U[size + 1], ELEM_UT[size + 1]
    signed = opc[0] == "s"
    ne = ELEM_S[size] if signed else ELEM_U[size]
    off = (8 >> size) if q else 0
    cast = f"({uw})({ELEM_ST[size + 1]})" if signed else f"({uw})"
    narrow_m = f"{cast}c->v[{rm}].{ne}[{off} + i]"
    if opc.endswith("w"):
        wide_n = f"c->v[{rn}].{ew}[i]"
        op = "+" if "add" in opc else "-"
        body = f"t.{ew}[i] = ({uw})({wide_n} {op} {narrow_m});"
    else:
        narrow_n = f"{cast}c->v[{rn}].{ne}[{off} + i]"
        op = {"addl": "+", "subl": "-", "mull": "*"}[opc[1:]]
        body = f"t.{ew}[i] = ({uw})({narrow_n} {op} {narrow_m});"
    return vloop(rd, lanes(size + 1, 1), body)


def h_ext(f, ins):
    q, rd, rn, rm, idx = f["q"], f["rd"], f["rn"], f["rm"], f["index"]
    n = 16 if q else 8
    return vloop(rd, n, f"t.b[i] = (i + {idx} < {n}) ? c->v[{rn}].b[i + {idx}] : c->v[{rm}].b[i + {idx} - {n}];")


def _post(f, nbytes: int) -> list[str]:
    if not f["post"]:
        return []
    inc = lit(nbytes, 1) if f["rm"] == 31 else X(f["rm"], 1)
    return setXS(f["rn"], 1, f"{XS(f['rn'])} + {inc}")


def h_simd_ldst_rep(f, ins):
    rt, rn, size, q, selem = f["rt"], f["rn"], f["size"], f["q"], f["selem"]
    e, ut = ELEM_U[size], ELEM_UT[size]
    out = [f"{{ uint64_t a = {XS(rn)};"]
    for k in range(selem):
        r = (rt + k) % 32
        out.append(f"{{ {ut} v = L{8 << size}(a + {k << size}); V128 t = {{0}}; "
                   f"for (int i = 0; i < {lanes(size, q)}; i++) t.{e}[i] = v; c->v[{r}] = t; }}")
    out += _post(f, selem << size)
    out.append("}")
    return [" ".join(out)]


def h_simd_ldst_single(f, ins):
    rt, rn, selem, es, idx, load = f["rt"], f["rn"], f["selem"], f["esize"], f["index"], f["load"]
    e = ELEM_U[es]
    out = [f"{{ uint64_t a = {XS(rn)};"]
    for k in range(selem):
        r = (rt + k) % 32
        if load:
            out.append(f"c->v[{r}].{e}[{idx}] = L{8 << es}(a + {k << es});")
        else:
            out.append(f"S{8 << es}(a + {k << es}, c->v[{r}].{e}[{idx}]);")
    out += _post(f, selem << es)
    out.append("}")
    return [" ".join(out)]


def h_simd_ldst_multi(f, ins):
    rt, rn, selem, nregs, size, q, load = f["rt"], f["rn"], f["selem"], f["nregs"], f["size"], f["q"], f["load"]
    e, ut = ELEM_U[size], ELEM_UT[size]
    esz = 1 << size
    nl = lanes(size, q)
    out = [f"{{ uint64_t a = {XS(rn)};"]
    if selem == 1:  # consecutive registers, no interleave
        for k in range(nregs):
            r = (rt + k) % 32
            nb = 16 if q else 8
            if load:
                out.append(f"{{ V128 t = {{0}}; __builtin_memcpy(&t, (const void *)(a + {k * nb}), {nb}); c->v[{r}] = t; }}")
            else:
                out.append(f"__builtin_memcpy((void *)(a + {k * nb}), &c->v[{r}], {nb});")
    else:  # interleaved structures
        regs = [(rt + k) % 32 for k in range(selem)]
        if load:
            out.append(" ".join(f"V128 t{k} = {{0}};" for k in range(selem)))
            out.append(f"for (int i = 0; i < {nl}; i++) {{ " +
                       " ".join(f"t{k}.{e}[i] = L{8 << size}(a + (i * {selem} + {k}) * {esz});" for k in range(selem)) + " }")
            out.append(" ".join(f"c->v[{r}] = t{k};" for k, r in enumerate(regs)))
        else:
            out.append(f"for (int i = 0; i < {nl}; i++) {{ " +
                       " ".join(f"S{8 << size}(a + (i * {selem} + {k}) * {esz}, c->v[{r}].{e}[i]);"
                                for k, r in enumerate(regs)) + " }")
    out += _post(f, nregs * (16 if q else 8))
    out.append("}")
    return [" ".join(out)]


_HANDLERS = {
    "add_imm": h_addsub_imm, "adds_imm": h_addsub_imm, "sub_imm": h_addsub_imm, "subs_imm": h_addsub_imm,
    "addsub_reg": h_addsub_reg, "addsub_ext": h_addsub_ext, "adcsbc": h_adcsbc,
    "logic_imm": h_logic_imm, "logic_reg": h_logic_reg, "movw": h_movw,
    "adr": h_adr, "adrp": h_adr,
    "ubfm": h_bitfield, "sbfm": h_bitfield, "bfm": h_bitfield, "extr": h_extr,
    "dp1": h_dp1, "dp2": h_dp2, "dp3": h_dp3, "csel": h_csel, "ccmp": h_ccmp,
    "ldst": h_ldst, "prfm": h_prfm, "prfm_lit": h_prfm, "ldstp": h_ldstp, "ldr_lit": h_ldr_lit,
    "ldxr": h_ldxr, "stxr": h_stxr, "ldar": h_ldar, "stlr": h_stlr, "clrex": h_clrex,
    "dmb": h_barrier, "dsb": h_barrier, "isb": h_barrier, "hint": h_hint,
    "mrs": h_mrs, "msr": h_msr, "brk": h_brk,
    "fp1": h_fp1, "fp2": h_fp2, "fp3": h_fp3, "fcmp": h_fcmp, "fccmp": h_fccmp, "fcsel": h_fcsel,
    "fmov_imm": h_fmov_imm, "fmov_gen": h_fmov_gen, "fcvt_int": h_fcvt_int, "fcvt_fixed": h_fcvt_fixed,
    "simd_logic": h_simd_logic, "simd_modimm": h_simd_modimm, "simd_fp3": h_simd_fp3, "simd_fp_elem": h_simd_fp_elem,
    "ins_gen": h_ins_gen, "ins_elem": h_ins_elem, "dup_gen": h_dup_gen, "dup_elem": h_dup_elem,
    "dup_elem_scalar": h_dup_elem_scalar, "mov_to_gen": h_mov_to_gen, "simd_misc": h_simd_misc,
    "simd_int3": h_simd_int3, "simd_pair_scalar": h_simd_pair_scalar, "simd_shift": h_simd_shift,
    "simd_diff": h_simd_diff, "ext": h_ext,
    "simd_ldst_rep": h_simd_ldst_rep, "simd_ldst_single": h_simd_ldst_single, "simd_ldst_multi": h_simd_ldst_multi,
}

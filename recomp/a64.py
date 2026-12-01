"""AArch64 (A64) instruction decoder.

decode(word, addr) -> Insn
  insn.op      canonical operation name (no aliases), e.g. "add_imm", "ubfm", "ldr_uimm"
  insn.f       dict of decoded fields (register numbers, immediates, sizes)
  insn.text    LLVM-style assembly text, aliases applied, used to verify the decoder
               against llvm-objdump.
Unknown encodings give op == "unknown".

Field conventions: rd/rn/rm/ra/rt/rt2/rs are register numbers (31 means SP or ZR depending on
the instruction); sf = 1 for 64-bit; imm values are already sign-extended/scaled where noted.
"""
from __future__ import annotations

import struct

COND = ["eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"]
SHIFT = ["lsl", "lsr", "asr", "ror"]
EXTEND = ["uxtb", "uxth", "uxtw", "uxtx", "sxtb", "sxth", "sxtw", "sxtx"]

SYSREGS = {
    (3, 3, 13, 0, 2): "TPIDR_EL0",
    (3, 3, 13, 0, 3): "TPIDRRO_EL0",
    (3, 3, 4, 4, 0): "FPCR",
    (3, 3, 4, 4, 1): "FPSR",
    (3, 3, 0, 0, 1): "CTR_EL0",
    (3, 3, 0, 0, 7): "DCZID_EL0",
    (3, 3, 14, 0, 2): "CNTVCT_EL0",
    (3, 3, 14, 0, 0): "CNTFRQ_EL0",
    (3, 3, 4, 2, 1): "DAIF",
    (3, 3, 4, 2, 0): "NZCV",
}


class Insn:
    __slots__ = ("addr", "word", "op", "f", "text")

    def __init__(self, addr: int, word: int, op: str, f: dict, text: str):
        self.addr, self.word, self.op, self.f, self.text = addr, word, op, f, text

    def __repr__(self) -> str:
        return f"<{self.addr:#x} {self.op} {self.text}>"


# --- small helpers ------------------------------------------------------------

def bits(w: int, hi: int, lo: int) -> int:
    return (w >> lo) & ((1 << (hi - lo + 1)) - 1)


def sext(v: int, n: int) -> int:
    return v - (1 << n) if v & (1 << (n - 1)) else v


def hx(v: int) -> str:
    return f"#0x{v:x}" if v >= 0 else f"#-0x{-v:x}"


def R(n: int, sf: int) -> str:
    """General register, 31 = zero register."""
    if n == 31:
        return "xzr" if sf else "wzr"
    return f"{'x' if sf else 'w'}{n}"


def RS(n: int, sf: int) -> str:
    """General register, 31 = stack pointer."""
    if n == 31:
        return "sp" if sf else "wsp"
    return f"{'x' if sf else 'w'}{n}"


def V(n: int, size: str) -> str:
    """Scalar FP/SIMD register: size is one of b h s d q."""
    return f"{size}{n}"


def addr_fmt(rn: int, off: int = 0) -> str:
    base = RS(rn, 1)
    return f"[{base}]" if off == 0 else f"[{base}, {hx(off)}]"


def decode_bit_masks(n: int, imms: int, immr: int, size: int) -> int | None:
    """DecodeBitMasks for logical immediates. Returns the immediate or None if reserved."""
    combined = (n << 6) | (~imms & 0x3F)
    if combined == 0:
        return None
    length = combined.bit_length() - 1
    if length < 1:
        return None
    esize = 1 << length
    levels = esize - 1
    s, r = imms & levels, immr & levels
    if s == levels:
        return None
    welem = (1 << (s + 1)) - 1
    # rotate right by r within esize
    elem = ((welem >> r) | (welem << (esize - r))) & ((1 << esize) - 1) if r else welem
    out = 0
    for i in range(size // esize):
        out |= elem << (i * esize)
    return out


def movz_encodable(v: int, size: int) -> bool:
    for sh in range(0, size, 16):
        if v & ~(0xFFFF << sh) & ((1 << size) - 1) == 0:
            return True
    return False


def vfp_expand_imm(imm8: int) -> float:
    """VFPExpandImm: imm8 = a:b:cd:efgh -> (-1)^a * (1 + efgh/16) * 2^e, e = (NOT b):cd - 3."""
    sign, b6, b54, frac = imm8 >> 7, (imm8 >> 6) & 1, (imm8 >> 4) & 3, imm8 & 0xF
    unbiased = (((b6 ^ 1) << 2) | b54) - 3
    val = (16 + frac) / 16.0 * (2.0 ** unbiased)
    return -val if sign else val


def fpimm_text(imm8: int) -> str:
    return f"#{vfp_expand_imm(imm8):.8f}"


# --- decoding --------------------------------------------------------------------

def decode(word: int, addr: int = 0) -> Insn:
    op0 = bits(word, 28, 25)
    try:
        if op0 in (0b1000, 0b1001):
            r = _dp_imm(word, addr)
        elif op0 in (0b1010, 0b1011):
            r = _branch_sys(word, addr)
        elif op0 & 0b0101 == 0b0100:
            r = _ldst(word, addr)
        elif op0 & 0b0111 == 0b0101:
            r = _dp_reg(word, addr)
        elif op0 & 0b0111 == 0b0111:
            r = _fp_simd(word, addr)
        else:
            r = None
    except _Undef:
        r = None
    if r is None:
        return Insn(addr, word, "unknown", {}, "<unknown>")
    op, f, text = r
    return Insn(addr, word, op, f, text)


class _Undef(Exception):
    pass


def _t(mn: str, *ops: str) -> str:
    return f"{mn}\t{', '.join(ops)}" if ops else mn


# ---- data processing (immediate) ----

def _dp_imm(w: int, addr: int):
    op1 = bits(w, 25, 23)
    sf = bits(w, 31, 31)
    rd, rn = bits(w, 4, 0), bits(w, 9, 5)

    if op1 in (0b000, 0b001):  # adr / adrp
        immlo, immhi = bits(w, 30, 29), bits(w, 23, 5)
        imm = sext((immhi << 2) | immlo, 21)
        if bits(w, 31, 31):
            target = (addr & ~0xFFF) + (imm << 12)
            return "adrp", {"rd": rd, "target": target}, _t("adrp", R(rd, 1), f"0x{target:x}")
        target = addr + imm
        return "adr", {"rd": rd, "target": target}, _t("adr", R(rd, 1), f"0x{target:x}")

    if op1 == 0b010:  # add/sub immediate
        opc, s, sh = bits(w, 30, 30), bits(w, 29, 29), bits(w, 22, 22)
        imm12 = bits(w, 21, 10)
        imm = imm12 << (12 * sh)
        op = ("sub" if opc else "add") + ("s" if s else "")
        f = {"sf": sf, "rd": rd, "rn": rn, "imm": imm, "setflags": s, "sub": opc}
        immtxt = [hx(imm12)] + (["lsl #12"] if sh else [])
        if s and rd == 31:
            return op + "_imm", f, _t("cmn" if not opc else "cmp", RS(rn, sf), *immtxt)
        if not s and not opc and imm == 0 and (rd == 31 or rn == 31):
            return op + "_imm", f, _t("mov", RS(rd, sf), RS(rn, sf))
        dst = R(rd, sf) if s else RS(rd, sf)
        return op + "_imm", f, _t(op, dst, RS(rn, sf), *immtxt)

    if op1 == 0b100:  # logical immediate
        opc, n = bits(w, 30, 29), bits(w, 22, 22)
        immr, imms = bits(w, 21, 16), bits(w, 15, 10)
        if not sf and n:
            raise _Undef
        size = 64 if sf else 32
        imm = decode_bit_masks(n, imms, immr, size)
        if imm is None:
            raise _Undef
        mn = ["and", "orr", "eor", "ands"][opc]
        f = {"sf": sf, "rd": rd, "rn": rn, "imm": imm, "opc": mn}
        if mn == "ands" and rd == 31:
            return "logic_imm", f, _t("tst", R(rn, sf), hx(imm))
        if mn == "orr" and rn == 31 and not movz_encodable(imm, size) and not movz_encodable(~imm & ((1 << size) - 1), size):
            return "logic_imm", f, _t("mov", RS(rd, sf), hx(sext(imm, size)))
        dst = R(rd, sf) if mn == "ands" else RS(rd, sf)
        return "logic_imm", f, _t(mn, dst, R(rn, sf), hx(imm))

    if op1 == 0b101:  # move wide
        opc, hw = bits(w, 30, 29), bits(w, 22, 21)
        imm16 = bits(w, 20, 5)
        if opc == 1 or (not sf and hw >= 2):
            raise _Undef
        mn = {0: "movn", 2: "movz", 3: "movk"}[opc]
        f = {"sf": sf, "rd": rd, "imm16": imm16, "shift": hw * 16, "opc": mn}
        size = 64 if sf else 32
        mask = (1 << size) - 1
        if mn == "movz" and not (imm16 == 0 and hw != 0):
            v = imm16 << (hw * 16)
            return "movw", f, _t("mov", R(rd, sf), hx(v if sf else sext(v, 32)))
        if mn == "movn" and not (imm16 == 0 and hw != 0) and (sf or imm16 != 0xFFFF):
            v = ~(imm16 << (hw * 16)) & mask
            return "movw", f, _t("mov", R(rd, sf), hx(sext(v, size)))
        ops = [R(rd, sf), hx(imm16)] + ([f"lsl #{hw * 16}"] if hw else [])
        return "movw", f, _t(mn, *ops)

    if op1 == 0b110:  # bitfield
        opc, n = bits(w, 30, 29), bits(w, 22, 22)
        immr, imms = bits(w, 21, 16), bits(w, 15, 10)
        if opc == 3 or n != sf:
            raise _Undef
        size = 64 if sf else 32
        f = {"sf": sf, "rd": rd, "rn": rn, "immr": immr, "imms": imms}
        d, s = R(rd, sf), R(rn, sf)
        if opc == 0:  # SBFM
            if imms == size - 1:
                return "sbfm", f, _t("asr", d, s, f"#{immr}")
            if immr == 0 and imms in (7, 15) or (immr == 0 and imms == 31 and sf):
                mn = {7: "sxtb", 15: "sxth", 31: "sxtw"}[imms]
                return "sbfm", f, _t(mn, d, R(rn, 0))
            if imms < immr:
                return "sbfm", f, _t("sbfiz", d, s, f"#{size - immr}", f"#{imms + 1}")
            return "sbfm", f, _t("sbfx", d, s, f"#{immr}", f"#{imms - immr + 1}")
        if opc == 1:  # BFM
            if imms < immr:
                if rn == 31:
                    return "bfm", f, _t("bfc", d, f"#{size - immr}", f"#{imms + 1}")
                return "bfm", f, _t("bfi", d, s, f"#{size - immr}", f"#{imms + 1}")
            return "bfm", f, _t("bfxil", d, s, f"#{immr}", f"#{imms - immr + 1}")
        # UBFM
        if imms != size - 1 and imms + 1 == immr:
            return "ubfm", f, _t("lsl", d, s, f"#{size - 1 - imms}")
        if imms == size - 1:
            return "ubfm", f, _t("lsr", d, s, f"#{immr}")
        if immr == 0 and imms in (7, 15) and not sf:
            return "ubfm", f, _t("uxtb" if imms == 7 else "uxth", d, s)
        if imms < immr:
            return "ubfm", f, _t("ubfiz", d, s, f"#{size - immr}", f"#{imms + 1}")
        return "ubfm", f, _t("ubfx", d, s, f"#{immr}", f"#{imms - immr + 1}")

    if op1 == 0b111:  # extract
        rm, imms = bits(w, 20, 16), bits(w, 15, 10)
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "lsb": imms}
        if rn == rm:
            return "extr", f, _t("ror", R(rd, sf), R(rn, sf), hx(imms))
        return "extr", f, _t("extr", R(rd, sf), R(rn, sf), R(rm, sf), hx(imms))
    return None


# ---- branches, exceptions, system ----

def _branch_sys(w: int, addr: int):
    op0 = bits(w, 31, 29)
    if op0 in (0b000, 0b100):  # b / bl
        target = addr + (sext(bits(w, 25, 0), 26) << 2)
        mn = "bl" if op0 == 0b100 else "b"
        return mn, {"target": target}, _t(mn, f"0x{target:x}")
    if op0 in (0b001, 0b101):
        if bits(w, 25, 25) == 0:  # cbz/cbnz
            sf, opv, rt = bits(w, 31, 31), bits(w, 24, 24), bits(w, 4, 0)
            target = addr + (sext(bits(w, 23, 5), 19) << 2)
            mn = "cbnz" if opv else "cbz"
            return mn, {"sf": sf, "rt": rt, "target": target}, _t(mn, R(rt, sf), f"0x{target:x}")
        # tbz/tbnz
        b5, opv, rt = bits(w, 31, 31), bits(w, 24, 24), bits(w, 4, 0)
        bit = (b5 << 5) | bits(w, 23, 19)
        target = addr + (sext(bits(w, 18, 5), 14) << 2)
        mn = "tbnz" if opv else "tbz"
        return mn, {"rt": rt, "bit": bit, "target": target}, _t(mn, R(rt, b5), hx(bit), f"0x{target:x}")
    if op0 == 0b010 and bits(w, 25, 24) == 0 and bits(w, 4, 4) == 0:  # b.cond
        cond = bits(w, 3, 0)
        target = addr + (sext(bits(w, 23, 5), 19) << 2)
        return "bcond", {"cond": cond, "target": target}, _t(f"b.{COND[cond]}", f"0x{target:x}")
    if op0 == 0b110:
        if bits(w, 25, 24) == 0:  # exception generation
            opc, ll = bits(w, 23, 21), bits(w, 1, 0)
            imm16 = bits(w, 20, 5)
            names = {(0, 1): "svc", (0, 2): "hvc", (0, 3): "smc", (1, 0): "brk", (2, 0): "hlt"}
            mn = names.get((opc, ll))
            if mn is None:
                raise _Undef
            return mn, {"imm": imm16}, _t(mn, hx(imm16))
        if bits(w, 25, 22) == 0b0100:  # system
            return _system(w)
        if bits(w, 25, 25) == 1:  # unconditional branch (register)
            opc, op2, op3, rn, op4 = bits(w, 24, 21), bits(w, 20, 16), bits(w, 15, 10), bits(w, 9, 5), bits(w, 4, 0)
            if op2 != 0x1F or op3 != 0 or op4 != 0:
                raise _Undef
            if opc == 0:
                return "br", {"rn": rn}, _t("br", R(rn, 1))
            if opc == 1:
                return "blr", {"rn": rn}, _t("blr", R(rn, 1))
            if opc == 2:
                return "ret", {"rn": rn}, _t("ret") if rn == 30 else _t("ret", R(rn, 1))
            raise _Undef
    return None


def _system(w: int):
    l, op0, op1, crn, crm, op2, rt = (bits(w, 21, 21), bits(w, 20, 19), bits(w, 18, 16), bits(w, 15, 12),
                                      bits(w, 11, 8), bits(w, 7, 5), bits(w, 4, 0))
    if op0 == 0 and l == 0 and crn == 3 and op1 == 3 and rt == 31:  # barriers
        opts = {15: "sy", 14: "st", 13: "ld", 11: "ish", 10: "ishst", 9: "ishld", 7: "nsh", 3: "osh"}
        if op2 == 2:
            return "clrex", {}, _t("clrex")
        if op2 in (4, 5):
            mn = "dsb" if op2 == 4 else "dmb"
            return mn, {"opt": crm}, _t(mn, opts.get(crm, hx(crm)))
        if op2 == 6:
            return "isb", {}, _t("isb")
    if op0 == 0 and l == 0 and crn == 2 and op1 == 3 and rt == 31:  # hints
        hint = (crm << 3) | op2
        names = {0: "nop", 1: "yield", 2: "wfe", 3: "wfi", 4: "sev", 5: "sevl"}
        if hint in names:
            return "hint", {"hint": hint}, _t(names[hint])
        return "hint", {"hint": hint}, _t("hint", hx(hint))
    if op0 >= 2:  # mrs / msr (register)
        key = (op0, op1, crn, crm, op2)
        name = SYSREGS.get(key, f"S{op0}_{op1}_C{crn}_C{crm}_{op2}")
        f = {"rt": rt, "sysreg": key}
        if l:
            return "mrs", f, _t("mrs", R(rt, 1), name)
        return "msr", f, _t("msr", name, R(rt, 1))
    return None


# ---- loads and stores ----

_INT_LS = {  # (size, opc) -> (mnemonic suffix, register sf for rt, access bytes, signed)
    (0, 0): ("strb", 0), (0, 1): ("ldrb", 0), (0, 2): ("ldrsb", 1), (0, 3): ("ldrsb", 0),
    (1, 0): ("strh", 0), (1, 1): ("ldrh", 0), (1, 2): ("ldrsh", 1), (1, 3): ("ldrsh", 0),
    (2, 0): ("str", 0), (2, 1): ("ldr", 0), (2, 2): ("ldrsw", 1),
    (3, 0): ("str", 1), (3, 1): ("ldr", 1), (3, 2): ("prfm", 1),
}
_FP_SIZES = "bhsdq"


def _ls_reg_kind(size: int, v: int, opc: int):
    """Return (mnemonic, rt_text_fn, scale_log2) for single-register loads/stores."""
    if v:
        scale = size | ((opc >> 1) << 2)
        if scale > 4:
            raise _Undef
        mn = "ldr" if opc & 1 else "str"
        return mn, (lambda rt: V(rt, _FP_SIZES[scale])), scale, ("fp", scale, bool(opc & 1))
    k = _INT_LS.get((size, opc))
    if k is None:
        raise _Undef
    mn, sf = k
    return mn, (lambda rt: R(rt, sf)), size, ("int", size, mn, sf)


PRFOPS = {0: "pldl1keep", 1: "pldl1strm", 2: "pldl2keep", 3: "pldl2strm", 4: "pldl3keep", 5: "pldl3strm",
          8: "plil1keep", 9: "plil1strm", 10: "plil2keep", 11: "plil2strm", 12: "plil3keep", 13: "plil3strm",
          16: "pstl1keep", 17: "pstl1strm", 18: "pstl2keep", 19: "pstl2strm", 20: "pstl3keep", 21: "pstl3strm"}


def _prf(rt: int) -> str:
    return PRFOPS.get(rt, hx(rt))


def _ldst(w: int, addr: int):
    op0, op1, op2, op3, op4 = bits(w, 31, 28), bits(w, 26, 26), bits(w, 24, 23), bits(w, 21, 16), bits(w, 11, 10)
    rt, rn = bits(w, 4, 0), bits(w, 9, 5)

    # Advanced SIMD load/store multiple / single structures
    if op0 & 0b1011 == 0b0000 and op1 == 1:
        return _simd_ldst(w)

    # load/store exclusive & ordered
    if op0 & 0b0011 == 0b0000 and op1 == 0 and op2 < 2:
        size, o2, l, o1, o0 = bits(w, 31, 30), bits(w, 23, 23), bits(w, 22, 22), bits(w, 21, 21), bits(w, 15, 15)
        rs, rt2 = bits(w, 20, 16), bits(w, 14, 10)
        sf = 1 if size == 3 else 0
        sfx = {0: "b", 1: "h"}.get(size, "")
        f = {"size": size, "rt": rt, "rn": rn, "rs": rs, "rt2": rt2, "load": l, "acqrel": o0, "pair": o1, "ordered": o2}
        a = f"[{RS(rn, 1)}]"
        if o2 == 0:
            if o1:  # pair exclusive
                if size < 2:
                    raise _Undef
                if l:
                    mn = ("ldaxp" if o0 else "ldxp")
                    return "ldxp", f, _t(mn, R(rt, sf), R(rt2, sf), a)
                mn = ("stlxp" if o0 else "stxp")
                return "stxp", f, _t(mn, R(rs, 0), R(rt, sf), R(rt2, sf), a)
            if l:
                mn = ("ldaxr" if o0 else "ldxr") + sfx
                return "ldxr", f, _t(mn, R(rt, sf), a)
            mn = ("stlxr" if o0 else "stxr") + sfx
            return "stxr", f, _t(mn, R(rs, 0), R(rt, sf), a)
        if o1 == 0 and o0 == 1:
            mn = ("ldar" if l else "stlr") + sfx
            return ("ldar" if l else "stlr"), f, _t(mn, R(rt, sf), a)
        if o1 == 0 and o0 == 0:
            mn = ("ldlar" if l else "stllr") + sfx
            return ("ldar" if l else "stlr"), f, _t(mn, R(rt, sf), a)
        raise _Undef

    # load register (literal)
    if op0 & 0b0011 == 0b0001 and op2 < 2:
        opc, v = bits(w, 31, 30), bits(w, 26, 26)
        target = addr + (sext(bits(w, 23, 5), 19) << 2)
        f = {"rt": rt, "target": target, "v": v, "opc": opc}
        if v:
            if opc == 3:
                raise _Undef
            return "ldr_lit", f, _t("ldr", V(rt, "sdq"[opc]), f"0x{target:x}")
        if opc == 3:
            return "prfm_lit", f, _t("prfm", _prf(rt), f"0x{target:x}")
        if opc == 2:
            return "ldr_lit", f, _t("ldrsw", R(rt, 1), f"0x{target:x}")
        return "ldr_lit", f, _t("ldr", R(rt, opc), f"0x{target:x}")

    # load/store pair
    if op0 & 0b0011 == 0b0010:
        opc, v, l = bits(w, 31, 30), bits(w, 26, 26), bits(w, 22, 22)
        rt2 = bits(w, 14, 10)
        imm7 = sext(bits(w, 21, 15), 7)
        mode = op2  # 0 no-alloc, 1 post, 2 offset, 3 pre
        if v:
            if opc == 3:
                raise _Undef
            scale = 2 + opc
            reg = lambda r: V(r, "sdq"[opc])  # noqa: E731
            kind = ("fp", scale)
        else:
            if opc == 3 or (opc == 1 and not l):
                raise _Undef
            scale = 3 if opc == 2 else 2
            sf = 1 if opc == 2 else (1 if opc == 1 else 0)
            reg = lambda r, sf=sf: R(r, sf)  # noqa: E731
            kind = ("int", scale, opc == 1)
        off = imm7 << scale
        if mode == 0:
            mn = "ldnp" if l else "stnp"
        else:
            mn = ("ldpsw" if (not v and opc == 1) else "ldp") if l else "stp"
        f = {"rt": rt, "rt2": rt2, "rn": rn, "off": off, "mode": mode, "load": l, "kind": kind}
        base = RS(rn, 1)
        if mode == 1:
            a = f"[{base}], {hx(off)}"
        elif mode == 3:
            a = f"[{base}, {hx(off)}]!"
        else:
            a = addr_fmt(rn, off)
        return "ldstp", f, _t(mn, reg(rt), reg(rt2), a)

    # load/store register (all single-register forms)
    if op0 & 0b0011 == 0b0011:
        size, v, opc = bits(w, 31, 30), bits(w, 26, 26), bits(w, 23, 22)
        if op2 >= 2:  # unsigned immediate
            mn, rtxt, scale, kind = _ls_reg_kind(size, v, opc)
            off = bits(w, 21, 10) << scale
            f = {"rt": rt, "rn": rn, "off": off, "mode": "uimm", "kind": kind}
            if mn == "prfm":
                return "prfm", f, _t("prfm", _prf(rt), addr_fmt(rn, off))
            return "ldst", f, _t(mn, rtxt(rt), addr_fmt(rn, off))
        if bits(w, 21, 21) == 0:
            imm9 = sext(bits(w, 20, 12), 9)
            mn, rtxt, scale, kind = _ls_reg_kind(size, v, opc)
            base = RS(rn, 1)
            f = {"rt": rt, "rn": rn, "off": imm9, "kind": kind}
            if op4 == 0:  # unscaled
                f["mode"] = "unscaled"
                if mn == "prfm":
                    return "prfm", f, _t("prfum", _prf(rt), addr_fmt(rn, imm9))
                umn = mn.replace("ldr", "ldur").replace("str", "stur")
                return "ldst", f, _t(umn, rtxt(rt), addr_fmt(rn, imm9))
            if op4 == 1:
                f["mode"] = "post"
                return "ldst", f, _t(mn, rtxt(rt), f"[{base}], {hx(imm9)}")
            if op4 == 3:
                f["mode"] = "pre"
                return "ldst", f, _t(mn, rtxt(rt), f"[{base}, {hx(imm9)}]!")
            # op4 == 2: unprivileged (ldtr) - not expected in user code
            raise _Undef
        if op4 == 2:  # register offset
            mn, rtxt, scale, kind = _ls_reg_kind(size, v, opc)
            rm, option, s = bits(w, 20, 16), bits(w, 15, 13), bits(w, 12, 12)
            if option not in (2, 3, 6, 7):
                raise _Undef
            amount = scale if s else 0
            f = {"rt": rt, "rn": rn, "rm": rm, "option": option, "amount": amount, "mode": "reg", "kind": kind}
            mreg = R(rm, 1 if option & 1 else 0)
            parts = [RS(rn, 1), mreg]
            if option == 3:
                if s:
                    parts.append(f"lsl #{scale}")
            else:
                parts.append(EXTEND[option] + (f" #{scale}" if s else ""))
            a = "[" + ", ".join(parts) + "]"
            if mn == "prfm":
                return "prfm", f, _t("prfm", _prf(rt), a)
            return "ldst", f, _t(mn, rtxt(rt), a)
        raise _Undef  # atomics (LSE) - not expected for this target
    return None


def _simd_ldst(w: int):
    """ld1-ld4 / st1-st4 multiple and single structures (incl. ld1r..ld4r)."""
    q, l, post = bits(w, 30, 30), bits(w, 22, 22), bits(w, 23, 23)
    rm, opcode, size, rn, rt = bits(w, 20, 16), bits(w, 15, 12), bits(w, 11, 10), bits(w, 9, 5), bits(w, 4, 0)
    single = bits(w, 24, 24)
    base = RS(rn, 1)
    if not single:
        table = {0b0000: (4, 4), 0b0010: (1, 4), 0b0100: (3, 3), 0b0110: (1, 3), 0b0111: (1, 1),
                 0b1000: (2, 2), 0b1010: (1, 2)}
        if opcode not in table or bits(w, 21, 21):
            raise _Undef
        selem, rpt = table[opcode]
        nregs = selem * rpt if selem == 1 else selem
        arr = ["8b", "16b", "4h", "8h", "2s", "4s", "1d", "2d"][size * 2 + q]
        regs = "{ " + ", ".join(f"v{(rt + i) % 32}.{arr}" for i in range(nregs)) + " }"
        mn = ("ld" if l else "st") + str(selem)
        total = nregs * (16 if q else 8)
        a = f"[{base}]"
        if post:
            a += ", " + (f"#{total}" if rm == 31 else R(rm, 1))
        f = {"rt": rt, "rn": rn, "rm": rm, "post": post, "selem": selem, "nregs": nregs, "size": size, "q": q, "load": l}
        return "simd_ldst_multi", f, _t(mn, regs, a)
    # single structure
    r = bits(w, 21, 21)
    s = bits(w, 12, 12)
    selem = ((opcode >> 1) & 1) * 2 + r + 1  # opcode<1>:R + 1
    scale = opcode >> 2
    if scale == 3:  # replicate (ldNr)
        if not l or s:
            raise _Undef
        arr = ["8b", "16b", "4h", "8h", "2s", "4s", "1d", "2d"][size * 2 + q]
        regs = "{ " + ", ".join(f"v{(rt + i) % 32}.{arr}" for i in range(selem)) + " }"
        a = f"[{base}]"
        if post:
            a += ", " + (f"#{selem << size}" if rm == 31 else R(rm, 1))
        f = {"rt": rt, "rn": rn, "rm": rm, "post": post, "selem": selem, "size": size, "q": q, "replicate": True}
        return "simd_ldst_rep", f, _t(f"ld{selem}r", regs, a)
    index = (q << 3) | (s << 2) | size
    if scale == 0:
        esz, idx = "b", index
    elif scale == 1:
        if size & 1:
            raise _Undef
        esz, idx = "h", index >> 1
    elif scale == 2:
        if size & 2:
            raise _Undef
        if size & 1 == 0:
            esz, idx = "s", index >> 2
        else:
            if s:
                raise _Undef
            esz, idx, scale = "d", index >> 3, 3
    regs = "{ " + ", ".join(f"v{(rt + i) % 32}.{esz}" for i in range(selem)) + " }" + f"[{idx}]"
    a = f"[{base}]"
    if post:
        a += ", " + (f"#{selem << scale}" if rm == 31 else R(rm, 1))
    f = {"rt": rt, "rn": rn, "rm": rm, "post": post, "selem": selem, "esize": scale, "index": idx, "load": l}
    return "simd_ldst_single", f, _t(("ld" if l else "st") + str(selem), regs, a)


# ---- data processing (register) ----

def _shift_txt(t: int, amt: int) -> list[str]:
    return [f"{SHIFT[t]} #{amt}"] if amt else []


def _dp_reg(w: int, addr: int):
    sf, op0, op1, op2, op3 = bits(w, 31, 31), bits(w, 30, 30), bits(w, 28, 28), bits(w, 24, 21), bits(w, 15, 10)
    rd, rn, rm = bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16)

    if op1 == 0 and op2 & 0b1000 == 0:  # logical (shifted register)
        opc, sh, n = bits(w, 30, 29), bits(w, 23, 22), bits(w, 21, 21)
        amt = bits(w, 15, 10)
        if not sf and amt >= 32:
            raise _Undef
        mn = [["and", "bic"], ["orr", "orn"], ["eor", "eon"], ["ands", "bics"]][opc][n]
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "shift": sh, "amount": amt, "opc": mn}
        st = _shift_txt(sh, amt)
        if mn == "orr" and rn == 31 and amt == 0 and sh == 0:
            return "logic_reg", f, _t("mov", R(rd, sf), R(rm, sf))
        if mn == "orn" and rn == 31:
            return "logic_reg", f, _t("mvn", R(rd, sf), R(rm, sf), *st)
        if mn == "ands" and rd == 31:
            return "logic_reg", f, _t("tst", R(rn, sf), R(rm, sf), *st)
        return "logic_reg", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf), *st)

    if op1 == 0 and op2 & 0b1001 == 0b1000:  # add/sub (shifted register)
        opc, s, sh, amt = bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 15, 10)
        if sh == 3 or (not sf and amt >= 32):
            raise _Undef
        mn = ("sub" if opc else "add") + ("s" if s else "")
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "shift": sh, "amount": amt, "sub": opc, "setflags": s}
        st = _shift_txt(sh, amt)
        if s and rd == 31:
            return "addsub_reg", f, _t("cmp" if opc else "cmn", R(rn, sf), R(rm, sf), *st)
        if opc and rn == 31:
            return "addsub_reg", f, _t("negs" if s else "neg", R(rd, sf), R(rm, sf), *st)
        return "addsub_reg", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf), *st)

    if op1 == 0 and op2 & 0b1001 == 0b1001:  # add/sub (extended register)
        opc, s, opt, imm3 = bits(w, 30, 30), bits(w, 29, 29), bits(w, 15, 13), bits(w, 12, 10)
        if imm3 > 4 or bits(w, 23, 22):
            raise _Undef
        mn = ("sub" if opc else "add") + ("s" if s else "")
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "option": opt, "amount": imm3, "sub": opc, "setflags": s}
        mreg = R(rm, 1 if (opt & 3) == 3 else 0)
        is_lsl = (rd == 31 or rn == 31) and opt == (3 if sf else 2)
        if is_lsl:
            ext = [f"lsl #{imm3}"] if imm3 else []
        else:
            ext = [EXTEND[opt] + (f" #{imm3}" if imm3 else "")]
        if s and rd == 31:
            return "addsub_ext", f, _t("cmp" if opc else "cmn", RS(rn, sf), mreg, *ext)
        dst = R(rd, sf) if s else RS(rd, sf)
        return "addsub_ext", f, _t(mn, dst, RS(rn, sf), mreg, *ext)

    if op1 == 1 and op2 == 0b0000 and op3 == 0:  # adc/sbc
        opc, s = bits(w, 30, 30), bits(w, 29, 29)
        mn = ("sbc" if opc else "adc") + ("s" if s else "")
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "sub": opc, "setflags": s}
        if opc and rn == 31:
            return "adcsbc", f, _t("ngcs" if s else "ngc", R(rd, sf), R(rm, sf))
        return "adcsbc", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf))

    if op1 == 1 and op2 == 0b0010:  # conditional compare
        opc, s, o2, o3 = bits(w, 30, 30), bits(w, 29, 29), bits(w, 10, 10), bits(w, 4, 4)
        if not s or o2 or o3:
            raise _Undef
        cond, nzcv, imm = bits(w, 15, 12), bits(w, 3, 0), bits(w, 11, 11)
        mn = "ccmp" if opc else "ccmn"
        f = {"sf": sf, "rn": rn, "rm": rm, "imm_form": imm, "cond": cond, "nzcv": nzcv, "sub": opc}
        second = hx(rm) if imm else R(rm, sf)
        return "ccmp", f, _t(mn, R(rn, sf), second, hx(nzcv), COND[cond])

    if op1 == 1 and op2 == 0b0100:  # conditional select
        op, s, o2 = bits(w, 30, 30), bits(w, 29, 29), bits(w, 11, 10)
        if s or o2 > 1:
            raise _Undef
        cond = bits(w, 15, 12)
        mn = [["csel", "csinc"], ["csinv", "csneg"]][op][o2]
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "cond": cond, "opc": mn}
        inv = COND[cond ^ 1]
        if cond < 14 and mn != "csel":
            if rn == rm and rn == 31 and mn in ("csinc", "csinv"):
                return "csel", f, _t("cset" if mn == "csinc" else "csetm", R(rd, sf), inv)
            if rn == rm and rn != 31 or (rn == rm and mn == "csneg"):
                alias = {"csinc": "cinc", "csinv": "cinv", "csneg": "cneg"}[mn]
                return "csel", f, _t(alias, R(rd, sf), R(rn, sf), inv)
        return "csel", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf), COND[cond])

    if op1 == 1 and op2 == 0b0110:
        if op0 == 0:  # data processing (2 source)
            opcode = bits(w, 15, 10)
            names = {2: "udiv", 3: "sdiv", 8: "lsl", 9: "lsr", 10: "asr", 11: "ror"}
            if opcode not in names or bits(w, 29, 29):
                raise _Undef
            mn = names[opcode]
            f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "opc": mn}
            return "dp2", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf))
        # data processing (1 source)
        opcode2, opcode = bits(w, 20, 16), bits(w, 15, 10)
        if opcode2 or bits(w, 29, 29):
            raise _Undef
        names = {0: "rbit", 1: "rev16", 2: "rev32" if sf else "rev", 3: "rev", 4: "clz", 5: "cls"}
        if opcode not in names or (opcode == 3 and not sf):
            raise _Undef
        mn = names[opcode]
        f = {"sf": sf, "rd": rd, "rn": rn, "opc": mn}
        return "dp1", f, _t(mn, R(rd, sf), R(rn, sf))

    if op1 == 1 and op2 & 0b1000:  # data processing (3 source)
        op54, op31, o0 = bits(w, 30, 29), bits(w, 23, 21), bits(w, 15, 15)
        ra = bits(w, 14, 10)
        if op54:
            raise _Undef
        f = {"sf": sf, "rd": rd, "rn": rn, "rm": rm, "ra": ra}
        if op31 == 0:
            mn = "msub" if o0 else "madd"
            f["opc"] = mn
            if ra == 31:
                return "dp3", f, _t("mneg" if o0 else "mul", R(rd, sf), R(rn, sf), R(rm, sf))
            return "dp3", f, _t(mn, R(rd, sf), R(rn, sf), R(rm, sf), R(ra, sf))
        if not sf:
            raise _Undef
        if op31 in (1, 5):
            u = op31 == 5
            mn = ("u" if u else "s") + ("msubl" if o0 else "maddl")
            f["opc"] = mn
            if ra == 31:
                alias = ("u" if u else "s") + ("mnegl" if o0 else "mull")
                return "dp3", f, _t(alias, R(rd, 1), R(rn, 0), R(rm, 0))
            return "dp3", f, _t(mn, R(rd, 1), R(rn, 0), R(rm, 0), R(ra, 1))
        if op31 in (2, 6) and not o0:
            mn = "umulh" if op31 == 6 else "smulh"
            f["opc"] = mn
            return "dp3", f, _t(mn, R(rd, 1), R(rn, 1), R(rm, 1))
        raise _Undef
    return None


# ---- floating point and SIMD ----

_FTYPE = {0: "s", 1: "d", 3: "h"}


def _fp_simd(w: int, addr: int):
    op0, op1, op2, op3 = bits(w, 31, 28), bits(w, 24, 23), bits(w, 22, 19), bits(w, 18, 10)
    # Scalar floating point (op0 = x0x1, op1 = 0x): op2 = x1xx is FP data processing / FP<->int,
    # op2 = x0xx is FP<->fixed-point conversion. Both are handled by _fp_scalar.
    if op0 & 0b0101 == 0b0001 and op1 & 0b10 == 0:
        return _fp_scalar(w)
    if op0 & 0b0101 == 0b0001 and op1 & 0b10 == 0b10 and bits(w, 24, 24) == 1:
        return _fp_dp3(w)
    from recomp import a64_simd  # SIMD lives in its own module
    return a64_simd.decode(w, addr)


def _fp_dp3(w: int):
    ftype, o1, o0 = bits(w, 23, 22), bits(w, 21, 21), bits(w, 15, 15)
    if ftype not in _FTYPE or bits(w, 31, 29):
        raise _Undef
    t = _FTYPE[ftype]
    rd, rn, rm, ra = bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16), bits(w, 14, 10)
    mn = [["fmadd", "fmsub"], ["fnmadd", "fnmsub"]][o1][o0]
    f = {"ftype": ftype, "rd": rd, "rn": rn, "rm": rm, "ra": ra, "opc": mn}
    return "fp3", f, _t(mn, V(rd, t), V(rn, t), V(rm, t), V(ra, t))


def _fp_scalar(w: int):
    sf, s, ftype = bits(w, 31, 31), bits(w, 29, 29), bits(w, 23, 22)
    rd, rn, rm = bits(w, 4, 0), bits(w, 9, 5), bits(w, 20, 16)
    if s:
        raise _Undef
    if bits(w, 21, 21) == 0:  # conversion between FP and fixed-point
        rmode, opcode, scale = bits(w, 20, 19), bits(w, 18, 16), bits(w, 15, 10)
        if ftype not in _FTYPE:
            raise _Undef
        t = _FTYPE[ftype]
        fbits = 64 - scale
        f = {"sf": sf, "ftype": ftype, "rd": rd, "rn": rn, "fbits": fbits, "rmode": rmode, "opcode": opcode}
        if rmode == 0 and opcode in (2, 3):
            mn = "scvtf" if opcode == 2 else "ucvtf"
            return "fcvt_fixed", f, _t(mn, V(rd, t), R(rn, sf), hx(fbits))
        if rmode == 3 and opcode in (0, 1):
            mn = "fcvtzs" if opcode == 0 else "fcvtzu"
            return "fcvt_fixed", f, _t(mn, R(rd, sf), V(rn, t), hx(fbits))
        raise _Undef

    op3 = bits(w, 15, 10)
    if op3 == 0:  # conversion between FP and integer
        rmode, opcode = bits(w, 20, 19), bits(w, 18, 16)
        f = {"sf": sf, "ftype": ftype, "rd": rd, "rn": rn, "rmode": rmode, "opcode": opcode}
        if opcode in (6, 7):  # fmov general
            if ftype == 2 and rmode == 1 and sf:  # fmov xd, vn.d[1] / vd.d[1], xn
                if opcode == 6:
                    return "fmov_gen", f, _t("fmov", R(rd, 1), f"v{rn}.d[1]")
                return "fmov_gen", f, _t("fmov", f"v{rd}.d[1]", R(rn, 1))
            if rmode != 0 or ftype not in _FTYPE:
                raise _Undef
            t = _FTYPE[ftype]
            if opcode == 6:
                return "fmov_gen", f, _t("fmov", R(rd, sf), V(rn, t))
            return "fmov_gen", f, _t("fmov", V(rd, t), R(rn, sf))
        if ftype not in _FTYPE:
            raise _Undef
        t = _FTYPE[ftype]
        if opcode in (2, 3) and rmode == 0:
            return "fcvt_int", f, _t("scvtf" if opcode == 2 else "ucvtf", V(rd, t), R(rn, sf))
        if opcode in (0, 1):
            mn = "fcvt" + "npmz"[rmode] + ("s" if opcode == 0 else "u")
            return "fcvt_int", f, _t(mn, R(rd, sf), V(rn, t))
        if opcode in (4, 5) and rmode == 0:
            return "fcvt_int", f, _t("fcvta" + ("s" if opcode == 4 else "u"), R(rd, sf), V(rn, t))
        raise _Undef

    if sf:
        raise _Undef
    if ftype not in _FTYPE:
        raise _Undef
    t = _FTYPE[ftype]

    if bits(w, 14, 10) == 0b10000:  # data processing 1 source
        opcode = bits(w, 20, 15)
        f = {"ftype": ftype, "rd": rd, "rn": rn, "opcode": opcode}
        names = {0: "fmov", 1: "fabs", 2: "fneg", 3: "fsqrt", 8: "frintn", 9: "frintp", 10: "frintm",
                 11: "frintz", 12: "frinta", 14: "frintx", 15: "frinti"}
        if opcode in names:
            f["opc"] = names[opcode]
            return "fp1", f, _t(names[opcode], V(rd, t), V(rn, t))
        if opcode in (4, 5, 7):  # fcvt
            dt = {4: "s", 5: "d", 7: "h"}[opcode]
            if dt == t:
                raise _Undef
            f["opc"] = "fcvt"
            return "fp1", f, _t("fcvt", V(rd, dt), V(rn, t))
        raise _Undef

    if bits(w, 13, 10) == 0b1000:  # compare
        op, opcode2 = bits(w, 15, 14), bits(w, 4, 0)
        if op:
            raise _Undef
        mn = "fcmpe" if opcode2 & 0x10 else "fcmp"
        zero = bool(opcode2 & 0x8)
        f = {"ftype": ftype, "rn": rn, "rm": rm, "zero": zero, "signal": bool(opcode2 & 0x10)}
        return "fcmp", f, _t(mn, V(rn, t), "#0.0" if zero else V(rm, t))

    if bits(w, 12, 10) == 0b100:  # fmov immediate
        imm8 = bits(w, 20, 13)
        if bits(w, 9, 5):
            raise _Undef
        f = {"ftype": ftype, "rd": rd, "imm8": imm8, "value": vfp_expand_imm(imm8)}
        return "fmov_imm", f, _t("fmov", V(rd, t), fpimm_text(imm8))

    if bits(w, 11, 10) == 0b01:  # conditional compare
        cond, op, nzcv = bits(w, 15, 12), bits(w, 4, 4), bits(w, 3, 0)
        mn = "fccmpe" if op else "fccmp"
        f = {"ftype": ftype, "rn": rn, "rm": rm, "cond": cond, "nzcv": nzcv, "signal": op}
        return "fccmp", f, _t(mn, V(rn, t), V(rm, t), hx(nzcv), COND[cond])

    if bits(w, 11, 10) == 0b10:  # data processing 2 source
        opcode = bits(w, 15, 12)
        names = ["fmul", "fdiv", "fadd", "fsub", "fmax", "fmin", "fmaxnm", "fminnm", "fnmul"]
        if opcode >= len(names):
            raise _Undef
        f = {"ftype": ftype, "rd": rd, "rn": rn, "rm": rm, "opc": names[opcode]}
        return "fp2", f, _t(names[opcode], V(rd, t), V(rn, t), V(rm, t))

    if bits(w, 11, 10) == 0b11:  # conditional select
        cond = bits(w, 15, 12)
        f = {"ftype": ftype, "rd": rd, "rn": rn, "rm": rm, "cond": cond}
        return "fcsel", f, _t("fcsel", V(rd, t), V(rn, t), V(rm, t), COND[cond])
    raise _Undef


def words(code: bytes):
    """Iterate little-endian 32-bit words."""
    return struct.iter_unpack("<I", code)

"""Advanced SIMD (NEON) decoding, vector and scalar forms used by the game.

Same conventions as recomp.a64: returns (op, fields, llvm_text) or None / raises a64._Undef.
Common fields: q (128-bit), size (element size log2: 0=b 1=h 2=s 3=d), rd/rn/rm, opc (mnemonic).
"""
from __future__ import annotations

from recomp.a64 import COND, R, _t, _Undef, bits, fpimm_text, hx, vfp_expand_imm  # noqa: F401

ARR = ["8b", "16b", "4h", "8h", "2s", "4s", "1d", "2d"]
ESZ = "bhsd"


def arr(size: int, q: int) -> str:
    return ARR[size * 2 + q]


def VA(n: int, size: int, q: int) -> str:
    return f"v{n}.{arr(size, q)}"


def VF(n: int, sz: int, q: int) -> str:
    """Float vector: sz 0 = single, 1 = double."""
    if sz and not q:
        raise _Undef
    return f"v{n}." + ("2d" if sz else ("4s" if q else "2s"))


def SF(n: int, sz: int) -> str:
    return f"{'d' if sz else 's'}{n}"


def decode(w: int, addr: int):
    if bits(w, 31, 31):
        return None
    q, u = bits(w, 30, 30), bits(w, 29, 29)
    top = bits(w, 28, 24)
    scalar = q == 1 and top in (0b11110, 0b11111)
    if top == 0b01110 or (scalar and top == 0b11110):
        if top == 0b01110 and bits(w, 21, 21) == 0 and bits(w, 15, 15) == 0 and bits(w, 10, 10) == 0 and u == 1 \
                and bits(w, 23, 22) == 0 and not scalar:
            return _ext(w)
        if bits(w, 23, 21) == 0b000 and bits(w, 15, 15) == 0 and bits(w, 10, 10) == 1 and top == 0b01110:
            return _copy(w)
        if scalar and bits(w, 23, 21) == 0b000 and bits(w, 15, 15) == 0 and bits(w, 10, 10) == 1:
            return _scalar_copy(w)
        if bits(w, 21, 21) == 1 and bits(w, 10, 10) == 1:
            return _three_same(w, scalar)
        if bits(w, 21, 17) == 0b10000 and bits(w, 11, 10) == 0b10:
            return _two_misc(w, scalar)
        if bits(w, 21, 17) == 0b11000 and bits(w, 11, 10) == 0b10:
            return _pairwise_scalar(w) if scalar else _across(w)
        if bits(w, 21, 21) == 1 and bits(w, 11, 10) == 0 and not scalar:
            return _three_diff(w)
        if bits(w, 21, 21) == 0 and bits(w, 15, 15) == 0 and bits(w, 11, 10) == 0b10 and not scalar:
            return _permute(w)
        if bits(w, 21, 21) == 0 and bits(w, 15, 15) == 0 and bits(w, 11, 10) == 0b00 and not scalar and u == 0:
            return _tbl(w)
        return None
    if top == 0b01111 or (scalar and top == 0b11111):
        if bits(w, 10, 10) == 1:
            if not scalar and bits(w, 23, 19) == 0:
                return _mod_imm(w)
            return _shift_imm(w, scalar)
        return _indexed(w, scalar)
    return None


# ---- groups ------------------------------------------------------------------

def _ext(w: int):
    q, rm, imm4, rn, rd = bits(w, 30, 30), bits(w, 20, 16), bits(w, 14, 11), bits(w, 9, 5), bits(w, 4, 0)
    if not q and imm4 >= 8:
        raise _Undef
    f = {"q": q, "rd": rd, "rn": rn, "rm": rm, "index": imm4}
    a = "16b" if q else "8b"
    return "ext", f, _t("ext", f"v{rd}.{a}", f"v{rn}.{a}", f"v{rm}.{a}", hx(imm4))


def _lowest_size(imm5: int) -> int:
    for s in range(4):
        if imm5 & (1 << s):
            return s
    raise _Undef


def _copy(w: int):
    q, op, imm5, imm4, rn, rd = bits(w, 30, 30), bits(w, 29, 29), bits(w, 20, 16), bits(w, 14, 11), bits(w, 9, 5), bits(w, 4, 0)
    size = _lowest_size(imm5)
    idx = imm5 >> (size + 1)
    e = ESZ[size]
    f = {"q": q, "size": size, "rd": rd, "rn": rn, "index": idx}
    if op == 1:  # INS (element)
        if not q:
            raise _Undef
        idx2 = imm4 >> size
        f["index2"] = idx2
        return "ins_elem", f, _t("mov", f"v{rd}.{e}[{idx}]", f"v{rn}.{e}[{idx2}]")
    if imm4 == 0b0000:
        if size == 3 and not q:
            raise _Undef
        return "dup_elem", f, _t("dup", VA(rd, size, q), f"v{rn}.{e}[{idx}]")
    if imm4 == 0b0001:
        if size == 3 and not q:
            raise _Undef
        return "dup_gen", f, _t("dup", VA(rd, size, q), R(rn, 1 if size == 3 else 0))
    if imm4 == 0b0011:
        if not q:
            raise _Undef
        return "ins_gen", f, _t("mov", f"v{rd}.{e}[{idx}]", R(rn, 1 if size == 3 else 0))
    if imm4 == 0b0101:  # SMOV
        if size == 3 or (size == 2 and not q):
            raise _Undef
        f["signed"] = 1
        return "mov_to_gen", f, _t("smov", R(rd, q), f"v{rn}.{e}[{idx}]")
    if imm4 == 0b0111:  # UMOV
        if (size == 3) != bool(q):
            raise _Undef
        f["signed"] = 0
        mn = "mov" if size >= 2 else "umov"
        return "mov_to_gen", f, _t(mn, R(rd, q), f"v{rn}.{e}[{idx}]")
    raise _Undef


def _scalar_copy(w: int):
    op, imm5, imm4, rn, rd = bits(w, 29, 29), bits(w, 20, 16), bits(w, 14, 11), bits(w, 9, 5), bits(w, 4, 0)
    if op or imm4:
        raise _Undef
    size = _lowest_size(imm5)
    idx = imm5 >> (size + 1)
    f = {"size": size, "rd": rd, "rn": rn, "index": idx, "scalar": 1}
    return "dup_elem_scalar", f, _t("mov", f"{ESZ[size]}{rd}", f"v{rn}.{ESZ[size]}[{idx}]")


_INT3 = {  # (U, opcode) -> mnemonic
    (0, 0b00000): "shadd", (1, 0b00000): "uhadd", (0, 0b00001): "sqadd", (1, 0b00001): "uqadd",
    (0, 0b00010): "srhadd", (1, 0b00010): "urhadd", (0, 0b00100): "shsub", (1, 0b00100): "uhsub",
    (0, 0b00101): "sqsub", (1, 0b00101): "uqsub", (0, 0b00110): "cmgt", (1, 0b00110): "cmhi",
    (0, 0b00111): "cmge", (1, 0b00111): "cmhs", (0, 0b01000): "sshl", (1, 0b01000): "ushl",
    (0, 0b01001): "sqshl", (1, 0b01001): "uqshl", (0, 0b01010): "srshl", (1, 0b01010): "urshl",
    (0, 0b01100): "smax", (1, 0b01100): "umax", (0, 0b01101): "smin", (1, 0b01101): "umin",
    (0, 0b01110): "sabd", (1, 0b01110): "uabd", (0, 0b01111): "saba", (1, 0b01111): "uaba",
    (0, 0b10000): "add", (1, 0b10000): "sub", (0, 0b10001): "cmtst", (1, 0b10001): "cmeq",
    (0, 0b10010): "mla", (1, 0b10010): "mls", (0, 0b10011): "mul", (1, 0b10011): "pmul",
    (0, 0b10100): "smaxp", (1, 0b10100): "umaxp", (0, 0b10101): "sminp", (1, 0b10101): "uminp",
    (0, 0b10110): "sqdmulh", (1, 0b10110): "sqrdmulh", (0, 0b10111): "addp",
}
_FP3 = {  # (U, a, opcode)
    (0, 0, 0b11000): "fmaxnm", (0, 0, 0b11001): "fmla", (0, 0, 0b11010): "fadd", (0, 0, 0b11011): "fmulx",
    (0, 0, 0b11100): "fcmeq", (0, 0, 0b11110): "fmax", (0, 0, 0b11111): "frecps",
    (0, 1, 0b11000): "fminnm", (0, 1, 0b11001): "fmls", (0, 1, 0b11010): "fsub", (0, 1, 0b11110): "fmin",
    (0, 1, 0b11111): "frsqrts",
    (1, 0, 0b11000): "fmaxnmp", (1, 0, 0b11010): "faddp", (1, 0, 0b11011): "fmul", (1, 0, 0b11100): "fcmge",
    (1, 0, 0b11101): "facge", (1, 0, 0b11110): "fmaxp", (1, 0, 0b11111): "fdiv",
    (1, 1, 0b11000): "fminnmp", (1, 1, 0b11010): "fabd", (1, 1, 0b11100): "fcmgt", (1, 1, 0b11101): "facgt",
    (1, 1, 0b11110): "fminp",
}
_LOGIC = {(0, 0): "and", (0, 1): "bic", (0, 2): "orr", (0, 3): "orn",
          (1, 0): "eor", (1, 1): "bsl", (1, 2): "bit", (1, 3): "bif"}


def _three_same(w: int, scalar: bool):
    q, u, size, rm, opcode, rn, rd = (bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 20, 16),
                                      bits(w, 15, 11), bits(w, 9, 5), bits(w, 4, 0))
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn, "rm": rm, "scalar": int(scalar)}
    if opcode >= 0b11000:  # floating point
        a, sz = size >> 1, size & 1
        mn = _FP3.get((u, a, opcode))
        if mn is None:
            raise _Undef
        f.update(opc=mn, sz=sz)
        if scalar:
            if mn not in ("fabd", "fcmeq", "fcmge", "fcmgt", "facge", "facgt", "fmulx", "frecps", "frsqrts"):
                raise _Undef
            return "simd_fp3", f, _t(mn, SF(rd, sz), SF(rn, sz), SF(rm, sz))
        return "simd_fp3", f, _t(mn, VF(rd, sz, q), VF(rn, sz, q), VF(rm, sz, q))
    if opcode == 0b00011:  # logical
        mn = _LOGIC[(u, size)]
        if scalar:
            raise _Undef
        f["opc"] = mn
        a = "16b" if q else "8b"
        if mn == "orr" and rn == rm:
            return "simd_logic", f, _t("mov", f"v{rd}.{a}", f"v{rn}.{a}")
        return "simd_logic", f, _t(mn, f"v{rd}.{a}", f"v{rn}.{a}", f"v{rm}.{a}")
    mn = _INT3.get((u, opcode))
    if mn is None:
        raise _Undef
    f["opc"] = mn
    if scalar:
        if size != 3 and mn in ("add", "sub", "cmgt", "cmhi", "cmge", "cmhs", "cmeq", "cmtst", "sshl", "ushl"):
            raise _Undef
        return "simd_int3", f, _t(mn, f"{ESZ[size]}{rd}", f"{ESZ[size]}{rn}", f"{ESZ[size]}{rm}")
    if size == 3 and not q:
        raise _Undef
    return "simd_int3", f, _t(mn, VA(rd, size, q), VA(rn, size, q), VA(rm, size, q))


# two-register misc: (U, opcode) for integer; (U, a, opcode) for float-ish ones
_MISC_INT = {
    (0, 0b00000): "rev64", (1, 0b00000): "rev32", (0, 0b00001): "rev16",
    (0, 0b00010): "saddlp", (1, 0b00010): "uaddlp", (0, 0b00011): "suqadd", (1, 0b00011): "usqadd",
    (0, 0b00100): "cls", (1, 0b00100): "clz", (0, 0b00101): "cnt",
    (0, 0b00110): "sadalp", (1, 0b00110): "uadalp", (0, 0b00111): "sqabs", (1, 0b00111): "sqneg",
    (0, 0b01000): "cmgt", (1, 0b01000): "cmge", (0, 0b01001): "cmeq", (1, 0b01001): "cmle",
    (0, 0b01010): "cmlt", (0, 0b01011): "abs", (1, 0b01011): "neg",
    (0, 0b10010): "xtn", (1, 0b10010): "sqxtun", (1, 0b10011): "shll", (0, 0b10100): "sqxtn", (1, 0b10100): "uqxtn",
}
_MISC_FP = {
    (0, 0, 0b10110): "fcvtn", (1, 0, 0b10110): "fcvtxn", (0, 0, 0b10111): "fcvtl",
    (0, 0, 0b11000): "frintn", (0, 0, 0b11001): "frintm", (0, 0, 0b11010): "fcvtns", (0, 0, 0b11011): "fcvtms",
    (0, 0, 0b11100): "fcvtas", (0, 0, 0b11101): "scvtf",
    (0, 1, 0b01100): "fcmgt", (0, 1, 0b01101): "fcmeq", (0, 1, 0b01110): "fcmlt", (0, 1, 0b01111): "fabs",
    (0, 1, 0b11000): "frintp", (0, 1, 0b11001): "frintz", (0, 1, 0b11010): "fcvtps", (0, 1, 0b11011): "fcvtzs",
    (0, 1, 0b11100): "urecpe", (0, 1, 0b11101): "frecpe",
    (1, 0, 0b11000): "frinta", (1, 0, 0b11001): "frintx", (1, 0, 0b11010): "fcvtnu", (1, 0, 0b11011): "fcvtmu",
    (1, 0, 0b11100): "fcvtau", (1, 0, 0b11101): "ucvtf",
    (1, 1, 0b01100): "fcmge", (1, 1, 0b01101): "fcmle", (1, 1, 0b01111): "fneg",
    (1, 1, 0b11001): "frinti", (1, 1, 0b11010): "fcvtpu", (1, 1, 0b11011): "fcvtzu",
    (1, 1, 0b11100): "ursqrte", (1, 1, 0b11101): "frsqrte", (1, 1, 0b11111): "fsqrt",
}


def _two_misc(w: int, scalar: bool):
    q, u, size, opcode, rn, rd = bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 16, 12), bits(w, 9, 5), bits(w, 4, 0)
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn, "scalar": int(scalar)}
    if (u, opcode) == (1, 0b00101):  # NOT / RBIT
        if scalar or size > 1:
            raise _Undef
        a = "16b" if q else "8b"
        mn = "mvn" if size == 0 else "rbit"
        f["opc"] = "not" if size == 0 else "rbit"
        return "simd_misc", f, _t(mn, f"v{rd}.{a}", f"v{rn}.{a}")
    a, sz = size >> 1, size & 1
    fmn = _MISC_FP.get((u, a, opcode))
    if fmn is not None:
        f.update(opc=fmn, sz=sz)
        if fmn in ("fcvtn", "fcvtxn"):
            if scalar:
                raise _Undef
            dst = (("8h" if q else "4h") if not sz else ("4s" if q else "2s"))
            src = "4s" if not sz else "2d"
            return "simd_misc", f, _t(fmn + ("2" if q else ""), f"v{rd}.{dst}", f"v{rn}.{src}")
        if fmn == "fcvtl":
            if scalar:
                raise _Undef
            src = (("8h" if q else "4h") if not sz else ("4s" if q else "2s"))
            dst = "4s" if not sz else "2d"
            return "simd_misc", f, _t(fmn + ("2" if q else ""), f"v{rd}.{dst}", f"v{rn}.{src}")
        zero = fmn in ("fcmgt", "fcmeq", "fcmlt", "fcmge", "fcmle")
        if scalar:
            ops = [SF(rd, sz), SF(rn, sz)]
        else:
            ops = [VF(rd, sz, q), VF(rn, sz, q)]
        if zero:
            ops.append("#0.0")
        return "simd_misc", f, _t(fmn, *ops)
    mn = _MISC_INT.get((u, opcode))
    if mn is None:
        raise _Undef
    f["opc"] = mn
    if mn in ("xtn", "sqxtn", "uqxtn", "sqxtun"):
        if size == 3:
            raise _Undef
        if scalar:
            return "simd_misc", f, _t(mn, f"{ESZ[size]}{rd}", f"{ESZ[size + 1]}{rn}")
        return "simd_misc", f, _t(mn + ("2" if q else ""), VA(rd, size, q), VA(rn, size + 1, 1))
    if mn == "shll":
        return "simd_misc", f, _t("shll" + ("2" if q else ""), VA(rd, size + 1, 1), VA(rn, size, q), f"#{8 << size}")
    if mn in ("saddlp", "uaddlp", "sadalp", "uadalp"):
        return "simd_misc", f, _t(mn, VA(rd, size + 1, q), VA(rn, size, q))
    zero = mn in ("cmgt", "cmge", "cmeq", "cmle", "cmlt")
    if scalar:
        ops = [f"{ESZ[size]}{rd}", f"{ESZ[size]}{rn}"]
    else:
        if size == 3 and not q:
            raise _Undef
        ops = [VA(rd, size, q), VA(rn, size, q)]
    if zero:
        ops.append("#0")
    return "simd_misc", f, _t(mn, *ops)


def _pairwise_scalar(w: int):
    u, size, opcode, rn, rd = bits(w, 29, 29), bits(w, 23, 22), bits(w, 16, 12), bits(w, 9, 5), bits(w, 4, 0)
    f = {"u": u, "size": size, "rd": rd, "rn": rn}
    if u == 0 and opcode == 0b11011 and size == 3:
        f["opc"] = "addp"
        return "simd_pair_scalar", f, _t("addp", f"d{rd}", f"v{rn}.2d")
    if u == 1:
        a, sz = size >> 1, size & 1
        names = {(0, 0b01100): "fmaxnmp", (0, 0b01101): "faddp", (0, 0b01111): "fmaxp",
                 (1, 0b01100): "fminnmp", (1, 0b01111): "fminp"}
        mn = names.get((a, opcode))
        if mn:
            f.update(opc=mn, sz=sz)
            return "simd_pair_scalar", f, _t(mn, SF(rd, sz), f"v{rn}." + ("2d" if sz else "2s"))
    raise _Undef


def _across(w: int):
    q, u, size, opcode, rn, rd = bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 16, 12), bits(w, 9, 5), bits(w, 4, 0)
    names = {(0, 0b00011): "saddlv", (1, 0b00011): "uaddlv", (0, 0b01010): "smaxv", (1, 0b01010): "umaxv",
             (0, 0b11010): "sminv", (1, 0b11010): "uminv", (0, 0b11011): "addv"}
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn}
    mn = names.get((u, opcode))
    if mn:
        if size == 3 or (size == 2 and not q):
            raise _Undef
        f["opc"] = mn
        dsz = size + 1 if mn.endswith("lv") else size
        return "simd_across", f, _t(mn, f"{ESZ[dsz]}{rd}", VA(rn, size, q))
    if u == 1 and q == 1:
        a = size >> 1
        fnames = {(0, 0b01100): "fmaxnmv", (0, 0b01111): "fmaxv", (1, 0b01100): "fminnmv", (1, 0b01111): "fminv"}
        mn = fnames.get((a, opcode))
        if mn and not size & 1:
            f["opc"] = mn
            return "simd_across", f, _t(mn, f"s{rd}", f"v{rn}.4s")
    raise _Undef


_DIFF = {  # (U, opcode)
    (0, 0b0000): "saddl", (1, 0b0000): "uaddl", (0, 0b0001): "saddw", (1, 0b0001): "uaddw",
    (0, 0b0010): "ssubl", (1, 0b0010): "usubl", (0, 0b0011): "ssubw", (1, 0b0011): "usubw",
    (0, 0b0100): "addhn", (1, 0b0100): "raddhn", (0, 0b0101): "sabal", (1, 0b0101): "uabal",
    (0, 0b0110): "subhn", (1, 0b0110): "rsubhn", (0, 0b0111): "sabdl", (1, 0b0111): "uabdl",
    (0, 0b1000): "smlal", (1, 0b1000): "umlal", (0, 0b1010): "smlsl", (1, 0b1010): "umlsl",
    (0, 0b1100): "smull", (1, 0b1100): "umull", (0, 0b1110): "pmull",
}


def _three_diff(w: int):
    q, u, size, rm, opcode, rn, rd = (bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 20, 16),
                                      bits(w, 15, 12), bits(w, 9, 5), bits(w, 4, 0))
    mn = _DIFF.get((u, opcode))
    if mn is None or size == 3:
        raise _Undef
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn, "rm": rm, "opc": mn}
    name = mn + ("2" if q else "")
    wide, narrow = VA(rd, size + 1, 1), VA(rn, size, q)
    if mn.endswith("w"):
        return "simd_diff", f, _t(name, wide, VA(rn, size + 1, 1), VA(rm, size, q))
    if mn.endswith("hn"):
        return "simd_diff", f, _t(name, VA(rd, size, q), VA(rn, size + 1, 1), VA(rm, size + 1, 1))
    return "simd_diff", f, _t(name, wide, narrow, VA(rm, size, q))


def _permute(w: int):
    q, size, rm, opcode, rn, rd = bits(w, 30, 30), bits(w, 23, 22), bits(w, 20, 16), bits(w, 14, 12), bits(w, 9, 5), bits(w, 4, 0)
    names = {1: "uzp1", 2: "trn1", 3: "zip1", 5: "uzp2", 6: "trn2", 7: "zip2"}
    mn = names.get(opcode)
    if mn is None or (size == 3 and not q):
        raise _Undef
    f = {"q": q, "size": size, "rd": rd, "rn": rn, "rm": rm, "opc": mn}
    return "simd_permute", f, _t(mn, VA(rd, size, q), VA(rn, size, q), VA(rm, size, q))


def _tbl(w: int):
    q, rm, ln, op, rn, rd = bits(w, 30, 30), bits(w, 20, 16), bits(w, 14, 13), bits(w, 12, 12), bits(w, 9, 5), bits(w, 4, 0)
    if bits(w, 23, 22):
        raise _Undef
    a = "16b" if q else "8b"
    regs = "{ " + ", ".join(f"v{(rn + i) % 32}.16b" for i in range(ln + 1)) + " }"
    mn = "tbx" if op else "tbl"
    f = {"q": q, "rd": rd, "rn": rn, "rm": rm, "len": ln + 1, "opc": mn}
    return "simd_tbl", f, _t(mn, f"v{rd}.{a}", regs, f"v{rm}.{a}")


def _vec_imm64(imm8: int) -> int:
    v = 0
    for i in range(8):
        if imm8 & (1 << i):
            v |= 0xFF << (8 * i)
    return v


def _mod_imm(w: int):
    q, op, cmode, o2, rd = bits(w, 30, 30), bits(w, 29, 29), bits(w, 15, 12), bits(w, 11, 11), bits(w, 4, 0)
    imm8 = (bits(w, 18, 16) << 5) | bits(w, 9, 5)
    f = {"q": q, "op": op, "cmode": cmode, "imm8": imm8, "rd": rd}
    if o2:
        raise _Undef
    if cmode & 0b1001 == 0b0000 or cmode & 0b1001 == 0b0001:  # 32-bit shifted
        shift = ((cmode >> 1) & 3) * 8
        if cmode & 1:
            mn = "bic" if op else "orr"
        else:
            mn = "mvni" if op else "movi"
        a = "4s" if q else "2s"
        ops = [f"v{rd}.{a}", hx(imm8)] + ([f"lsl #{shift}"] if shift else [])
        f.update(opc=mn, esize=32, shift=shift)
        return "simd_modimm", f, _t(mn, *ops)
    if cmode & 0b1101 == 0b1000 or cmode & 0b1101 == 0b1001:  # 16-bit shifted
        shift = ((cmode >> 1) & 1) * 8
        if cmode & 1:
            mn = "bic" if op else "orr"
        else:
            mn = "mvni" if op else "movi"
        a = "8h" if q else "4h"
        ops = [f"v{rd}.{a}", hx(imm8)] + ([f"lsl #{shift}"] if shift else [])
        f.update(opc=mn, esize=16, shift=shift)
        return "simd_modimm", f, _t(mn, *ops)
    if cmode & 0b1110 == 0b1100:  # 32-bit shifting ones (msl)
        shift = 8 if cmode & 1 == 0 else 16
        mn = "mvni" if op else "movi"
        a = "4s" if q else "2s"
        f.update(opc=mn, esize=32, msl=shift)
        return "simd_modimm", f, _t(mn, f"v{rd}.{a}", hx(imm8), f"msl #{shift}")
    if cmode == 0b1110:
        if op == 0:
            a = "16b" if q else "8b"
            f.update(opc="movi", esize=8)
            return "simd_modimm", f, _t("movi", f"v{rd}.{a}", hx(imm8))
        v = _vec_imm64(imm8)
        f.update(opc="movi", esize=64, value=v)
        txt = "#0000000000000000" if v == 0 else f"#{v:#016x}"
        if q:
            return "simd_modimm", f, _t("movi", f"v{rd}.2d", txt)
        return "simd_modimm", f, _t("movi", f"d{rd}", txt)
    if cmode == 0b1111:
        if op == 0:
            a = "4s" if q else "2s"
            f.update(opc="fmov", esize=32, value=vfp_expand_imm(imm8))
            return "simd_modimm", f, _t("fmov", f"v{rd}.{a}", fpimm_text(imm8))
        if not q:
            raise _Undef
        f.update(opc="fmov", esize=64, value=vfp_expand_imm(imm8))
        return "simd_modimm", f, _t("fmov", f"v{rd}.2d", fpimm_text(imm8))
    raise _Undef


_SHIFT_OPS = {  # (U, opcode)
    (0, 0b00000): "sshr", (1, 0b00000): "ushr", (0, 0b00010): "ssra", (1, 0b00010): "usra",
    (0, 0b00100): "srshr", (1, 0b00100): "urshr", (0, 0b00110): "srsra", (1, 0b00110): "ursra",
    (1, 0b01000): "sri", (0, 0b01010): "shl", (1, 0b01010): "sli",
    (0, 0b10000): "shrn", (1, 0b10000): "sqshrun", (0, 0b10001): "rshrn", (1, 0b10001): "sqrshrun",
    (0, 0b10010): "sqshrn", (1, 0b10010): "uqshrn", (0, 0b10100): "sshll", (1, 0b10100): "ushll",
    (0, 0b11100): "scvtf", (1, 0b11100): "ucvtf", (0, 0b11111): "fcvtzs", (1, 0b11111): "fcvtzu",
}
_LEFT = {"shl", "sli", "sshll", "ushll"}


def _shift_imm(w: int, scalar: bool):
    q, u, immh, immb, opcode, rn, rd = (bits(w, 30, 30), bits(w, 29, 29), bits(w, 22, 19), bits(w, 18, 16),
                                        bits(w, 15, 11), bits(w, 9, 5), bits(w, 4, 0))
    if immh == 0:
        raise _Undef
    mn = _SHIFT_OPS.get((u, opcode))
    if mn is None:
        raise _Undef
    size = immh.bit_length() - 1
    esize = 8 << size
    immhb = (immh << 3) | immb
    amount = immhb - esize if mn in _LEFT else 2 * esize - immhb
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn, "amount": amount, "opc": mn, "scalar": int(scalar)}
    if mn in ("scvtf", "ucvtf", "fcvtzs", "fcvtzu"):
        if size < 2:
            raise _Undef
        sz = size - 2
        if scalar:
            return "simd_shift", f, _t(mn, SF(rd, sz), SF(rn, sz), hx(amount))
        return "simd_shift", f, _t(mn, VF(rd, sz, q), VF(rn, sz, q), hx(amount))
    if scalar:
        if size != 3 and mn not in ("sqshrn", "uqshrn", "sqshrun", "sqrshrun"):
            raise _Undef
        return "simd_shift", f, _t(mn, f"{ESZ[size]}{rd}", f"{ESZ[size]}{rn}", hx(amount))
    if mn in ("shrn", "rshrn", "sqshrn", "uqshrn", "sqshrun", "sqrshrun"):
        if size == 3:
            raise _Undef
        return "simd_shift", f, _t(mn + ("2" if q else ""), VA(rd, size, q), VA(rn, size + 1, 1), hx(amount))
    if mn in ("sshll", "ushll"):
        if size == 3:
            raise _Undef
        return "simd_shift", f, _t(mn + ("2" if q else ""), VA(rd, size + 1, 1), VA(rn, size, q), hx(amount))
    if size == 3 and not q:
        raise _Undef
    return "simd_shift", f, _t(mn, VA(rd, size, q), VA(rn, size, q), hx(amount))


def _indexed(w: int, scalar: bool):
    q, u, size, l, m, rm4, opcode, h, rn, rd = (bits(w, 30, 30), bits(w, 29, 29), bits(w, 23, 22), bits(w, 21, 21),
                                                bits(w, 20, 20), bits(w, 19, 16), bits(w, 15, 12), bits(w, 11, 11),
                                                bits(w, 9, 5), bits(w, 4, 0))
    f = {"q": q, "u": u, "size": size, "rd": rd, "rn": rn, "scalar": int(scalar)}
    fp = {(0, 0b0001): "fmla", (0, 0b0101): "fmls", (0, 0b1001): "fmul", (1, 0b1001): "fmulx"}
    if (u, opcode) in fp and size >= 2:
        mn = fp[(u, opcode)]
        sz = size & 1
        if sz:
            if l:
                raise _Undef
            idx, es = h, "d"
        else:
            idx, es = (h << 1) | l, "s"
        rm = (m << 4) | rm4
        f.update(opc=mn, sz=sz, rm=rm, index=idx)
        if scalar:
            return "simd_fp_elem", f, _t(mn, SF(rd, sz), SF(rn, sz), f"v{rm}.{es}[{idx}]")
        return "simd_fp_elem", f, _t(mn, VF(rd, sz, q), VF(rn, sz, q), f"v{rm}.{es}[{idx}]")
    ints = {(1, 0b0000): "mla", (1, 0b0100): "mls", (0, 0b1000): "mul",
            (0, 0b0010): "smlal", (1, 0b0010): "umlal", (0, 0b1010): "smull", (1, 0b1010): "umull",
            (0, 0b0110): "smlsl", (1, 0b0110): "umlsl", (0, 0b1100): "sqdmulh", (0, 0b1101): "sqrdmulh"}
    mn = ints.get((u, opcode))
    if mn is None or size in (0, 3) or scalar:
        raise _Undef
    if size == 1:
        idx, rm, es = (h << 2) | (l << 1) | m, rm4, "h"
    else:
        idx, rm, es = (h << 1) | l, (m << 4) | rm4, "s"
    f.update(opc=mn, rm=rm, index=idx)
    if mn.endswith("l"):
        return "simd_int_elem", f, _t(mn + ("2" if q else ""), VA(rd, size + 1, 1), VA(rn, size, q), f"v{rm}.{es}[{idx}]")
    return "simd_int_elem", f, _t(mn, VA(rd, size, q), VA(rn, size, q), f"v{rm}.{es}[{idx}]")

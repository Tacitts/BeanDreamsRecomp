"""Parse GCC/LLVM C++ exception tables (LSDA, .gcc_except_table) to find landing pads."""
from __future__ import annotations

from recomp.ehframe import DW_EH_PE_omit, _read_enc, _uleb
from recomp import elf as elfmod


def landing_pads(e: elfmod.Elf, lsda: int, func_start: int) -> list[int]:
    """Return the landing-pad addresses listed in the LSDA at `lsda` for the function at func_start."""
    # Read enough bytes for the header and call-site table (tables are small)
    off = e.vaddr_to_offset(lsda)
    if off is None:
        return []
    data = e.data[off:off + 0x10000]
    p = 0
    lp_enc = data[p]; p += 1
    lpstart = func_start
    if lp_enc != DW_EH_PE_omit:
        v, p = _read_enc(data, p, lp_enc, lsda)
        lpstart = v
    tt_enc = data[p]; p += 1
    if tt_enc != DW_EH_PE_omit:
        _, p = _uleb(data, p)
    cs_enc = data[p]; p += 1
    cs_len, p = _uleb(data, p)
    end = p + cs_len
    pads = []
    while p < end:
        _start, p = _read_enc(data, p, cs_enc & 0x0F, lsda)
        _len, p = _read_enc(data, p, cs_enc & 0x0F, lsda)
        lp, p = _read_enc(data, p, cs_enc & 0x0F, lsda)
        _action, p = _uleb(data, p)
        if lp:
            pads.append(lpstart + lp)
    return sorted(set(pads))

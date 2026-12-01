"""Parse .eh_frame to get exact function ranges (one FDE per compiled function)."""
from __future__ import annotations

import struct
from dataclasses import dataclass

DW_EH_PE_absptr, DW_EH_PE_uleb128, DW_EH_PE_udata2, DW_EH_PE_udata4, DW_EH_PE_udata8 = 0x00, 0x01, 0x02, 0x03, 0x04
DW_EH_PE_sleb128, DW_EH_PE_sdata2, DW_EH_PE_sdata4, DW_EH_PE_sdata8 = 0x09, 0x0A, 0x0B, 0x0C
DW_EH_PE_pcrel, DW_EH_PE_datarel, DW_EH_PE_indirect, DW_EH_PE_omit = 0x10, 0x30, 0x80, 0xFF


@dataclass
class Fde:
    start: int
    size: int
    lsda: int | None  # address of the C++ exception table entry, if any

    @property
    def end(self) -> int:
        return self.start + self.size


def _uleb(b: bytes, p: int) -> tuple[int, int]:
    r = s = 0
    while True:
        x = b[p]; p += 1
        r |= (x & 0x7F) << s; s += 7
        if x < 0x80:
            return r, p


def _sleb(b: bytes, p: int) -> tuple[int, int]:
    r = s = 0
    while True:
        x = b[p]; p += 1
        r |= (x & 0x7F) << s; s += 7
        if x < 0x80:
            if x & 0x40:
                r -= 1 << s
            return r, p


def _read_enc(b: bytes, p: int, enc: int, base_addr: int) -> tuple[int | None, int]:
    """Read a pointer with DWARF EH encoding. base_addr is the vaddr of b[0]."""
    if enc == DW_EH_PE_omit:
        return None, p
    here = base_addr + p
    fmt = enc & 0x0F
    if fmt == DW_EH_PE_absptr or fmt == DW_EH_PE_udata8:
        v = struct.unpack_from("<Q", b, p)[0]; p += 8
    elif fmt == DW_EH_PE_udata4:
        v = struct.unpack_from("<I", b, p)[0]; p += 4
    elif fmt == DW_EH_PE_sdata4:
        v = struct.unpack_from("<i", b, p)[0]; p += 4
    elif fmt == DW_EH_PE_udata2:
        v = struct.unpack_from("<H", b, p)[0]; p += 2
    elif fmt == DW_EH_PE_sdata2:
        v = struct.unpack_from("<h", b, p)[0]; p += 2
    elif fmt == DW_EH_PE_sdata8:
        v = struct.unpack_from("<q", b, p)[0]; p += 8
    elif fmt == DW_EH_PE_uleb128:
        v, p = _uleb(b, p)
    elif fmt == DW_EH_PE_sleb128:
        v, p = _sleb(b, p)
    else:
        raise ValueError(f"unsupported pointer encoding {enc:#x}")
    app = enc & 0x70
    if app == DW_EH_PE_pcrel:
        v += here
    elif app not in (0, DW_EH_PE_datarel):
        raise ValueError(f"unsupported pointer application {enc:#x}")
    return v & 0xFFFFFFFFFFFFFFFF, p


def parse(data: bytes, vaddr: int) -> list[Fde]:
    cies: dict[int, tuple[int, int]] = {}  # offset -> (fde pointer encoding, lsda encoding)
    fdes: list[Fde] = []
    p = 0
    while p + 4 <= len(data):
        length = struct.unpack_from("<I", data, p)[0]
        if length == 0:
            break
        if length == 0xFFFFFFFF:
            raise ValueError("64-bit DWARF eh_frame not supported")
        rec, body = p, p + 4
        end = body + length
        cie_ptr = struct.unpack_from("<I", data, body)[0]
        q = body + 4
        if cie_ptr == 0:  # CIE
            _ver = data[q]; q += 1
            aug_end = data.index(b"\0", q)
            aug = data[q:aug_end].decode(); q = aug_end + 1
            _caf, q = _uleb(data, q)
            _daf, q = _sleb(data, q)
            _ra, q = _uleb(data, q)
            fde_enc, lsda_enc = DW_EH_PE_absptr, DW_EH_PE_omit
            if aug.startswith("z"):
                _alen, q = _uleb(data, q)
                for ch in aug[1:]:
                    if ch == "R":
                        fde_enc = data[q]; q += 1
                    elif ch == "L":
                        lsda_enc = data[q]; q += 1
                    elif ch == "P":
                        penc = data[q]; q += 1
                        _, q = _read_enc(data, q, penc, vaddr)
                    elif ch in "SB":
                        pass
            cies[rec] = (fde_enc, lsda_enc)
        else:  # FDE
            cie_off = body - cie_ptr
            fde_enc, lsda_enc = cies[cie_off]
            start, q = _read_enc(data, q, fde_enc, vaddr)
            size, q = _read_enc(data, q, fde_enc & 0x0F, vaddr)
            lsda = None
            if lsda_enc != DW_EH_PE_omit:
                _alen, q = _uleb(data, q)
                lsda, q = _read_enc(data, q, lsda_enc, vaddr)
                if lsda == 0:
                    lsda = None
            if size:
                fdes.append(Fde(start, size, lsda))
        p = end
    return fdes

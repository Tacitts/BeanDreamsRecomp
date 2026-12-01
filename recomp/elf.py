"""Minimal ELF64 little-endian reader for AArch64 shared objects."""
from __future__ import annotations

import struct
from dataclasses import dataclass, field

# Dynamic tags
DT_NULL, DT_NEEDED, DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ = 0, 1, 5, 6, 7, 8
DT_INIT, DT_FINI, DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ = 12, 13, 25, 26, 27, 28
DT_JMPREL, DT_PLTRELSZ, DT_SONAME = 23, 2, 14

# AArch64 relocation types
R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025
R_AARCH64_JUMP_SLOT = 1026
R_AARCH64_RELATIVE = 1027
R_AARCH64_TLS_TPREL64 = 1030
R_AARCH64_TLSDESC = 1031
RELOC_NAMES = {
    R_AARCH64_ABS64: "ABS64",
    R_AARCH64_GLOB_DAT: "GLOB_DAT",
    R_AARCH64_JUMP_SLOT: "JUMP_SLOT",
    R_AARCH64_RELATIVE: "RELATIVE",
    R_AARCH64_TLS_TPREL64: "TLS_TPREL64",
    R_AARCH64_TLSDESC: "TLSDESC",
}

STT_NOTYPE, STT_OBJECT, STT_FUNC, STT_TLS, STT_GNU_IFUNC = 0, 1, 2, 6, 10
STB_LOCAL, STB_GLOBAL, STB_WEAK = 0, 1, 2
SHN_UNDEF = 0
PT_LOAD, PT_DYNAMIC, PT_TLS, PT_GNU_EH_FRAME = 1, 2, 7, 0x6474E550
EM_AARCH64 = 183


@dataclass
class Section:
    name: str
    type: int
    flags: int
    addr: int
    offset: int
    size: int
    link: int
    info: int
    entsize: int


@dataclass
class Segment:
    type: int
    flags: int
    offset: int
    vaddr: int
    filesz: int
    memsz: int
    align: int


@dataclass
class Symbol:
    index: int
    name: str
    value: int
    size: int
    type: int
    bind: int
    shndx: int

    @property
    def is_import(self) -> bool:
        return self.shndx == SHN_UNDEF and bool(self.name)


@dataclass
class Reloc:
    offset: int
    type: int
    sym: int
    addend: int

    @property
    def type_name(self) -> str:
        return RELOC_NAMES.get(self.type, str(self.type))


@dataclass
class Elf:
    data: bytes
    sections: list[Section] = field(default_factory=list)
    segments: list[Segment] = field(default_factory=list)
    dynsyms: list[Symbol] = field(default_factory=list)
    needed: list[str] = field(default_factory=list)
    soname: str = ""
    relocs: list[Reloc] = field(default_factory=list)  # .rela.dyn + .rela.plt
    init_array: list[int] = field(default_factory=list)
    fini_array: list[int] = field(default_factory=list)

    # --- helpers -------------------------------------------------------
    def section(self, name: str) -> Section | None:
        return next((s for s in self.sections if s.name == name), None)

    def section_bytes(self, name: str) -> bytes:
        s = self.section(name)
        if s is None or s.type == 8:  # SHT_NOBITS
            return b""
        return self.data[s.offset:s.offset + s.size]

    def vaddr_to_offset(self, vaddr: int) -> int | None:
        for seg in self.segments:
            if seg.type == PT_LOAD and seg.vaddr <= vaddr < seg.vaddr + seg.filesz:
                return seg.offset + (vaddr - seg.vaddr)
        return None

    def read(self, vaddr: int, size: int) -> bytes:
        off = self.vaddr_to_offset(vaddr)
        if off is None:
            raise ValueError(f"address {vaddr:#x} not in a file-backed segment")
        return self.data[off:off + size]

    def u64(self, vaddr: int) -> int:
        return struct.unpack("<Q", self.read(vaddr, 8))[0]

    @property
    def image_size(self) -> int:
        return max(s.vaddr + s.memsz for s in self.segments if s.type == PT_LOAD)


def _cstr(blob: bytes, off: int) -> str:
    end = blob.index(b"\0", off)
    return blob[off:end].decode("utf-8", "replace")


def parse(data: bytes) -> Elf:
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError("not a 64-bit little-endian ELF file")
    (e_type, e_machine, _ver, _entry, phoff, shoff, _flags, _ehsize,
     phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)
    if e_machine != EM_AARCH64:
        raise ValueError(f"expected AArch64 (183), got machine {e_machine}")

    elf = Elf(data)

    for i in range(phnum):
        p_type, p_flags, off, vaddr, _paddr, filesz, memsz, align = struct.unpack_from(
            "<IIQQQQQQ", data, phoff + i * phentsize)
        elf.segments.append(Segment(p_type, p_flags, off, vaddr, filesz, memsz, align))

    raw = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
    shstr = raw[shstrndx]
    names = data[shstr[4]:shstr[4] + shstr[5]]
    for name, typ, flags, addr, off, size, link, info, _align, entsize in raw:
        elf.sections.append(Section(_cstr(names, name), typ, flags, addr, off, size, link, info, entsize))

    # Dynamic symbols
    dynstr = elf.section_bytes(".dynstr")
    dynsym = elf.section_bytes(".dynsym")
    for i in range(len(dynsym) // 24):
        st_name, info, _other, shndx, value, size = struct.unpack_from("<IBBHQQ", dynsym, i * 24)
        elf.dynsyms.append(Symbol(i, _cstr(dynstr, st_name), value, size, info & 0xF, info >> 4, shndx))

    # Dynamic section
    dyn = elf.section_bytes(".dynamic")
    tags: dict[int, int] = {}
    for i in range(0, len(dyn), 16):
        tag, val = struct.unpack_from("<qQ", dyn, i)
        if tag == DT_NULL:
            break
        if tag == DT_NEEDED:
            elf.needed.append(_cstr(dynstr, val))
        elif tag == DT_SONAME:
            elf.soname = _cstr(dynstr, val)
        else:
            tags[tag] = val

    # Relocations (RELA)
    for start_tag, size_tag in ((DT_RELA, DT_RELASZ), (DT_JMPREL, DT_PLTRELSZ)):
        if start_tag in tags:
            blob = elf.read(tags[start_tag], tags[size_tag])
            for i in range(0, len(blob), 24):
                off, info, addend = struct.unpack_from("<QQq", blob, i)
                elf.relocs.append(Reloc(off, info & 0xFFFFFFFF, info >> 32, addend))

    # Constructors / destructors. Entries are usually 0 in the file and filled by RELATIVE relocs.
    rel_by_off = {r.offset: r for r in elf.relocs if r.type == R_AARCH64_RELATIVE}

    def ptr_array(addr_tag: int, size_tag: int) -> list[int]:
        if addr_tag not in tags:
            return []
        base, out = tags[addr_tag], []
        for i in range(tags[size_tag] // 8):
            slot = base + i * 8
            r = rel_by_off.get(slot)
            out.append(r.addend if r else elf.u64(slot))
        return out

    elf.init_array = ptr_array(DT_INIT_ARRAY, DT_INIT_ARRAYSZ)
    elf.fini_array = ptr_array(DT_FINI_ARRAY, DT_FINI_ARRAYSZ)
    return elf

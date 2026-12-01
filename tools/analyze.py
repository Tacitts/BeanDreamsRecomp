"""Milestone 1 analyzer: inspect libKumoGame.so inside a user's APK and report what
the recompiler has to handle.

Usage: python -I tools/analyze.py <bean-dreams.apk> [--out build/analysis] [--objdump PATH]

Outputs (in --out):
  report.md        human-readable summary
  functions.tsv    start, end, size, has_lsda, source, name  (every function the translator must emit)
  imports.tsv      imported symbols and which relocation types reference them
  mnemonics.tsv    ARM64 instruction mnemonics by frequency (the translator's to-do list)
Nothing from the game is written except addresses, sizes and symbol names.
"""
from __future__ import annotations

import argparse
import bisect
import collections
import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from recomp import apk, ehframe, elf  # noqa: E402

DEFAULT_OBJDUMP = r"C:\Program Files\LLVM\bin\llvm-objdump.exe"


def find_objdump(arg: str | None) -> str:
    for cand in (arg, shutil.which("llvm-objdump"), DEFAULT_OBJDUMP):
        if cand and os.path.exists(cand):
            return cand
    raise SystemExit("llvm-objdump not found; pass --objdump")


def discover_functions(e: elf.Elf) -> list[dict]:
    text = e.section(".text")
    t0, t1 = text.addr, text.addr + text.size
    eh = e.section(".eh_frame")
    fdes = ehframe.parse(e.section_bytes(".eh_frame"), eh.addr)

    funcs: dict[int, dict] = {}
    for f in fdes:
        funcs[f.start] = {"start": f.start, "end": f.end, "lsda": f.lsda is not None, "src": {"eh_frame"}, "names": []}

    for s in e.dynsyms:
        if s.type in (elf.STT_FUNC, elf.STT_GNU_IFUNC) and not s.is_import and t0 <= s.value < t1:
            fn = funcs.get(s.value)
            if fn is None:
                fn = funcs[s.value] = {"start": s.value, "end": s.value + max(s.size, 4), "lsda": False,
                                       "src": set(), "names": []}
            fn["src"].add("symbol")
            fn["names"].append(s.name)
            if s.size and fn["end"] != s.value + s.size and "eh_frame" in fn["src"]:
                fn.setdefault("size_mismatch", s.value + s.size)

    for addr in e.init_array + e.fini_array:
        if addr in funcs:
            funcs[addr]["src"].add("init_array")
        elif t0 <= addr < t1:
            funcs[addr] = {"start": addr, "end": addr + 4, "lsda": False, "src": {"init_array"}, "names": []}

    out = sorted(funcs.values(), key=lambda f: f["start"])
    return out


def coverage_gaps(funcs: list[dict], t0: int, t1: int) -> list[tuple[int, int]]:
    gaps, cur = [], t0
    for f in funcs:
        if f["start"] > cur:
            gaps.append((cur, f["start"]))
        cur = max(cur, f["end"])
    if cur < t1:
        gaps.append((cur, t1))
    return gaps


LINE_RE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)\s*([^/]*?)\s*(?://.*)?$")


def disassemble(objdump: str, so_path: str):
    """Yield (address, mnemonic, operands) for every instruction in .text."""
    proc = subprocess.Popen([objdump, "-d", "--no-show-raw-insn", "--section=.text", so_path],
                            stdout=subprocess.PIPE, text=True, encoding="utf-8", errors="replace")
    for line in proc.stdout:
        m = LINE_RE.match(line)
        if m:
            yield int(m.group(1), 16), m.group(2), m.group(3)
    if proc.wait() != 0:
        raise SystemExit("llvm-objdump failed")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("apk")
    ap.add_argument("--out", default="build/analysis")
    ap.add_argument("--objdump")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)

    data = apk.read_game_library(args.apk)
    e = elf.parse(data)
    text = e.section(".text")
    t0, t1 = text.addr, text.addr + text.size
    plt = e.section(".plt")

    funcs = discover_functions(e)
    starts = [f["start"] for f in funcs]
    gaps = coverage_gaps(funcs, t0, t1)

    # --- imports -----------------------------------------------------------
    sym_relocs: dict[int, collections.Counter] = collections.defaultdict(collections.Counter)
    for r in e.relocs:
        if r.sym:
            sym_relocs[r.sym][r.type_name] += 1
    imports = [s for s in e.dynsyms if s.is_import]
    internal_preemptible = sum(
        1 for r in e.relocs if r.sym and not e.dynsyms[r.sym].is_import and r.type_name in ("JUMP_SLOT", "GLOB_DAT", "ABS64"))

    # --- instruction census -------------------------------------------------
    objdump = find_objdump(args.objdump)
    with tempfile.TemporaryDirectory() as td:
        so_path = os.path.join(td, "libKumoGame.so")
        with open(so_path, "wb") as fh:
            fh.write(data)
        mnem = collections.Counter()
        branches = collections.Counter()
        n_insn = 0
        tpidr = 0
        indirect_in = collections.Counter()
        recent: collections.deque = collections.deque(maxlen=6)
        gap_starts = [a for a, _ in gaps]
        veneers = 0
        for addr, mn, ops in disassemble(objdump, so_path):
            n_insn += 1
            mnem[mn] += 1
            gi = bisect.bisect_right(gap_starts, addr) - 1
            in_gap = gi >= 0 and addr < gaps[gi][1]
            if in_gap and mn == "b" and recent and recent[-1][0] != "b" and len(recent) >= 2 and recent[-2][0] == "b":
                veneers += 1  # pattern: b <skip page>; <moved insn>; b <back into function>
            recent.append((mn, ops))
            if mn == "br":
                prev = [m for m, _ in list(recent)[:-1]]
                kind = "jump table" if "adr" in prev[-5:] and any(m.startswith("ldr") for m in prev[-5:]) else "indirect tail call"
                indirect_in[f"br ({kind})"] += 1
                continue
            if "tpidr_el0" in ops.lower():
                tpidr += 1
            if mn in ("b", "bl") or mn.startswith("b.") or mn in ("cbz", "cbnz", "tbz", "tbnz"):
                m = re.match(r"(?:[wx]\d+, )?(?:#\d+, )?0x([0-9a-f]+)", ops)
                if not m:
                    continue
                target = int(m.group(1), 16)
                i = bisect.bisect_right(starts, addr) - 1
                own = funcs[i] if i >= 0 and funcs[i]["start"] <= addr < funcs[i]["end"] else None
                if plt and plt.addr <= target < plt.addr + plt.size:
                    kind = "to PLT"
                elif own and own["start"] <= target < own["end"] and target != own["start"]:
                    kind = "inside function"
                elif target in set_starts(starts):
                    kind = "to function start"
                else:
                    kind = "into another function body"
                branches[(mn if mn == "bl" else "b" if mn == "b" else "cond", kind)] += 1
            elif mn in ("blr", "braa", "blraa"):
                indirect_in[mn] += 1

    # --- write outputs ---------------------------------------------------------
    with open(os.path.join(args.out, "functions.tsv"), "w", encoding="utf-8") as fh:
        fh.write("start\tend\tsize\thas_lsda\tsource\tname\n")
        for f in funcs:
            fh.write(f"{f['start']:#x}\t{f['end']:#x}\t{f['end'] - f['start']}\t{int(f['lsda'])}\t"
                     f"{'+'.join(sorted(f['src']))}\t{f['names'][0] if f['names'] else ''}\n")
    with open(os.path.join(args.out, "imports.tsv"), "w", encoding="utf-8") as fh:
        fh.write("symbol\ttype\trelocs\n")
        for s in sorted(imports, key=lambda s: s.name):
            kinds = ",".join(f"{k}x{v}" for k, v in sorted(sym_relocs[s.index].items()))
            fh.write(f"{s.name}\t{'func' if s.type == elf.STT_FUNC else 'object' if s.type == elf.STT_OBJECT else s.type}\t{kinds}\n")
    with open(os.path.join(args.out, "mnemonics.tsv"), "w", encoding="utf-8") as fh:
        fh.write("mnemonic\tcount\n")
        for k, v in mnem.most_common():
            fh.write(f"{k}\t{v}\n")

    src_counts = collections.Counter("+".join(sorted(f["src"])) for f in funcs)
    gap_bytes = sum(b - a for a, b in gaps)
    lines = [
        "# libKumoGame.so analysis",
        "",
        f"- SHA-256: `{apk.sha256(data)}`",
        f"- Image size: {e.image_size:#x} bytes; .text {t0:#x}-{t1:#x} ({text.size:,} bytes)",
        f"- Needs: {', '.join(e.needed)}",
        "",
        "## Functions",
        f"- {len(funcs):,} functions ({sum(f['lsda'] for f in funcs):,} with C++ exception tables)",
        *[f"  - found via {k}: {v:,}" for k, v in src_counts.most_common()],
        f"- .text not covered by any function: {gap_bytes:,} bytes in {len(gaps)} gaps",
        f"- Static constructors: {len(e.init_array)}, destructors: {len(e.fini_array)}",
        "",
        "## Relocations",
        *[f"- {k}: {v:,}" for k, v in collections.Counter(r.type_name for r in e.relocs).most_common()],
        f"- Imported symbols: {len(imports)}",
        f"- Relocations pointing at the library's own exported symbols (resolve internally): {internal_preemptible:,}",
        "",
        "## Instructions",
        f"- {n_insn:,} instructions, {len(mnem)} distinct mnemonics",
        f"- Reads of TPIDR_EL0 (thread pointer): {tpidr:,}",
        "- Direct branches:",
        *[f"  - {k[0]} {k[1]}: {v:,}" for k, v in sorted(branches.items())],
        "- Indirect branches: " + ", ".join(f"{k} {v:,}" for k, v in indirect_in.most_common()),
        f"- Cortex-A53 erratum 843419 veneers (moved instruction + jump back) in uncovered gaps: {veneers:,}",
        "",
        "Top 40 mnemonics:",
        "",
        "| mnemonic | count |",
        "|---|---|",
        *[f"| {k} | {v:,} |" for k, v in mnem.most_common(40)],
    ]
    if gaps:
        lines += ["", "Largest uncovered gaps:", ""] + [
            f"- {a:#x}-{b:#x} ({b - a} bytes)" for a, b in sorted(gaps, key=lambda g: g[0] - g[1])[:10]]
    with open(os.path.join(args.out, "report.md"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    print("\n".join(lines[:40]))
    print(f"\nwrote {args.out}/report.md, functions.tsv, imports.tsv, mnemonics.tsv")


_STARTS_CACHE: dict[int, set[int]] = {}


def set_starts(starts: list[int]) -> set[int]:
    key = id(starts)
    if key not in _STARTS_CACHE:
        _STARTS_CACHE[key] = set(starts)
    return _STARTS_CACHE[key]


if __name__ == "__main__":
    main()

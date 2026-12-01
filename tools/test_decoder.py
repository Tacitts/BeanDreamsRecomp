"""Oracle test: decode every .text instruction with recomp.a64 and compare to llvm-objdump.

Usage: python -I tools/test_decoder.py <bean-dreams.apk> [--objdump PATH] [--show N] [--only MNEMONIC]

Reports, per llvm mnemonic, how many instructions match exactly, mismatch, or are not decoded,
and prints sample mismatches. Exit code 0 only if everything matches.
"""
from __future__ import annotations

import argparse
import collections
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from recomp import a64, apk, elf  # noqa: E402
from tools.analyze import find_objdump  # noqa: E402

LINE = re.compile(r"^\s*([0-9a-f]+):\s+(\S+)(?:\s+(.*?))?\s*$")


def normalize(text: str) -> str:
    text = re.sub(r"\s*<[^>]*>$", "", text.strip())   # symbol annotations
    text = re.sub(r"\s*//.*$", "", text)               # comments
    text = re.sub(r"\s+", " ", text)
    return text


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("apk")
    ap.add_argument("--objdump")
    ap.add_argument("--show", type=int, default=3)
    ap.add_argument("--only")
    args = ap.parse_args()

    data = apk.read_game_library(args.apk)
    e = elf.parse(data)
    text = e.section(".text")
    code = e.section_bytes(".text")

    with tempfile.TemporaryDirectory() as td:
        so = os.path.join(td, "lib.so")
        with open(so, "wb") as fh:
            fh.write(data)
        out = subprocess.run([find_objdump(args.objdump), "-d", "--no-show-raw-insn", "--section=.text", so],
                             capture_output=True, text=True, encoding="utf-8", errors="replace", check=True).stdout

    ref: dict[int, tuple[str, str]] = {}
    for line in out.splitlines():
        m = LINE.match(line)
        if m:
            ops = normalize(m.group(3) or "")
            ref[int(m.group(1), 16)] = (m.group(2), f"{m.group(2)} {ops}".strip())

    stats: dict[str, collections.Counter] = collections.defaultdict(collections.Counter)
    samples: dict[str, list[str]] = collections.defaultdict(list)
    for i, (word,) in enumerate(a64.words(code)):
        addr = text.addr + i * 4
        if addr not in ref:
            continue
        mn, want = ref[addr]
        if args.only and mn != args.only:
            continue
        ins = a64.decode(word, addr)
        got = normalize(ins.text.replace("\t", " "))
        if want == got or (mn == "<unknown>" and ins.op == "unknown"):
            stats[mn]["ok"] += 1
        elif ins.op == "unknown":
            stats[mn]["undecoded"] += 1
            if len(samples[mn]) < args.show:
                samples[mn].append(f"  {addr:#x} {word:08x}  want: {want}   (not decoded)")
        else:
            stats[mn]["mismatch"] += 1
            if len(samples[mn]) < args.show:
                samples[mn].append(f"  {addr:#x} {word:08x}  want: {want}\n  {' ' * 19}got:  {got}  [{ins.op}]")

    total = collections.Counter()
    for c in stats.values():
        total.update(c)
    n = sum(total.values())
    print(f"{n:,} instructions: {total['ok']:,} match ({100 * total['ok'] / n:.2f}%), "
          f"{total['mismatch']:,} mismatch, {total['undecoded']:,} not decoded")
    bad = sorted(((c["mismatch"] + c["undecoded"], mn) for mn, c in stats.items() if c["mismatch"] + c["undecoded"]),
                 reverse=True)
    if bad:
        print(f"\n{len(bad)} mnemonics with problems (worst first):")
        for cnt, mn in bad:
            c = stats[mn]
            print(f"{mn}: {c['ok']:,} ok, {c['mismatch']:,} mismatch, {c['undecoded']:,} not decoded")
            for s in samples[mn]:
                print(s)
    sys.exit(0 if not bad else 1)


if __name__ == "__main__":
    main()

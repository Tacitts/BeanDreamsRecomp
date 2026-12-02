"""Translate libKumoGame.so from a user's APK into C.

Usage: python -I tools/translate.py <bean-dreams.apk> [--out build/gen] [--per-file 400] [--only ADDR]

Writes (all derived from the user's own APK, so git-ignored):
  bdr_decls.h        prototypes for every translated function and imported symbol
  funcs_NNN.c        translated functions
  bdr_table.c        sorted guest-address -> host-function table for indirect calls
  translate_report.txt
"""
from __future__ import annotations

import argparse
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from recomp import apk, elf  # noqa: E402
from recomp.emitter import Program, c_ident, fname  # noqa: E402

PRELUDE = '#include "bdr_cpu.h"\n#include "bdr_decls.h"\n'


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("apk")
    ap.add_argument("--out", default="build/gen")
    ap.add_argument("--per-file", type=int, default=400)
    ap.add_argument("--only", help="translate a single function (hex address) and print it")
    args = ap.parse_args()

    data = apk.read_game_library(args.apk)
    prog = Program(elf.parse(data))

    if args.only:
        print(prog.emit_function(int(args.only, 16)))
        return

    os.makedirs(args.out, exist_ok=True)
    t0 = time.time()
    starts = prog.starts
    nfiles = 0
    for i in range(0, len(starts), args.per_file):
        chunk = starts[i:i + args.per_file]
        with open(os.path.join(args.out, f"funcs_{nfiles:03d}.c"), "w", encoding="utf-8") as fh:
            fh.write(PRELUDE)
            for s in chunk:
                fh.write(prog.emit_function(s))
                fh.write("\n\n")
        nfiles += 1

    with open(os.path.join(args.out, "bdr_decls.h"), "w", encoding="utf-8") as fh:
        fh.write("#pragma once\n#include \"bdr_cpu.h\"\n")
        for s in starts:
            fh.write(f"void {fname(s)}(CPU *c);\n")
        for name in sorted(prog.stats.imports_used):
            fh.write(f"void {c_ident(name)}(CPU *c); /* {name} */\n")

    with open(os.path.join(args.out, "bdr_table.c"), "w", encoding="utf-8") as fh:
        fh.write(PRELUDE)
        fh.write("typedef struct { uint64_t addr; bdr_fn fn; } bdr_entry;\n")
        # The table and the image base live in the game DLL; the runtime finds them by name.
        fh.write("#if defined(BDR_FREESTANDING)\n#define BDR_EXPORT\n#elif defined(_WIN32)\n"
                 "#define BDR_EXPORT __declspec(dllexport)\n#else\n"
                 "#define BDR_EXPORT __attribute__((visibility(\"default\")))\n#endif\n")
        fh.write("uint64_t bdr_image_base;\n")
        fh.write("BDR_EXPORT void bdr_set_image_base(uint64_t base) { bdr_image_base = base; }\n")
        fh.write(f"BDR_EXPORT const unsigned bdr_function_count = {len(starts)};\n")
        fh.write("BDR_EXPORT const bdr_entry bdr_function_table[] = {\n")
        for s in starts:
            fh.write(f"  {{0x{s:x}ull, {fname(s)}}},\n")
        fh.write("};\n")

    st = prog.stats
    lines = [
        f"functions: {st.functions:,}  instructions: {st.instructions:,}  files: {nfiles}  time: {time.time() - t0:.1f}s",
        f"jump tables recovered: {st.jump_tables}  likely jump tables not recovered: {st.jump_tables_failed}",
        f"unresolved direct calls: {st.calls_unresolved}  branches into other function bodies: {st.cross_function_branches}",
        f"  failed jump tables at: {', '.join(hex(a) for a in st.failed_tables_at)}",
        f"  cross-function branches: {', '.join(f'{a:#x}->{t:#x}' for a, t in st.cross_branches_at)}",
        f"imports used: {len(st.imports_used)}",
        f"unsupported instructions: {sum(st.unsupported.values())}",
        *[f"  {k}: {v}" for k, v in st.unsupported.most_common()],
    ]
    with open(os.path.join(args.out, "translate_report.txt"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()

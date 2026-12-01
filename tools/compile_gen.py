"""Compile the translated C (from tools/translate.py) to object files with Clang, in parallel.

Usage: python -I tools/compile_gen.py [--gen build/gen] [--obj build/obj] [--clang PATH] [-O2] [-j N]
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
DEFAULT_CLANG = r"C:\Program Files\LLVM\bin\clang.exe"
# -ffp-contract=off: never fuse a separate multiply and add (ARM rounds them separately).
FLAGS = ["--target=x86_64-pc-windows-msvc", "-ffreestanding", "-DBDR_FREESTANDING", "-ffp-contract=off", "-c",
         "-Wno-unused-label", "-Wno-unused-variable"]


def find_clang(arg: str | None) -> str:
    for cand in (arg, shutil.which("clang"), DEFAULT_CLANG):
        if cand and os.path.exists(cand):
            return cand
    raise SystemExit("clang not found; pass --clang")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--gen", default="build/gen")
    ap.add_argument("--obj", default="build/obj")
    ap.add_argument("--clang")
    ap.add_argument("-O", dest="opt", default="2")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    clang = find_clang(args.clang)
    os.makedirs(args.obj, exist_ok=True)
    sources = sorted(f for f in os.listdir(args.gen) if f.endswith(".c"))
    inc = ["-I", os.path.join(ROOT, "runtime", "include"), "-I", args.gen]

    def build(name: str) -> tuple[str, int, str]:
        out = os.path.join(args.obj, name[:-2] + ".o")
        r = subprocess.run([clang, *FLAGS, f"-O{args.opt}", *inc, os.path.join(args.gen, name), "-o", out],
                           capture_output=True, text=True)
        return name, r.returncode, r.stderr

    t0 = time.time()
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        for name, rc, err in pool.map(build, sources):
            if rc or err.strip():
                print(f"--- {name} (exit {rc})\n{err.strip()[:2000]}")
                failed += rc != 0
    print(f"compiled {len(sources) - failed}/{len(sources)} files in {time.time() - t0:.1f}s")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()

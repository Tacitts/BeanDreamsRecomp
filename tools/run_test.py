"""Run a scripted test of the installed game and save the last frame as PNG.

Usage: python -I tools/run_test.py NAME [game options...]
  e.g. python -I tools/run_test.py level1 --frames 2600 --tap 1500:640,400 --tap 2300:320,500

Runs build/runtime/BeanDreamsRecomp.exe --play --novsync --screenshot ... with the given options,
writes build/run/NAME.png and prints the interesting lines of the game log.
"""
from __future__ import annotations

import os
import re
import struct
import subprocess
import sys
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
RUNTIME = os.path.join(ROOT, "build", "runtime")
OUT = os.path.join(ROOT, "build", "run")


def bmp_to_png(src: str, dst: str) -> None:
    d = open(src, "rb").read()
    off = struct.unpack_from("<I", d, 10)[0]
    w, h = struct.unpack_from("<ii", d, 18)
    rows = []
    for y in range(h):
        row = d[off + (h - 1 - y) * w * 4: off + (h - y) * w * 4]
        px = bytearray(w * 3)
        px[0::3], px[1::3], px[2::3] = row[2::4], row[1::4], row[0::4]
        rows.append(b"\x00" + bytes(px))

    def chunk(t: bytes, x: bytes) -> bytes:
        return struct.pack(">I", len(x)) + t + x + struct.pack(">I", zlib.crc32(t + x) & 0xFFFFFFFF)
    with open(dst, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                 chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))


def main() -> None:
    name, opts = sys.argv[1], sys.argv[2:]
    os.makedirs(OUT, exist_ok=True)
    bmp = os.path.join(OUT, name + ".bmp")
    if os.path.exists(bmp):
        os.remove(bmp)
    cmd = [os.path.join(RUNTIME, "BeanDreamsRecomp.exe"), "--play", "--novsync", "--screenshot", bmp, *opts]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    log = open(os.path.join(RUNTIME, "game", "bdr_runtime.log"), encoding="utf-8", errors="replace").read()
    keep = re.compile(r"GL: using|render scale|level|achievement|controller|screenshot|exiting|FATAL|CRASH|"
                      r"video|error", re.I)
    print(f"exit {r.returncode}")
    for line in log.splitlines():
        if keep.search(line):
            print("  " + line[:200])
    if os.path.exists(bmp):
        bmp_to_png(bmp, os.path.join(OUT, name + ".png"))
        os.remove(bmp)
        print(f"wrote {os.path.join(OUT, name + '.png')}")


if __name__ == "__main__":
    main()

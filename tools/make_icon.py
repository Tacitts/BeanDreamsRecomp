"""Draw the launcher icon (original art: a green bean on a night-blue rounded square) and write
runtime/res/app.ico with 16, 24, 32, 48, 64 and 256 px images.

Usage: python -I tools/make_icon.py
"""
from __future__ import annotations

import math
import os
import struct
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
SIZES = [16, 24, 32, 48, 64, 256]
SS = 4  # supersampling per axis


def inside_rounded_square(x: float, y: float, r: float) -> bool:
    cx = min(max(x, r), 1 - r)
    cy = min(max(y, r), 1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def bean(x: float, y: float) -> bool:
    """Kidney-bean shape: an ellipse with a bite taken out of its lower edge."""
    ex, ey = (x - 0.5) / 0.34, (y - 0.56) / 0.25
    if ex * ex + ey * ey > 1:
        return False
    bx, by = (x - 0.5) / 0.13, (y - 0.86) / 0.10
    return bx * bx + by * by > 1


def sample(x: float, y: float) -> tuple[float, float, float, float]:
    if not inside_rounded_square(x, y, 0.2):
        return (0, 0, 0, 0)
    # background: night-sky gradient with a moon glow
    t = y
    r, g, b = 0.10 + 0.10 * t, 0.16 + 0.22 * t, 0.38 + 0.30 * t
    glow = max(0.0, 1 - math.hypot(x - 0.72, y - 0.26) / 0.22)
    r, g, b = r + 0.35 * glow, g + 0.33 * glow, b + 0.20 * glow
    if bean(x, y):
        # shaded green bean
        shade = 0.75 + 0.25 * (1 - (y - 0.31) / 0.5)
        r, g, b = 0.30 * shade, 0.78 * shade, 0.22 * shade
        hl = max(0.0, 1 - math.hypot((x - 0.38) / 0.12, (y - 0.43) / 0.05))
        r, g, b = r + 0.5 * hl, g + 0.3 * hl, b + 0.5 * hl
        for ex in (0.42, 0.58):  # eyes
            if math.hypot(x - ex, y - 0.55) < 0.035:
                r, g, b = 0.05, 0.08, 0.05
    return (min(r, 1), min(g, 1), min(b, 1), 1)


def render(size: int) -> bytes:
    rows = []
    for py in range(size):
        row = bytearray()
        for px in range(size):
            acc = [0.0, 0.0, 0.0, 0.0]
            for sy in range(SS):
                for sx in range(SS):
                    r, g, b, a = sample((px + (sx + 0.5) / SS) / size, (py + (sy + 0.5) / SS) / size)
                    acc[0] += r * a; acc[1] += g * a; acc[2] += b * a; acc[3] += a
            n = SS * SS
            a = acc[3] / n
            if a > 0:
                row += bytes((int(255 * acc[0] / acc[3]), int(255 * acc[1] / acc[3]), int(255 * acc[2] / acc[3]), int(255 * a)))
            else:
                row += b"\0\0\0\0"
        rows.append(b"\0" + bytes(row))

    def chunk(t: bytes, d: bytes) -> bytes:
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"".join(rows), 9)) + chunk(b"IEND", b""))


def main() -> None:
    images = [render(s) for s in SIZES]
    header = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    entries, data = b"", b""
    for s, png in zip(SIZES, images):
        entries += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(png), offset + len(data))
        data += png
    out = os.path.join(ROOT, "runtime", "res", "app.ico")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "wb") as fh:
        fh.write(header + entries + data)
    with open(os.path.join(ROOT, "runtime", "res", "app-256.png"), "wb") as fh:
        fh.write(images[-1])
    print(f"wrote {out}")


if __name__ == "__main__":
    main()

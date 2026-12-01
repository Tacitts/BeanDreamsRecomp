"""Read level names from the game's .plevel files (gzip + property list) in the player's APK.

The first property block of a level holds its settings as string values, e.g. name = "Ninja 3",
category = "world07". Used to show readable level names in the speedrun timer and Discord status.
"""
from __future__ import annotations

import gzip
import struct
import zipfile


def level_props(data: bytes) -> dict[str, str]:
    d = gzip.decompress(data)
    p = 0x18
    n = struct.unpack_from("<I", d, p)[0]
    p += 4
    props: dict[str, str] = {}
    for _ in range(min(n, 256)):
        kl = struct.unpack_from("<I", d, p)[0]
        key = d[p + 4:p + 4 + kl].decode("latin1")
        p += 4 + kl + 12                      # key, two zero words, type
        vl = struct.unpack_from("<I", d, p)[0]
        props[key] = d[p + 4:p + 4 + vl].decode("utf-8", "replace")
        p += 4 + vl
    return props


def level_table(apk_path: str) -> list[tuple[str, str, str]]:
    """(file name, category, name) for every level in the APK."""
    out = []
    with zipfile.ZipFile(apk_path) as z:
        for info in z.infolist():
            if info.filename.startswith("assets/Media/Levels/") and info.filename.endswith(".plevel"):
                try:
                    props = level_props(z.read(info))
                except Exception:  # noqa: BLE001 - skip anything unexpected
                    continue
                name = info.filename.rsplit("/", 1)[1]
                clean = lambda s: s.replace("\t", " ").replace("\n", " ").strip()  # noqa: E731
                out.append((name, clean(props.get("category", "")), clean(props.get("name", ""))))
    return sorted(out)

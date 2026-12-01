"""List method names and signatures of Java classes in an APK's classes.dex (names only, no code).

Usage: python -I tools/dexinfo.py <apk> [class-substring ...]
Example: python -I tools/dexinfo.py bean-dreams.apk com/kumobius/android/NativeInterface
"""
from __future__ import annotations

import struct
import sys
import zipfile


def uleb(d: bytes, p: int) -> tuple[int, int]:
    r = s = 0
    while True:
        b = d[p]; p += 1
        r |= (b & 0x7F) << s; s += 7
        if b < 0x80:
            return r, p


def read_dex(d: bytes):
    (str_n, str_off, type_n, type_off, proto_n, proto_off, field_n, field_off,
     meth_n, meth_off, class_n, class_off) = struct.unpack_from("<12I", d, 0x38)

    def string(i: int) -> str:
        off = struct.unpack_from("<I", d, str_off + 4 * i)[0]
        _, p = uleb(d, off)
        return d[p:d.index(b"\0", p)].decode("utf-8", "replace")

    def typ(i: int) -> str:
        return string(struct.unpack_from("<I", d, type_off + 4 * i)[0])

    def proto(i: int) -> str:
        _shorty, ret, params = struct.unpack_from("<III", d, proto_off + 12 * i)
        args = ""
        if params:
            n = struct.unpack_from("<I", d, params)[0]
            args = "".join(typ(struct.unpack_from("<H", d, params + 4 + 2 * k)[0]) for k in range(n))
        return f"({args}){typ(ret)}"

    methods = []
    for i in range(meth_n):
        cls, pro, name = struct.unpack_from("<HHI", d, meth_off + 8 * i)
        methods.append((typ(cls), string(name), proto(pro)))
    return methods


def main() -> None:
    apk, filters = sys.argv[1], sys.argv[2:]
    with zipfile.ZipFile(apk) as z:
        dexes = [n for n in z.namelist() if n.startswith("classes") and n.endswith(".dex")]
        for name in dexes:
            for cls, meth, sig in read_dex(z.read(name)):
                if not filters or any(f in cls for f in filters):
                    print(f"{cls} {meth}{sig}")


if __name__ == "__main__":
    main()

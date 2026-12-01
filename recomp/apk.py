"""Read the game library out of a user-supplied APK."""
from __future__ import annotations

import hashlib
import zipfile

LIB_PATH = "lib/arm64-v8a/libKumoGame.so"


def read_game_library(apk_path: str) -> bytes:
    with zipfile.ZipFile(apk_path) as z:
        try:
            return z.read(LIB_PATH)
        except KeyError:
            raise SystemExit(f"{apk_path} does not contain {LIB_PATH}; is this a Bean Dreams APK?") from None


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()

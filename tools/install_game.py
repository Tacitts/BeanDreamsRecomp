"""Install Bean Dreams from the player's APK: translate the game code and compile it on this PC.

Usage: python -I tools/install_game.py <bean-dreams.apk> --game DIR --toolchain DIR --sdk DIR [-j N]

  --game       output folder (gets bean-dreams.apk, libKumoGame.so, the game library, install.json)
  --toolchain  Windows: llvm-mingw root (bin/x86_64-w64-mingw32-clang.exe). Linux / macOS: a folder
               with bin/clang, or empty to use `clang` from PATH (or $CC)
  --sdk        runtime SDK folder (include/bdr_cpu.h; on Windows also libbdr.dll.a)

The game library is bdr_game.dll (Windows), bdr_game.so (Linux) or bdr_game.dylib (macOS). On
Linux and macOS it leaves the runtime's functions undefined; they come from the executable.

Progress for the launcher is printed as lines:  @@ <percent> <message>
The last line is "@@ 100 done" on success; errors are printed as "@@error <message>".
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, ROOT)
from recomp import apk as apkmod, elf, levels  # noqa: E402
from recomp.emitter import Program, c_ident, fname  # noqa: E402

IS_WIN = sys.platform == "win32"
IS_MAC = sys.platform == "darwin"
GAME_LIB = "bdr_game.dll" if IS_WIN else "bdr_game.dylib" if IS_MAC else "bdr_game.so"
# exported from the game library; the runtime finds them by name
EXPORT = ('#if defined(_WIN32)\n#define BDR_EXPORT __declspec(dllexport)\n#else\n'
          '#define BDR_EXPORT __attribute__((visibility("default")))\n#endif\n')
TRANSLATOR_VERSION = 5   # must match BDR_TRANSLATOR_VERSION in runtime/src/rt.h (2: entry hooks for extras)
KNOWN_BUILDS = {
    "1ec34a5353c9b6f4f94def79d651793b40f006ee68fbe2189aa204c742e832ec": "Bean Dreams 4.8 (Android, arm64)",
}
GEN_FLAGS = ["-O2", "-ffp-contract=off", "-Wno-unused-label", "-Wno-unused-variable"] + ([] if IS_WIN else ["-fPIC"])
PER_FILE = 400


def find_compiler(toolchain: str) -> str:
    if IS_WIN:
        cc = os.path.join(toolchain, "bin", "x86_64-w64-mingw32-clang.exe")
        if not os.path.exists(cc):
            fail(f"compiler not found at {cc}")
        return cc
    if toolchain and os.path.exists(os.path.join(toolchain, "bin", "clang")):
        return os.path.join(toolchain, "bin", "clang")
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        if IS_MAC:
            fail("Clang was not found. Install Apple's Command Line Tools (run xcode-select --install in Terminal).")
        fail("Clang was not found. Install it with your package manager (for example: sudo apt install clang).")
    return cc


def progress(pct: float, msg: str) -> None:
    print(f"@@ {int(pct)} {msg}", flush=True)


def fail(msg: str) -> None:
    print(f"@@error {msg}", flush=True)
    sys.exit(1)


def translate(data: bytes, gen: str, on_progress) -> int:
    """Translate the game library into C files in `gen`. Returns the number of .c files."""
    os.makedirs(gen, exist_ok=True)
    for f in os.listdir(gen):
        os.remove(os.path.join(gen, f))
    prog = Program(elf.parse(data))
    starts = prog.starts
    prelude = '#include "bdr_cpu.h"\n#include "bdr_decls.h"\n'
    nfiles = 0
    for i in range(0, len(starts), PER_FILE):
        with open(os.path.join(gen, f"funcs_{nfiles:03d}.c"), "w", encoding="utf-8") as fh:
            fh.write(prelude)
            for s in starts[i:i + PER_FILE]:
                fh.write(prog.emit_function(s) + "\n\n")
        nfiles += 1
        on_progress(min(i + PER_FILE, len(starts)) / len(starts))
    with open(os.path.join(gen, "bdr_decls.h"), "w", encoding="utf-8") as fh:
        fh.write('#pragma once\n#include "bdr_cpu.h"\n')
        fh.writelines(f"void {fname(s)}(CPU *c);\n" for s in starts)
        fh.writelines(f"void {c_ident(n)}(CPU *c);\n" for n in sorted(prog.stats.imports_used))
    with open(os.path.join(gen, "bdr_table.c"), "w", encoding="utf-8") as fh:
        fh.write(prelude)
        fh.write("typedef struct { uint64_t addr; bdr_fn fn; } bdr_entry;\n")
        fh.write(EXPORT)
        fh.write("uint64_t bdr_image_base;\n")
        fh.write("BDR_EXPORT void bdr_set_image_base(uint64_t base) { bdr_image_base = base; }\n")
        fh.write(f"BDR_EXPORT const unsigned bdr_function_count = {len(starts)};\n")
        fh.write("BDR_EXPORT const bdr_entry bdr_function_table[] = {\n")
        fh.writelines(f"  {{0x{s:x}ull, {fname(s)}}},\n" for s in starts)
        fh.write("};\n")
    st = prog.stats
    if sum(st.unsupported.values()) or st.calls_unresolved:
        fail(f"translation incomplete: {sum(st.unsupported.values())} unsupported instructions, "
             f"{st.calls_unresolved} unresolved calls")
    return nfiles + 1


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("apk")
    ap.add_argument("--game", required=True)
    ap.add_argument("--toolchain", required=True)
    ap.add_argument("--sdk", required=True)
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--allow-unknown", action="store_true", help="install even if the APK is not a tested build")
    args = ap.parse_args()
    t0 = time.time()

    progress(0, "Reading the APK")
    try:
        data = apkmod.read_game_library(args.apk)
    except SystemExit as ex:
        fail(str(ex))
    except Exception as ex:  # noqa: BLE001
        fail(f"could not read {args.apk}: {ex}")
    so_hash = apkmod.sha256(data)
    name = KNOWN_BUILDS.get(so_hash)
    if not name:
        if not args.allow_unknown:
            fail("this APK is not a version this build was tested with (only Bean Dreams 4.8 for Android is supported)")
        name = f"unknown build {so_hash[:12]}"
    progress(1, f"Found {name}")

    game = os.path.abspath(args.game)
    os.makedirs(game, exist_ok=True)
    stamp = os.path.join(game, "install.json")
    if os.path.exists(stamp):
        os.remove(stamp)  # an interrupted install must not look complete
    dst_apk = os.path.join(game, "bean-dreams.apk")
    if os.path.abspath(args.apk).lower() != dst_apk.lower():
        progress(2, "Copying the APK")
        shutil.copyfile(args.apk, dst_apk)
    with open(os.path.join(game, "libKumoGame.so"), "wb") as fh:
        fh.write(data)
    # readable level names for the speedrun timer / Discord status
    with open(os.path.join(game, "levels.tsv"), "w", encoding="utf-8") as fh:
        fh.writelines(f"{f}\t{c}\t{n}\n" for f, c, n in levels.level_table(dst_apk))

    gen = os.path.join(game, "cache", "gen")
    progress(3, "Translating the game code")
    nfiles = translate(data, gen, lambda f: progress(3 + 17 * f, "Translating the game code"))

    obj = os.path.join(game, "cache", "obj")
    os.makedirs(obj, exist_ok=True)
    for f in os.listdir(obj):
        os.remove(os.path.join(obj, f))
    cc = find_compiler(args.toolchain)
    inc = ["-I", os.path.join(args.sdk, "include"), "-I", gen]
    sources = sorted(f for f in os.listdir(gen) if f.endswith(".c"))
    done = 0

    def build(src: str):
        out = os.path.join(obj, src[:-2] + ".o")
        r = subprocess.run([cc, *GEN_FLAGS, *inc, "-c", os.path.join(gen, src), "-o", out],
                           capture_output=True, text=True, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        return src, r.returncode, r.stderr

    progress(20, f"Compiling (0/{len(sources)})")
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        for src, rc, err in pool.map(build, sources):
            if rc:
                fail(f"compiling {src} failed: {err.strip()[:500]}")
            done += 1
            progress(20 + 75 * done / len(sources), f"Compiling ({done}/{len(sources)})")

    progress(96, "Linking")
    dll = os.path.join(game, GAME_LIB)
    objs = [os.path.join(obj, s[:-2] + ".o") for s in sources]
    if IS_WIN:
        link = [cc, "-shared", "-o", dll, *objs, "-L", args.sdk, "-lbdr"]
    elif IS_MAC:
        link = [cc, "-dynamiclib", "-undefined", "dynamic_lookup", "-o", dll, *objs]
    else:
        link = [cc, "-shared", "-o", dll, *objs]
    r = subprocess.run(link,
                       capture_output=True, text=True, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    if r.returncode:
        fail(f"linking failed: {r.stderr.strip()[:800]}")

    with open(stamp, "w", encoding="utf-8") as fh:
        json.dump({"game": name, "so_sha256": so_hash, "translator_version": TRANSLATOR_VERSION,
                   "c_files": nfiles, "seconds": round(time.time() - t0, 1)}, fh, indent=1)
    shutil.rmtree(os.path.join(game, "cache", "obj"), ignore_errors=True)
    progress(100, "done")


if __name__ == "__main__":
    main()

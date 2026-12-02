"""Build the runtime / launcher executable (no game code) with llvm-mingw.

Usage: python -I tools/build_runtime.py [--mingw DIR] [--sdl DIR] [--ffmpeg DIR] [--debug] [-j N]

Windows uses llvm-mingw; Linux and macOS use the system clang (or $CC), with SDL3 and FFmpeg from
--sdl / --ffmpeg install prefixes (copied next to the executable) or pkg-config.

Outputs in build/runtime/:
  BeanDreamsRecomp.exe     launcher + runtime (exports its runtime functions)
  SDL3.dll
  sdk/libbdr.dll.a         import library the game DLL links against
  sdk/include/bdr_cpu.h    header the translated code includes

The game itself is built separately on the player's PC by tools/install_game.py.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import glob
import os
import shutil
import subprocess
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, ROOT)
from recomp.emitter import c_ident  # noqa: E402

BUILD = os.path.join(ROOT, "build")
OUT = os.path.join(BUILD, "runtime")
PROGRAMS = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Programs")
IS_WIN = sys.platform == "win32"
IS_MAC = sys.platform == "darwin"
EXE_NAME = "BeanDreamsRecomp.exe" if IS_WIN else "BeanDreamsRecomp"
# ANGLE (OpenGL ES on Direct3D) from MSYS2, plus the runtime DLLs it depends on
ANGLE_DLLS = ["libEGL.dll", "libGLESv2.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "zlib1.dll"]


def find_mingw(arg: str | None) -> str:
    if arg:
        return arg
    cands = sorted(glob.glob(os.path.join(PROGRAMS, "llvm-mingw-*-ucrt-x86_64")), reverse=True)
    if not cands:
        raise SystemExit("llvm-mingw not found; pass --mingw")
    return cands[0]


def find_sdl(arg: str | None) -> str:
    if arg:
        return arg
    cands = sorted(glob.glob(os.path.join(PROGRAMS, "SDL3-*", "x86_64-w64-mingw32")), reverse=True)
    if not cands:
        raise SystemExit("SDL3 (mingw devel package) not found; pass --sdl")
    return cands[0]


FFMPEG_DLLS = ["avcodec-62.dll", "avformat-62.dll", "avutil-60.dll", "swresample-6.dll", "swscale-9.dll"]


def find_ffmpeg(arg: str | None) -> str:
    """FFmpeg 8.1 LGPL shared build (bin/, include/, lib/)."""
    if arg:
        return arg
    if os.environ.get("BDR_FFMPEG"):
        return os.environ["BDR_FFMPEG"]
    cands = sorted(glob.glob(os.path.join(PROGRAMS, "ffmpeg-8.1-lgpl", "ffmpeg-*-shared-*")), reverse=True)
    if not cands:
        raise SystemExit("FFmpeg (LGPL shared build) not found; pass --ffmpeg")
    return cands[0]


def stale(target: str, *sources: str) -> bool:
    if not os.path.exists(target):
        return True
    t = os.path.getmtime(target)
    return any(os.path.getmtime(s) > t for s in sources if os.path.exists(s))


def gen_imports(names_file: str, out: str) -> None:
    names = [ln.strip() for ln in open(names_file, encoding="utf-8") if ln.strip() and not ln.startswith("#")]
    lines = ['#include "rt.h"', "", "/* Generated from runtime/imports.txt: fallback stubs for imports the runtime",
             " * does not implement. Real implementations in runtime/src override these weak definitions. */", ""]
    for name in names:
        lines += [f"__attribute__((weak)) void {c_ident(name)}(CPU *c) {{",
                  "    static int seen;",
                  f'    if (!seen++) rt_log("unimplemented import: {name} (lr %s)", rt_symbol_name(c->x[30]));',
                  "    c->x[0] = 0;", "}"]
    lines += ["", "const rt_import rt_imports[] = {"] + [f'    {{"{n}", {c_ident(n)}}},' for n in names]
    lines += ["};", f"const unsigned rt_import_count = {len(names)};"]
    os.makedirs(os.path.dirname(out), exist_ok=True)
    new = "\n".join(lines) + "\n"
    if not os.path.exists(out) or open(out, encoding="utf-8").read() != new:
        with open(out, "w", encoding="utf-8") as fh:
            fh.write(new)


ICON_DENSITIES = ("xxxhdpi", "xxhdpi", "xhdpi", "hdpi", "mdpi", "ldpi")   # 192, 144, 96, 72, 48, 36 px


def write_game_icon(apk: str, out: str) -> None:
    """An .ico with every launcher-icon size the APK has, stored as PNG entries (Windows Vista+)."""
    import struct
    import zipfile
    frames = []
    with zipfile.ZipFile(apk) as z:
        names = set(z.namelist())
        for d in ICON_DENSITIES:
            n = f"res/mipmap-{d}-v4/icon.png"
            if n in names:
                png = z.read(n)
                w, h = struct.unpack(">II", png[16:24])
                frames.append((w, h, png))
    if not frames:
        raise SystemExit(f"no launcher icon found in {apk}")
    header = struct.pack("<HHH", 0, 1, len(frames))
    entries, data, offset = b"", b"", 6 + 16 * len(frames)
    for w, h, png in frames:
        entries += struct.pack("<BBBBHHII", w if w < 256 else 0, h if h < 256 else 0, 0, 0, 1, 32, len(png), offset)
        data += png
        offset += len(png)
    with open(out, "wb") as fh:
        fh.write(header + entries + data)


FONTS = (("rt_font_regular", "Inter-Regular.ttf"), ("rt_font_semibold", "Inter-SemiBold.ttf"),
         ("rt_font_bold", "Inter-Bold.ttf"))


def gen_fonts(font_dir: str, out: str) -> None:
    """Embed the UI fonts (Inter, SIL OFL) as byte arrays; only rewritten when a font changes."""
    srcs = [os.path.join(font_dir, f) for _, f in FONTS]
    if not stale(out, *srcs, __file__):
        return
    with open(out, "w", encoding="ascii") as fh:
        fh.write("/* generated by tools/build_runtime.py from runtime/res/fonts (Inter, SIL Open Font License) */\n")
        fh.write("#include <stddef.h>\n")
        for name, f in FONTS:
            data = open(os.path.join(font_dir, f), "rb").read()
            fh.write(f"const unsigned char {name}[{len(data)}] = {{\n")
            for i in range(0, len(data), 32):
                fh.write(",".join(str(b) for b in data[i:i + 32]) + ",\n")
            fh.write(f"}};\nconst size_t {name}_size = {len(data)};\n")


def pkg_config(*args: str) -> list[str]:
    r = subprocess.run(["pkg-config", *args], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"pkg-config {' '.join(args)} failed:\n{r.stderr}")
    return r.stdout.split()


def posix_deps(args) -> tuple[list[str], list[str], list[str]]:
    """Linux / macOS: include flags, link flags and shared libraries to copy next to the executable.
    SDL3 and FFmpeg come from --sdl / --ffmpeg prefixes (bundled with the release) or pkg-config."""
    inc, link, bundle = [], [], []
    if args.sdl:
        inc += ["-I", os.path.join(args.sdl, "include")]
        link += ["-L", os.path.join(args.sdl, "lib"), "-lSDL3"]
        bundle += glob.glob(os.path.join(args.sdl, "lib", "libSDL3.so*")) + glob.glob(os.path.join(args.sdl, "lib", "libSDL3*.dylib"))
    else:
        inc += pkg_config("--cflags", "sdl3")
        link += pkg_config("--libs", "sdl3")
    ff_libs = ["libavformat", "libavcodec", "libavutil", "libswresample", "libswscale"]
    ffmpeg = args.ffmpeg or os.environ.get("BDR_FFMPEG")
    if ffmpeg:
        inc += ["-I", os.path.join(ffmpeg, "include")]
        link += ["-L", os.path.join(ffmpeg, "lib")] + ["-l" + n[3:] for n in ff_libs]
        for n in ff_libs:
            bundle += glob.glob(os.path.join(ffmpeg, "lib", n + ".so*")) + glob.glob(os.path.join(ffmpeg, "lib", n + "*.dylib"))
    else:
        inc += pkg_config("--cflags", *ff_libs)
        link += pkg_config("--libs", *ff_libs)
    return inc, link, bundle


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mingw", help="Windows: llvm-mingw root")
    ap.add_argument("--sdl", help="SDL3: Windows mingw devel package; elsewhere an install prefix (else pkg-config)")
    ap.add_argument("--ffmpeg", help="FFmpeg: Windows LGPL shared build; elsewhere an install prefix (else pkg-config)")
    ap.add_argument("--angle", help="macOS: folder with ANGLE's libEGL.dylib and libGLESv2.dylib (or BDR_ANGLE)")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--debug", action="store_true")
    ap.add_argument("--version", default="0.2.0")
    ap.add_argument("--icon-apk", help="Bean Dreams APK to take the exe's icon from (Windows release builds)")
    args = ap.parse_args()
    ver_file = os.path.join(BUILD, "rt_obj", "version.txt")
    args.version_changed = not os.path.exists(ver_file) or open(ver_file).read() != args.version
    os.makedirs(os.path.dirname(ver_file), exist_ok=True)
    with open(ver_file, "w") as fh:
        fh.write(args.version)
    t0 = time.time()

    if IS_WIN:
        mingw, sdl, ffmpeg = find_mingw(args.mingw), find_sdl(args.sdl), find_ffmpeg(args.ffmpeg)
        cc = os.path.join(mingw, "bin", "x86_64-w64-mingw32-clang.exe")
        dep_inc = ["-I", os.path.join(sdl, "include"), "-I", os.path.join(ffmpeg, "include")]
        dep_link = ["-L", os.path.join(sdl, "lib"), "-lSDL3",
                    "-L", os.path.join(ffmpeg, "lib"), "-lavformat", "-lavcodec", "-lavutil", "-lswresample", "-lswscale",
                    "-lole32", "-lshell32", "-luuid"]
        bundle = []
    else:
        cc = os.environ.get("CC") or shutil.which("clang") or "cc"
        dep_inc, dep_link, bundle = posix_deps(args)

    rt_gen = os.path.join(BUILD, "rt_gen", "imports_gen.c")
    gen_imports(os.path.join(ROOT, "runtime", "imports.txt"), rt_gen)

    gen_dir = os.path.join(BUILD, "rt_gen")
    ver_h = os.path.join(gen_dir, "version.h")
    major, minor, patch = (args.version.split(".") + ["0", "0"])[:3]
    ver_text = (f"#define BDR_VER_MAJOR {int(major)}\n#define BDR_VER_MINOR {int(minor)}\n"
                f"#define BDR_VER_PATCH {int(patch)}\n#define BDR_VER_STRING \"{args.version}\"\n")
    if not os.path.exists(ver_h) or open(ver_h, encoding="utf-8").read() != ver_text:
        with open(ver_h, "w", encoding="utf-8") as fh:
            fh.write(ver_text)
    fonts_c = os.path.join(gen_dir, "fonts_gen.c")
    gen_fonts(os.path.join(ROOT, "runtime", "res", "fonts"), fonts_c)
    inc = ["-I", os.path.join(ROOT, "runtime", "include"), "-I", os.path.join(ROOT, "runtime", "src"),
           "-I", gen_dir, "-I", os.path.join(ROOT, "third_party"), *dep_inc]
    obj_dir = os.path.join(BUILD, "rt_obj")
    os.makedirs(obj_dir, exist_ok=True)
    headers = glob.glob(os.path.join(ROOT, "runtime", "include", "*.h")) + glob.glob(os.path.join(ROOT, "runtime", "src", "*.h")) + [ver_h]
    opt = ["-O0", "-g"] if args.debug else ["-O1", "-g"]
    if not IS_WIN:
        opt += ["-fPIC", "-D_FILE_OFFSET_BITS=64", "-D_GNU_SOURCE"]
    sources = sorted(glob.glob(os.path.join(ROOT, "runtime", "src", "*.c"))) + [rt_gen, fonts_c]
    jobs = []
    for src in sources:
        out = os.path.join(obj_dir, os.path.basename(src)[:-2] + ".o")
        if stale(out, src, *headers):
            jobs.append([cc, *opt, "-Wall", "-Wno-unused-parameter", *inc, "-c", src, "-o", out])
    for stale_obj in glob.glob(os.path.join(obj_dir, "*.o")):   # objects from removed sources
        if os.path.basename(stale_obj)[:-2] not in {os.path.basename(s)[:-2] for s in sources} | {"app_res"}:
            os.remove(stale_obj)

    def run(cmd):
        r = subprocess.run(cmd, capture_output=True, text=True)
        return cmd[-3], r.returncode, r.stderr

    failed = 0
    if jobs:
        print(f"compiling {len(jobs)} runtime files...")
        with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
            for src, rc, err in pool.map(run, jobs):
                if rc or err.strip():
                    print(f"--- {os.path.basename(src)}\n{err.strip()[:3000]}")
                failed += rc != 0
    if failed:
        raise SystemExit(f"{failed} files failed to compile")

    sdk = os.path.join(OUT, "sdk")
    os.makedirs(os.path.join(sdk, "include"), exist_ok=True)
    exe = os.path.join(OUT, EXE_NAME)
    objs = [os.path.join(obj_dir, os.path.basename(s)[:-2] + ".o") for s in sources]

    if IS_WIN:
        # resources: icon, version info, manifest
        res_dir = os.path.join(ROOT, "runtime", "res")
        res_obj = os.path.join(obj_dir, "app_res.o")
        # Release builds pass --icon-apk so the exe shows the game's own icon, taken from the APK on the build
        # machine into build\rt_gen (never into the repository). Without it the exe keeps the bean icon.
        icon_apk = args.icon_apk or os.environ.get("BDR_ICON_APK")
        icon = os.path.join(res_dir, "app.ico")
        if icon_apk:
            icon = os.path.join(gen_dir, "game_icon.ico")
            write_game_icon(icon_apk, icon)
        elif os.environ.get("BDR_ICON_ICO"):   # CI: a ready .ico (from a repository secret), never committed
            icon = os.environ["BDR_ICON_ICO"]
            icon_apk = icon
        rc_text = open(os.path.join(res_dir, "app.rc"), encoding="utf-8").read()
        rc_text = rc_text.replace('"app.ico"', '"' + icon.replace("\\", "/") + '"')
        rc_text = rc_text.replace('"app.manifest"', '"' + os.path.join(res_dir, "app.manifest").replace("\\", "/") + '"')
        gen_rc = os.path.join(gen_dir, "app.rc")
        with open(gen_rc, "w", encoding="utf-8") as fh:
            fh.write(rc_text)
        r = subprocess.run([os.path.join(mingw, "bin", "x86_64-w64-mingw32-windres.exe"), "-I", res_dir, "-I", gen_dir,
                            gen_rc, "-o", res_obj], capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"resource compile failed:\n{r.stderr}")
        print(f"icon: {'the game icon from ' + os.path.basename(icon_apk) if icon_apk else 'project bean icon'}")
        link = [cc, "-o", exe, *objs, res_obj, "-g", "-mwindows",
                "-Wl,--export-all-symbols", f"-Wl,--out-implib,{os.path.join(sdk, 'libbdr.dll.a')}", *dep_link]
    elif IS_MAC:
        # the game library leaves the runtime's functions undefined and finds them in the executable
        link = [cc, "-o", exe, *objs, "-g", "-Wl,-export_dynamic", "-Wl,-rpath,@executable_path", *dep_link, "-lm"]
    else:
        link = [cc, "-o", exe, *objs, "-g", "-rdynamic", "-Wl,-rpath,$ORIGIN", *dep_link, "-lm", "-lpthread", "-ldl"]
    r = subprocess.run(link, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"link failed:\n{r.stderr[:5000]}")

    if IS_WIN:
        shutil.copy2(os.path.join(sdl, "bin", "SDL3.dll"), os.path.join(OUT, "SDL3.dll"))
        for dll in FFMPEG_DLLS:
            shutil.copy2(os.path.join(ffmpeg, "bin", dll), os.path.join(OUT, dll))
        angle = os.path.join(PROGRAMS, "angle-msys2", "ucrt64", "bin")
        if os.path.isdir(angle):
            for dll in ANGLE_DLLS:
                shutil.copy2(os.path.join(angle, dll), os.path.join(OUT, dll))
        else:
            print("note: ANGLE not found; the fallback renderer will not be available")
    else:
        if IS_MAC:   # ANGLE (OpenGL ES on Metal): macOS has no OpenGL ES of its own
            angle = args.angle or os.environ.get("BDR_ANGLE")
            if angle:
                bundle += [os.path.join(angle, n) for n in ("libEGL.dylib", "libGLESv2.dylib")]
            else:
                print("note: no --angle folder; the game needs ANGLE's libEGL.dylib and libGLESv2.dylib on macOS")
        for lib in bundle:   # keep symlinks (libSDL3.so.0 -> libSDL3.so.0.x.y)
            dst = os.path.join(OUT, os.path.basename(lib))
            if os.path.lexists(dst):
                os.remove(dst)
            if os.path.islink(lib):
                os.symlink(os.readlink(lib), dst)
            else:
                shutil.copy2(lib, dst)
    shutil.copy2(os.path.join(ROOT, "runtime", "include", "bdr_cpu.h"), os.path.join(sdk, "include", "bdr_cpu.h"))
    # achievement icons ((c) Kumobius), next to the program
    icons = os.path.join(ROOT, "runtime", "res", "achievement-icons")
    if os.path.isdir(icons):
        dst = os.path.join(OUT, "achievement-icons")
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(icons, dst, ignore=lambda d, names: [n for n in names if not n.lower().endswith(".png")])
    print(f"built {exe} in {time.time() - t0:.1f}s")


if __name__ == "__main__":
    main()

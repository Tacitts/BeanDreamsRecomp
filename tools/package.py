"""Package the launcher for players: build/dist/BeanDreamsRecomp/ and an archive of it
(Windows: a .zip; Linux: a .tar.gz).

Usage: python -I tools/package.py [--mingw DIR] [--python DIR] [--sdl DIR] [--ffmpeg DIR] [--version X.Y.Z] [--no-zip]

Run tools/build_runtime.py first. The package contains no game code or data: players choose
their own APK in the launcher, which translates and compiles the game on their PC.

Windows layout:
  BeanDreamsRecomp.exe, SDL3.dll, FFmpeg DLLs, README.txt, licenses/
  sdk/          runtime import library + header used to compile the game
  translator/   recomp/ + tools/ (translator and install script)
  python/       official embeddable Python
  toolchain/    trimmed llvm-mingw: just what compiling and linking the game DLL needs

Linux layout: BeanDreamsRecomp, libSDL3.so.0 and the FFmpeg libraries (from build/runtime, so build with
--sdl and --ffmpeg prefixes), README.txt, licenses/, sdk/, translator/. Python 3 and clang come from the
player's system.
"""
from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
PROGRAMS = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Programs")
RUNTIME = os.path.join(ROOT, "build", "runtime")
DIST = os.path.join(ROOT, "build", "dist")
NAME = "BeanDreamsRecomp"
IS_WIN = sys.platform == "win32"

# toolchain files, relative to the llvm-mingw root (found by tracing a game build; see docs)
TOOLCHAIN_FILES = [
    "LICENSE.TXT",
    "bin/clang.exe", "bin/clang-23.exe", "bin/clang-target-wrapper.exe", "bin/x86_64-w64-mingw32-clang.exe",
    "bin/ld.lld.exe", "bin/lld.exe",
    "bin/libLLVM-23.dll", "bin/libclang-cpp.dll", "bin/libc++.dll", "bin/libunwind.dll",
    "bin/mingw32-common.cfg", "bin/x86_64-w64-windows-gnu.cfg", "bin/x86_64-pc-windows-gnu.cfg",
    "lib/clang/23/lib/windows/libclang_rt.builtins-x86_64.a",
    # headers the generated code includes (bdr_cpu.h: stdint.h, setjmp.h)
    "include/_mingw.h", "include/_mingw_mac.h", "include/_mingw_secapi.h", "include/corecrt.h",
    "include/setjmp.h", "include/stddef.h", "include/stdint.h", "include/vadefs.h",
    "include/_mingw_off_t.h", "include/sdks/_mingw_ddk.h",
]
TOOLCHAIN_DIRS = ["lib/clang/23/include"]   # compiler builtin headers (copied whole)
TOOLCHAIN_LIBS = [  # x86_64-w64-mingw32/lib: what `clang -shared` links for the game DLL
    "dllcrt2.o", "crtbegin.o", "crtend.o", "libmingw32.a", "libunwind.a", "libmoldname.a", "libmingwex.a",
    "libmsvcrt.a", "libucrt.a", "libucrtbase.a", "libadvapi32.a", "libshell32.a", "libuser32.a", "libkernel32.a",
]


def newest(pattern: str) -> str:
    c = sorted(glob.glob(pattern), reverse=True)
    if not c:
        raise SystemExit(f"not found: {pattern}")
    return c[0]


def copy(src: str, dst: str) -> None:
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def copy_translator(out: str) -> None:
    tr = os.path.join(out, "translator")
    for f in glob.glob(os.path.join(ROOT, "recomp", "*.py")):
        copy(f, os.path.join(tr, "recomp", os.path.basename(f)))
    for f in ("__init__.py", "analyze.py", "translate.py", "install_game.py"):
        copy(os.path.join(ROOT, "tools", f), os.path.join(tr, "tools", f))


ICONS = os.path.join(ROOT, "runtime", "res", "achievement-icons")
ICONS_NOTE = ("The achievement icons in achievement-icons and the program's icon are (c) Kumobius. They are\n"
              "not covered by this project's GPL licence.\n")


def copy_achievement_icons(out: str) -> None:
    """The achievement icons (runtime/res/achievement-icons, (c) Kumobius)."""
    icons = sorted(glob.glob(os.path.join(ICONS, "*.png")))
    if not icons:
        print("note: no achievement icons in runtime/res/achievement-icons")
        return
    for f in icons:
        copy(f, os.path.join(out, "achievement-icons", os.path.basename(f)))
    os.makedirs(os.path.join(out, "licenses"), exist_ok=True)
    with open(os.path.join(out, "licenses", "achievement-icons.txt"), "w", encoding="utf-8") as fh:
        fh.write(ICONS_NOTE)
    print(f"achievement icons: {len(icons)}")


def fresh_dir(out: str) -> None:
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)


def report_size(out: str) -> None:
    size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(out) for f in fs)
    print(f"packaged {out} ({size / 1e6:.0f} MB)")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mingw")
    ap.add_argument("--python")
    ap.add_argument("--sdl", help="Windows: SDL3 mingw devel package; Linux: the SDL3 install prefix (licence)")
    ap.add_argument("--ffmpeg", help="Linux / macOS: the FFmpeg install prefix the runtime was built with (licence)")
    ap.add_argument("--angle", help="macOS: the ANGLE folder the runtime was built with (licence)")
    ap.add_argument("--version", default="0.2.0")
    ap.add_argument("--no-zip", action="store_true")
    args = ap.parse_args()
    if IS_WIN:
        package_windows(args)
    elif sys.platform == "darwin":
        package_macos(args)
    else:
        package_linux(args)


INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>Bean Dreams</string>
  <key>CFBundleDisplayName</key><string>Bean Dreams</string>
  <key>CFBundleExecutable</key><string>BeanDreamsRecomp</string>
  <key>CFBundleIdentifier</key><string>io.github.tacitts.beandreamsrecomp</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>{version}</string>
  <key>CFBundleVersion</key><string>{version}</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
"""


def sign_app(app: str) -> None:
    """Ad-hoc sign the whole bundle, inside out: the libraries in Contents/MacOS, then the app, which seals
    Contents/Resources. Without a sealed bundle signature macOS calls a downloaded app "damaged"."""
    main_exe = os.path.join(app, "Contents", "MacOS", NAME)
    files = []
    for d, _, names in os.walk(os.path.join(app, "Contents", "MacOS")):
        files += [os.path.join(d, n) for n in names if os.path.join(d, n) != main_exe]
    for i in range(0, len(files), 200):
        subprocess.run(["codesign", "--force", "--sign", "-", *files[i:i + 200]], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", app], check=True)
    subprocess.run(["codesign", "--verify", "--deep", "--strict", "--verbose=2", app], check=True)
    print(f"signed {app} ({len(files) + 1} files)")


def package_macos(args) -> None:
    """BeanDreamsRecomp.app: the program and its libraries in Contents/MacOS, everything else (sdk, translator,
    icons, licences) in Contents/Resources, which is where SDL_GetBasePath points in an app bundle. Zipped
    with a README. The player's files go to ~/Library/Application Support/BeanDreamsRecomp."""
    exe = os.path.join(RUNTIME, NAME)
    if not os.path.exists(exe):
        raise SystemExit("run tools/build_runtime.py first")
    # libraries by install name (libSDL3.0.dylib, libavcodec.62.dylib) plus ANGLE
    libs = [f for f in os.listdir(RUNTIME) if re.fullmatch(r"lib.+\.\d+\.dylib", f)]
    libs += [f for f in ("libEGL.dylib", "libGLESv2.dylib") if os.path.exists(os.path.join(RUNTIME, f))]
    for need in ("libSDL3.", "libavcodec.", "libEGL.", "libGLESv2."):
        if not any(f.startswith(need) for f in libs):
            raise SystemExit(f"{need}*dylib is not in build/runtime: build with --sdl, --ffmpeg and --angle")

    os.makedirs(DIST, exist_ok=True)
    top = os.path.join(DIST, NAME)
    fresh_dir(top)
    app = os.path.join(top, f"{NAME}.app")
    macos = os.path.join(app, "Contents", "MacOS")
    copy(exe, os.path.join(macos, NAME))
    for f in libs:
        copy(os.path.join(RUNTIME, f), os.path.join(macos, f))   # follows symlinks
    res = os.path.join(app, "Contents", "Resources")
    shutil.copytree(os.path.join(RUNTIME, "sdk"), os.path.join(res, "sdk"))
    copy_translator(res)
    copy_achievement_icons(res)
    with open(os.path.join(app, "Contents", "Info.plist"), "w", encoding="utf-8") as fh:
        fh.write(INFO_PLIST.format(version=args.version))

    lic = os.path.join(res, "licenses")
    found = {
        "SDL3.txt": glob.glob(os.path.join(args.sdl or "-", "share", "licenses", "SDL3", "LICENSE.txt")),
        "FFmpeg-LGPL.txt": glob.glob(os.path.join(args.ffmpeg or "-", "LICENSE.txt")),
        "ANGLE.txt": glob.glob(os.path.join(args.angle or "-", "LICENSE")),
    }
    for name, hits in found.items():
        if hits:
            copy(hits[0], os.path.join(lic, name))
        else:
            print(f"note: {name} not found")
    copy(os.path.join(ROOT, "runtime", "res", "fonts", "OFL.txt"), os.path.join(lic, "Inter-OFL.txt"))
    copy(os.path.join(ROOT, "third_party", "imgui", "LICENSE.txt"), os.path.join(lic, "imgui.txt"))
    with open(os.path.join(top, "README.txt"), "w", encoding="utf-8") as fh:
        fh.write(README_MACOS.format(version=args.version))

    sign_app(app)
    report_size(top)
    if not args.no_zip:
        zpath = os.path.join(DIST, f"{NAME}-{args.version}-macos-arm64.zip")
        if os.path.exists(zpath):
            os.remove(zpath)
        # ditto keeps file modes and the app's code signatures, which Finder's unzip expects
        subprocess.run(["ditto", "-c", "-k", "--keepParent", top, zpath], check=True)
        print(f"zipped {zpath} ({os.path.getsize(zpath) / 1e6:.0f} MB)")


def package_linux(args) -> None:
    exe = os.path.join(RUNTIME, NAME)
    if not os.path.exists(exe):
        raise SystemExit("run tools/build_runtime.py first")
    # the libraries the program loads by soname (libSDL3.so.0, libavcodec.so.62, ...), copied as real files
    libs = [f for f in os.listdir(RUNTIME) if re.fullmatch(r"lib.+\.so\.\d+", f)]
    if not any(f.startswith("libSDL3.") for f in libs):
        raise SystemExit("libSDL3.so.0 is not in build/runtime: build with --sdl PREFIX")
    if not any(f.startswith("libavcodec.") for f in libs):
        raise SystemExit("FFmpeg is not in build/runtime: build with --ffmpeg PREFIX (an LGPL shared build), "
                         "not the system FFmpeg, so the package runs on other distributions")

    out = os.path.join(DIST, NAME)
    fresh_dir(out)
    copy(exe, os.path.join(out, NAME))
    for f in libs:
        copy(os.path.join(RUNTIME, f), os.path.join(out, f))   # follows symlinks
    shutil.copytree(os.path.join(RUNTIME, "sdk"), os.path.join(out, "sdk"))
    copy_translator(out)
    copy_achievement_icons(out)

    lic = os.path.join(out, "licenses")
    sdl_lic = glob.glob(os.path.join(args.sdl or "", "share", "licenses", "SDL3", "LICENSE.txt")) if args.sdl else []
    if sdl_lic:
        copy(sdl_lic[0], os.path.join(lic, "SDL3.txt"))
    else:
        print("note: SDL3 licence not found (pass --sdl PREFIX)")
    ffmpeg = args.ffmpeg or os.environ.get("BDR_FFMPEG")
    ff_lic = os.path.join(ffmpeg or "", "LICENSE.txt")
    if ffmpeg and os.path.exists(ff_lic):
        copy(ff_lic, os.path.join(lic, "FFmpeg-LGPL.txt"))
    else:
        print("note: FFmpeg licence not found (pass --ffmpeg PREFIX)")
    copy(os.path.join(ROOT, "runtime", "res", "fonts", "OFL.txt"), os.path.join(lic, "Inter-OFL.txt"))
    copy(os.path.join(ROOT, "third_party", "imgui", "LICENSE.txt"), os.path.join(lic, "imgui.txt"))

    with open(os.path.join(out, "README.txt"), "w", encoding="utf-8") as fh:
        fh.write(README_LINUX.format(version=args.version))

    report_size(out)
    if not args.no_zip:
        tpath = os.path.join(DIST, f"{NAME}-{args.version}-linux-x64.tar.gz")
        with tarfile.open(tpath, "w:gz", compresslevel=9) as t:
            t.add(out, arcname=NAME)
        print(f"archived {tpath} ({os.path.getsize(tpath) / 1e6:.0f} MB)")


def package_windows(args) -> None:
    mingw = args.mingw or newest(os.path.join(PROGRAMS, "llvm-mingw-*-ucrt-x86_64"))
    python = args.python or newest(os.path.join(PROGRAMS, "python-embed-*"))
    sdl = args.sdl or newest(os.path.join(PROGRAMS, "SDL3-*"))
    exe = os.path.join(RUNTIME, f"{NAME}.exe")
    if not os.path.exists(exe):
        raise SystemExit("run tools/build_runtime.py first")

    out = os.path.join(DIST, NAME)
    fresh_dir(out)

    copy(exe, os.path.join(out, f"{NAME}.exe"))
    copy(os.path.join(RUNTIME, "SDL3.dll"), os.path.join(out, "SDL3.dll"))
    angle_dlls = ["libEGL.dll", "libGLESv2.dll", "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "zlib1.dll"]
    for dll in angle_dlls:
        if os.path.exists(os.path.join(RUNTIME, dll)):
            copy(os.path.join(RUNTIME, dll), os.path.join(out, dll))
    for dll in ("avcodec-62.dll", "avformat-62.dll", "avutil-60.dll", "swresample-6.dll", "swscale-9.dll"):   # FFmpeg (LGPL)
        copy(os.path.join(RUNTIME, dll), os.path.join(out, dll))
    shutil.copytree(os.path.join(RUNTIME, "sdk"), os.path.join(out, "sdk"))

    copy_translator(out)
    copy_achievement_icons(out)

    shutil.copytree(python, os.path.join(out, "python"), ignore=shutil.ignore_patterns("__pycache__"))

    tc = os.path.join(out, "toolchain")
    missing = []
    for rel in TOOLCHAIN_FILES:
        src = os.path.join(mingw, rel)
        if os.path.exists(src):
            copy(src, os.path.join(tc, rel))
        else:
            missing.append(rel)
    for rel in TOOLCHAIN_DIRS:
        shutil.copytree(os.path.join(mingw, rel), os.path.join(tc, rel))
    for lib in TOOLCHAIN_LIBS:
        src = os.path.join(mingw, "x86_64-w64-mingw32", "lib", lib)
        if os.path.exists(src):
            copy(src, os.path.join(tc, "x86_64-w64-mingw32", "lib", lib))
        else:
            missing.append(lib)
    if missing:
        print("note: not in this toolchain (skipped):", ", ".join(missing))

    lic = os.path.join(out, "licenses")
    copy(os.path.join(mingw, "LICENSE.TXT"), os.path.join(lic, "llvm-mingw.txt"))
    copy(os.path.join(python, "LICENSE.txt"), os.path.join(lic, "python.txt"))
    copy(os.path.join(sdl, "LICENSE.txt"), os.path.join(lic, "SDL3.txt"))
    ffmpeg = os.environ.get("BDR_FFMPEG") or (sorted(glob.glob(os.path.join(PROGRAMS, "ffmpeg-8.1-lgpl", "ffmpeg-*-shared-*"))) or [""])[-1]
    if ffmpeg and os.path.exists(os.path.join(ffmpeg, "LICENSE.txt")):
        copy(os.path.join(ffmpeg, "LICENSE.txt"), os.path.join(lic, "FFmpeg-LGPL.txt"))
    copy(os.path.join(ROOT, "runtime", "res", "fonts", "OFL.txt"), os.path.join(lic, "Inter-OFL.txt"))
    copy(os.path.join(ROOT, "third_party", "imgui", "LICENSE.txt"), os.path.join(lic, "imgui.txt"))
    msys_lic = os.path.join(PROGRAMS, "angle-msys2", "ucrt64", "share", "licenses")
    for name in ("angleproject", "libgcc", "libstdc++", "libwinpthread", "zlib"):
        d = os.path.join(msys_lic, name)
        for f in glob.glob(os.path.join(d, "*")):
            copy(f, os.path.join(lic, f"{name}-{os.path.basename(f)}"))

    with open(os.path.join(out, "README.txt"), "w", encoding="utf-8") as fh:
        fh.write(README.format(version=args.version))

    report_size(out)
    if not args.no_zip:
        zpath = os.path.join(DIST, f"{NAME}-{args.version}-windows-x64.zip")
        with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for d, _, fs in os.walk(out):
                for f in fs:
                    full = os.path.join(d, f)
                    z.write(full, os.path.relpath(full, DIST))
        print(f"zipped {zpath} ({os.path.getsize(zpath) / 1e6:.0f} MB)")


README = """Bean Dreams Recomp {version}
=============================

An unofficial native Windows port of the Android version of Bean Dreams, made by static
recompilation. No game code or data is included (apart from the game's icon and the
achievement icons): you need your own copy of the game's APK (Bean Dreams 4.8 for Android).

Getting started
1. Extract this folder anywhere you can write to (not Program Files).
2. Run BeanDreamsRecomp.exe. The launcher opens.
3. Click "Choose APK..." (or drop the APK on the window) and select your Bean Dreams APK. The
   launcher copies it into the "game" folder, translates the game's ARM64 code to C and compiles
   it on this PC with the bundled compiler. This takes a minute or two and only happens once.
4. Press PLAY (or Enter).

After installing, the launcher runs the game once in the background to take its title screen
for the banner. "Create desktop shortcut" on the Play page adds a shortcut to the launcher.

Updates: the launcher checks this project's GitHub releases when it starts (and from its
About page). Updating only replaces the program's own files; your game, saves and settings
are kept.

Controls (keys are rebindable on the launcher's Controls page)
- The bean bounces by itself; you steer it left and right.
- Mouse: the left button is a finger (menus work like the touch screen).
- Keyboard: Left/A and Right/D steer and move through menus, Up/Down move through menus,
  Space/Enter select, Esc goes back / pauses.
- Controllers use the game's own controller layout (the game shows a highlight around the
  selected item): d-pad or left stick to steer and to pick worlds and levels, A to select,
  B to go back, Start to pause. Rumble can be turned off.
- World map: Y (or Z) zooms out to the overview and back in; zoomed out, either stick
  pans the map (with a mouse, drag it). View (or Tab) or the trophy button shows achievements.
- F11 or Alt+Enter: fullscreen. F12: screenshot (saved to the screenshots folder).
  F3: speedrun timer.

Settings (launcher pages, saved to bdr_settings.ini when you press Play or Save)
- Window size (incl. 21:9 and 32:9), borderless or exclusive fullscreen, vsync.
  The window position is remembered.
- Renderer: Auto tries native OpenGL ES, then ANGLE (Direct3D 11).
- Anti-aliasing (MSAA), render scale with smooth or crisp-pixel filtering.
- Volume, hide mouse cursor, timer, achievement pop-ups, number of save backups,
  Discord "Now playing" (needs your own Discord application ID).
Game logic always runs at 60 updates per second, as on the phone; higher refresh rates
just present frames more often.

Saves and achievements
- Saves: the launcher backs up your save each time you play and can restore a backup.
- Achievements: earned achievements are listed in the launcher (from this port on), with
  their icons. To use different icons, put PNGs named after each achievement in
  game\\achievement-icons (the "Icons folder" button on the Achievements page opens it).

Premium
- Premium mode is always on: each Premium world opens with the island it connects to.

Not available
- Store purchases, ads, leaderboards and cloud saves.

Files
- game\\           your APK copy, the compiled game (bdr_game.dll) and saves (game\\save)
- game\\bdr_runtime.log, game\\install.log   logs to include when reporting a problem
- python\\, toolchain\\   bundled Python and compiler, used only to build the game

Bean Dreams and its achievement icons are (c) Kumobius. This project is not affiliated
with or endorsed by Kumobius.
Third-party licenses are in the licenses folder.
"""

README_LINUX = """Bean Dreams Recomp {version} for Linux
======================================

An unofficial native Linux port of the Android version of Bean Dreams, made by static
recompilation. No game code or data is included (apart from the game's icon and the
achievement icons): you need your own copy of the game's APK (Bean Dreams 4.8 for Android).

Requirements
- 64-bit x86 Linux with glibc 2.39 or newer (Ubuntu 24.04, Fedora 40, Debian 13, Arch, SteamOS 3
  or newer) and OpenGL ES or OpenGL drivers.
- Python 3 and clang, used once to build the game from your APK:
    Ubuntu / Debian:  sudo apt install python3 clang
    Fedora:           sudo dnf install python3 clang
    Arch / SteamOS:   sudo pacman -S python clang

Getting started
1. Extract this folder anywhere in your home folder.
2. Run ./BeanDreamsRecomp (or double-click it in your file manager). The launcher opens.
3. Click "Choose APK..." (or drop the APK on the window) and select your Bean Dreams APK. The
   launcher copies it into the "game" folder, translates the game's ARM64 code to C and compiles
   it with clang. This takes a minute or two and only happens once.
4. Press PLAY (or Enter).

"Add to applications menu" on the Play page adds Bean Dreams to your desktop's app menu.

Updates: the launcher checks this project's GitHub releases when it starts (and from its
About page), using the curl and tar programs. Updating only replaces the program's own files;
your game, saves and settings are kept.

Controls (keys are rebindable on the launcher's Controls page)
- The bean bounces by itself; you steer it left and right.
- Mouse: the left button is a finger (menus work like the touch screen).
- Keyboard: Left/A and Right/D steer and move through menus, Up/Down move through menus,
  Space/Enter select, Esc goes back / pauses.
- Controllers use the game's own controller layout: d-pad or left stick to steer and to pick
  worlds and levels, A to select, B to go back, Start to pause. Rumble can be turned off.
- World map: Y zooms out to the overview and back in; zoomed out, either stick pans the map.
- F11 or Alt+Enter: fullscreen. F12: screenshot (saved to the screenshots folder).
  F3: speedrun timer.

Premium
- Premium mode is always on: each Premium world opens with the island it connects to.

Not available
- Store purchases, ads, leaderboards and cloud saves.

Files
- game/           your APK copy, the compiled game (bdr_game.so) and saves (game/save)
- game/bdr_runtime.log, game/install.log   logs to include when reporting a problem

Bean Dreams and its achievement icons are (c) Kumobius. This project is not affiliated
with or endorsed by Kumobius.
Third-party licenses are in the licenses folder.
"""

README_MACOS = """Bean Dreams Recomp {version} for macOS (experimental)
=====================================================

An unofficial native port of the Android version of Bean Dreams, made by static recompilation.
No game code or data is included (apart from the game's icon and the achievement icons): you
need your own copy of the game's APK (Bean Dreams 4.8 for Android). The macOS build is
experimental: it runs on a real Mac but has had little testing, so please report what works
and what doesn't.

Requirements
- A Mac with Apple Silicon (M1 or newer) and macOS 13 Ventura or newer.
- Apple's Command Line Tools (Python 3 and clang), used once to build the game from your APK.
  Install them by running this in Terminal:  xcode-select --install

Getting started
1. Move BeanDreamsRecomp.app to your Applications folder (or anywhere you like).
2. The app isn't signed by Apple, so macOS blocks it the first time. Open it once, then go to
   System Settings > Privacy & Security and click "Open Anyway" (on macOS 13 and 14 you can
   also right-click the app and choose Open). Or run this in Terminal once:
       xattr -dr com.apple.quarantine /Applications/BeanDreamsRecomp.app
3. Open the app. In the launcher, click "Choose APK..." (or drop the APK on the window) and select
   your Bean Dreams APK. The launcher translates the game's ARM64 code to C and compiles it with
   clang. This takes a minute or two and only happens once.
4. Press PLAY (or Return).

Your files: the installed game, saves, settings and screenshots are kept in
~/Library/Application Support/BeanDreamsRecomp, so replacing the app keeps them.

Updates: the launcher checks this project's GitHub releases. On macOS it opens the download page;
replace the app with the new one.

Graphics: macOS has no OpenGL ES of its own, so the game uses ANGLE (OpenGL ES on Metal), included
in the app.

Controls
- The bean bounces by itself; you steer it left and right.
- Mouse or trackpad: a click is a finger (menus work like the touch screen).
- Keyboard: Left/A and Right/D steer and move through menus, Up/Down move through menus,
  Space/Return select, Esc goes back / pauses. Keys are rebindable on the launcher's Controls page.
- Controllers (Xbox, PlayStation, and others macOS supports): d-pad or left stick to steer, A to
  select, B to go back, Start to pause.
- F11: fullscreen. F12: screenshot. F3: speedrun timer.

Premium
- Premium mode is always on: each Premium world opens with the island it connects to.

Not available
- Store purchases, ads, leaderboards and cloud saves.

Reporting problems: include game/bdr_runtime.log and game/install.log from
~/Library/Application Support/BeanDreamsRecomp.

Bean Dreams and its achievement icons are (c) Kumobius. This project is not affiliated
with or endorsed by Kumobius.
Third-party licenses are in BeanDreamsRecomp.app/Contents/MacOS/licenses.
"""

if __name__ == "__main__":
    sys.exit(main())

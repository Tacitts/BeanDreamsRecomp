# Development

How the port works, how to build it, and the tools for testing and debugging it.

**No game code or data belongs in this repository.** Everything taken from the APK (the translated
code, analysis output, textures, the title-screen banner and the icon) is produced on the player's
PC and stays under `build/` or the install's `game\` folder, which are git-ignored.

## How it works
1. **Analyze**: read `lib/arm64-v8a/libKumoGame.so` from the APK and find every function
   (from `.eh_frame`, dynamic symbols and `init_array`), relocation and import.
2. **Translate**: turn each ARM64 function into C. Guest pointers are host pointers (both are 64-bit
   little-endian), so memory accesses translate one to one.
3. **Compile**: build the C with a bundled Clang into `bdr_game.dll`, kept on the player's PC.
4. **Run**: the executable (which contains no game code) loads that DLL and stands in for Android:
   bionic libc shims, an OpenGL ES 2 context, and the game's Java calls (audio, video, input, files,
   store, achievements) reimplemented on SDL3 and FFmpeg.

## Milestones
- [x] **1. Analyzer** (`tools/analyze.py`). Findings: [milestone1-findings.md](milestone1-findings.md)
- [x] **2. ARM64 → C translator**, verified against a reference emulator
  - Instruction decoder (`recomp/a64.py`, `recomp/a64_simd.py`): all 816,501 instructions in the game
    decode and match `llvm-objdump` exactly (`tools/test_decoder.py`); 70 canonical ops
  - Per-instruction C semantics (`recomp/cgen.py`, runtime header `runtime/include/bdr_cpu.h`)
  - Function emitter (`recomp/emitter.py`): calls resolved through the PLT, tail calls, indirect calls
    via a lookup table, 277 jump tables recovered (+1 safe fallback), erratum veneers inlined
  - The whole library translates (`tools/translate.py`, ~5 s) and compiles with Clang -O2 without
    errors or warnings (`tools/compile_gen.py`, ~16 s on 12 cores)
  - Differential test against Unicorn (`tools/difftest.py`): every function runs with random
    registers in Unicorn and natively, comparing x0-x30 (except the PLT scratch registers x16/x17),
    sp, v0-v31, heap, stack, TLS and writable data. About 5,250-5,310 functions pass with 3 cases each,
    0 game-code failures; the rest are skipped because random inputs reach imports or bad pointers in
    Unicorn (which ones varies a little between runs, as the host memory layout does).
  - Known limitation: FPSR floating-point exception flags aren't tracked. Only the soft-float
    `long double` helpers (`__addtf3` etc., 7 functions) read them.
- [x] **3. Runtime until the game boots** ([milestone3-notes.md](milestone3-notes.md)): loader, bionic
  libc stand-ins, threads, JNI, C++ exceptions, guest setjmp/longjmp, virtual filesystem.
- [x] **4. Graphics**: SDL3 window with a native OpenGL ES 2 context (the game's shaders are ES-only),
  ANGLE (Direct3D 11) as a fallback; 62 GL imports bound by `tools/gen_gl.py`.
- [x] **5. Playable** ([milestone5-notes.md](milestone5-notes.md)): sound and music (now FFmpeg +
  SDL mixer), input, saves, and answers for the game's network, store and social calls.
- [x] **6. Videos**: intro and cutscenes decoded into a GL texture (now with FFmpeg, `media.c`).
- [x] **7. Launcher and packaging**: `BeanDreamsRecomp.exe` checks the APK against the supported build,
  copies it into `game\`, translates and compiles it (~25 s on 12 cores) with a bundled Python and a
  trimmed llvm-mingw.

## Notable pieces
- **Entry hooks** (`ENTRY_HOOKS` in `recomp/emitter.py`): the translator calls runtime functions on entry
  to a few game functions: achievements (`GiveAchievement`, `AndroidAchievementManager::SetPending`),
  level changes and completions (speedrun timer, Discord status), and the world map's zoom level
  (stick panning). Changing hooks changes the generated code, so bump `TRANSLATOR_VERSION` in
  `tools/install_game.py` and `BDR_TRANSLATOR_VERSION` in `runtime/src/rt.h`; installs then ask for a
  rebuild.
- **Fixed 60 Hz logic** (`runtime/src/main.c`): the game is written for exactly 60 updates per second
  (jump counting and timers break at other rates), so it always advances in 1/60 s steps.
- **Controller support** (`main.c`): the game has its own controller mode (built for Android TV / OUYA).
  The runtime sends Android key codes (d-pad, A/B/X/Y, shoulders, Start) and reports a d-pad while the
  player uses a controller or keyboard, which turns on the game's focus highlight.
- **Render target** (`main.c`): render scale and pillarboxing (wider than 2.4:1) draw the game into an
  offscreen framebuffer; the runtime binds it before every frame.
- **Portable layer** (`runtime/src/os.c`, `text.c`, `media.c`): paths are UTF-8 everywhere; files,
  folders, processes, dialogs and threads go through SDL3 (`os.c`, with small `#ifdef _WIN32` parts),
  text is the embedded Inter font drawn with stb_truetype, and audio/video decoding is FFmpeg. The
  bionic libc host backends use SDL threads (`libc_thread.c`) and a small `h_*` file layer with Windows
  and POSIX versions (`libc_io.c`). The shortcut is a `.lnk` on Windows and a `.desktop` entry on Linux.
- **Launcher** (`runtime/src/launcher.c`, `image.c`): an SDL3 window drawn by hand into a pixel buffer. The banner is the game's
  own title screen, rendered by `--grab-title` in a hidden window on a copy of the save; the window and
  shortcut icon is the game's icon from the player's APK. Neither is shipped.
- **Overlay** (`runtime/src/overlay.c`, `features.c`): speedrun timer, pop-ups and the achievements menu,
  drawn with their own GL state saved and restored around the game's.

## Building
Needs Windows, Python 3.10+, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw), the SDL3 mingw
development package and an FFmpeg 8.1 LGPL shared build (`ffmpeg-n8.1-latest-win64-lgpl-shared-8.1` from
[BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds), unpacked into
`%LOCALAPPDATA%\Programs\ffmpeg-8.1-lgpl\`; or `--ffmpeg DIR` / `BDR_FFMPEG`). All are found
automatically in `%LOCALAPPDATA%\Programs`. `.github/workflows/build.yml` does the same on GitHub Actions.

```
python -I tools/build_runtime.py                          # -> build\runtime\BeanDreamsRecomp.exe + sdk\
python -I tools/install_game.py path\to\bean-dreams.apk --game build\runtime\game ^
    --toolchain %LOCALAPPDATA%\Programs\llvm-mingw-...-ucrt-x86_64 --sdk build\runtime\sdk
build\runtime\BeanDreamsRecomp.exe
```

Release builds take the exe's icon from the game: `--icon-apk path\to\bean-dreams.apk` (or the
`BDR_ICON_APK` environment variable) writes the APK's launcher icons into `build\rt_gen\game_icon.ico`
and compiles that in. The icon never goes into the repository; without the option the exe gets the
project's bean icon (`runtime/res/app.ico`).

### Linux
Needs Python 3.10+, clang, and SDL3 3.4 and FFmpeg 8.1 install prefixes. SDL3 is built from source
(Ubuntu's packages are too old). FFmpeg is the LGPL shared build
`ffmpeg-n8.1-latest-linux64-lgpl-shared-8.1` from BtbN, so the package runs on any distribution.
Without `--sdl` / `--ffmpeg` the system's libraries are used through pkg-config, which is fine for
local builds but can't be packaged. The CI `linux` job shows the full list of SDL3 build dependencies.

```
python3 -I tools/build_runtime.py --sdl /opt/sdl3 --ffmpeg /opt/ffmpeg   # -> build/runtime/BeanDreamsRecomp
build/runtime/BeanDreamsRecomp --install path/to/bean-dreams.apk         # uses the system clang
build/runtime/BeanDreamsRecomp
```

The executable is linked with `-rpath $ORIGIN`, so it finds the bundled `libSDL3.so.0` and FFmpeg
libraries next to itself. The game library (`game/bdr_game.so`) is built with `-fPIC` and leaves the
runtime's symbols undefined, so they resolve against the executable (`-rdynamic`). WSL works for
testing (WSLg shows the window), but its remote display lags and makes the sound crackle. That's
WSL, not the port: a plain SDL program does the same once its window redraws every frame.

### macOS (experimental)
Apple Silicon only. Needs Xcode's Command Line Tools, SDL3 3.4 (built with CMake for arm64), an FFmpeg
8.1 build and ANGLE's `libEGL.dylib` / `libGLESv2.dylib`. macOS has no OpenGL ES, so the game always
renders through ANGLE on Metal. The CI `macos` job is the recipe:
- **FFmpeg**: built from source with only what the game's media needs (AAC, H.264, the MP4/M4A demuxer),
  LGPL, with `--install-name-dir=@rpath`.
- **ANGLE**: built from source (`ANGLE_COMMIT`, a Chromium release branch) with only the Metal backend,
  since Chromium no longer ships it as separate libraries. It takes a while the first time and is
  cached after that.
- **Check**: `.github/ci/gles_check.c` confirms SDL gets an OpenGL ES 2 context through them.

```
python3 -I tools/build_runtime.py --sdl SDL_PREFIX --ffmpeg FFMPEG_PREFIX --angle ANGLE_DIR
python3 -I tools/package.py --sdl SDL_PREFIX --ffmpeg FFMPEG_PREFIX --angle ANGLE_DIR --version 0.2.0
```

The package is `BeanDreamsRecomp.app`, with the program, its libraries, the translator and the SDK all in
`Contents/MacOS` (the launcher looks for its tools next to itself), zipped with `ditto` as
`BeanDreamsRecomp-<ver>-macos-arm64.zip`. An .app is read-only and macOS may run a downloaded one
from a randomised copy, so `os_data_dir()` is `~/Library/Application Support/BeanDreamsRecomp` there.
The game, settings and screenshots go in that folder, and the updater opens the release page instead
of replacing files. The game library is `bdr_game.dylib`, linked with `-undefined dynamic_lookup`
against the executable (`-export_dynamic`). The app isn't signed or notarized; each binary carries
the linker's ad-hoc signature.

The translator on its own:

```
python -I tools/translate.py path\to\bean-dreams.apk --out build/gen
python -I tools/compile_gen.py --gen build/gen --obj build/obj
python -I tools/test_decoder.py path\to\bean-dreams.apk     # decoder vs llvm-objdump
python tools/difftest.py path\to\bean-dreams.apk --all       # translated code vs Unicorn (pip install unicorn)
python -I tools/analyze.py path\to\bean-dreams.apk --out build/analysis
```

## Running
`BeanDreamsRecomp.exe` with no arguments opens the launcher. Other modes:
- `--play`: the installed game in `game\`, with the launcher's settings.
- `--install APK`: the launcher's installer without the window (prints progress).
- `--grab-title`: renders the title screen in a hidden window for the launcher's banner.
- `--dll D --so S --apk A`: run explicit files.

## Testing
Scripted runs: `--frames N`, `--screenshot out.bmp`, `--novsync` (one logic step per frame, videos
skipped), `--max-rate N` (cap steps per second so timings repeat), `--test-save DIR` (use a separate save
folder, never the player's), `--tap FRAME:X,Y[:HELD]`, `--pad FRAME:BUTTON[:HELD]` or
`--pad FRAME:AXIS=VALUE[:HELD]` (a virtual controller; SDL button and axis names), `--test-screenshot N`,
`--test-achievements N`, `--size WxH`, `--scale PCT`, `--renderer native|angle`, `--headless`, `-v`.

`tools/run_test.py NAME [options]` runs `--play` with these and saves `build\run\NAME.png`. Level 1 is
cleared on a new save with only the controller:

```
python -I tools/run_test.py complete --frames 4300 --pad 1500:a --pad 2300:a:10 --pad 2700:leftx=30000:1000 --test-save build\testsave
```

## Updates
`runtime/src/update.c`. The launcher asks `api.github.com/repos/Tacitts/BeanDreamsRecomp/releases/latest`
at start-up and on its About page, compares the release tag (`v0.3.0`) with the build's version, and
offers the release's asset for this platform (`windows-x64` `.zip`, `linux-x64` `.tar.gz`). Installing
downloads it into `update\` with the system's `curl`, unpacks it with `tar`, and copies the program's files
over the install, keeping Unix file modes. `game\`, `bdr_settings.ini`, `screenshots\`
and `logs\` are never touched; on Windows, files in use (the exe, `SDL3.dll`) are renamed to `*.old` and
removed at the next start. The launcher then restarts; if the new version uses a different translator version,
the Play page asks for a rebuild.

Pushing a tag like `v0.3.0` makes the GitHub Actions workflow build and package both platforms, then
its `release` job publishes one release with both archives (the repository secret `GAME_ICON_ICO_BASE64`, a base64 copy of `build\rt_gen\game_icon.ico`, gives the
exe the game's icon; without it the exe gets the bean icon). By hand, a release needs: a tag like `v0.3.0`,
the version passed to `build_runtime.py --version` and
`package.py --version`, and the package archives (each one `BeanDreamsRecomp\` folder) attached as assets.

Testing: `BDR_UPDATE_API=<url>` points the check at another releases endpoint, and
`BeanDreamsRecomp --apply-update ARCHIVE` installs a local .zip or .tar.gz over that copy without the launcher.

## Packaging
```
python -I tools/package.py --version 0.2.0     # -> build\dist\BeanDreamsRecomp\ and a zip
```
The package bundles the official embeddable Python, the parts of llvm-mingw that compiling and linking
the game needs (found by tracing a build), SDL3, FFmpeg and ANGLE. It contains no game code or data.

On Linux, `python3 -I tools/package.py --sdl PREFIX --ffmpeg PREFIX --version 0.2.0` makes
`build/dist/BeanDreamsRecomp-0.2.0-linux-x64.tar.gz`: the program, `libSDL3.so.0` and the FFmpeg
libraries under their sonames, the translator, the SDK and the licences (about 60 MB). Python and clang
come from the player's system. It refuses a build linked against the system FFmpeg.

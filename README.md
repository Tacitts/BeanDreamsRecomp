<p align="center"><img src="docs/images/logo.png" width="180" alt="Bean Dreams Recompiled logo"></p>

<h1 align="center">Bean Dreams Recompiled</h1>

<p align="center">
  <b>Bean Dreams (Android) recompiled to run natively on Windows, Linux, and macOS.</b>
</p>

<p align="center">
  <a href="https://github.com/Tacitts/BeanDreamsRecomp/releases/latest"><img src="https://img.shields.io/badge/%E2%AC%87_Download-latest_release-0078d6?style=for-the-badge&labelColor=1b2740" alt="Download the latest release"></a>
</p>

<p align="center">
  <b><a href="https://github.com/Tacitts/BeanDreamsRecomp/releases">Releases</a></b> ·
  <a href="docs/DEVELOPMENT.md">Development</a> ·
  <a href="https://github.com/Tacitts/BeanDreamsRecomp/issues">Issues</a> ·
  <a href="LICENSE">License</a>
</p>

An unofficial native Windows and Linux port of the Android version of Bean Dreams, with an
experimental macOS build. The game's ARM64 code is statically recompiled to run as a native program, with
no emulator.

**You need your own copy of the game (the Bean Dreams 4.8 APK).** No game files are included: the
start screen translates the code from your APK on your own PC the first time you install it.

## Features
- The full game: intro, cutscenes, menus, all levels, music and sound, saves
- Any window size or aspect ratio (up to 21:9 shows more of each level), windowed, borderless or
  exclusive fullscreen
- Render scale with smooth or crisp-pixel filtering, MSAA
- Xbox controller using the game's own controller mode (highlighted menus, d-pad and stick to pick
  levels, stick panning on the world map), vibration, and a rebindable keyboard
- Premium mode always on: each Premium world opens with the island it connects to
- All 31 achievements, with their icons, pop-ups and an achievements menu
- Speedrun timer, PNG screenshots, automatic save backups with restore
- In-window start screen and in-game `F1` settings overlay (Dear ImGui) for installing the game,
  settings, controls, saves, achievements and updates (with an option to skip the start screen)
- Updates through the About tab (Windows and Linux), which keep your game, saves and settings
- Optional Discord "Now playing" status

## Getting started
1. Download the release for your system (`windows-x64.zip`, `linux-x64.tar.gz` or `macos-arm64.zip`)
   and extract it anywhere you can write to (on Windows, not Program Files).
2. Run `BeanDreamsRecomp.exe` (Windows), `./BeanDreamsRecomp` (Linux) or `BeanDreamsRecomp.app` (macOS)
   to open the launcher.
3. Choose your Bean Dreams APK, or drag it onto the window. The launcher translates and compiles the
   game's code on your PC; this takes about half a minute and only happens once.
4. Press Play.

Requirements:
- Windows: Windows 10 or 11 (64-bit) and a graphics card with OpenGL ES or Direct3D 11 support.
- Linux: 64-bit x86 with glibc 2.39 or newer (Ubuntu 24.04, Fedora 40, Debian 13, Arch, SteamOS 3),
  OpenGL drivers, and Python 3 and clang from your package manager (`sudo apt install python3 clang`),
  which build the game from your APK.
- macOS (experimental, with little testing so far): Apple Silicon and macOS 13 or newer, with
  Apple's Command Line Tools (`xcode-select --install`). The app isn't signed by Apple: open it once, then
  allow it in System Settings > Privacy & Security ("Open Anyway"). Your game, saves and settings go in
  `~/Library/Application Support/BeanDreamsRecomp`.

While playing: F1 opens the settings overlay, F11 or Alt+Enter toggles fullscreen, F12 takes a
screenshot and F3 shows the speedrun timer. R restarts a level, like LB or X on a controller. On the
world map, Y (or Z) zooms out and back in, and View (or Tab) shows achievements.

## Reporting problems
Open an issue and attach:
- `game/bdr_runtime.log` from next to the program (the launcher's About page has a button that opens it)
- For an install problem, `game/install.log`
- Whether you're on Windows or Linux (and which distribution)

## Building from source
See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for build steps, how the port works and the testing tools.

## Credits
- **Tacitts**: project lead, testing and releases
- **Claude (Anthropic)**: co-developer of the translator, runtime and launcher
- **Kumobius**: made Bean Dreams

Built on the work of:
- [SDL3](https://www.libsdl.org/): window, input, controllers and audio output
- [LLVM/Clang](https://llvm.org/) via [llvm-mingw](https://github.com/mstorsjo/llvm-mingw): compiles the
  translated game code on the player's PC (included in Windows releases; Linux uses the system's clang)
- [FFmpeg](https://ffmpeg.org/): decodes the game's music, sounds and videos (LGPL shared libraries,
  included in releases)
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT): the start screen and in-game F1 settings overlay
- [Inter](https://rsms.me/inter/) font (SIL OFL) and [stb_truetype](https://github.com/nothings/stb): the
  overlay's text
- [Python](https://www.python.org/): runs the translator (embeddable build included in Windows releases)
- [ANGLE](https://chromium.googlesource.com/angle/angle): OpenGL ES on Direct3D 11 for drivers without
  OpenGL ES, and on Metal for macOS (included in Windows and macOS releases)
- [Unicorn](https://www.unicorn-engine.org/): the reference CPU emulator the translator is tested against
- [Ghidra](https://ghidra-sre.org/): used to study the game's code

## License
Licensed under the GNU General Public License v3.0 (see LICENSE).

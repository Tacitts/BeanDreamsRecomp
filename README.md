# Bean Dreams Recompiled

An unofficial native Windows port of the Android version of Bean Dreams. The game's ARM64 code is
statically recompiled to run as a native Windows program, with no emulator.

You need your own copy of the game (the Bean Dreams 4.8 APK). No game files are included: the
launcher translates the code from your APK on your own PC the first time you install it.

[Download the latest release](../../releases/latest)

## Features
- The full game: intro, cutscenes, menus, all levels, music and sound, saves
- Any window size or aspect ratio (up to 21:9 shows more of each level), windowed, borderless or
  exclusive fullscreen
- Render scale with smooth or crisp-pixel filtering, MSAA
- Xbox controller using the game's own controller mode (highlighted menus, d-pad and stick to pick
  levels, stick panning on the world map), vibration, and a rebindable keyboard
- All 31 achievements, with pop-ups and an achievements menu
- Speedrun timer, PNG screenshots, automatic save backups with restore
- A launcher for installing the game, settings, controls, saves, achievements and updates
- Updates through the launcher, which keep your game, saves and settings
- Optional Discord "Now playing" status

## Getting started
1. Download the zip from Releases and extract it anywhere you can write to (not Program Files).
2. Run `BeanDreamsRecomp.exe` to open the launcher.
3. Choose your Bean Dreams APK, or drag it onto the window. The launcher translates and compiles the
   game's code on your PC; this takes about half a minute and only happens once.
4. Press Play.

Requirements: Windows 10 or 11 (64-bit) and a graphics card with OpenGL ES or Direct3D 11 support.

While playing: F11 or Alt+Enter toggles fullscreen, F12 takes a screenshot and F3 shows the speedrun
timer. On the world map, Y (or Z) zooms out and back in, and View (or Tab) shows achievements.

## Known issues
- In-app purchases don't work, so the Premium worlds stay locked
- Google Play features (leaderboards, cloud saves) don't work; achievements earned on a phone don't
  carry over
- The game's logic always runs at 60 updates per second, as on the phone; faster displays only show
  frames more often
- A full playthrough hasn't been confirmed yet, so later levels may have problems

## Reporting problems
Open an issue and attach:
- `game\bdr_runtime.log` from next to `BeanDreamsRecomp.exe` (the launcher's About page has a button
  that opens it)
- For an install problem, `game\install.log`

## Building from source
See [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) for build steps, how the port works and the testing tools.

## Credits
- **Tacitts**: project lead, testing and releases
- **Claude (Anthropic)**: co-developer of the translator, runtime and launcher
- **Kumobius**: made Bean Dreams

Built on the work of:
- [SDL3](https://www.libsdl.org/): window, input, controllers and audio output
- [LLVM/Clang](https://llvm.org/) via [llvm-mingw](https://github.com/mstorsjo/llvm-mingw): compiles the
  translated game code on the player's PC (included in releases)
- [FFmpeg](https://ffmpeg.org/): decodes the game's music, sounds and videos (LGPL shared libraries,
  included in releases)
- [Inter](https://rsms.me/inter/) font (SIL OFL) and [stb_truetype](https://github.com/nothings/stb): the
  launcher's and overlay's text
- [Python](https://www.python.org/): runs the translator (embeddable build included in releases)
- [ANGLE](https://chromium.googlesource.com/angle/angle): OpenGL ES on Direct3D 11 for drivers without
  OpenGL ES (included in releases)
- [Unicorn](https://www.unicorn-engine.org/): the reference CPU emulator the translator is tested against
- [Ghidra](https://ghidra-sre.org/): used to study the game's code

## License
Licensed under the GNU General Public License v3.0 (see LICENSE).

Bean Dreams is © Kumobius. This project isn't affiliated with or endorsed by Kumobius.

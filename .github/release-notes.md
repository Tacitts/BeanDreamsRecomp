Bean Dreams Recompiled: an unofficial native port of the Android version of Bean Dreams, made by
static recompilation (no emulator).

**You need your own copy of the game** (the Bean Dreams 4.8 APK for Android). No game code is
included: the launcher translates the code from your APK on your own computer the first time.

## What's new in 1.1.0
- **Linux is no longer experimental**
- Achievement pop-ups show what the achievement was for
- No more Premium purchase prompt when you click a Premium island that isn't open yet
- PlayStation controllers get their own button names (Cross, Circle, Options...) and a green light bar
- Holding a controller direction keeps scrolling the achievements menu
- The program uses the game's own icon

Updating from 1.0.0 through the launcher? Press **Rebuild** on the Play page once: this version
changes the translated game code.

## Downloads

| System | File | Status |
| --- | --- | --- |
| Windows 10 / 11 (64-bit) | `BeanDreamsRecomp-*-windows-x64.zip` | Supported |
| Linux (64-bit x86, glibc 2.39+) | `BeanDreamsRecomp-*-linux-x64.tar.gz` | Supported |
| macOS 13+ (Apple Silicon) | `BeanDreamsRecomp-*-macos-arm64.zip` | **Experimental** |

**The macOS build is experimental.** It runs on a real Mac, but it has had little testing. Expect problems, and
please open an issue with what you find (include `game/bdr_runtime.log`).

- **Linux** also needs Python 3 and clang from your package manager (for example
  `sudo apt install python3 clang`), used once to build the game from your APK.
- **macOS** needs Apple's Command Line Tools (`xcode-select --install`). The app isn't signed by
  Apple: open it once, then allow it in System Settings > Privacy & Security ("Open Anyway").

## Getting started
1. Download the file for your system and extract it anywhere you can write to.
2. Open the launcher (`BeanDreamsRecomp.exe`, `./BeanDreamsRecomp` or `BeanDreamsRecomp.app`).
3. Choose your Bean Dreams APK. The launcher builds the game once; this takes about half a minute.
4. Press Play.

## Highlights
- The full game: intro, cutscenes, menus, all levels, music and sound, saves
- Any window size or aspect ratio, windowed, borderless or exclusive fullscreen
- Controllers using the game's own controller mode, vibration, and a rebindable keyboard
- Premium mode always on: each Premium world opens with the island it connects to
- All 31 achievements with their icons, pop-ups and an achievements menu
- Speedrun timer, screenshots, automatic save backups, and updates through the launcher

## Known issues
- Google Play features (leaderboards, cloud saves) don't work
- A full playthrough hasn't been confirmed yet, so later levels may have problems
- Under WSL on Windows the Linux build lags and crackles; use the Windows build there

Bean Dreams is © Kumobius. This project isn't affiliated with or endorsed by Kumobius.

# Bean Dreams Recomp

An unofficial native Windows port of the Android version of Bean Dreams, by static recompilation.

**No game code or data is included in this repository or in its releases.** The launcher reads the
player's own Bean Dreams APK, translates the game's ARM64 code to x86-64 *on the player's PC* the
first time it runs, and keeps the result there. Bean Dreams is © Kumobius; this project is not
affiliated with or endorsed by them.

## How it works
1. **Analyze**: read `lib/arm64-v8a/libKumoGame.so` from the APK and find every function
   (from `.eh_frame`, dynamic symbols and `init_array`), relocation and import.
2. **Translate**: turn each ARM64 function into C. Guest pointers are host pointers (both are 64-bit
   little-endian), so memory accesses translate one to one.
3. **Compile**: build the C with a bundled Clang into a DLL, cached on the player's PC.
4. **Run**: a runtime stands in for Android: bionic libc shims, OpenGL ES 2 via ANGLE,
   the game's Java calls (audio, input, files) reimplemented on SDL.

## Status
- [x] Milestone 1: analyzer (`tools/analyze.py`). Findings: [docs/milestone1-findings.md](docs/milestone1-findings.md)
- [ ] Milestone 2: ARM64 → C translator, verified against a reference emulator
- [ ] Milestone 3: runtime (libc shims, loader, startup) until the game boots
- [ ] Milestone 4: graphics (ANGLE + SDL) until the title screen shows
- [ ] Milestone 5: input, audio, saves; launcher UI

## Running the analyzer
Needs Python 3.10+ and LLVM (`llvm-objdump`).

```
python -I tools/analyze.py path\to\bean-dreams.apk --out build/analysis
```

Writes `report.md`, `functions.tsv`, `imports.tsv` and `mnemonics.tsv` to `build/analysis/`
(git-ignored, since they are derived from the game).

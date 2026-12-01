# Milestone 5: sound, input and platform calls

The game is playable: the title screen, the tutorial and the first level run, the bean responds to
touches (mouse or keyboard), sound effects and music play, and progress is saved.

## Audio (`runtime/src/audio.c`)
- The game's sounds and music are AAC `.m4a` files stored uncompressed in the APK. `apk.c` reads
  them straight out of the zip; Windows Media Foundation decodes them to float PCM (no extra
  libraries). MinGW's headers lack `MFCreateMFByteStreamOnStream`, so it is declared locally.
- An SDL3 audio callback mixes up to 64 sound voices plus one music track at 48 kHz, resampling
  each clip from 44.1 kHz with the per-sound pitch, volume and looping the game asks for.
- Sounds are decoded once at `loadSound` (49 clips, all under ~2 s). Music is decoded on
  `playMusic` (~66 s tracks), which can cause a short hitch when a track starts; streaming decode
  would remove it.

## Java callbacks (`runtime/src/platform.c`)
| Area | Behaviour |
|---|---|
| `loadSound`, `playSound`, `stopSound`, `setSound*`, `getSound*` | real audio |
| `playMusic`, `stopMusic`, `setMusicVolume`, `setMusicEnabled`, `getMusicSyncTime` | real audio (`playMusic(path, -1, ...)` loops) |
| `playVideo`, `isPlayingVideo` | video not supported yet: reported as "not playing", so the intro is skipped |
| `startDownload` (remote configuration from Kumobius' server) | not fetched; `NativeDownloadFailure` is delivered on the next frame |
| `iap*` (store) | unavailable; nothing is ever reported as purchased |
| ads, analytics, cloud, scores, notifications, sharing | no-ops |
| `openUrl`, `canOpenUrl` | not supported (logged) |
| `exitGame` | closes the window |

Calls back into the game (like the download failure) are queued and delivered at the start of the
next frame rather than from inside the Java call.

## Input (`runtime/src/main.c`)
- Left mouse button = one finger (touch id 0).
- Keyboard: Left/A and Right/D hold a touch at 15% / 85% of the width (the game steers with the
  left and right halves of the screen), Space/Enter/Up/W tap the centre, Esc is Android's Back key.

## Verified
Scripted run (`--tap`, fixed time step): tap past the title, tap the sleeping bean, hold the right
side: the tutorial appears, the bean bounces right across the level, the brick counter goes to 2/5,
`playSound("jump", 1, 1, 0)` fires, and the save databases are written to the save folder.

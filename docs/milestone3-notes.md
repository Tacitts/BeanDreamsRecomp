# Milestone 3: the game boots

`build/bdr.exe` loads the translated game, runs its 580 static constructors, calls
`NativeInit`, `NativeResized`, `NativeActivate` and then `NativeRender` every frame. No window
yet: OpenGL calls go to stubs. 600 frames run cleanly.

```
python -I tools/build_runtime.py path\to\bean-dreams.apk
cd build\run
..\bdr.exe --so ..\libKumoGame.so --apk path\to\bean-dreams.apk --frames 600 [-v]
```
Log: `bdr_runtime.log` in the working directory. `-v` logs every Java call, file open and lock.

## Runtime pieces (`runtime/src`)
| File | What it does |
|---|---|
| `core.c` | ELF loader + relocations, thunk addresses for host functions, guest threads (8 MB stack, bionic TLS with stack guard at `[tp+0x28]`), guest calls, AAPCS64 variadic/`va_list` readers, C++ exception resume, guest `setjmp`/`longjmp`, crash handler |
| `format.c` | `printf`/`scanf` engines over guest arguments (LP64, 32-bit `wchar_t`, binary128 `long double`) |
| `libc_core.c` | memory (headered blocks so `malloc`/`posix_memalign`/`free` mix), strings, wide chars (UTF-8 <-> UTF-32), C locale, number parsing, math, `qsort`, logging, `atexit` |
| `libc_io.c` | stdio (`__sF`), fds, `stat` (bionic layout, real NTFS file IDs), directories, time, `mmap`, `dlopen`/`dl_iterate_phdr`, virtual filesystem |
| `libc_thread.c` | pthread mutexes (lazy critical sections), condition variables, TLS keys, `pthread_once`, threads |
| `jni.c` | `JNIEnv`/`JavaVM` with all 233 slots; Java calls are logged and return defaults |
| `gl_stub.c` | placeholder GL ES 2 calls returning plausible values |
| `main.c` | boot sequence |

Imports without a hand-written implementation get a generated weak stub that logs its first call.

## Things the game needed that weren't obvious
- **Virtual filesystem.** SQLite only treats paths starting with `/` as absolute, so the game sees
  `/bdr/bundle.apk/assets` (bundle), `/bdr/save/` (saves) and `/bdr/cwd`. The engine splits bundle
  paths at `.apk/` into zip file + folder inside it.
- **File identity.** SQLite tells files apart by `(st_dev, st_ino)`; Windows' `stat` reports inode 0
  for everything, so `stat`/`fstat` use the volume serial number and NTFS file index.
- **Locks.** `fcntl(F_GETLK)` must report `F_UNLCK`, or SQLite thinks the database is locked.
- **C++ exceptions are part of normal start-up.** On first run `RemoteOptions::LoadFile` throws and
  catches `std::ios_base::failure` (no saved remote options yet). Support:
  - landing pads come from the LSDAs (11,418 pads in 3,882 functions, `recomp/lsda.py`);
  - each function with pads registers a frame record and a `setjmp` point on entry;
  - libgcc's unwinder ends `_Unwind_RaiseException`/`_Unwind_Resume`/... with
    `__builtin_eh_return`; a `ret` there whose x30 is not the caller's return address is a jump to a
    landing pad, so the runtime `longjmp`s back into the right activation (matched by function range
    and stack pointer), which then jumps to the pad.
  - Clang's `__builtin_setjmp` crashes on 64-bit Windows; the C library `setjmp`/`longjmp` work.
- **FreeType uses `setjmp`/`longjmp`** for error recovery: each guest `bl setjmp` gets a host
  `setjmp` in place, and guest `longjmp` restores the saved guest registers.

## What the game asked for (600 frames)
Java (`INativeResponder`): `loadSound` x49 (all sound effects, by name and APK path),
`cloudReady`, `setMusicEnabled(1)`, `startDownload(1, <remote config URL>)`, `cloudPushData`.

OpenGL ES 2 (32 functions): `glAttachShader glBindAttribLocation glBindBuffer glBindTexture
glBlendFunc glBufferData glClear glClearColor glCompileShader glDeleteBuffers glDeleteTextures
glDepthFunc glDepthMask glDisable glDisableVertexAttribArray glDrawElements glEnable
glEnableVertexAttribArray glLineWidth glLinkProgram glPixelStorei glScissor glShaderSource
glTexImage2D glTexParameteri glTexSubImage2D glUseProgram glVertexAttrib2fv glVertexAttrib4fv
glVertexAttribPointer glViewport` plus the ones in `gl_stub.c`.

## Decisions for later milestones
- `startDownload` (remote configuration from Kumobius' server): not fetched; the platform layer
  should answer with `NativeDownloadFailure`, which the game already handles.
- In-app purchases: the store is reported as unavailable. Purchases are not faked.
- `pthread_key_create` destructors don't run (only libc++'s exception globals use one).

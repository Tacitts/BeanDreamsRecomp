# Milestone 1 findings: libKumoGame.so (Bean Dreams 4.8, Android)

Reference build: SHA-256 `1ec34a5353c9b6f4f94def79d651793b40f006ee68fbe2189aa204c742e832ec`.
Other versions may differ; the launcher should check this hash and warn on unknown builds.

## Layout
- Two load segments: RX `0x0–0x839298` (headers, dynsym, relocations, PLT, `.text`, `.rodata`, eh_frame)
  and RW `0x849898–0x8a80c0` (`.data.rel.ro`, `.got`, `.data`, `.bss`). Total image 0x8a80c0 bytes.
- `.text` `0x3d6030–0x6f85c8`: 3,286,424 bytes, 816,501 instructions, 177 distinct mnemonics.
- Imports only from `libc`, `libm`, `libdl`, `liblog`, `libGLESv2`: 270 symbols
  (about 205 libc/libm/C++ runtime, 62 GL ES 2, 2 logging). Everything else goes through JNI.

## Functions
- 18,136 functions. 18,134 have exact ranges from `.eh_frame` FDEs; 15,498 also have an exported name.
- 3,882 functions carry C++ exception tables (LSDA). `__cxa_throw` is only reached from SQLite
  wrappers, `ZUtil` helpers and library code, i.e. error paths. **Plan:** first version treats a throw
  as fatal (log + stop); real unwinding later if needed.
- 580 static constructors in `init_array`, 2 destructors.
- Uncovered `.text`: 20,544 bytes in 8 gaps:
  - 5 × 4 KB pages, each holding one **Cortex-A53 erratum 843419 veneer**: the function branches
    out to `<moved instruction>; b back`. The translator should inline the moved instruction.
    Sites: 0x3fe004, 0x405008, 0x444000, 0x44c004, 0x508004.
  - 0x406f04–0x406f40: two small `init_array` entries without FDEs (0x406f04, 0x406f14). Translate
    by following control flow from each entry instead of relying on a known range.
  - 0x6f85bc–0x6f85c8: padding, not code.

## Relocations (30,594)
- ABS64 17,147, JUMP_SLOT 7,068, GLOB_DAT 3,808, RELATIVE 2,571. No TLS relocations.
- 27,739 point at the library's *own* exported symbols (vtables, PLT calls to its own functions),
  because exported symbols are preemptible. Resolve them internally at load time.

## Control flow
- Direct calls: 12,364 `bl` to function starts and 63,981 `bl` through the PLT (mostly to the
  library's own functions). The translator should resolve PLT targets through JUMP_SLOT relocations
  and emit direct C calls.
- Tail calls: 292 `b` to function starts, 5,647 `b` to the PLT.
- Indirect: `blr` 7,111 (virtual calls, function pointers), `br` 1,217 = 277 switch jump tables
  (`adr` + `ldrb/ldrh` + `add` + `br`) + 940 indirect tail calls (mostly boost::function and
  pointer-to-member invokers). Indirect calls go through a guest-address → host-function table.
- No branches into the middle of other functions apart from the erratum veneers above.

## Other
- `TPIDR_EL0` is read 4,200 times, almost all for the stack-protector canary at `[tp, #0x28]`.
  The runtime needs a per-thread bionic-style TLS block.
- Exclusive load/store (`ldxr`/`stxr`, `stlr`) appear, so atomics must map to host atomics.
- NEON/FP instructions are present (`ld1`–`ld4`, `fcvt*`, `cm*`, `ushll`, ...); the long tail of
  rare mnemonics in `mnemonics.tsv` is the translator's checklist.

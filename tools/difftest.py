"""Differential test: run translated leaf functions natively and in Unicorn, compare results.

Usage: python tools/difftest.py <bean-dreams.apk> [--cases 4] [--limit N] [--only ADDR] [--rebuild] [--show 20]

(Run without -I: Unicorn is a user-site package.)

Memory is set up at the *same addresses* for both sides (image, stack, heap, TLS), so pointer
values compare directly. The heap is filled with pointers back into itself, so functions that
follow pointers stay inside mapped memory. A case only runs natively if Unicorn finished it
cleanly. Compares x0-x30, sp, v0-v31, the heap, the stack, TLS and the image's writable segment.
"""
from __future__ import annotations

import argparse
import collections
import ctypes
import os
import random
import struct
import subprocess
import sys
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, ROOT)

from unicorn import UC_ARCH_ARM64, UC_MODE_ARM, Uc, UcError  # noqa: E402
from unicorn import arm64_const as A  # noqa: E402

from recomp import a64, apk, elf  # noqa: E402
from recomp.emitter import Program, c_ident, fname  # noqa: E402
from tools.compile_gen import find_clang  # noqa: E402

OUT = os.path.join(ROOT, "build", "difftest")
LLD = r"C:\Program Files\LLVM\bin\lld-link.exe"
UCRT_GLOB = r"C:\Program Files (x86)\Windows Kits\10\Lib"

STACK_SZ = 0x40000
HEAP_SZ = 0x40000
TLS_SZ = 0x1000
MAX_INSNS = 300_000

# ---------------------------------------------------------------------------------------------
# function selection


NON_LEAF = {"bl", "blr", "unknown", "brk", "msr", "hint_wait"}


def is_leaf(prog: Program, start: int) -> bool:
    end = prog.ends[start]
    insns = [prog.decode_at(a) for a in range(start, end, 4)]
    for k, ins in enumerate(insns):
        op = ins.op
        if op in NON_LEAF:
            return False
        if op == "mrs" and ins.f["sysreg"] != (3, 3, 13, 0, 2):
            return False
        if op in ("b", "bcond", "cbz", "cbnz", "tbz", "tbnz"):
            t = ins.f["target"]
            if not start <= t < end:
                return False
        if op == "br" and prog.recover_jump_table(insns, k, start, end) is None:
            return False
    return True


# ---------------------------------------------------------------------------------------------
# building the test DLL


def ucrt_lib() -> str:
    for ver in sorted(os.listdir(UCRT_GLOB), reverse=True):
        p = os.path.join(UCRT_GLOB, ver, "ucrt", "x64", "ucrt.lib")
        if os.path.exists(p):
            return p
    raise SystemExit("ucrt.lib not found in the Windows SDK")


def build_dll(prog: Program, funcs: list[int], per_file: int = 300) -> str:
    gen = os.path.join(OUT, "gen")
    obj = os.path.join(OUT, "obj")
    os.makedirs(gen, exist_ok=True)
    os.makedirs(obj, exist_ok=True)
    for f in os.listdir(gen):
        os.remove(os.path.join(gen, f))
    for f in os.listdir(obj):
        os.remove(os.path.join(obj, f))
    prelude = '#include "bdr_cpu.h"\n#include "bdr_decls.h"\n'
    for i in range(0, len(funcs), per_file):
        with open(os.path.join(gen, f"t_{i // per_file:03d}.c"), "w") as fh:
            fh.write(prelude)
            for s in funcs[i:i + per_file]:
                fh.write(prog.emit_function(s) + "\n\n")
    # Functions may call any other function (when testing everything) or imports: declare all,
    # and stub imports so that reaching one is reported instead of crashing.
    with open(os.path.join(gen, "bdr_decls.h"), "w") as fh:
        fh.write("#pragma once\n#include \"bdr_cpu.h\"\n")
        for s in prog.starts:
            fh.write(f"void {fname(s)}(CPU *c);\n")
        for name in sorted(prog.stats.imports_used):
            fh.write(f"void {c_ident(name)}(CPU *c);\n")
    with open(os.path.join(gen, "imports.c"), "w") as fh:
        fh.write(prelude)
        for name in sorted(prog.stats.imports_used):
            fh.write(f'void {c_ident(name)}(CPU *c) {{ bdr_unhandled(c, 0, "import {name}"); }}\n')
    # Functions outside the tested set that tested code calls directly: emit them too.
    tested = set(funcs)
    missing = sorted(set(prog.starts) - tested)
    if missing and len(funcs) < len(prog.starts):
        with open(os.path.join(gen, "callees.c"), "w") as fh:
            fh.write(prelude)
            for s in missing:
                fh.write(f'void {fname(s)}(CPU *c) {{ bdr_unhandled(c, G(0x{s:x}), "call outside tested set"); }}\n')
    with open(os.path.join(gen, "table.c"), "w") as fh:
        fh.write(prelude)
        fh.write("typedef struct { uint64_t addr; bdr_fn fn; } bdr_entry;\n")
        fh.write(f"const unsigned bdr_function_count = {len(funcs)};\n")
        fh.write("const bdr_entry bdr_function_table[] = {\n")
        fh.write("".join(f"  {{0x{s:x}ull, {fname(s)}}},\n" for s in funcs))
        fh.write("};\n")

    clang = find_clang(None)
    inc = ["-I", os.path.join(ROOT, "runtime", "include"), "-I", gen]
    flags = ["--target=x86_64-pc-windows-msvc", "-ffreestanding", "-DBDR_FREESTANDING", "-O2", "-march=native", "-ffp-contract=off",
             "-mno-stack-arg-probe", "-c", "-Wno-unused-label", "-Wno-unused-variable"]
    jobs = []
    for f in sorted(os.listdir(gen)):
        if f.endswith(".c"):
            jobs.append([clang, *flags, *inc, os.path.join(gen, f), "-o", os.path.join(obj, f[:-2] + ".o")])
    jobs.append([clang, *flags, "-fno-builtin", *inc, os.path.join(ROOT, "runtime", "test", "harness_rt.c"),
                 "-o", os.path.join(obj, "harness_rt.o")])
    procs = [subprocess.Popen(j, stderr=subprocess.PIPE, text=True) for j in jobs]
    for p, j in zip(procs, jobs):
        _, err = p.communicate()
        if p.returncode:
            raise SystemExit(f"compile failed: {j[-3]}\n{err[:3000]}")
    dll = os.path.join(OUT, "difftest.dll")
    objs = [os.path.join(obj, f) for f in os.listdir(obj)]
    r = subprocess.run([LLD, "/dll", "/noentry", "/nodefaultlib", f"/out:{dll}", *objs, ucrt_lib()],
                       capture_output=True, text=True)
    if r.returncode:
        raise SystemExit(f"link failed:\n{r.stdout}\n{r.stderr}")
    return dll


# ---------------------------------------------------------------------------------------------
# memory


class CPU(ctypes.Structure):
    _fields_ = [("x", ctypes.c_uint64 * 31), ("sp", ctypes.c_uint64), ("v", (ctypes.c_uint8 * 16) * 32),
                ("tpidr", ctypes.c_uint64), ("fpcr", ctypes.c_uint64), ("fpsr", ctypes.c_uint64),
                ("excl_addr", ctypes.c_uint64), ("excl_val", ctypes.c_uint64)]


k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.VirtualAlloc.restype = ctypes.c_void_p
k32.VirtualAlloc.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32]


def valloc(size: int) -> int:
    p = k32.VirtualAlloc(None, size, 0x3000, 0x04)  # MEM_COMMIT|MEM_RESERVE, PAGE_READWRITE
    if not p:
        raise MemoryError("VirtualAlloc failed")
    return p


def page_up(n: int) -> int:
    return (n + 0xFFFF) & ~0xFFFF


def build_image(e: elf.Elf, base: int) -> bytearray:
    img = bytearray(page_up(e.image_size))
    for seg in e.segments:
        if seg.type == elf.PT_LOAD:
            img[seg.vaddr:seg.vaddr + seg.filesz] = e.data[seg.offset:seg.offset + seg.filesz]
    for r in e.relocs:
        if r.type == elf.R_AARCH64_RELATIVE:
            v = base + r.addend
        elif r.type in (elf.R_AARCH64_ABS64, elf.R_AARCH64_GLOB_DAT, elf.R_AARCH64_JUMP_SLOT):
            s = e.dynsyms[r.sym]
            v = 0 if s.is_import else base + s.value + r.addend
        else:
            continue
        struct.pack_into("<Q", img, r.offset, v & 0xFFFFFFFFFFFFFFFF)
    return img


# ---------------------------------------------------------------------------------------------


class Env:
    def __init__(self, e: elf.Elf):
        self.e = e
        self.img_sz = page_up(e.image_size)
        self.IMG = valloc(self.img_sz)
        self.STK = valloc(STACK_SZ)
        self.HEAP = valloc(HEAP_SZ)
        self.TLS = valloc(0x10000)
        self.SENT = valloc(0x10000)
        self.image = bytes(build_image(e, self.IMG))
        rw = [s for s in e.segments if s.type == elf.PT_LOAD and s.flags & 2][0]
        self.rw_lo, self.rw_hi = rw.vaddr & ~0xFFF, rw.vaddr + rw.memsz
        ctypes.memmove(self.IMG, self.image, len(self.image))
        self.uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        for addr, size in ((self.IMG, self.img_sz), (self.STK, STACK_SZ), (self.HEAP, HEAP_SZ),
                           (self.TLS, 0x10000), (self.SENT, 0x10000)):
            self.uc.mem_map(addr, size)
        self.uc.mem_write(self.IMG, self.image)
        rnd = random.Random(1234)
        heap = bytearray(HEAP_SZ)
        lo, span = self.HEAP + 0x10000, HEAP_SZ - 0x20000
        for off in range(0, HEAP_SZ, 8):
            r = rnd.random()
            if r < 0.6:
                v = (lo + rnd.randrange(span)) & ~7
            elif r < 0.8:
                v = rnd.randrange(256)
            else:
                v = struct.unpack("<Q", struct.pack("<ff", rnd.uniform(-100, 100), rnd.uniform(-100, 100)))[0]
            struct.pack_into("<Q", heap, off, v)
        self.heap0 = bytes(heap)
        tls = bytearray(0x10000)
        struct.pack_into("<Q", tls, 0x28, 0x5EED5EED12345678)  # stack canary slot
        self.tls0 = bytes(tls)

    def regions(self):
        return [("heap", self.HEAP, HEAP_SZ), ("stack", self.STK, STACK_SZ), ("tls", self.TLS, 0x1000),
                ("data", self.IMG + self.rw_lo, self.rw_hi - self.rw_lo)]

    def reset_memory(self):
        rw = self.image[self.rw_lo:self.rw_hi]
        for writer in (lambda a, b: self.uc.mem_write(a, b), lambda a, b: ctypes.memmove(a, b, len(b))):
            writer(self.HEAP, self.heap0)
            writer(self.STK, bytes(STACK_SZ))
            writer(self.TLS, self.tls0)
            writer(self.IMG + self.rw_lo, rw)


def make_regs(env: Env, rnd: random.Random):
    lo, span = env.HEAP + 0x10000, HEAP_SZ - 0x20000
    x = []
    for i in range(31):
        r = rnd.random()
        if r < 0.7:
            x.append((lo + rnd.randrange(span)) & ~7)
        elif r < 0.85:
            x.append(rnd.randrange(64))
        else:
            x.append(rnd.getrandbits(32))
    x[29] = env.STK + STACK_SZ - 0x800
    x[30] = env.SENT
    sp = env.STK + STACK_SZ - 0x1000
    v = []
    for i in range(32):
        if rnd.random() < 0.5:
            lanes = [struct.pack("<f", rnd.uniform(-1000, 1000)) for _ in range(4)]
        else:
            lanes = [struct.pack("<d", rnd.uniform(-1000, 1000)) for _ in range(2)]
        v.append(int.from_bytes(b"".join(lanes), "little"))
    return x, sp, v


UC_X = [A.UC_ARM64_REG_X0 + i for i in range(29)] + [A.UC_ARM64_REG_X29, A.UC_ARM64_REG_X30]
UC_Q = [A.UC_ARM64_REG_Q0 + i for i in range(32)]


def run_unicorn(env: Env, start: int, x, sp, v):
    uc = env.uc
    for i, r in enumerate(UC_X):
        uc.reg_write(r, x[i])
    uc.reg_write(A.UC_ARM64_REG_SP, sp)
    for i, r in enumerate(UC_Q):
        uc.reg_write(r, v[i])
    uc.reg_write(A.UC_ARM64_REG_TPIDR_EL0, env.TLS)
    uc.reg_write(A.UC_ARM64_REG_NZCV, 0)
    try:
        uc.emu_start(env.IMG + start, env.SENT, count=MAX_INSNS)
    except UcError as ex:
        return None, f"fault: {ex}"
    if uc.reg_read(A.UC_ARM64_REG_PC) != env.SENT:
        return None, "did not finish"
    xs = [uc.reg_read(r) for r in UC_X]
    vs = [uc.reg_read(r) for r in UC_Q]
    mem = {name: bytes(uc.mem_read(a, n)) for name, a, n in env.regions()}
    return (xs, uc.reg_read(A.UC_ARM64_REG_SP), vs, mem), None


def run_native(env: Env, dll, idx: int, x, sp, v):
    c = CPU()
    for i in range(31):
        c.x[i] = x[i]
    c.sp = sp
    for i in range(32):
        ctypes.memmove(c.v[i], v[i].to_bytes(16, "little"), 16)
    c.tpidr = env.TLS
    c.excl_addr = 0xFFFFFFFFFFFFFFFF
    trap = ctypes.c_uint64(0)
    what = dll.bdr_run(idx, ctypes.byref(c), ctypes.byref(trap))
    xs = list(c.x)
    vs = [int.from_bytes(bytes(c.v[i]), "little") for i in range(32)]
    mem = {name: ctypes.string_at(a, n) for name, a, n in env.regions()}
    return (xs, c.sp, vs, mem), (what.decode() if what else None)


def is_nan_pair(a: int, b: int, bits: int) -> bool:
    exp = (0xFF << 23) if bits == 32 else (0x7FF << 52)
    mant = ((1 << 23) - 1) if bits == 32 else ((1 << 52) - 1)
    def nan(x):  # noqa: E306
        return (x & exp) == exp and (x & mant) != 0
    return nan(a) and nan(b)


def compare(u, n) -> tuple[list[str], bool]:
    """Return (differences, nan_only)."""
    diffs, nan_only = [], True
    for i in range(31):
        if i in (16, 17):
            # IP0/IP1: scratch registers the dynamic linker's PLT stubs clobber. The translation
            # calls targets directly (no stub), and the ABI forbids relying on them across calls.
            continue
        if u[0][i] != n[0][i]:
            diffs.append(f"x{i}: arm={u[0][i]:#x} native={n[0][i]:#x}")
            nan_only = False
    if u[1] != n[1]:
        diffs.append(f"sp: arm={u[1]:#x} native={n[1]:#x}")
        nan_only = False
    for i in range(32):
        a, b = u[2][i], n[2][i]
        if a != b:
            diffs.append(f"v{i}: arm={a:032x} native={b:032x}")
            lanes32 = all(((a >> s) & 0xFFFFFFFF) == ((b >> s) & 0xFFFFFFFF) or
                          is_nan_pair((a >> s) & 0xFFFFFFFF, (b >> s) & 0xFFFFFFFF, 32) for s in range(0, 128, 32))
            lanes64 = all(((a >> s) & (2**64 - 1)) == ((b >> s) & (2**64 - 1)) or
                          is_nan_pair((a >> s) & (2**64 - 1), (b >> s) & (2**64 - 1), 64) for s in (0, 64))
            if not (lanes32 or lanes64):
                nan_only = False
    for name in u[3]:
        ma, mb = u[3][name], n[3][name]
        if ma != mb:
            idx = [i for i in range(len(ma)) if ma[i] != mb[i]]
            first, cnt = idx[0], len(idx)
            diffs.append(f"{name}+{first:#x}: {cnt} bytes differ (arm {ma[first:first + 8].hex()} native {mb[first:first + 8].hex()})")
            # NaN-only if every differing byte sits in an aligned float or double that is NaN on both sides
            for i in idx:
                w4 = i & ~3
                a4, b4 = struct.unpack_from("<I", ma, w4)[0], struct.unpack_from("<I", mb, w4)[0]
                w8 = i & ~7
                a8, b8 = struct.unpack_from("<Q", ma, w8)[0], struct.unpack_from("<Q", mb, w8)[0]
                if not (is_nan_pair(a4, b4, 32) or is_nan_pair(a8, b8, 64)):
                    nan_only = False
                    break
    return diffs, nan_only and bool(diffs)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("apk")
    ap.add_argument("--cases", type=int, default=4)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--only")
    ap.add_argument("--rebuild", action="store_true")
    ap.add_argument("--show", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--all", action="store_true", help="test every function, not only leaf functions")
    args = ap.parse_args()

    e = elf.parse(apk.read_game_library(args.apk))
    prog = Program(e)
    if args.only:
        funcs = [int(a, 16) for a in args.only.split(",")]
    else:
        funcs = list(prog.starts) if args.all else [s for s in prog.starts if is_leaf(prog, s)]
        if args.limit:
            funcs = random.Random(args.seed).sample(funcs, min(args.limit, len(funcs)))
            funcs.sort()
    print(f"{len(funcs):,} {'' if args.all else 'leaf '}functions selected (of {len(prog.starts):,})")

    dll_path = os.path.join(OUT, "difftest.dll")
    stamp = os.path.join(OUT, "funcs.txt")
    want = "\n".join(hex(s) for s in funcs)
    if args.rebuild or not os.path.exists(dll_path) or not os.path.exists(stamp) or open(stamp).read() != want:
        t0 = time.time()
        build_dll(prog, funcs)
        with open(stamp, "w") as fh:
            fh.write(want)
        print(f"built test DLL in {time.time() - t0:.1f}s")
    dll = ctypes.CDLL(dll_path)
    dll.bdr_run.restype = ctypes.c_char_p
    dll.bdr_run.argtypes = [ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p]
    dll.bdr_set_base.argtypes = [ctypes.c_uint64]
    dll.bdr_addr.restype = ctypes.c_uint64

    env = Env(e)
    dll.bdr_set_base(env.IMG)
    index = {dll.bdr_addr(i): i for i in range(dll.bdr_count())}

    current = {"f": None}
    last = {"t": time.time()}

    def watchdog():
        while True:
            time.sleep(5)
            if current["f"] is not None and time.time() - last["t"] > 20:
                print(f"\nHANG in native {fname(current['f'])} ({prog.names.get(current['f'], '')})", flush=True)
                os._exit(3)
    threading.Thread(target=watchdog, daemon=True).start()

    res = collections.Counter()
    failures = []
    t0 = time.time()
    for n_done, start in enumerate(funcs):
        rnd = random.Random(start ^ args.seed)
        fstat = "skip"
        for case in range(args.cases):
            x, sp, v = make_regs(env, rnd)
            env.reset_memory()
            u, err = run_unicorn(env, start, x, sp, v)
            if u is None:
                res["case skipped (unicorn: " + err.split(" (")[0] + ")"] += 1
                continue
            current["f"], last["t"] = start, time.time()
            try:
                nat, trap = run_native(env, dll, index[start], x, sp, v)
            except OSError as ex:
                current["f"] = None
                failures.append((start, case, [f"native crash: {ex}"]))
                res["case failed (native crash)"] += 1
                fstat = "fail"
                break
            current["f"] = None
            if trap:
                failures.append((start, case, [f"native trap: {trap}"]))
                res["case failed (trap)"] += 1
                fstat = "fail"
                break
            diffs, nan_only = compare(u, nat)
            if not diffs:
                res["case passed"] += 1
                fstat = "pass" if fstat != "fail" else fstat
            elif nan_only:
                res["case NaN-only difference"] += 1
                fstat = "pass" if fstat != "fail" else fstat
            else:
                res["case failed (state differs)"] += 1
                failures.append((start, case, diffs))
                fstat = "fail"
                break
        res["functions " + fstat] += 1
        if (n_done + 1) % 500 == 0:
            print(f"  {n_done + 1:,}/{len(funcs):,} functions, {time.time() - t0:.0f}s", flush=True)

    print(f"\n{len(funcs):,} functions in {time.time() - t0:.0f}s")
    for k in sorted(res):
        print(f"  {k}: {res[k]:,}")
    for start, case, diffs in failures[:args.show]:
        print(f"\n{fname(start)} {prog.names.get(start, '')[:80]} (case {case})")
        for d in diffs[:6]:
            print(f"   {d}")
    with open(os.path.join(OUT, "failures.txt"), "w") as fh:
        for start, case, diffs in failures:
            fh.write(f"{start:#x}\t{case}\t{' | '.join(diffs[:6])}\n")


if __name__ == "__main__":
    main()

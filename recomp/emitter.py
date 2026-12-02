"""Turn whole guest functions into C functions.

Program(elf) collects everything shared between functions (function starts, PLT -> symbol map,
erratum veneers); Program.emit_function(start, end) returns the C source of one function.
"""
from __future__ import annotations

import bisect
import collections
import struct
from dataclasses import dataclass, field

from recomp import a64, cgen, ehframe, lsda, elf as elfmod
from recomp.cgen import COND_MACRO, X, XS
from tools.analyze import coverage_gaps, discover_functions

BRANCH_OPS = {"b", "bcond", "cbz", "cbnz", "tbz", "tbnz"}

# Runtime hooks called on entry to specific guest functions (diagnostics / special handling).
ENTRY_HOOKS = {
    "__cxa_throw": "bdr_hook_cxa_throw",
    # extras (runtime/src/features.c): achievements, speedrun timer, Discord status
    "_ZN3App15BeanGameManager15GiveAchievementERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE":
        "bdr_hook_give_achievement",
    "_ZN3App14ProjectRuntime23DoChangeLevelByFilePathERKN5boost10filesystem4pathEfRKN5ZUtil6ColourIfEE":
        "bdr_hook_level_change",
    "_ZN3App15BeanGameManager15OnLevelCompleteEiibiib": "bdr_hook_level_complete",
    # world map camera: lets the runtime know whether the map is zoomed out (stick panning)
    "_ZN3App27LevelSelectCameraController12SetZoomLevelENS_20LevelSelectZoomLevel4TypeEb": "bdr_hook_map_zoom",
    # world map set-up: Premium islands open in the usual order
    "_ZN3App21LevelSelectController20HandleExistingBricksERKNSt6__ndk16vectorIPNS_17LevelSelectBridgeENS1_9allocatorIS4_EEEERNS2_IPNS_26LevelSelectButtonBehaviourENS5_ISB_EEEERNS2_INS1_5tupleIJiSB_EEENS5_ISG_EEEERNS2_IPNS_20LevelSelectIslandBoxENS5_ISL_EEEE":
        "bdr_hook_map_islands",
    "_ZN12ZAchievement25AndroidAchievementManager10SetPendingERKNSt6__ndk16vectorINS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEENS6_IS8_EEEERKNS2_INS1_4pairIS8_lEENS6_ISE_EEEE":
        "bdr_hook_achievements_pending",
}

# Runtime hooks that may answer for the guest function: a nonzero result returns at once, with x0 as
# the hook set it. Only for functions without landing pads.
RETURN_HOOKS = {
    # world map: a Premium island opens only after the island before it
    "_ZNK3App21LevelSelectController15CanUnlockIslandEPNS_20LevelSelectIslandBoxERNSt6__ndk16vectorIS2_NS3_9allocatorIS2_EEEE":
        "bdr_hook_can_unlock_island",
    # world map: no Premium purchase prompt (Premium is always owned)
    "_ZN3App21LevelSelectController13ShowIapIslandEPNS_20LevelSelectIslandBoxE": "bdr_hook_skip",
}

# libgcc unwinder entry points that finish with __builtin_eh_return: their epilogue sets sp and
# x30 to the landing pad and `ret`s there. A `ret` whose x30 differs from the caller's return
# address is a jump to a landing pad, handled by the runtime (bdr_eh_resume).
EH_RETURN_FUNCS = {"_Unwind_RaiseException", "_Unwind_ForcedUnwind", "_Unwind_Resume", "_Unwind_Resume_or_Rethrow"}


def fname(addr: int) -> str:
    return f"f_{addr:x}"


def c_ident(name: str) -> str:
    return "imp_" + "".join(ch if ch.isalnum() or ch == "_" else "_" for ch in name)


@dataclass
class Stats:
    functions: int = 0
    instructions: int = 0
    unsupported: collections.Counter = field(default_factory=collections.Counter)
    jump_tables: int = 0
    jump_tables_failed: int = 0
    failed_tables_at: list = field(default_factory=list)
    cross_branches_at: list = field(default_factory=list)
    calls_unresolved: int = 0
    cross_function_branches: int = 0
    imports_used: set = field(default_factory=set)
    eh_functions: int = 0


class Program:
    def __init__(self, e: elfmod.Elf):
        self.e = e
        text = e.section(".text")
        self.text_lo, self.text_hi = text.addr, text.addr + text.size
        self.funcs = discover_functions(e)
        self.starts = [f["start"] for f in self.funcs]
        self.start_set = set(self.starts)
        self.ends = {f["start"]: f["end"] for f in self.funcs}
        self.names = {f["start"]: (f["names"][0] if f["names"] else "") for f in self.funcs}
        self.gaps = coverage_gaps(self.funcs, self.text_lo, self.text_hi)
        self.plt = self._map_plt()
        self.sym_by_index = e.dynsyms
        self.stats = Stats()
        self._fix_small_init_stubs()
        self.landing_pads = self._find_landing_pads()

    def _find_landing_pads(self) -> dict[int, list[int]]:
        """C++ exception landing pads per function (from the LSDAs referenced by .eh_frame)."""
        eh = self.e.section(".eh_frame")
        out = {}
        for fde in ehframe.parse(self.e.section_bytes(".eh_frame"), eh.addr):
            if fde.lsda and fde.start in self.ends:
                pads = [p for p in lsda.landing_pads(self.e, fde.lsda, fde.start) if fde.start <= p < self.ends[fde.start]]
                if pads:
                    out[fde.start] = pads
        return out

    # ---- setup ----
    def _fix_small_init_stubs(self) -> None:
        """Functions found only via init_array have a 4-byte placeholder range: extend to the next start."""
        for i, f in enumerate(self.funcs):
            if f["src"] == {"init_array"}:
                nxt = self.starts[i + 1] if i + 1 < len(self.starts) else self.text_hi
                f["end"] = nxt
                self.ends[f["start"]] = nxt

    def _map_plt(self) -> dict[int, elfmod.Symbol]:
        """Map each PLT stub address to the symbol of its JUMP_SLOT relocation (by decoding the stub)."""
        plt = self.e.section(".plt")
        if plt is None:
            return {}
        slot_sym = {r.offset: self.e.dynsyms[r.sym] for r in self.e.relocs if r.type == elfmod.R_AARCH64_JUMP_SLOT}
        out = {}
        code = self.e.section_bytes(".plt")
        for off in range(32, len(code) - 15, 16):
            addr = plt.addr + off
            w = struct.unpack_from("<4I", code, off)
            i0, i1 = a64.decode(w[0], addr), a64.decode(w[1], addr + 4)
            if i0.op != "adrp" or i1.op != "ldst":
                continue
            slot = i0.f["target"] + i1.f["off"]
            if slot in slot_sym:
                out[addr] = slot_sym[slot]
        return out

    def in_gap(self, addr: int) -> bool:
        i = bisect.bisect_right([g[0] for g in self.gaps], addr) - 1
        return i >= 0 and addr < self.gaps[i][1]

    def decode_at(self, addr: int) -> a64.Insn:
        return a64.decode(struct.unpack("<I", self.e.read(addr, 4))[0], addr)

    # ---- call target resolution ----
    def resolve_call(self, target: int) -> tuple[str, str] | None:
        """Return (kind, C expression of function to call) for a direct call/tail-call target."""
        if target in self.start_set:
            return "internal", fname(target)
        sym = self.plt.get(target)
        if sym is not None:
            if sym.is_import:
                self.stats.imports_used.add(sym.name)
                return "import", c_ident(sym.name)
            if sym.value in self.start_set:
                return "internal", fname(sym.value)
        return None

    # ---- jump tables ----
    def recover_jump_table(self, insns: list[a64.Insn], k: int, fstart: int, fend: int):
        """insns[k] is `br xT`. Return list of target addresses, or None."""
        br = insns[k]
        treg = br.f["rn"]
        add = load = adr = None
        load_k = None
        base_reg = entry_reg = None
        for j in range(k - 1, max(-1, k - 17), -1):
            ins = insns[j]
            if add is None and ins.op in ("addsub_reg", "addsub_ext") and ins.f["rd"] == treg and not ins.f["sub"]:
                add = ins
                base_reg, entry_reg = ins.f["rn"], ins.f["rm"]
                continue
            if add is not None and load is None and ins.op == "ldst" and ins.f["mode"] == "reg" and ins.f["rt"] == entry_reg:
                load, load_k = ins, j
                continue
            if add is not None and adr is None and ins.op == "adr" and ins.f["rd"] == base_reg:
                adr = ins
        if not (add and load and adr):
            return None
        shift_ok = (add.op == "addsub_reg" and add.f["shift"] == 0 and add.f["amount"] == 2) or \
                   (add.op == "addsub_ext" and add.f["amount"] == 2)
        if not shift_ok:
            return None
        base = adr.f["target"]
        kind = load.f["kind"]
        if kind[0] != "int":
            return None
        esize = kind[1]
        signed = kind[2].startswith("ldrs") or (add.op == "addsub_ext" and add.f["option"] >= 4)
        tab_reg, idx_reg = load.f["rn"], load.f["rm"]
        # Table address: the last adrp(+add) into tab_reg before the load. Search back from the load
        # (the base `adr` may reuse the same register after it) through the whole function, since
        # the table address is sometimes set up once before a loop.
        tab = None
        lo = None
        for ins in reversed(insns[:load_k]):
            if lo is None and ins.op == "add_imm" and ins.f["rd"] == tab_reg and ins.f["rn"] == tab_reg:
                lo = ins.f["imm"]
            elif ins.op == "adrp" and ins.f["rd"] == tab_reg:
                tab = ins.f["target"] + (lo or 0)
                break
            elif ins.op == "adr" and ins.f["rd"] == tab_reg:
                tab = ins.f["target"]
                break
            elif ins.f.get("rd") == tab_reg or (ins.op in ("ldst", "ldstp") and tab_reg in (ins.f.get("rt"), ins.f.get("rt2"))
                                                and ins.f["kind"][0] == "int"):
                return None  # table register written by something else: don't guess
        if tab is None:
            return None
        # bound: cmp idx, #N ; b.hi
        count = None
        for j in range(k - 1, max(-1, k - 40), -1):
            ins = insns[j]
            if ins.op == "subs_imm" and ins.f["rd"] == 31 and ins.f["rn"] == idx_reg:
                nxt = [x for x in insns[j + 1:k] if x.op == "bcond"]
                if nxt and a64.COND[nxt[0].f["cond"]] == "hi":
                    count = ins.f["imm"] + 1
                elif nxt and a64.COND[nxt[0].f["cond"]] == "hs":
                    count = ins.f["imm"]
                break
        targets = []
        limit = count if count is not None else 256
        fmt = {0: "b", 1: "h", 2: "i"}[esize]
        if not signed:
            fmt = fmt.upper()
        for i in range(limit):
            try:
                raw = struct.unpack("<" + fmt, self.e.read(tab + i * (1 << esize), 1 << esize))[0]
            except ValueError:
                break
            t = base + (raw << 2)
            if not fstart <= t < fend:
                if count is None:
                    break
                return None
            targets.append(t)
        return targets or None

    # ---- function emission ----
    def emit_function(self, start: int) -> str:
        end = self.ends[start]
        st = self.stats
        st.functions += 1
        insns = [self.decode_at(a) for a in range(start, end, 4)]
        st.instructions += len(insns)

        labels: set[int] = set()
        tables: dict[int, list[int]] = {}
        veneer_backs: dict[int, tuple[a64.Insn, int]] = {}

        def intra(t: int) -> bool:
            return start <= t < end

        for k, ins in enumerate(insns):
            if ins.op in BRANCH_OPS:
                t = ins.f["target"]
                if intra(t):
                    labels.add(t)
                elif self.in_gap(t):
                    moved = self.decode_at(t)
                    back = self.decode_at(t + 4)
                    if back.op == "b" and intra(back.f["target"]):
                        veneer_backs[t] = (moved, back.f["target"])
                        labels.add(back.f["target"])
            elif ins.op == "br":
                tg = self.recover_jump_table(insns, k, start, end)
                if tg:
                    tables[ins.addr] = tg
                    labels.update(tg)
                    st.jump_tables += 1
                elif any(x.op == "adr" for x in insns[max(0, k - 6):k]):
                    # Looks like a jump table we can't read statically (e.g. table address spilled
                    # to the stack). Fall back to a switch over every instruction in the function:
                    # always correct, just less optimizable.
                    st.jump_tables_failed += 1
                    st.failed_tables_at.append(ins.addr)
                    every = list(range(start, end, 4))
                    tables[ins.addr] = every
                    labels.update(every)

        name = self.names.get(start, "")
        pads = self.landing_pads.get(start, [])
        labels.update(pads)
        eh_return = name in EH_RETURN_FUNCS
        out = [f"/* {name} */" if name else ""]
        if pads:
            # Functions with landing pads run inside a frame record (bdr_cpu.h) that the runtime can
            # longjmp back into when the unwinder resumes at one of the pads.
            st.eh_functions += 1
            cases = " ".join(f"case 0x{p:x}: goto L_{p:x};" for p in pads)
            out += [
                f"static void {fname(start)}_body(CPU *c, uint64_t bdr_lp);",
                f"void {fname(start)}(CPU *c) {{",
                f"  BdrEhFrame fr; bdr_eh_push(&fr, c, 0x{start:x}, 0x{end:x});",
                f"  if (bdr_setjmp(fr.jb)) {fname(start)}_body(c, fr.target); else {fname(start)}_body(c, 0);",
                "  bdr_eh_pop(&fr);",
                "}",
                f"static void {fname(start)}_body(CPU *c, uint64_t bdr_lp) {{",
                "  Flags F = {0}; (void)F;",
                f'  if (bdr_lp) switch (bdr_lp) {{ {cases} default: bdr_unhandled(c, G(bdr_lp), "landing pad"); return; }}',
            ]
        else:
            out += [f"void {fname(start)}(CPU *c) {{", "  Flags F = {0}; (void)F;"]
        if eh_return:
            out.append("  uint64_t bdr_entry_lr = c->x[30];")
        hook = ENTRY_HOOKS.get(name)
        if hook:
            out.append(f"  {hook}(c);")
        hook = RETURN_HOOKS.get(name)
        if hook:
            assert not pads and not eh_return, name
            out.append(f"  if ({hook}(c)) return;")

        def branch_to(t: int, ins: a64.Insn) -> str:
            if intra(t):
                return f"goto L_{t:x};"
            if t in veneer_backs:
                moved, back = veneer_backs[t]
                try:
                    body = " ".join(cgen.emit(moved))
                except cgen.Unsupported as ex:
                    st.unsupported[str(ex).split(":")[0]] += 1
                    body = f'bdr_unhandled(c, G(0x{moved.addr:x}), "veneer"); return;'
                return f"{{ {body} goto L_{back:x}; }}"
            r = self.resolve_call(t)
            if r:
                return f"{{ {r[1]}(c); return; }}"
            if self.text_lo <= t < self.text_hi and self.decode_at(t).op == "ret":
                return "return;"  # tail-branch to a shared `ret`
            st.cross_function_branches += 1
            st.cross_branches_at.append((ins.addr, t))
            return f'{{ bdr_unhandled(c, G(0x{ins.addr:x}), "branch into function body"); return; }}'

        last_terminal = False
        for k, ins in enumerate(insns):
            a = ins.addr
            if a in labels:
                out.append(f"L_{a:x}:;")
            op, f = ins.op, ins.f
            terminal = False
            if op == "b":
                line = branch_to(f["target"], ins)
                terminal = True
            elif op == "bcond":
                line = f"if ({COND_MACRO[f['cond']]}) {branch_to(f['target'], ins)}"
            elif op in ("cbz", "cbnz"):
                cmp = "==" if op == "cbz" else "!="
                line = f"if ({X(f['rt'], f['sf'])} {cmp} 0) {branch_to(f['target'], ins)}"
            elif op in ("tbz", "tbnz"):
                cmp = "==" if op == "tbz" else "!="
                line = f"if ((({X(f['rt'], 1)} >> {f['bit']}) & 1) {cmp} 0) {branch_to(f['target'], ins)}"
            elif op == "bl":
                r = self.resolve_call(f["target"])
                if r and r[1] == c_ident("setjmp"):
                    # guest setjmp: a host setjmp right here, so guest longjmp can come back (bdr_cpu.h)
                    line = (f"c->x[30] = G(0x{a + 4:x}); {{ int sj = bdr_gsetjmp(c); "
                            f"c->x[0] = bdr_setjmp(*bdr_gsetjmp_buf(sj)) ? bdr_gsetjmp_value(sj) : 0; }}")
                elif r:
                    line = f"c->x[30] = G(0x{a + 4:x}); {r[1]}(c);"
                else:
                    st.calls_unresolved += 1
                    line = f'bdr_unhandled(c, G(0x{a:x}), "unresolved call"); return;'
            elif op == "blr":
                line = f"{{ uint64_t t = {X(f['rn'])}; c->x[30] = G(0x{a + 4:x}); bdr_call_indirect(c, t); }}"
            elif op == "br":
                if a in tables:
                    cases = " ".join(f"case 0x{t:x}: goto L_{t:x};" for t in dict.fromkeys(tables[a]))
                    line = (f"switch ({X(f['rn'])} - bdr_image_base) {{ {cases} "
                            f'default: bdr_unhandled(c, G(0x{a:x}), "jump table"); return; }}')
                else:
                    line = f"bdr_call_indirect(c, {X(f['rn'])}); return;"
                terminal = True
            elif op == "ret":
                line = "if (c->x[30] != bdr_entry_lr) bdr_eh_resume(c); return;" if eh_return else "return;"
                terminal = True
            elif op == "unknown":
                line = f'bdr_unhandled(c, G(0x{a:x}), "undecodable instruction"); return;'
                terminal = True
            else:
                try:
                    line = " ".join(cgen.emit(ins))
                except cgen.Unsupported as ex:
                    st.unsupported[str(ex).split(":")[0] + " | " + ins.text.split("\t")[0]] += 1
                    line = f'bdr_unhandled(c, G(0x{a:x}), "{ins.text.split(chr(9))[0]}"); return;'
                terminal = op == "brk"
            out.append(f"  {line}" if line else "  ;")
            last_terminal = terminal
        if not last_terminal:
            out.append(f"  bdr_fell_off(c, G(0x{end:x}));")
        out.append("}")
        return "\n".join(x for x in out if x != "")

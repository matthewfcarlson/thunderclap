#!/usr/bin/env python3
"""Equivalence verifier: is our compiled function *behaviourally* the same as the original?

  tools/equiv.py SRC 0xADDR [--symbol S] [--inputs 64] [--map map.json] [--json] [-- extra cl flags]

Levels (docs/tasks/09-equivalent-decomp.md, docs/equivalence.md):
  1  compiles with MSVC 7.1 (plus an optional host-clang syntax check, warning only)
  2  same references: the same callees, globals, vftables, strings and float constants as the original
  3  differential execution in Unicorn: original bytes and our object run side by side from identical
     fuzzed states; calls are stubbed and recorded; return value, memory writes, call trace and
     callee-saved registers must agree on every input. Branch coverage of the original is reported.

Library use: verify(src, addr, ...) -> report dict (see docs/equivalence.md for the format).
Exit status: 0 = equivalent (level 3), 1 = anything else.
"""
import argparse
import hashlib
import itertools
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict

import capstone
from capstone import x86_const as cx

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import addr_names  # noqa: E402
from compare import CompileError, DEFAULT_FLAGS, compile_obj, diff as asm_diff, strip_padding  # noqa: E402
from msvc_demangle import DemangleError, _Parser  # noqa: E402
from xbe import Xbe  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
XBE_PATH = os.path.join(ROOT, "isos/extracted/default.xbe")
FUNCS_CSV = os.path.join(ROOT, "build/functions.csv")
RTTI_JSON = os.path.join(ROOT, "build/rtti.json")
XBSYMS = os.path.join(ROOT, "build/xbsymbols.txt")
# (integ2, D101) the XDK name -> address list is a local input (made from the player's XBE): tools/jobq.py ships the
# laptop's copy with every queue job as .inputs/xbsymbols.txt, so every host binds XDK names the same way
XBSYMS_SHIPPED = os.path.join(ROOT, ".inputs/xbsymbols.txt")


def xbsyms_path():
    """(integ2, D101) The XDK symbol list this checker binds with: the shipped copy in a queue job, else the checkout's.
    None when neither exists."""
    for p in (XBSYMS_SHIPPED, XBSYMS):
        if os.path.exists(p):
            return p
    return None


def xbsyms_digest():
    """(integ2, D101) A digest of the XDK symbol list (part of the checker's digest and of the views' and the 64-bit
    gate's cache keys): a host with another list, or none, never shares a cached view or result."""
    p = xbsyms_path()
    if p is None:
        return "none"
    with open(p, "rb") as f:
        return hashlib.sha1(f.read()).hexdigest()[:12]
GHIDRA_C = os.path.join(ROOT, "build/farm/ghidra_c")

M32 = 0xFFFFFFFF
M64 = 0xFFFFFFFFFFFFFFFF
PAGE = 0x1000

# ---------------------------------------------------------------------------------------------
# Address-space layout for level 3 (everything else is mapped lazily on first touch).
IMAGE_LO, IMAGE_HI = 0x10000, 0x58C000          # the XBE image (header + sections)
NULL_HI = 0x10000                               # 0..0xFFFF: zero-filled "null page" region
HEAP, HEAP_SIZE = 0x40000000, 0x100000           # fuzzed pointers point in here
OURS = 0x60000000                               # our linked object
OURS_SIZE = 0x100000
POISON = 0x6FFF0000                             # unresolved externals point here (never mapped)
STACK_LO, STACK_HI = 0x7EF00000, 0x7F000000
ENTRY_ESP = STACK_HI - 0x10000
TRAMP = 0x7FFF0000                              # call-stub trampolines + sentinel
SENTINEL = TRAMP + 0xE00
FSLOT = TRAMP + 0xF00                           # float returned by a stubbed callee
TIB = 0x7FFE0000                                # fs:[0] (SEH chain)
GDT = 0x7FFD0000
RESERVED = [(OURS, OURS + OURS_SIZE), (POISON, POISON + 0x10000), (STACK_LO, STACK_HI),
            (GDT, GDT + PAGE), (TIB, TIB + PAGE), (TRAMP, TRAMP + PAGE)]
STACK_FILL = 0x5A5A5A5A
FRAMEUB_STATUSES = ("gs_failure",)   # (wprove1) the frame-UB rules' set-asides
RARE_HITS = 4               # directed inputs also re-drive branch sides taken by fewer inputs than this
ARRAY_WINDOW = 16          # most bytes compared behind a scalar or unknown pointer (e.g. float v[4])
POINTEE_WINDOW = 4096        # most bytes of a stack local passed by pointer that are compared at a call
# (integ3, workclock) the run loop's budget is counted in work, not time: per emulator run, WORK_RUN units plus
# WORK_STEP per emulated instruction and WORK_CALL per stubbed call (a fit of CPU time on mac2/studio over 128 tree
# blocks: within 0.6x..1.35x of it for 90% of them), at WORK_PER_SEC units to a budget second. A host's speed changes how long a check takes, never which
# inputs it drew or what they reached; CPU time is only a safety cap (WALL_CAP times the budget), and a run it cuts is
# marked `time_cut_wall` (time-cut like any budget stop)
WORK = [0]
WORKN = {"runs": 0, "steps": 0, "writes": 0, "calls": 0, "unmapped": 0}   # (calibration: the parts)
WORK_RUN, WORK_STEP, WORK_CALL = 680, 16, 130     # (microseconds on the reference hosts)
WORK_PER_SEC = float(os.environ.get("EQUIV_WORK_PER_SEC", "0") or 0) or 1.0e6
WALL_CAP = float(os.environ.get("EQUIV_WALL_CAP", "8"))
# (rev5 2) these change how many inputs a budget reaches: a run with one set is another check and proves nothing (they
# join the report's equiv_off, which tree_tu.proves and wine_gate.judge refuse; equiv64 puts its own in eq64_off)
WORK_KNOBS = ("EQUIV_WORK_PER_SEC", "EQUIV_WALL_CAP", "EQ64_WORK_PER_SEC", "EQ64_RUN_SECONDS")


def work_knobs_set():
    return ["env:%s=%s" % (k, os.environ[k]) for k in WORK_KNOBS if os.environ.get(k, "") != ""]
LONG_STEPS = 1000000        # step budget once every early input of the original ran out of 50k steps
PROBE_STEPS = 8000000       # round 7: one input run this long tells long but finite code from runaway loops
EARLY_STEPS = 256           # round 11: an original that returns within this many steps returned early
MIN_CONCLUSIVE = 8          # fewer completed inputs than this (or less coverage than MIN_COVERAGE): inconclusive
MIN_COVERAGE = 0.25
ACCEPT_COVERAGE = 0.75      # the bar for promotion to equivalent/ (promote-remote.sh, farm.ts, clone_equivalent.py):
ACCEPT_INPUTS = 50          # `promotable` in the report; `status` keeps its looser meaning
RMW_MNEMS = frozenset(("inc", "dec", "add", "sub", "and", "or", "xor", "adc", "sbb", "not", "neg", "shl", "shr", "sar",
                       "sal", "rol", "ror", "rcl", "rcr", "xchg", "xadd", "cmpxchg", "bts", "btr", "btc"))
EQUIV_OFF = set(os.environ.get("EQUIV_OFF", "").split(","))   # A/B experiments: switch named round-6 changes off
# (integ1) rules written but not adopted: on only when named here (a reviewer signs off before one becomes a default)
EQUIV_ON = set(os.environ.get("EQUIV_ON", "").split(","))
# (round 22, crtarity) stack words of CRT routines tools/platform_map.py identifies by hand, from their documented
# signatures (the static scan stops at their SEH frames): __RTDynamicCast(5), __RTtypeid(1)
CRT_ARITY = {0x344e74: 5, 0x3449e4: 1}
MAX_FAIL = int(os.environ.get("EQUIV_MAXFAIL", "3"))     # (round 18) stop after this many failing inputs (triage: more)
ONLY_SEEDS = {int(x) for x in os.environ.get("EQUIV_SEEDS", "").split(",") if x.strip()}
DEFAULT_POINTEE = 4         # ... when the callee's parameter type is unknown (e.g. virtual calls)

REL32, DIR32 = 0x14, 0x06
# Differences that equivalent code can legitimately have (level 3 still checks the behaviour):
# an immediate that merely looks like an address, a float constant loaded another way (fld1/fldz, double vs
# float), a string read in pieces vs whole, and CRT routines the original inlined.
SOFT_L2 = ("missing_address_constant", "missing_float_constant", "float_constant_not_in_original",
           "missing_data_ref_interior", "extra_data_ref_interior", "intrinsic_call")
CALLEE_SAVED = ("ebx", "esi", "edi", "ebp")

STRCMP_HELPERS = ("_strcmp", "__stricmp", "_strncmp")     # their .rdata operand is planted (directed inputs)
# CRT helpers that are executed for real instead of stubbed (pure: registers/stack only).
HELPERS = {0x0034483C: "__ftol2", 0x00345880: "__chkstk"}
# (round 21, helpers64) the 64-bit integer helpers: pure functions of the stack words/registers, executed for real too, so a
# source whose compiler inlines the operation (clang's mul/shift/div sequences) is compared by what it computes
HELPERS64 = {0x003457D0: "__allmul", 0x00346DB0: "__alldiv", 0x00347010: "__aulldiv", 0x00347680: "__aulldvrm",
             0x00347720: "__aullshr", 0x0035A7B0: "__aullrem", 0x0035A9B0: "__allshr"}
# Calls that are skipped on both sides: no trace entry, registers and memory untouched. The /GS check
# compares a stack cookie and returns; its caller's `add esp, N` afterwards releases the frame.
IGNORED_CALLS = {0x0034502E: "__security_check_cookie"}
# ... but it is __fastcall: the cookie (read from this global in the prologue) must arrive in ecx
SECURITY_COOKIE = 0x004D9968
# C-linkage CRT/compiler names whose address is fixed (mined from verified matches).
BUILTIN_NAMES = {
    "__ftol2": 0x0034483C, "__ftol": 0x0034483C, "__chkstk": 0x00345880, "__alloca_probe": 0x00345880,
    "__isnan": 0x0034476F, "_strncpy": 0x00345650, "_malloc": 0x003479AA,
    "@__security_check_cookie@4": 0x0034502E,
}


# ---------------------------------------------------------------------------------------------
# Shared, lazily loaded program data.
class Program:
    _inst = None

    @classmethod
    def get(cls):
        if cls._inst is None:
            cls._inst = cls()
        return cls._inst

    def __init__(self):
        import csv
        self.xbe = Xbe(XBE_PATH)
        self.funcs = {}
        self.names = defaultdict(list)
        with open(FUNCS_CSV) as f:
            for r in csv.DictReader(f):
                a = int(r["address"], 16)
                self.funcs[a] = (int(r["size"]), r["name"])
                self.names[r["name"]].append(a)
        self.vftables = {}
        self.vt_slots = []          # every vtable's slot list (round 12, vext)
        self.rtti = {}
        # functions reached through a vtable: their callers can't be found by scanning for `call`
        self.virtual_funcs = {a for a, (_, n) in self.funcs.items() if "vfunc_" in n}
        self.typedescs = {}         # '.?AVNode@scenegraph@pure3d@@' -> its RTTI type descriptor (??_R0)
        if os.path.exists(RTTI_JSON):
            for c in json.load(open(RTTI_JSON))["classes"]:
                self.rtti[c["mangled"]] = c
                self.typedescs.setdefault(c["mangled"], c.get("td"))
                for b in c.get("bases", []):
                    self.typedescs.setdefault(b["name"], b.get("td"))
                for v in c["vtables"]:
                    self.vftables[v["address"]] = c["mangled"]
                    self.vt_slots.append(v.get("slots") or [])
                    self.virtual_funcs.update(v.get("slots") or ())
        self.xbsyms = {}
        # (integ2, D91) build/xbsymbols.txt is a laptop-only file (no queue host has it): binding names through it made
        # a check differ by host (0x00320d30's D3D callees: `xdk` on the laptop; `paired` / `ordered` on the hosts, at
        # the same addresses, so the checker view and its proof ledger entry differed). The proofs are the hosts', so
        # every host binds the same way: by the code, never by this file (it is not read; xbsyms stays empty)
        # (integ2, D101; user decision c, replacing D91's removal) read again, from the copy every queue job ships
        # (rev5: without it 0x00320d30 calling D3D_BlockOnTime for D3D_CheckDeviceFormat passed). A checker run with
        # no list refuses rather than binding differently from the hosts that have one
        xp_ = xbsyms_path()
        if xp_ is None:
            raise SystemExit("equiv: no XDK symbol list (build/xbsymbols.txt, or .inputs/xbsymbols.txt in a queue job): "
                             "a checker without it binds XDK names differently (D101)")
        for line in open(xp_):
            m = re.match(r"\s*(\w+)__(\w+)\s*=\s*0x([0-9a-fA-F]+)", line)
            if m:
                self.xbsyms.setdefault(m.group(2), int(m.group(3), 16))
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self._page_cache = {}
        self._pop_cache = {}
        text = next(s for s in self.xbe.sections if s.name == ".text")
        self.text = (text.va, text.va + text.vsize)

    def image_page(self, page):
        """Original image bytes for one page (sections may share pages; BSS reads as zero)."""
        b = self._page_cache.get(page)
        if b is None:
            buf = bytearray(PAGE)
            if page == 0x10000:
                buf[:] = self.xbe.data[:PAGE]
            for s in self.xbe.sections:
                lo, hi = max(page, s.va), min(page + PAGE, s.va + s.rsize)
                if lo < hi:
                    buf[lo - page:hi - page] = self.xbe.data[s.raw + lo - s.va:s.raw + hi - s.va]
            b = self._page_cache[page] = bytes(buf)
        return b

    def read(self, va, n):
        out = bytearray()
        while n > 0:
            page = va & ~0xFFF
            take = min(n, page + PAGE - va)
            if IMAGE_LO <= page < IMAGE_HI:
                out += self.image_page(page)[va - page:va - page + take]
            else:
                out += b"\0" * take
            va += take
            n -= take
        return bytes(out)

    def u32(self, va):
        return struct.unpack("<I", self.read(va, 4))[0]

    def rdata_ranges(self):
        """(wine1, rowrite) [(lo, hi)] of the XBE's .rdata sections (cached)."""
        r = self.__dict__.get("_rdata_r")
        if r is None:
            r = self._rdata_r = [(s.va, s.va + s.vsize) for s in self.xbe.sections if s.name == ".rdata"]
        return r

    def section_name(self, va):
        s = self.xbe.section_of(va)
        return s.name if s else None

    def is_func_start(self, va):
        return va in self.funcs

    def callee_pop(self, target, depth=0):
        """Bytes a callee pops (ret N), 0 for cdecl, None if unknown (no ret found / not code)."""
        if target in self._pop_cache:
            return self._pop_cache[target]
        res = None
        if self.text[0] <= target < self.text[1] or self.section_name(target) in ("D3D", "XGRPH", "DSOUND", "XPP"):
            body = (target, target + self.funcs[target][0]) if target in self.funcs else None
            view = CodeView(self.read, target, body, self)
            try:
                view.build(limit=4000)
                rets = [i for i in view.insns.values() if i.kind == "ret"]
                if rets:
                    res = max(i.ret_imm for i in rets)
                elif depth < 4:
                    # every exit is a tail call: the function pops what its tail callee pops
                    for i in view.insns.values():
                        if i.kind == "jmp" and i.target is not None and not view.internal_target(i.target):
                            res = self.callee_pop(i.target, depth + 1)
                            if res is not None:
                                break
            except Exception:
                res = None
        self._pop_cache[target] = res
        return res


    def noreturn(self, target, depth=0):
        """Does a function never return (longjmp, a throw/error helper)? True when no path reaches a ret:
        every path ends in int3/hlt, a call to a function that doesn't return (or one followed by int3 or
        the end of the body), or an indirect jump after reloading esp (longjmp). Conservative: unknown
        code returns."""
        cache = self.__dict__.setdefault("_noret", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or target not in self.funcs or depth > 3:
            return False
        cache[target] = False           # recursion guard
        lo, hi = target, target + self.funcs[target][0]
        view = CodeView(self.read, target, (lo, hi), self)
        work, seen, res, steps = [target], set(), True, 0
        esp_load = False
        while work and res and steps < 2000:
            a = work.pop()
            while res and steps < 2000:
                if a in seen:
                    break
                if not lo <= a < hi:
                    res = False
                    break
                seen.add(a)
                steps += 1
                i = view.decode(a)
                if i is None:
                    res = False
                    break
                if i.mnemonic == "mov" and i.ops and i.ops[0] == ("reg", "esp") and i.ops[1][0] == "mem":
                    esp_load = True
                if i.kind == "ret":
                    res = False
                    break
                if i.kind == "stop":
                    if i.mnemonic != "int3":
                        res = False     # (int 0x2c and the like: a debugger service, which returns)
                    break
                if i.kind == "call":
                    nxt = view.decode(a + i.size)
                    # (a call the compiler lets run into int3 never returns)
                    if i.target is not None and (self.noreturn(i.target, depth + 1) or (
                            nxt is not None and nxt.mnemonic == "int3")):
                        break
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is not None:
                        work.append(i.target)
                elif i.kind == "jmp":
                    if i.target is not None and lo <= i.target < hi:
                        a = i.target
                        continue
                    if i.target is not None:
                        res = res and self.noreturn(i.target, depth + 1)
                    elif i.mem is not None and i.mem[2] and not i.mem[1] and view._table(i):
                        work.extend(view._table(i))
                    else:
                        res = res and esp_load      # longjmp: esp reloaded, then an indirect jump
                    break
                a += i.size
        cache[target] = res and steps < 2000 and not work
        return cache[target]

    def is_code(self, va):
        """Game .text or XDK library code (D3D8, XGRPH, DSOUND, XPP)."""
        return self.text[0] <= va < self.text[1] or self.section_name(va) in ("D3D", "XGRPH", "DSOUND", "XPP")

    _REGS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp")
    _ALIAS = {"al": "eax", "ah": "eax", "ax": "eax", "cl": "ecx", "ch": "ecx", "cx": "ecx", "dl": "edx",
              "dh": "edx", "dx": "edx", "bl": "ebx", "bh": "ebx", "bx": "ebx", "si": "esi", "di": "edi",
              "bp": "ebp", "sil": "esi", "dil": "edi"}

    def _regs_rw(self, ci):
        try:
            r, w = ci.regs_access()
        except Exception:
            return set(), set()
        rn = {self._ALIAS.get(ci.reg_name(x), ci.reg_name(x)) for x in r}
        wn = {self._ALIAS.get(ci.reg_name(x), ci.reg_name(x)) for x in w}
        ops = ci.op_str.split(", ")
        if ci.mnemonic in ("xor", "sub", "sbb") and len(ops) == 2 and ops[0] == ops[1]:
            rn.discard(self._ALIAS.get(ops[0], ops[0]))     # xor eax, eax: a write, not a read
        if len(ops) == 2 and ((ci.mnemonic == "or" and ops[1] in ("0xffffffff", "-1")) or
                              (ci.mnemonic == "and" and ops[1] in ("0", "0x0"))):
            rn.discard(self._ALIAS.get(ops[0], ops[0]))     # or edx, -1 / and eax, 0: constant result
        if ci.mnemonic == "lea" and len(ops) == 2 and ops[1] in ("[%s]" % ops[0], "dword ptr [%s]" % ops[0]):
            rn.discard(ops[0])                              # lea ecx, [ecx]: alignment nop
        if ci.mnemonic in ("mov", "xchg") and len(ops) == 2 and ops[0] == ops[1]:
            rn.discard(self._ALIAS.get(ops[0], ops[0]))     # mov edi, edi: hot-patch nop
        if ci.mnemonic == "push" and ops[0] in self._REGS:
            rn.discard(ops[0])                              # a save or `push ecx` local allocation
        return rn, wn

    def reg_inputs(self, target, depth=0):
        """Registers a function reads before writing them (ecx = this, LTCG register args); None if unknown."""
        cache = self.__dict__.setdefault("_reg_in", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or depth > 3:
            return None
        cache[target] = set()           # recursion guard
        body = (target, target + self.funcs[target][0]) if target in self.funcs else None
        view = CodeView(self.read, target, body, self)
        reads = set()
        work = [(target, frozenset())]
        seen = set()
        steps = 0
        while work and steps < 400:
            a, written = work.pop()
            while steps < 400:
                if (a, written) in seen:
                    break
                seen.add((a, written))
                steps += 1
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
                if ci is None:
                    break
                i = view.decode(a)
                rn, wn = self._regs_rw(ci)
                reads |= {x for x in rn if x in self._REGS and x not in written}
                written = written | frozenset(x for x in wn if x in self._REGS)
                if i.kind in ("ret", "stop"):
                    break
                if i.kind == "call" or (i.kind == "jmp" and i.target is not None and not view.internal_target(i.target)):
                    if i.target is not None:
                        sub = self.reg_inputs(i.target, depth + 1)
                        if sub:
                            reads |= {x for x in sub if x not in written}
                    if i.kind == "jmp":
                        break
                    written = written | {"eax", "ecx", "edx"}
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, written))
                elif i.kind == "jmp":
                    if i.target is not None and view.internal_target(i.target):
                        a = i.target
                        continue
                    break
                a += i.size
        # Only the caller-saved argument registers: callee-saved ones read early are usually saves or
        # LTCG oddities, and comparing them would flag equivalent code with other register allocation.
        self.__dict__.setdefault("_reg_in_all", {})[target] = set(reads)
        reads &= {"eax", "ecx", "edx"}
        cache[target] = reads
        return reads

    _SUBREGS = {"eax": {"eax": 32, "ax": 16, "ah": 16, "al": 8}, "ecx": {"ecx": 32, "cx": 16, "ch": 16, "cl": 8},
                "edx": {"edx": 32, "dx": 16, "dh": 16, "dl": 8}, "ebx": {"ebx": 32, "bx": 16, "bh": 16, "bl": 8},
                "esi": {"esi": 32, "si": 16}, "edi": {"edi": 32, "di": 16}, "ebp": {"ebp": 32, "bp": 16}}

    def reg_read_width(self, target, reg):
        """(round 7) How many low bits of an incoming register a function reads before it overwrites the
        register: 8 for a byte flag in cl (`test cl, cl`; the high bytes are whatever the caller left), 32
        when unknown. Every path is followed (calls and returns end a path: a callee is assumed to read all
        of it)."""
        cache = self.__dict__.setdefault("_rwidth", {})
        key = (target, reg)
        if key in cache:
            return cache[key]
        cache[key] = 32
        if not self.is_code(target) or reg not in self._SUBREGS:
            return 32
        subs = self._SUBREGS[reg]
        body = (target, target + self.funcs[target][0]) if target in self.funcs else None
        view = CodeView(self.read, target, body, self)
        width, work, seen, steps = 0, [target], set(), 0
        while work and steps < 400:
            a = work.pop()
            while a not in seen and steps < 400:
                seen.add(a)
                steps += 1
                i = view.decode(a)
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None) if i is not None else None
                if ci is None:
                    cache[key] = 32
                    return 32
                try:
                    r, w = ci.regs_access()
                except Exception:
                    cache[key] = 32
                    return 32
                rn = {ci.reg_name(x) for x in r}
                wn = {ci.reg_name(x) for x in w}
                ops = ci.op_str.split(", ")
                if ci.mnemonic in ("xor", "sub", "sbb") and len(ops) == 2 and ops[0] == ops[1]:
                    rn.discard(ops[0])
                if ci.mnemonic in ("push", "pushal", "pushfd") and ops[0] == reg:
                    rn.discard(reg)                  # a save
                for n_ in rn:
                    if n_ in subs:
                        width = max(width, subs[n_])
                if width >= 32 or i.kind in ("call", "ret", "stop") or (i.kind == "jmp" and (
                        i.target is None or not view.internal_target(i.target))):
                    if i.kind == "call" or i.kind == "jmp":
                        width = 32                   # a callee may read it
                    break
                if reg in wn or (reg == "eax" and "eax" in wn):
                    break                            # overwritten: the rest is the function's own value
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append(i.target)
                elif i.kind == "jmp":
                    a = i.target
                    continue
                a += i.size
            if width >= 32:
                break
        cache[key] = 32 if steps >= 400 else (width or 32)
        return cache[key]

    def _rw_local(self, target):
        """(own eax/ecx/edx writes, [callee addresses or None (unknown)]) of one function, or None."""
        cache = self.__dict__.setdefault("_rw_loc", {})
        if target in cache:
            return cache[target]
        view = CodeView(self.read, target, (target, target + self.funcs[target][0]), self).build(limit=3000)
        out, calls = set(), []
        for a, i in view.insns.items():
            ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
            if ci is None:
                cache[target] = None
                return None
            nop = (i.mnemonic in ("mov", "xchg") and i.mem is None and len(i.regs) == 2 and i.regs[0] == i.regs[1]) or \
                (i.mnemonic == "lea" and len(i.regs) == 1 and i.mem is not None and i.mem[1] == i.regs[0]
                 and not i.mem[2] and not i.mem[4])
            if not nop or "nopwrite" in EQUIV_OFF:
                # (alignment padding, `lea ecx, [ecx]`, writes nothing: a callee that only has it keeps ecx)
                out |= self._regs_rw(ci)[1] & {"eax", "ecx", "edx"}
            if a in view.tables:
                continue                                  # a jump table inside the function
            if i.kind == "call" or (i.kind == "jmp" and not (i.target is not None and view.internal_target(i.target))):
                calls.append(i.target)
        cache[target] = (out, calls)
        return cache[target]

    def reg_writes(self, target, depth=0):
        """Which of eax/ecx/edx a function may change (its own writes plus its callees'), or None.

        (cl4, rwfix) The callees' writes are a least fixpoint over the call graph reached from TARGET (calls
        down to depth 3; anything beyond, indirect, or unreadable counts as writing all three), so a function that
        calls itself, or two that call each other, get the registers they really write. The recursion guard
        used to assume a self-recursive callee clobbers all three, and a rewrite that relies on the original
        keeping a value in edx across a call to a callee that never writes edx (0x0030ecb0 calls itself) could not
        be proven."""
        cache = self.__dict__.setdefault("_reg_wr", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or target not in self.funcs or depth > 3:
            return None
        worst = {"eax", "ecx", "edx"}
        if "rwfix" in EQUIV_OFF:
            cache[target] = worst           # recursion guard: assume the worst
            loc = self._rw_local(target)
            if loc is None:
                return None
            out = set(loc[0])
            for c in loc[1]:
                sub = self.reg_writes(c, depth + 1) if c is not None else None
                out |= sub if sub is not None else worst
            cache[target] = out
            return out
        nodes, level, work = {}, {target: 0}, [target]
        while work:
            n = work.pop()
            loc = self._rw_local(n)
            nodes[n] = loc
            if loc is None:
                continue
            for c in loc[1]:
                if c is None or c in cache or c in level or not self.is_code(c) or c not in self.funcs \
                        or level[n] + 1 > 3:
                    continue
                level[c] = level[n] + 1
                work.append(c)
        res = {n: (set(worst) if nodes[n] is None else set(nodes[n][0])) for n in nodes}
        changed = True
        while changed:
            changed = False
            for n, loc in nodes.items():
                if loc is None:
                    continue
                add = set()
                for c in loc[1]:
                    if c in res:
                        add |= res[c]
                    elif c in cache and cache[c] is not None:
                        add |= cache[c]
                    else:
                        add |= worst
                if not add <= res[n]:
                    res[n] |= add
                    changed = True
        for n, v in res.items():
            cache.setdefault(n, v)
        return cache[target]

    def callee_writes(self, target, depth=0):
        """{argument location: bytes}: how far a function writes through each pointer argument.

        Locations are 'ecx'/'edx'/'eax' or a stack argument index. Only stores through the incoming pointer
        (or a copy, or the pointer plus a constant) count, including those of callees it passes the pointer
        on to (a base-class or member constructor). Loops that advance the pointer, string instructions and
        indirect calls are not followed, so this under-approximates; {} when unknown."""
        cache = self.__dict__.setdefault("_cwrites", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or depth > 4:
            return {}
        cache[target] = {}              # recursion guard
        rthis = self.__dict__.setdefault("_ret_this", {})
        rthis[target] = False
        rets = []                       # what eax holds at each ret (("ecx", 0): the incoming this)
        body = (target, target + self.funcs[target][0]) if target in self.funcs else None
        view = CodeView(self.read, target, body, self)
        out = {}
        init = (frozenset({"ecx": ("ecx", 0), "edx": ("edx", 0), "eax": ("eax", 0)}.items()), 0, None, frozenset())
        states = {}                     # addr -> merged (regs, d, fb, slots) on entry
        work = [(target, init)]
        steps = 0

        def meet(a, b):
            if a is None:
                return b
            ra, rb = dict(a[0]), dict(b[0])
            regs = frozenset((k, v) for k, v in ra.items() if rb.get(k) == v)
            d = a[1] if a[1] == b[1] else None
            fb = a[2] if a[2] == b[2] else None
            sa, sb = dict(a[3]), dict(b[3])
            slots = frozenset((k, v) for k, v in sa.items() if sb.get(k) == v) if d is not None else frozenset()
            return (regs, d, fb, slots)

        def note(loc, ext):
            if ext > 0:
                out[loc] = max(out.get(loc, 0), ext)

        while work and steps < 4000:
            a, st = work.pop()
            merged = meet(states.get(a), st)
            if states.get(a) == merged:
                continue
            states[a] = merged
            regs, d, fb, slots = dict(merged[0]), merged[1], merged[2], dict(merged[3])
            while steps < 4000:
                steps += 1
                i = view.decode(a)
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None) if i is not None else None
                if ci is None:
                    break
                m = i.mnemonic
                # stores through a tracked pointer
                for op in ci.operands:
                    # (round 7: capstone marks the memory operand of x87 stores as read only: `fstp [eax]`
                    # writing a vector through an out-pointer was missed)
                    if op.type == cx.X86_OP_MEM and (op.access & capstone.CS_AC_WRITE or (
                            m in X87_STORES and "x87st" not in EQUIV_OFF)):
                        mb = ci.reg_name(op.mem.base) if op.mem.base else None
                        if mb in regs and not op.mem.index and not m.startswith(("rep", "stos", "movs")):
                            loc, off = regs[mb]
                            disp = op.mem.disp - (1 << 32) if op.mem.disp & 0x80000000 else op.mem.disp
                            note(loc, off + disp + op.size)
                        elif mb == "esp" and d is not None and not op.mem.index and len(i.ops) == 2 and \
                                i.ops[1][0] == "reg" and m == "mov":
                            src = Program._ALIAS.get(i.ops[1][1], i.ops[1][1])
                            disp = op.mem.disp - (1 << 32) if op.mem.disp & 0x80000000 else op.mem.disp
                            if src in regs:
                                slots[d - disp] = regs[src]
                            else:
                                slots.pop(d - disp, None)
                rn, wn = self._regs_rw(ci)
                new = {}
                ops = i.ops
                if m == "mov" and len(ops) == 2 and ops[0][0] == "reg" and ops[0][1] in self._REGS:
                    if ops[1][0] == "reg" and ops[1][1] in regs:
                        new[ops[0][1]] = regs[ops[1][1]]
                    elif ops[1][0] == "mem" and not ops[1][1][2] and ops[1][1][0] is None:
                        base, disp = ops[1][1][1], ops[1][1][4]
                        disp = disp - (1 << 32) if disp & 0x80000000 else disp
                        k = None
                        if base == "esp" and d is not None:
                            k = disp - d - 4
                            if d - disp in slots:
                                new[ops[0][1]] = slots[d - disp]
                        elif base == "ebp" and fb is not None:
                            k = disp - fb - 4
                        if k is not None and k >= 0 and k % 4 == 0:
                            new[ops[0][1]] = (k // 4, 0)
                elif m == "lea" and len(ops) == 2 and ops[0][0] == "reg" and ops[1][0] == "mem":
                    _, base, index, _, disp, _ = ops[1][1]
                    disp = disp - (1 << 32) if disp & 0x80000000 else disp
                    if base in regs and not index:
                        loc, off = regs[base]
                        new[ops[0][1]] = (loc, off + disp)
                elif m in ("add", "sub") and len(ops) == 2 and ops[0][0] == "reg" and ops[0][1] in regs \
                        and ops[1][0] == "imm":
                    loc, off = regs[ops[0][1]]
                    imm = ops[1][1] - (1 << 32) if ops[1][1] & 0x80000000 else ops[1][1]
                    new[ops[0][1]] = (loc, off + (imm if m == "add" else -imm))
                # stack depth, pushes and pops
                if d is not None:
                    if m == "push":
                        d += 4
                        if ops and ops[0][0] == "reg" and ops[0][1] in regs:
                            slots[d] = regs[ops[0][1]]
                        else:
                            slots.pop(d, None)
                    elif m == "pop":
                        if ops and ops[0][0] == "reg" and d in slots:
                            new[ops[0][1]] = slots[d]
                        d -= 4
                    elif m in ("sub", "add") and i.op_str.startswith("esp,") and i.imms:
                        d += i.imms[0] if m == "sub" else -i.imms[0]
                    elif "esp" in wn and i.kind == "other":
                        d = None
                if m == "mov" and i.op_str == "ebp, esp":
                    fb = d
                elif m == "leave" or (m == "mov" and i.op_str == "esp, ebp"):
                    d = fb - 4 if (m == "leave" and fb is not None) else fb
                for r in wn:
                    if r in regs or r in new:
                        regs.pop(r, None)
                regs.update(new)
                if i.kind == "ret":
                    rets.append(regs.get("eax"))
                if i.kind in ("ret", "stop"):
                    break
                if i.kind == "call" or (i.kind == "jmp" and not (i.target is not None and view.internal_target(i.target))):
                    tail = i.kind == "jmp"
                    this_in = regs.get("ecx")
                    sub_this = i.target is not None and self.is_code(i.target) and \
                        (self.callee_writes(i.target, depth + 1) is not None) and \
                        self.__dict__.get("_ret_this", {}).get(i.target, False)
                    if tail:
                        rets.append(this_in if sub_this else None)
                    if i.target is not None and d is not None:
                        sub = self.callee_writes(i.target, depth + 1)
                        for loc2, ext2 in sub.items():
                            if isinstance(loc2, int):
                                key = d - 4 * loc2 - (4 if tail else 0)
                                src = slots.get(key)
                                if src is None and tail and key <= -4 and (-key - 4) % 4 == 0:
                                    src = ((-key - 4) // 4, 0)       # our own argument, passed on in place
                            else:
                                src = regs.get(loc2)
                            if src is not None:
                                note(src[0], src[1] + ext2)
                    if tail:
                        break
                    pop = self.callee_pop(i.target) if i.target is not None else None
                    if pop is None or d is None:
                        d = None
                        slots = {}
                    else:
                        d -= pop
                        slots = {k_: v_ for k_, v_ in slots.items() if k_ <= d}
                    for r in ("eax", "ecx", "edx"):
                        regs.pop(r, None)
                    if sub_this and this_in is not None:
                        regs["eax"] = this_in       # a base or member constructor returns its this
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, (frozenset(regs.items()), d, fb, frozenset(slots.items()))))
                elif i.kind == "jmp":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, (frozenset(regs.items()), d, fb, frozenset(slots.items()))))
                    elif i.target is None and i.mem is not None and i.mem[2]:
                        for t in view._table(i):
                            work.append((t, (frozenset(regs.items()), d, fb, frozenset(slots.items()))))
                    break
                a += i.size
                if a in states:
                    work.append((a, (frozenset(regs.items()), d, fb, frozenset(slots.items()))))
                    break
        cache[target] = out if steps < 4000 else {}
        rthis[target] = steps < 4000 and bool(rets) and all(x == ("ecx", 0) for x in rets)
        return cache[target]

    def callee_reads(self, target, depth=0):
        """(round 22, calleext/nofill/purecall) How far a function reads or writes through each pointer argument, with the
        escapes tracked: (extents, ret, writes, wother) or None when unknown (an SEH frame, a stack the scan loses, an
        untraceable jump). extents = {location: bytes, or None if the pointer escapes (stored to memory, indexed,
        advanced in a loop, held on one path only and used after the join, used in arithmetic, passed to an unknown
        callee, a negative offset, a frame slot holding it whose address is taken)}; a location missing from it is
        never dereferenced. Locations as callee_writes ('ecx'/'edx'/'eax' or a stack argument index). ret is the
        (location, offset) eax holds at every ret, or None. writes = {location: bytes written through it} for the
        locations that did not escape; wother: a write to memory other than the frame and those arguments. Unlike
        callee_writes this over-approximates: a byte outside [0, extent) is provably not accessed through that
        argument by this function or its callees."""
        cache = self.__dict__.setdefault("_creads", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or target not in self.funcs or depth > 5:
            return None
        cache[target] = None            # recursion guard (a recursive function: unknown)
        A = self._ALIAS
        body = (target, target + self.funcs[target][0])
        view = CodeView(self.read, target, body, self)
        ext = {}
        wr = {}                         # {location: bytes written through it} (escaped locations: see ext)
        rd = {}                         # (round 25, rdcap) {location: bytes READ through it}: write-only pointers read nothing
        wother = [False]                # a write to memory that is neither the frame nor through a tracked argument
        rets = []
        fail = [False]
        ESC = None

        GEN = ("#gen", 0)               # ebp written by this function as a general register (untracked)

        def note(loc, e):
            if loc in ("#gen", "#fa"):
                return
            if loc == "#p":
                esc(("#p", e))
                return
            if loc in ext and ext[loc] is ESC:
                return
            if e is ESC:
                ext[loc] = ESC
            else:
                ext[loc] = max(ext.get(loc, 0), e)

        def esc(v):
            if v is not None and v[0] == "#p":
                for l_ in v[1]:
                    esc((l_, 0))
            elif v is not None and v[0] not in ("#gen", "#fa"):
                ext[v[0]] = ESC

        def poison(*vs):
            """A register or slot that holds a tracked pointer on one path only: any later use of it escapes them."""
            locs = set()
            for v in vs:
                if v is None or v[0] in ("#gen", "#fa"):
                    continue
                locs |= set(v[1]) if v[0] == "#p" else {v[0]}
            return ("#p", frozenset(locs)) if locs else None

        # (gate1, rev1's review of argpop) a caller's argpop rule (below) lets a `ret N` callee's analysis speak only
        # for its N bytes of stack arguments: that holds only while the callee never addresses a slot past them (its
        # caller's locals, return address or own arguments: keys <= -4-N; argument j is key -4-4j). Such a callee is
        # unknown. (rev1's scan found none in the XBE whose access is real: the three hits are `_chkstk` frames whose
        # locals this scan keys wrongly, unknown either way.)
        pop_n = self.callee_pop(target) if "argbound" not in EQUIV_OFF else None
        init_slots = frozenset((-4 - 4 * j, (j, 0)) for j in range(32))
        init = (frozenset({"ecx": ("ecx", 0), "edx": ("edx", 0), "eax": ("eax", 0)}.items()), 0, None, init_slots)
        states = {}
        work = [(target, init)]
        steps = 0

        def meet(a, b):
            if a is None:
                return b
            ra, rb = dict(a[0]), dict(b[0])
            rg = {k: v for k, v in ra.items() if rb.get(k) == v}
            for k in set(ra) | set(rb):
                if ra.get(k) != rb.get(k):
                    pv = poison(ra.get(k), rb.get(k))
                    if pv is not None:
                        rg[k] = pv
            regs = frozenset(rg.items())
            if a[1] != b[1] or a[2] != b[2]:
                fail[0] = True
            sa, sb = dict(a[3]), dict(b[3])
            sg = {k: v for k, v in sa.items() if sb.get(k) == v}
            for k in set(sa) | set(sb):
                if sa.get(k) != sb.get(k):
                    pv = poison(sa.get(k), sb.get(k))
                    if pv is not None:
                        sg[k] = pv
            slots = frozenset(sg.items())
            return (regs, a[1], a[2], slots)

        def esc_window(slots, key0):
            """The address of a frame slot (`lea eax, [esp+8]`: a local passed by pointer, `f(&p)` with p = our
            argument) lets code read the slots around it: tracked pointers held there escape."""
            lo_ = max(0, key0 - 64) if key0 > 0 else key0 - 64     # (a local never spans our return address)
            for k_, v_ in list(slots.items()):
                if lo_ < k_ <= key0:
                    esc(v_)

        def o_lea_reg(ci_):
            return len(ci_.operands) == 2 and ci_.operands[0].type == cx.X86_OP_REG and \
                ci_.reg_name(ci_.operands[0].reg) in self._REGS

        def sdisp(x):
            return x - (1 << 32) if x & 0x80000000 else x

        while work and steps < 6000 and not fail[0]:
            a, st = work.pop()
            merged = meet(states.get(a), st)
            if states.get(a) == merged:
                continue
            states[a] = merged
            regs, d, fb, slots = dict(merged[0]), merged[1], merged[2], dict(merged[3])
            while steps < 6000 and not fail[0]:
                steps += 1
                i = view.decode(a)
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None) if i is not None else None
                if ci is None:
                    fail[0] = True
                    break
                m = ci.mnemonic
                try:
                    rr, ww = ci.regs_access()
                except Exception:   # noqa: BLE001
                    fail[0] = True
                    break
                rn = {A.get(ci.reg_name(x), ci.reg_name(x)) for x in rr}
                wn = {A.get(ci.reg_name(x), ci.reg_name(x)) for x in ww}
                ops = ci.operands
                modelled = set()            # tracked registers whose read here is modelled
                new = {}
                # memory operands: a tracked base is a dereference; a frame slot is a slot
                mem_slot = None             # (key, is_write) of a [esp+k]/[ebp+k] operand
                for op in ops:
                    if op.type != cx.X86_OP_MEM:
                        continue
                    mb = ci.reg_name(op.mem.base) if op.mem.base else None
                    mi = ci.reg_name(op.mem.index) if op.mem.index else None
                    disp = sdisp(op.mem.disp & 0xFFFFFFFF)
                    if mi in regs:
                        esc(regs[mi])       # an index: unknown offset
                    is_w = bool(op.access & capstone.CS_AC_WRITE) or m in X87_STORES
                    if is_w and m != "lea":
                        tr_ = regs.get(mb)
                        if mb == "esp" or (mb == "ebp" and fb is not None) or (tr_ is not None and tr_[0] == "#fa"):
                            pass            # the frame
                        elif tr_ is None or tr_[0] in ("#gen", "#p") or mi or m.startswith(("rep", "stos", "movs")):
                            wother[0] = True
                        elif sdisp(op.mem.disp & 0xFFFFFFFF) + tr_[1] < 0:
                            wother[0] = True
                    if mb in regs and regs[mb][0] in ("#gen", "#fa") and not (mb == "ebp" and fb is not None):
                        modelled.add(mb)    # ebp as a general register holding something untracked
                        if regs[mb][0] == "#fa":
                            esc_window(slots, regs[mb][1])      # a frame slot reached through its address
                    elif mb in regs and regs[mb][0] == "#p" and not (mb == "ebp" and fb is not None):
                        esc(regs[mb])
                        modelled.add(mb)
                        continue
                    elif mb in regs and not (mb == "ebp" and fb is not None):
                        loc, off = regs[mb]
                        modelled.add(mb)
                        if m == "lea":
                            if mi:
                                esc(regs[mb])
                            continue
                        if mi or off + disp < 0 or m.startswith(("rep", "stos", "movs", "lods", "scas", "cmps")):
                            esc(regs[mb])
                        else:
                            note(loc, off + disp + max(op.size, 1))
                            if op.access & capstone.CS_AC_WRITE or m in X87_STORES:
                                wr[loc] = max(wr.get(loc, 0), off + disp + max(op.size, 1))
                            if op.access & capstone.CS_AC_READ and m not in X87_STORES:
                                rd[loc] = max(rd.get(loc, 0), off + disp + max(op.size, 1))
                    elif mb == "esp" or (mb == "ebp" and fb is not None):
                        base = d if mb == "esp" else fb
                        if base is None:
                            fail[0] = True
                            break
                        if pop_n and base - disp <= -4 - pop_n:
                            fail[0] = True      # (argbound) a slot past our N bytes of arguments: see pop_n
                            break
                        if mi is None and m != "lea":
                            mem_slot = (base - disp, bool(op.access & capstone.CS_AC_WRITE) or m in X87_STORES,
                                        bool(op.access & capstone.CS_AC_READ) and m not in X87_STORES and m != "mov")
                        elif m == "lea" and o_lea_reg(ci):
                            # the address of a slot (an argument's or a local's): a frame address
                            new[ci.reg_name(ops[0].reg)] = ("#fa", base - disp)
                            esc_window(slots, base - disp)
                    elif mb == "ebp" and fb is None and "ebp" not in regs:
                        fail[0] = True      # a frame set up elsewhere (an SEH prolog helper), or the caller's ebp
                        break
                if fail[0]:
                    break
                o = [(x.type, ci.reg_name(x.reg) if x.type == cx.X86_OP_REG else None) for x in ops]
                if m == "mov" and len(ops) == 2 and o[0][0] == cx.X86_OP_REG and o[0][1] in self._REGS:
                    if o[1][0] == cx.X86_OP_REG and o[1][1] in regs:
                        new[o[0][1]] = regs[o[1][1]]
                        modelled.add(o[1][1])
                    elif mem_slot is not None and not mem_slot[1] and mem_slot[0] in slots:
                        new[o[0][1]] = slots[mem_slot[0]]
                elif m == "mov" and len(ops) == 2 and ops[0].type == cx.X86_OP_MEM and mem_slot is not None:
                    if o[1][0] == cx.X86_OP_REG and o[1][1] in regs:
                        slots[mem_slot[0]] = regs[o[1][1]]
                        modelled.add(o[1][1])
                    else:
                        slots.pop(mem_slot[0], None)
                elif mem_slot is not None and mem_slot[0] in slots and mem_slot[2] and not (
                        m in ("cmp", "test") or (m == "push" and not mem_slot[1])):
                    # a tracked slot read or changed by anything but a copy (`add [esp+8], 4`, `add eax, [esp+8]`)
                    esc(slots.pop(mem_slot[0]))
                elif mem_slot is not None and mem_slot[1]:
                    slots.pop(mem_slot[0], None)    # another write into the slot
                push_from = slots.get(mem_slot[0]) if m == "push" and mem_slot is not None and not mem_slot[1] else None
                if m == "lea" and len(ops) == 2 and o[0][0] == cx.X86_OP_REG:
                    mb = ci.reg_name(ops[1].mem.base) if ops[1].mem.base else None
                    if mb in regs and not ops[1].mem.index and not (mb == "ebp" and fb is not None) and \
                            regs[mb][0] not in ("#p", "#gen", "#fa"):
                        loc, off = regs[mb]
                        new[o[0][1]] = (loc, off + sdisp(ops[1].mem.disp & 0xFFFFFFFF))
                if m in ("add", "sub") and len(ops) == 2 and o[0][0] == cx.X86_OP_REG and o[0][1] in regs and \
                        ops[1].type == cx.X86_OP_IMM and regs[o[0][1]][0] not in ("#p", "#gen", "#fa"):
                    loc, off = regs[o[0][1]]
                    imm = sdisp(ops[1].imm & 0xFFFFFFFF)
                    new[o[0][1]] = (loc, off + (imm if m == "add" else -imm))
                    modelled.add(o[0][1])
                if m in ("cmp", "test"):
                    modelled |= rn
                if m == "push":
                    if o and o[0][0] == cx.X86_OP_REG and o[0][1] in regs:
                        modelled.add(o[0][1])
                if m in ("xor", "sub", "sbb") and len(ops) == 2 and o[0] == o[1] and o[0][0] == cx.X86_OP_REG:
                    modelled.add(o[0][1])   # xor eax, eax: a write
                if m == "mov" and len(ops) == 2 and o[0] == o[1]:
                    modelled.add(o[0][1])
                if m == "pop" and o and o[0][0] == cx.X86_OP_REG and o[0][1] in regs and \
                        A.get(o[0][1], o[0][1]) == "esp":
                    pass
                # any other read of a tracked register: the pointer escapes
                if i.kind not in ("call", "ret", "jmp", "jcc"):
                    for r in rn:
                        if r in regs and r not in modelled and r not in ("esp",) and \
                                not (r == "ebp" and fb is not None):
                            esc(regs[r])
                # stack depth
                if d is not None:
                    if m == "push":
                        d += 4
                        if o and o[0][0] == cx.X86_OP_REG and o[0][1] in regs:
                            slots[d] = regs[o[0][1]]
                        elif push_from is not None:
                            slots[d] = push_from        # push [esp+8]: an argument pointer passed on
                        else:
                            slots.pop(d, None)
                    elif m == "pop":
                        if o and o[0][0] == cx.X86_OP_REG:
                            if d in slots:
                                new[o[0][1]] = slots[d]
                        d -= 4
                    elif m in ("sub", "add") and len(ops) == 2 and o[0] == (cx.X86_OP_REG, "esp") and \
                            ops[1].type == cx.X86_OP_IMM:
                        d += ops[1].imm if m == "sub" else -ops[1].imm
                    elif "esp" in wn and i.kind == "other" and m not in ("mov",) or \
                            (m == "mov" and o and o[0] == (cx.X86_OP_REG, "esp") and ci.op_str != "esp, ebp"):
                        fail[0] = True
                        break
                if m == "mov" and ci.op_str == "ebp, esp":
                    fb = d
                    regs.pop("ebp", None)
                    new.pop("ebp", None)
                elif m == "leave" or (m == "mov" and ci.op_str == "esp, ebp"):
                    if fb is None:
                        fail[0] = True
                        break
                    d = fb - 4 if m == "leave" else fb
                    if m == "leave":
                        fb = None
                for r in wn:
                    if r in regs and r not in new:
                        regs.pop(r)
                regs.update(new)
                if "ebp" in wn and "ebp" not in new and not (m == "mov" and ci.op_str == "ebp, esp") and \
                        m not in ("pop", "leave"):
                    regs["ebp"] = GEN
                if m == "pop" and o and o[0] == (cx.X86_OP_REG, "ebp") and fb is not None and "ebp" not in new:
                    fb = None
                if i.kind == "ret":
                    rets.append(regs.get("eax"))
                    break
                if i.kind == "stop":
                    break
                if i.kind == "call" or (i.kind == "jmp" and not (i.target is not None and view.internal_target(i.target))):
                    tail = i.kind == "jmp"
                    if i.kind == "jmp" and i.target is None and i.mem is not None and i.mem[2]:
                        fail[0] = True      # a jump table we can't follow as a tail call
                        break
                    if d is None:
                        fail[0] = True
                        break
                    sub = self.callee_reads(i.target, depth + 1) if i.target is not None else None
                    passed = []             # (callee location, our tracked value)
                    for r in ("ecx", "edx", "eax"):
                        if r in regs:
                            passed.append((r, regs[r]))
                    # (x64eq, argpop) a known callee that ends `ret N` takes exactly N bytes of stack arguments: the words
                    # past them (our locals, our return address, our own incoming arguments) are not its parameters, so
                    # what its analysis says about its higher argument indices (an escape window of 16 words behind an
                    # argument whose address it takes) is not about them
                    npar = None
                    if sub is not None and not tail and i.target is not None and "argpop" not in EQUIV_OFF:
                        pop_ = self.callee_pop(i.target)
                        npar = pop_ // 4 if pop_ else None
                    for key, v in slots.items():
                        k_ = (d - key - (4 if tail else 0))
                        if npar is not None and k_ // 4 >= npar:
                            continue
                        if k_ >= 0 and k_ % 4 == 0 and k_ // 4 < 32 and (key > 0 or tail or sub is not None):
                            # (an unknown callee reads its own words: pushed in our frame, not our incoming
                            # arguments behind our return address, except through a tail jmp)
                            passed.append((k_ // 4, v))
                    for _, v in passed:
                        if v[0] == "#fa":
                            esc_window(slots, v[1])     # a callee given the address of our locals
                    if sub is None:
                        wother[0] = True
                        for _, v in passed:
                            esc(v)
                        # a stored copy of a pointer deeper in the frame can't be reached by the callee (not an
                        # argument), but we don't know how many words it takes: all of them escaped above
                        if not tail:
                            pop = self.callee_pop(i.target) if i.target is not None else None
                            if pop is None:
                                fail[0] = True
                                break
                    else:
                        sext, sret, swr, swo = sub
                        if swo:
                            wother[0] = True
                        for loc2 in swr:
                            v_ = dict(passed).get(loc2)
                            if v_ is None or v_[0] in ("#gen", "#p"):
                                wother[0] = True        # it writes through a pointer we did not get from our caller
                        for loc2, v in passed:
                            if loc2 in sext:
                                e2 = sext[loc2]
                                if e2 is ESC or v[0] in ("#p", "#gen", "#fa"):
                                    esc(v)
                                elif v[1] + e2 > 0:
                                    if v[1] < 0:
                                        esc(v)
                                    else:
                                        note(v[0], v[1] + e2)
                                        if swr.get(loc2):
                                            wr[v[0]] = max(wr.get(v[0], 0), v[1] + swr[loc2])
                                        srd_ = self.__dict__.get("_creads_rd", {}).get(i.target)
                                        r2_ = e2 if srd_ is None else srd_.get(loc2, 0)
                                        if r2_:
                                            rd[v[0]] = max(rd.get(v[0], 0), v[1] + r2_)
                    if tail:
                        if sub is not None and sub[1] is not None:
                            v = dict(passed).get(sub[1][0])
                            rets.append((v[0], v[1] + sub[1][1]) if v is not None and v[0] not in ("#p", "#gen", "#fa") else v)
                            if v is None:
                                pass
                        else:
                            rets.append(None)
                        break
                    pop = self.callee_pop(i.target) if i.target is not None else None
                    if pop is None:
                        fail[0] = True
                        break
                    d -= pop
                    slots = {k_: v_ for k_, v_ in slots.items() if k_ <= d}
                    for r in ("eax", "ecx", "edx"):
                        regs.pop(r, None)
                    if sub is not None and sub[1] is not None:
                        v = dict(passed).get(sub[1][0])
                        if v is not None:
                            regs["eax"] = (v[0], v[1] + sub[1][1]) if v[0] not in ("#p", "#gen", "#fa") else v
                    a += ci.size
                    continue
                st_ = (frozenset(regs.items()), d, fb, frozenset(slots.items()))
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, st_))
                    else:
                        fail[0] = True
                        break
                elif i.kind == "jmp":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, st_))
                    elif i.target is None and i.mem is not None and i.mem[2]:
                        for t in view._table(i):
                            work.append((t, st_))
                    else:
                        fail[0] = True
                    break
                a += ci.size
                if a in states:
                    work.append((a, (frozenset(regs.items()), d, fb, frozenset(slots.items()))))
                    break
        if fail[0] or work or steps >= 6000:
            cache[target] = None
            return None
        ret = rets[0] if rets and all(r == rets[0] for r in rets) else None
        if ret is not None and ret[0] in ("#p", "#gen", "#fa"):
            ret = None
        if rets and ret is None:
            for r in rets:
                esc(r)
        cache[target] = (ext, ret, {k_: v_ for k_, v_ in wr.items() if k_ in ext and ext[k_] is not None}, wother[0])
        self.__dict__.setdefault("_creads_rd", {})[target] = {k_: v_ for k_, v_ in rd.items() if k_ in ext and ext[k_] is not None}
        return cache[target]

    def callee_rd(self, target):
        """(round 25, rdcap) {location: bytes read through the pointer} of a function callee_reads understands (a location
        missing from it is never read: written only, or not dereferenced), else None."""
        if self.callee_reads(target) is None:
            return None
        return self.__dict__.get("_creads_rd", {}).get(target)

    def callee_pure(self, target, depth=0):
        """(round 21, vptrkeep) Does a function write no memory outside its own frame? Straight scan of its body: every
        instruction whose destination operand is memory must address the frame (`[esp+..]`, `[ebp-..]`), no string
        write, no indirect call or jump; direct calls and jumps must be pure functions themselves (depth 3). Used only
        to prove that a stubbed call cannot have changed a word of the caller's objects."""
        cache = self.__dict__.setdefault("_cpure", {})
        if target in cache:
            return cache[target]
        if depth > 3 or not self.is_code(target) or target not in self.funcs:
            return False
        cache[target] = False           # (recursion)
        ok = True
        end = target + self.funcs[target][0]
        for ci in self.md.disasm(self.read(target, end - target), target):
            m = ci.mnemonic
            if m.startswith(("rep", "stos", "movs", "ins", "outs")) or m in ("fxsave", "enter", "xchg", "cmpxchg", "xadd"):
                ok = False
                break
            if m in ("call", "jmp"):
                if ci.operands and ci.operands[0].type == capstone.x86.X86_OP_IMM:
                    t = ci.operands[0].imm
                    if target <= t < end:
                        continue
                    if not self.callee_pure(t, depth + 1):
                        ok = False
                        break
                    continue
                ok = False
                break
            if m in ("push", "pop", "ret", "nop", "lea", "cmp", "test") or m.startswith(("j", "ucomis", "fcom", "fld", "fucom", "fist")):
                # (pop [mem] writes memory: handled below by the operand scan; fist* writes: handled too)
                if not m.startswith("fist") and m not in ("pop",):
                    continue
            _, wr = ci.regs_access()
            for op in ci.operands:
                if op.type == capstone.x86.X86_OP_MEM and (op.access & capstone.CS_AC_WRITE):
                    base = ci.reg_name(op.mem.base) if op.mem.base else None
                    if base not in ("esp", "ebp") or op.mem.index:
                        ok = False
            if not ok:
                break
        cache[target] = ok
        return ok

    def returns_this(self, target):
        """Does the function return its incoming ecx in eax on every path (a constructor, `return *this`)?"""
        self.callee_writes(target)
        return self.__dict__.get("_ret_this", {}).get(target, False)

    def reg_inputs_all(self, target):
        """Every register (callee-saved ones included) a function reads before writing it."""
        self.reg_inputs(target)
        return self.__dict__.get("_reg_in_all", {}).get(target)

    def callee_stack_args(self, target, depth=0):
        """Number of stack argument words a function reads (its semantic arity), or None if unknown."""
        if "crtarity" not in EQUIV_OFF and target in CRT_ARITY:
            # (round 22, crtarity) CRT routines identified by hand (tools/platform_map.py IDENTIFIED) whose body the scan
            # can't follow (an SEH frame): their documented parameter count. `__RTDynamicCast(ptr, vfdelta, src, target,
            # isref)`: its arguments are pushed before the call that computes ptr (`push 0; push T; push S; push 0;
            # call [vt+0x10]; push eax; call __RTDynamicCast; add esp, 0x14`), and are its words, not the virtual's
            return CRT_ARITY[target]        # (not cached: EQUIV_OFF can change between checks in one process)
        cache = self.__dict__.setdefault("_nargs", {})
        if target in cache:
            return cache[target]
        if not self.is_code(target) or target not in self.funcs or depth > 3:
            return None
        cache[target] = None
        view = CodeView(self.read, target, (target, target + self.funcs[target][0]), self)
        best = 0
        ok = True
        prologue = view.prologue()
        work = [(target, 0, None, False, 0, frozenset())]       # (addr, esp depth, frame base, ebp is a general register)
        seen = set()
        steps = 0
        while work and steps < 3000 and ok:
            a, d, fb, gen, pend, wr = work.pop()
            while steps < 3000:
                if (a, d, fb, gen, pend, wr) in seen:
                    break
                seen.add((a, d, fb, gen, pend, wr))
                steps += 1
                i = view.decode(a)
                if i is None:
                    ok = False
                    break
                if i.mem is not None:
                    base, disp = i.mem[1], i.mem[4]
                    disp = disp - (1 << 32) if disp & 0x80000000 else disp
                    if base == "esp":
                        if d is None:
                            ok = False
                            break
                        off = disp - d - 4
                    elif base == "ebp" and gen:
                        off = -1                # ebp holds something else (`lea ebp, [eax + ebx]`)
                    elif base == "ebp":
                        if fb is None:          # a frame set up elsewhere (e.g. an SEH prolog helper)
                            ok = False
                            break
                        off = disp - fb - 4
                    else:
                        off = -1
                    if off >= 0 and i.mnemonic == "lea":
                        ok = False              # an argument's address escapes (va_list style): unknown
                        break
                    if off >= 0:
                        best = max(best, off // 4 + max(1, (i.mem[5] or 4) // 4))
                m, ops = i.mnemonic, i.op_str
                if i.ops and i.ops[0] == ("reg", "ebp") and m not in ("push", "cmp", "test") and \
                        not (m == "mov" and ops == "ebp, esp") and not (m == "pop" and fb is None):
                    gen = m != "pop"
                if m == "push" and a not in prologue and not (
                        i.ops and i.ops[0][0] == "reg" and i.ops[0][1] in CALLEE_SAVED and i.ops[0][1] not in wr):
                    pend += 4               # (not a save of a callee-saved register the function hasn't touched)
                if i.ops and i.ops[0][0] == "reg" and i.ops[0][1] in CALLEE_SAVED and m not in ("push", "cmp", "test"):
                    wr = wr | {i.ops[0][1]}
                if d is not None:
                    if m == "push":
                        d += 4
                    elif m == "pop":
                        d -= 4
                    elif m in ("sub", "add") and ops.startswith("esp,") and i.imms:
                        d += i.imms[0] if m == "sub" else -i.imms[0]
                    elif m == "and" and ops.startswith("esp,"):
                        d = None
                if m == "mov" and ops == "ebp, esp":
                    fb = d
                elif m == "leave" or (m == "mov" and ops == "esp, ebp"):
                    d = fb
                    fb = None if m == "leave" else fb
                    if m == "leave" and d is not None:
                        d -= 4
                if i.kind in ("ret", "stop"):
                    break
                if i.kind == "call":
                    pop = self.callee_pop(i.target) if i.target is not None else None
                    if pop is None and i.target is None:
                        # an indirect call: with nothing pushed for it, it pops nothing; otherwise the
                        # caller's use of the pushed words afterwards tells
                        if pend == 0:
                            pop = 0
                        else:
                            pu = view.pending_use(a, pend // 4)
                            if pu is not None:
                                pop = 0 if pu[0] in ("caller", "reader") else 4 * pu[1]
                    pend = 0
                    if pop is None:
                        d = None
                    elif d is not None:
                        d -= pop
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, d, fb, gen, pend, wr))
                elif i.kind == "jmp":
                    if i.target is not None and view.internal_target(i.target):
                        a = i.target
                        continue
                    if i.target is not None and d == 0:
                        sub = self.callee_stack_args(i.target, depth + 1)
                        if sub is None:
                            ok = False
                        else:
                            best = max(best, sub)
                    elif i.target is None and i.mem is not None and i.mem[2]:
                        for t in view._table(i):
                            work.append((t, d, fb, gen, pend, wr))
                    break
                a += i.size
        cache[target] = best if ok and steps < 3000 and not work else None
        return cache[target]

    def vslot_writes(self, disp, pop):
        """(round 12, vext) What the functions in vtable slot `disp` that pop `pop` bytes write through each
        stack argument: {argument index: sorted [bytes written, one per implementation that writes]}."""
        cache = self.__dict__.setdefault("_vsw", {})
        if (disp, pop) in cache:
            return cache[(disp, pop)]
        out = {}
        if disp % 4 == 0 and 0 <= disp < 0x1000:
            for t in sorted({sl[disp // 4] for sl in self.vt_slots if disp // 4 < len(sl)}):
                if not self.is_code(t) or self.callee_pop(t) != pop:
                    continue
                for loc, w in (self.callee_writes(t) or {}).items():
                    if isinstance(loc, int) and w:
                        out.setdefault(loc, []).append(w)
        cache[(disp, pop)] = out = {j: sorted(ws) for j, ws in out.items()}
        return out

    def static_fret(self, target, depth=0):
        """(round 28, x87conv) Does the original function return a float in st(0)? Every path from its entry is
        followed with the x87 stack depth tracked (its own x87 arguments first); at a call the depth goes down by the
        callee's x87 arguments and up by one when the code after the call takes a float result (`float_ret_after`
        at that site; at a pass-through call, `call g; ret`, whose answer depends on the caller's own return, by g's
        own answer). A `ret` reached at depth 1 says True, at depth 0 False. None when any path can't be followed
        (an unknown pass-through, an indirect jump, a read below the tracked stack) or two paths disagree."""
        cache = self.__dict__.setdefault("_sfret", {})
        busy = self.__dict__.setdefault("_sfret_busy", set())
        if target in cache:
            return cache[target]
        if target in busy or not self.is_code(target) or target not in self.funcs or depth > 3:
            return None         # (recursion, or too deep: no answer, and none kept)
        size = self.funcs[target][0]
        view = CodeView(self.read, target, (target, target + size), self)
        try:
            view.build(limit=4000)
        except Exception:   # noqa: BLE001 - unreadable code: no answer
            cache[target] = None
            return None
        busy.add(target)
        try:
            r_ = self._static_fret_walk(target, size, view, depth)
        finally:
            busy.discard(target)
        if r_ is not None or depth == 0:
            cache[target] = r_  # (a None found below the top may be a depth or recursion limit's: not kept)
        return r_

    def _static_fret_walk(self, target, size, view, depth):
        res = set()
        seen = set()
        work = [(target, self.x87_args(target))]
        steps = 0
        while work and steps < 8000 and None not in res and len(res) < 2:
            a, d = work.pop()
            while (a, d) not in seen and steps < 8000:
                seen.add((a, d))
                steps += 1
                i = view.decode(a)
                if i is None:
                    res.add(None)
                    break
                req, delta = i.x87
                if req > d:
                    res.add(None)
                    break
                d += delta
                if not 0 <= d <= 8:
                    res.add(None)
                    break
                if i.kind == "ret":
                    res.add(True if d == 1 else False if d == 0 else None)
                    break
                if i.kind == "call":
                    if i.target in IGNORED_CALLS:
                        a += i.size
                        continue
                    if i.target is not None and self.noreturn(i.target):
                        break
                    n_ = min(self.x87_args(i.target), d) if i.target is not None else 0
                    if n_:
                        # its x87 arguments are consumed and its result takes their place (`__CIasin`), unless its own
                        # code says it returns none (`__ftol2`: eax)
                        d -= n_
                        r_ = self.callee_fret(i.target, depth + 1)
                        d += 0 if r_ is False else 1
                    else:
                        f0 = view.float_ret_after(a, False, d)
                        f1 = view.float_ret_after(a, True, d)
                        if f0 != f1:
                            f0 = self.callee_fret(i.target, depth + 1) if i.target is not None else None
                            if f0 is None and self.eax_read_after(view, a):
                                f0 = False      # (`call [edx+0x24]; cmp eax, 4`: an integer result)
                            if f0 is None:
                                res.add(None)
                                break
                        d += 1 if f0 else 0
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is None:
                        res.add(None)
                        break
                    work.append((i.target, d))
                elif i.kind == "jmp":
                    if i.target is not None and target <= i.target < target + size:
                        a = i.target
                        continue
                    if i.target is None and a in view.tables:
                        work.extend((t_, d) for t_ in view.tables[a])
                        break
                    if i.target is not None and i.target in self.funcs and d == self.x87_args(i.target) <= 1:
                        r_ = self.callee_fret(i.target, depth + 1)     # a tail jump: the target's result is ours
                        res.add(r_)
                        break
                    res.add(None)
                    break
                elif i.kind == "stop":
                    break           # (int3, a call that never returns: no ret on this path)
                a += i.size
        if steps >= 8000 or work and None not in res and len(res) < 2:
            res.add(None)
        return res.pop() if len(res) == 1 else None

    def eax_read_after(self, view, site):
        """(round 28, x87conv) Does the code right after the call at `site` read eax before writing it (the callee's
        result is an integer: `call [edx+0x24]; cmp eax, 4`)? Straight-line code only, up to ten instructions."""
        i0 = view.decode(site)
        if i0 is None:
            return False
        a = site + i0.size
        for _ in range(10):
            ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
            i = view.decode(a)
            if ci is None or i is None:
                return False
            rn, wn = self._regs_rw(ci)
            if "eax" in rn:
                return True
            if "eax" in wn or i.kind != "other":
                return False
            a += ci.size
        return False

    def callee_fret(self, target, depth=0):
        """(round 28, x87conv) Does the original function return a float in st(0)? Its own code says it first
        (static_fret), then its direct callers (one that pops or uses st(0) right after the call: True; callers that
        don't: False). The callers come second: their scan starts from an empty x87 stack, so a value a caller keeps
        across the call (`fld [esi+0x6c]; push ...; call Reset; fstp [esi+0x6c]` in 0x001050d0) reads as a result."""
        cache = self.__dict__.setdefault("_cfret", {})
        if target in cache:
            return cache[target]
        r_ = self.static_fret(target, depth)
        if r_ is None:
            used, n = self.callers_use_return(target)
            r_ = (used == "st0") if n else None
        if depth == 0 or r_ is not None:
            cache[target] = r_      # (a deeper None may be the recursion guard's: not kept)
        return r_

    def vslot_fret(self, disp, pop):
        """(round 28, x87conv) The x87 return of the functions in vtable slot `disp` that pop `pop` bytes: True/False
        when every one whose code answers (static_fret) agrees, None otherwise."""
        cache = self.__dict__.setdefault("_vsfret", {})
        if (disp, pop) in cache:
            return cache[(disp, pop)]
        out = set()
        if disp % 4 == 0 and 0 <= disp < 0x1000:
            for t in sorted({sl[disp // 4] for sl in self.vt_slots if disp // 4 < len(sl)}):
                if not self.is_code(t) or self.callee_pop(t) != pop:
                    continue
                r_ = self.callee_fret(t)
                if r_ is not None:
                    out.add(r_)
        cache[(disp, pop)] = out.pop() if len(out) == 1 else None
        return cache[(disp, pop)]

    def x87_args(self, target, depth=0):
        """(round 11, x87args) x87 registers a callee takes as arguments: what its first instructions read below
        the stack it found (`__CIpow`: `fxch st(1); fstp qword [esp]; fst qword [esp+8]` takes st0 and st1 and
        leaves its result in their place). 0 for ordinary callees."""
        cache = self.__dict__.setdefault("_x87a", {})
        if "cintrin" in EQUIV_OFF:      # (the switch changes the answer: its own cache, for a regress run that flips it)
            cache = self.__dict__.setdefault("_x87a_nocintrin", {})
        if target in cache:
            return cache[target]
        cache[target] = 0
        if not self.is_code(target) or depth > 3:
            return 0
        view = CodeView(self.read, target, None, self)
        a, d, need = target, 0, 0
        for _ in range(24):
            i = view.decode(a)
            if i is None:
                break
            if i.kind == "jmp" and i.target is not None:
                if a == target:
                    cache[target] = self.x87_args(i.target, depth + 1)
                    return cache[target]
                nm_ = self.funcs.get(i.target, (0, ""))[1]
                if nm_ in ("__cintrindisp1", "__cintrindisp2") and "cintrin" not in EQUIV_OFF:
                    # (round 20, cintrin) `__CIfmod`: `mov edx, <descriptor>; jmp __cintrindisp2`. The dispatcher saves
                    # st0 (and st1) below its first branch, where the scan stops: one or two x87 arguments
                    cache[target] = need = int(nm_[-1])
                    return need
                a = i.target
                continue
            if i.kind != "other":
                break
            req, delta = i.x87
            need = max(need, req - d)
            d += delta
            a += i.size
        cache[target] = min(need, 3)
        return cache[target]

    def fret_wide(self, target, depth=0):
        """(round 24, fretwide) Can the float a callee leaves in st0 carry bits beyond a float's 24? False only when
        every `ret` it reaches is preceded (going back over non-x87 instructions, `fstp st(1)` and `fxch`) by a
        load that is exact as a float: `fld dword [m]`, `fldz`, `fld1` (a getter, `return m_x;`). Arithmetic, a
        double or extended load, an integer load, a call or anything the scan can't follow counts as wide."""
        cache = self.__dict__.setdefault("_fwide", {})
        if target in cache:
            return cache[target]
        cache[target] = True
        if not self.is_code(target) or target not in self.funcs or depth > 3:
            return True
        size = self.funcs[target][0]
        view = CodeView(self.read, target, (target, target + size), self)
        try:
            view.build(limit=4000)
        except Exception:   # noqa: BLE001 - unreadable code: wide (the strict answer)
            return True
        addrs = sorted(view.insns)
        if not addrs:
            return True
        pos = {a: j for j, a in enumerate(addrs)}
        joins = {i.target for i in view.insns.values() if i.kind in ("jcc", "jmp") and i.target is not None}
        for tg_ in view.tables.values():
            joins.update(tg_)
        wide = False
        rets = 0
        for a in addrs:
            i = view.insns[a]
            if i.kind == "jmp" and i.target is not None and not (target <= i.target < target + size):
                rets += 1
                if self.fret_wide(i.target, depth + 1):     # a tail jump: the target's result is ours
                    wide = True
                    break
                continue
            if i.kind != "ret":
                continue
            rets += 1
            exact = False
            j = pos[a] - 1
            while j >= 0:
                if addrs[j + 1] in joins:
                    break               # another path joins between the load and the ret: not followed (wide)
                p = view.insns[addrs[j]]
                if p.addr + p.size != addrs[j + 1]:
                    break               # no fall-through into the next instruction
                if p.kind in ("call", "jmp", "ret", "stop"):
                    break
                mn = p.mnemonic
                if not mn.startswith("f") or mn in ("fxch", "fnstsw", "fstsw", "fnstcw", "fldcw", "fwait",
                                                    "fcom", "fucom", "fst", "fist", "fnclex", "ftst"):
                    j -= 1
                    continue
                if mn == "fstp" and p.regs == ["st(1)"]:
                    j -= 1
                    continue
                if mn == "fld" and p.mem is not None and p.mem[5] == 4:
                    exact = True
                elif mn in ("fldz", "fld1"):
                    exact = True
                break
            if not exact:
                wide = True
                break
        cache[target] = wide or rets == 0
        return cache[target]

    def returns_arg0(self, target):
        """(round 24, retarg) Does the function return its first stack argument in eax on every path (`Vec3 *F(Vec3
        *out, ...) { ...; return out; }`: `mov eax, [esp+4]; ...; ret`)? Paths are followed with esp tracked over
        push/pop/sub/add esp, an ebp frame (`mov ebp, esp` ... `leave`) and calls (a direct callee pops what its `ret N`
        says; after an indirect one esp is unknown); a copy of the argument in a register counts, and callee-saved
        registers keep it across calls. Anything else (an esp change the scan can't follow, an indirect jump, more than
        3000 states) answers False."""
        cache = self.__dict__.setdefault("_retarg0", {})
        if target in cache:
            return cache[target]
        cache[target] = False
        if not self.is_code(target) or target not in self.funcs:
            return False
        lo, hi = target, target + self.funcs[target][0]
        view = CodeView(self.read, target, (lo, hi), self)
        # state: (addr, esp depth below the return address or None, ebp's depth or None, registers holding argument 0)
        work, seen, steps, rets = [(target, 0, None, frozenset())], set(), 0, 0
        while work:
            a, d, e, held = work.pop()
            while True:
                if (a, d, e, held) in seen:
                    break
                seen.add((a, d, e, held))
                steps += 1
                if steps > 3000 or not (lo <= a < hi):
                    return False
                i = view.decode(a)
                if i is None or i.kind == "stop":
                    return False
                if i.kind == "ret":
                    if "eax" not in held:
                        return False
                    rets += 1
                    break
                if i.kind == "jmp":
                    if i.target is None or not (lo <= i.target < hi):
                        return False
                    a = i.target
                    continue
                if i.kind == "jcc":
                    if i.target is None:
                        return False
                    work.append((i.target, d, e, held))
                    a += i.size
                    continue
                if i.kind == "call":
                    pop_ = self.callee_pop(i.target) if i.target is not None else None
                    d = d - pop_ if d is not None and pop_ is not None else None
                    held = frozenset(held - {"eax", "ecx", "edx"})
                    a += i.size
                    continue
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
                if ci is None:
                    return False
                rn, wn = self._regs_rw(ci)
                mn, ops = i.mnemonic, i.ops
                new = set(held)
                if mn == "push":
                    d = d + 4 if d is not None else None
                elif mn == "pop":
                    d = d - 4 if d is not None else None
                    if ops and ops[0] == ("reg", "ebp"):
                        e = None
                elif mn in ("sub", "add") and len(ops) == 2 and ops[0] == ("reg", "esp") and ops[1][0] == "imm":
                    if d is not None:
                        d += ops[1][1] if mn == "sub" else -ops[1][1]
                elif mn == "mov" and ops == [("reg", "ebp"), ("reg", "esp")]:
                    e = d
                elif mn == "mov" and ops == [("reg", "esp"), ("reg", "ebp")]:
                    d = e
                elif mn == "leave":
                    d = e - 4 if e is not None else None
                    e = None
                elif "esp" in wn or "ebp" in wn:
                    return False        # an esp or ebp change the scan does not follow
                dst = ops[0][1] if ops and ops[0][0] == "reg" else None
                for r_ in wn:
                    new.discard(r_)
                if ops and ops[0][0] == "mem" and (mn.startswith(("mov", "f")) or mn in (
                        "add", "sub", "and", "or", "xor", "inc", "dec", "neg", "not", "shl", "shr", "sar", "xchg")) \
                        and not mn.startswith(("fld", "fild", "fcom", "fucom", "fadd", "fsub", "fmul", "fdiv")):
                    m_ = ops[0][1]      # a store into the argument's own slot: it no longer holds the argument
                    if m_[2] is not None or (m_[1] == "esp" and (d is None or m_[4] <= d + 4 < m_[4] + max(m_[5], 4))) or \
                            (m_[1] == "ebp" and (e is None or m_[4] <= e + 4 < m_[4] + max(m_[5], 4))):
                        new.add("slot!")
                if mn == "mov" and dst in self._REGS and len(ops) == 2:
                    src_ = ops[1]
                    if "slot!" in held:
                        pass
                    elif src_[0] == "mem" and src_[1][2] is None and (
                            (src_[1][1] == "esp" and d is not None and src_[1][4] == d + 4) or
                            (src_[1][1] == "ebp" and e is not None and src_[1][4] == e + 4)):
                        new.add(dst)
                    elif src_[0] == "reg" and src_[1] in held:
                        new.add(dst)
                held = frozenset(new)
                a += i.size
        cache[target] = rets > 0
        return cache[target]

    def containing_func(self, va):
        """(entry, size) of the listed function whose body holds va, or None."""
        starts = self.__dict__.get("_starts")
        if starts is None:
            starts = self._starts = sorted(self.funcs)
        import bisect
        k = bisect.bisect_right(starts, va) - 1
        if k < 0:
            return None
        e = starts[k]
        return (e, self.funcs[e][0]) if va < e + self.funcs[e][0] else None

    def pending_at(self, entry, size, site, count_saves=False):
        """(round 11) The words pushed for calls but not yet taken at `site`, on every path from the entry of the
        function (entry, size) that holds it: a set of byte counts (None in it: unknown on some path). Pushes
        of untouched callee-saved registers and the prologue's are saves, not arguments; a call takes what its
        callee pops (unknown for an indirect call with words pending), `add esp` and `pop` release."""
        view = CodeView(self.read, entry, (entry, entry + size), self)
        prologue = view.prologue()
        out = set()
        work = [(entry, 0, frozenset())]
        seen = set()
        steps = 0
        while work and steps < 4000:
            a, pend, wr = work.pop()
            while steps < 4000:
                if (a, pend, wr) in seen:
                    break
                seen.add((a, pend, wr))
                steps += 1
                i = view.decode(a)
                if i is None:
                    out.add(None)
                    break
                if a == site:
                    out.add(pend)
                m, ops = i.mnemonic, i.op_str
                if pend is not None and (a not in prologue or (count_saves and m == "push" and i.ops and
                                                               i.ops[0][0] == "reg" and i.ops[0][1] in ("eax", "ecx", "edx"))):
                    if m == "push" and (count_saves or not (
                            i.ops and i.ops[0][0] == "reg" and i.ops[0][1] in CALLEE_SAVED and i.ops[0][1] not in wr)):
                        pend += 4       # (round 23, declarity: count_saves, an upper bound: `push esi` passing esi)
                    elif m == "pop" and pend:
                        pend -= 4
                    elif m == "add" and ops.startswith("esp,") and i.imms:
                        pend = max(0, pend - i.imms[0])
                    elif m == "sub" and ops.startswith("esp,") and i.imms:
                        pend += i.imms[0]           # (`sub esp, 8; fstp qword [esp]`: a double argument)
                    elif m == "leave" or (m == "mov" and ops == "esp, ebp"):
                        pend = 0
                    elif i.ops and i.ops[0] == ("reg", "esp") and m not in ("cmp", "test", "push", "pop"):
                        pend = None
                if i.ops and i.ops[0][0] == "reg" and i.ops[0][1] in CALLEE_SAVED and m not in ("push", "cmp", "test"):
                    wr = wr | {i.ops[0][1]}
                if i.kind in ("ret", "stop"):
                    break
                if i.kind == "call":
                    pop = self.callee_pop(i.target) if i.target is not None else (0 if pend == 0 else None)
                    if pend is not None:
                        pend = None if pop is None else max(0, pend - pop)
                    a += i.size
                    continue
                if i.kind == "jcc":
                    if i.target is not None and view.internal_target(i.target):
                        work.append((i.target, pend, wr))
                elif i.kind == "jmp":
                    if i.target is not None and view.internal_target(i.target):
                        a = i.target
                        continue
                    if i.target is None and i.mem is not None and i.mem[2]:
                        for t in view._table(i):
                            work.append((t, pend, wr))
                    break
                a += i.size
        if work:
            out.add(None)
        return out

    def ptr_call_pop(self, ea):
        """(round 11, ptrpop) How a callee reached through the fixed function pointer at `ea` (`call [ea]`)
        treats the stack, from the pointer's call sites across the image: "noargs" when some site passes it no
        words (nothing pending on any path: the pointer type takes no stack arguments, whatever its
        convention, so it pops nothing and pending words belong to a later call), "caller" when some site
        releases the words right after the call (`call [ea]; add esp, 8`: caller-cleaned, pops nothing).
        None when no site tells."""
        cache = self.__dict__.setdefault("_ptr_pop", {})
        if ea in cache:
            return cache[ea]
        res = None
        lo, hi = self.text
        data = self.__dict__.get("_text_bytes")
        if data is None:
            data = self._text_bytes = self.read(lo, hi - lo)
        pat = b"\xff\x15" + struct.pack("<I", ea)
        k = data.find(pat)
        n = 0
        while k >= 0 and n < 64 and res is None:
            site = lo + k
            n += 1
            f = self.containing_func(site)
            if f is not None:
                view = CodeView(self.read, f[0], (f[0], f[0] + f[1]), self)
                i = view.decode(site)
                if i is not None and i.kind == "call" and i.mem == (None, None, None, 1, ea, 4):
                    if view.immediate_cleanup(site):
                        res = "caller"
                    elif self.pending_at(f[0], f[1], site) == {0}:
                        res = "noargs"
            k = data.find(pat, k + 1)
        cache[ea] = res
        return res

    def call_sites(self, target):
        """Addresses of direct `call target` instructions in .text."""
        idx = self.__dict__.get("_sites")
        if idx is None:
            idx = defaultdict(list)
            lo, hi = self.text
            data = self.read(lo, hi - lo)
            k = data.find(b"\xe8")
            while k >= 0:
                if k + 5 <= len(data):
                    rel = struct.unpack_from("<i", data, k + 1)[0]
                    t = (lo + k + 5 + rel) & M32
                    if t in self.funcs:
                        idx[t].append(lo + k)
                k = data.find(b"\xe8", k + 1)
            self._sites = idx
        return idx.get(target, [])

    def global_writers(self, addr):
        """(round 21, wglobals) Functions (from the data inventory's xrefs) that store to the global at `addr` through its
        absolute address: a game global the scripts or other code change at run time (`tvm_SetSpawnDistanceOnCamera`)."""
        idx = self.__dict__.get("_gw_idx")
        if idx is None:
            idx = {}
            try:
                for it in json.load(open(os.path.join(ROOT, "config/data.json")))["items"]:
                    if it.get("size", 99) <= 8 and it.get("xrefs"):
                        idx[int(it["addr"], 16)] = [int(x, 16) for x in it["xrefs"]]
            except (OSError, ValueError, KeyError):
                pass
            self._gw_idx = idx
        cache = self.__dict__.setdefault("_gw_cache", {})
        if addr in cache:
            return cache[addr]
        out = []
        for f in idx.get(addr, ()):
            sz = self.funcs.get(f, (0,))[0]
            if not sz:
                continue
            for ci in self.md.disasm(self.read(f, sz), f):
                if not ci.operands or ci.operands[0].type != capstone.x86.X86_OP_MEM:
                    continue
                m_ = ci.operands[0].mem
                if m_.base or m_.index or m_.disp != addr:
                    continue
                mn = ci.mnemonic
                if (mn.startswith(("mov", "fst", "fist", "inc", "dec", "add", "sub", "and", "or", "xor", "neg", "not", "shl",
                                   "shr", "sar", "set", "xchg", "fnst", "cmpxchg", "stos")) and not mn.startswith("movs")
                        and not (len(ci.operands) == 1 and mn.startswith("mov"))) or (mn.startswith("movs") and len(ci.operands) == 2):
                    out.append(f)
                    break
        cache[addr] = out
        return out

    def callers_use_width(self, target):
        """(round 21, retwidth) 8 or 16 when every direct caller that reads the original's return value reads only `al` (or
        `ax`) of it (`test al, al`, `movzx ecx, al`, `cmp al, imm`), at least one does, and the function is not reached
        through a vtable; else 32. A bool/char/short function's caller never sees the upper bytes of eax: they are
        whatever the code left there (clang leaves the 0xffffff00 of a `setbe al`), not behaviour."""
        cache = self.__dict__.setdefault("_ruw", {})
        if target in cache:
            return cache[target]
        res = 32
        if target not in self.virtual_funcs:
            width, n = 0, 0
            for site in self.call_sites(target)[:40]:
                view = CodeView(self.read, site, None, self)
                first = view.decode(site)
                if first is None or first.kind != "call" or first.target != target:
                    continue
                n += 1
                a = site + 5
                for _ in range(10):
                    ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
                    if ci is None:
                        break
                    i = view.decode(a)
                    try:
                        r_, w_ = ci.regs_access()
                        rd = {ci.reg_name(x) for x in r_}
                    except Exception:   # noqa: BLE001
                        rd = set()
                    rn, wn = self._regs_rw(ci)
                    if "eax" in rn:
                        full = {"eax"} & rd
                        if full or not rd & {"al", "ax"}:
                            width = 32
                            n = -999
                        else:
                            width = max(width, 16 if "ax" in rd else 8)
                        break
                    if "eax" in wn or i.kind != "other":
                        break
                    a += ci.size
                if n < 0:
                    break
            if n > 0 and width:
                res = width
        cache[target] = res
        return res

    def callers_read_full_eax(self, target):
        """(round 26, sweep1, retwiden) Direct call sites of the original whose first use of the return value reads all
        of eax as a number (`cmp eax, 1`, `test eax, eax`, `mov [m], eax`, `add r, eax`): the function returns an int
        there, whatever its bool/char/short declaration says. A copy to another register, `push eax` (MSVC pushes a bool
        argument as all of eax) and a return straight to the caller's caller decide nothing. XboxSaveDrive::vfunc_11
        (crash1) and FUN_001b05a0 (cmp eax, 1) were declared narrow; clang leaves the upper bytes of eax undefined."""
        cache = self.__dict__.setdefault("_rfull", {})
        if target in cache:
            return cache[target]
        sites = []
        for site in self.call_sites(target)[:60]:
            a = site + 5
            for _ in range(12):
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
                if ci is None:
                    break
                mn = ci.mnemonic
                ops = [o_.strip() for o_ in ci.op_str.split(",")] if ci.op_str else []
                try:
                    r_, w_ = ci.regs_access()
                    rd = {ci.reg_name(x) for x in r_}
                    wr = {ci.reg_name(x) for x in w_}
                except Exception:   # noqa: BLE001
                    break
                if mn in ("xor", "sub", "sbb") and len(ops) == 2 and ops[0] == ops[1]:
                    rd = set()
                if mn in ("ret", "push", "call", "jmp", "xchg") or (mn.startswith("j") and not rd & {"eax", "ax", "al", "ah"}):
                    break
                if rd & {"al", "ah", "ax"} and "eax" not in rd:
                    break                       # a narrow read
                if "eax" in rd:
                    if mn == "mov" and len(ops) == 2 and ops[1] == "eax" and "[" not in ops[0]:
                        break                   # copied to another register: undecided
                    if mn in ("mov", "cmp", "test", "add", "sub", "and", "or", "xor", "imul", "adc", "sbb") and \
                            "eax" in ops and not ("[" in ops[0] and ops[0].startswith(("byte", "word"))):
                        sites.append(site)
                    break
                if wr & {"eax", "ax", "al", "ah"}:
                    break
                a += ci.size
        cache[target] = sites
        return sites

    def callers_use_return(self, target):
        """('eax'|'st0'|None, sites checked): does any direct caller consume the original's return value?"""
        uses_eax = uses_st0 = False
        n = 0
        for site in self.call_sites(target)[:40]:
            view = CodeView(self.read, site, None, self)
            first = view.decode(site)
            if first is None or first.kind != "call" or first.target != target:
                continue
            n += 1
            a = site + 5
            depth = 0
            for _ in range(10):
                ci = next(self.md.disasm(self.read(a, 16), a, 1), None)
                if ci is None:
                    break
                i = view.decode(a)
                req, delta = i.x87
                if req > depth:
                    uses_st0 = True
                    break
                depth += delta
                rn, wn = self._regs_rw(ci)
                if "eax" in rn:
                    uses_eax = True
                    break
                if "eax" in wn or i.kind != "other":
                    break
                a += ci.size
        return ("st0" if uses_st0 else "eax" if uses_eax else None), n


# ---------------------------------------------------------------------------------------------
# Instruction decoding and static analysis (shared by the original and our object).
UC_REGS = None


def _fast_uc(uc):
    """(integ5, D155a) Direct ctypes paths for the Machine's hot unicorn calls, the same values as the binding's own:
    reg_read of a plain register (the binding's default class, a zeroed uint64 the library fills) and mem_read (a
    fresh buffer of SIZE bytes) skip the binding's per-call class selection and generic argument building. Other
    registers (MSR, MMR, x87, vector) and any `aux` go to the binding's method. A plain register's value is kept while
    the CPU stands still: the cache empties on every reg_write, at the entry of every hook call and around emu_start
    (registers change only there). EQUIV_OFF=fastuc: the binding's own methods."""
    if "fastuc" in EQUIV_OFF:
        return uc
    import ctypes
    from unicorn.unicorn_py3 import unicorn as ub_
    from unicorn.unicorn_py3.arch.intel import UcIntel
    from unicorn import x86_const as u_
    if uc._select_reg_class(u_.UC_X86_REG_EAX) is not ub_.Uc._DEFAULT_REGTYPE or \
            uc._select_reg_class(UcIntel.REG_RANGE_FP[0]) is ub_.Uc._DEFAULT_REGTYPE:
        return uc       # (a binding whose register classes differ from the one this was written against: its own)
    special = frozenset(UcIntel.REG_RANGE_MSR) | frozenset(UcIntel.REG_RANGE_MMR) | frozenset(UcIntel.REG_RANGE_FP) | \
        frozenset(UcIntel.REG_RANGE_XMM) | frozenset(UcIntel.REG_RANGE_YMM) | frozenset(UcIntel.REG_RANGE_ZMM)
    lib, h, u64, byref, ok = ub_.uclib, uc._uch, ub_.Uc._DEFAULT_REGTYPE, ctypes.byref, ub_.uc.UC_ERR_OK
    sbuf, UcError_ = ctypes.create_string_buffer, ub_.UcError
    reg_read0, mem_read0 = uc.reg_read, uc.mem_read

    reg_write0, hook_add0, emu_start0 = uc.reg_write, uc.hook_add, uc.emu_start
    cache = {}      # plain register -> value, while the CPU stands still (inside one hook call, or between runs)

    def reg_read(reg_id, aux=None):
        if aux is not None or reg_id in special:
            return reg_read0(reg_id, aux)
        v_ = cache.get(reg_id)
        if v_ is not None:
            return v_
        v = u64()
        st = lib.uc_reg_read(h, reg_id, byref(v))
        if st != ok:
            raise UcError_(st, reg_id)
        cache[reg_id] = v_ = v.value
        return v_

    def reg_write(reg_id, value):
        cache.clear()       # (any register: eax, ax and al alias; EFLAGS and the x87 words too)
        return reg_write0(reg_id, value)

    from unicorn import unicorn_const as uconst_
    cfuncs = {uconst_.UC_HOOK_CODE: ub_.HOOK_CODE_CFUNC, uconst_.UC_HOOK_MEM_WRITE: ub_.HOOK_MEM_ACCESS_CFUNC,
              uconst_.UC_HOOK_MEM_UNMAPPED: ub_.HOOK_MEM_INVALID_CFUNC, uconst_.UC_HOOK_INTR: ub_.HOOK_INTR_CFUNC}
    keep = uc.__dict__.setdefault("_fast_hooks", [])     # (the native callbacks live as long as the engine)

    def hook_add(htype, callback, user_data=None, begin=1, end=0, *a):
        ft_ = cfuncs.get(htype)
        if ft_ is None or a:
            def cb_(*args):
                cache.clear()
                return callback(*args)
            return hook_add0(htype, cb_, user_data, begin, end, *a)

        # the binding's own callback wrapper (uccallback + the per-type adapter) in one frame: the callback gets
        # (uc, *the native arguments without the handle and key*, user_data); an exception is kept for emu_start to
        # raise and stops the emulation, as the binding does (a mem-invalid hook then returns false)
        def native(handle, *args):
            cache.clear()   # the CPU ran since the last hook: every register may have changed
            try:
                return callback(uc, *args[:-1], user_data)
            except BaseException as e:      # noqa: BLE001
                if uc._hook_exception is None:
                    uc._hook_exception = e
                uc.emu_stop()
        fp_ = ctypes.cast(ft_(native), ft_)
        hh_ = ub_.uc_hook_h()
        st = lib.uc_hook_add(h, ctypes.byref(hh_), htype, fp_, ctypes.cast(0, ctypes.c_void_p),
                             ctypes.c_uint64(begin), ctypes.c_uint64(end))
        if st != ok:
            raise UcError_(st)
        keep.append(fp_)
        return hh_.value

    def emu_start(*a, **k):
        cache.clear()
        try:
            return emu_start0(*a, **k)
        finally:
            cache.clear()

    def mem_read(address, size):
        data = sbuf(size)
        st = lib.uc_mem_read(h, address, data, size)
        if st != ok:
            raise UcError_(st, address, size)
        return bytearray(data)
    uc.reg_read, uc.mem_read, uc.reg_write, uc.hook_add, uc.emu_start = reg_read, mem_read, reg_write, hook_add, emu_start

    # (rev5) every other binding call that changes or bulk-reads the CPU state empties the cache first: none is used
    # today, so a first use can't read registers the cache kept from before it
    def clearing(f_):
        def g_(*a, **k):
            cache.clear()
            try:
                return f_(*a, **k)
            finally:
                cache.clear()
        return g_
    for nm_ in ("context_restore", "context_update", "reg_write_batch", "reg_read_batch", "ctl_remove_cache",
                "ctl_flush_tb", "ctl_request_cache"):
        if hasattr(uc, nm_):
            setattr(uc, nm_, clearing(getattr(uc, nm_)))
    return uc


def _uc_regs():
    global UC_REGS
    if UC_REGS is None:
        from unicorn import x86_const as u
        UC_REGS = {n: getattr(u, "UC_X86_REG_" + n.upper()) for n in (
            "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp", "eip", "ax", "bx", "cx", "dx", "si", "di",
            "al", "bl", "cl", "dl", "ah", "bh", "ch", "dh")}
    return UC_REGS


# Capstone spells clang's x87 compare-and-pop forms (DF E8+i / DF F0+i) `fucompi`/`fcompi`; the rest of this file
# knows them by their Intel names (round 18, found by nf1)
MNEMONIC_ALIASES = {"fucompi": "fucomip", "fcompi": "fcomip"}


class Insn:
    __slots__ = ("addr", "size", "mnemonic", "op_str", "kind", "target", "mem", "regs", "imms",
                 "ret_imm", "x87", "is_fpu_store", "ops")

    def __init__(self, ci, md):
        self.addr, self.size, self.op_str = ci.address, ci.size, ci.op_str
        self.mnemonic = MNEMONIC_ALIASES.get(ci.mnemonic, ci.mnemonic)
        self.target = None
        self.mem = None       # (seg, base, index, scale, disp, size)
        self.regs = []
        self.imms = []
        self.ops = []
        self.ret_imm = 0
        for op in ci.operands:
            if op.type == cx.X86_OP_REG:
                self.regs.append(ci.reg_name(op.reg))
                self.ops.append(("reg", ci.reg_name(op.reg)))
            elif op.type == cx.X86_OP_IMM:
                self.imms.append(op.imm & M32)
                self.ops.append(("imm", op.imm & M32))
            elif op.type == cx.X86_OP_MEM:
                m = op.mem
                self.mem = (ci.reg_name(m.segment) if m.segment else None,
                            ci.reg_name(m.base) if m.base else None,
                            ci.reg_name(m.index) if m.index else None, m.scale, m.disp & M32, op.size)
                self.ops.append(("mem", self.mem))
        mn = self.mnemonic
        if mn == "call":
            self.kind = "call"
        elif mn == "jmp" or mn == "ljmp":
            self.kind = "jmp"
        elif mn.startswith("j") or mn.startswith("loop") or mn in ("jecxz", "jcxz"):
            self.kind = "jcc"
        elif mn in ("ret", "retn", "retf"):
            self.kind = "ret"
            self.ret_imm = self.imms[0] if self.imms else 0
        elif mn in ("int3", "hlt", "ud2", "int"):
            self.kind = "stop"
        else:
            self.kind = "other"
        if self.kind in ("call", "jmp", "jcc") and self.imms and not self.mem and not self.regs:
            self.target = self.imms[0]
        self.x87 = x87_effect(self)
        self.is_fpu_store = mn in ("fst", "fstp")


def _st_index(name):
    m = re.match(r"st\((\d)\)", name or "")
    return int(m.group(1)) if m else None


def x87_effect(insn):
    """(required stack depth, depth delta) for x87 instructions; (0, 0) otherwise."""
    m = insn.mnemonic
    if not m.startswith("f"):
        return (0, 0)
    sts = [_st_index(r) for r in insn.regs if _st_index(r) is not None]
    hi = max(sts) + 1 if sts else 0
    has_mem = insn.mem is not None
    if m in ("fld", "fild", "fbld"):
        return (hi, 1)
    if m in ("fld1", "fldz", "fldpi", "fldl2e", "fldl2t", "fldlg2", "fldln2"):
        return (0, 1)
    if m in ("fst", "fist"):
        return (max(1, hi), 0)
    if m in ("fstp", "fistp", "fbstp", "fisttp"):
        return (max(1, hi), -1)
    if m in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
        return (1 if has_mem else max(1, hi), 0)
    if m in ("faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
        return (max(2, hi), -1)
    if m in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr", "ficom"):
        return (1, 0)
    if m in ("fcom", "fucom"):
        return (max(1, hi), 0) if not has_mem else (1, 0)
    if m in ("fcomp", "fucomp", "ficomp"):
        return ((max(1, hi), -1) if not has_mem else (1, -1))
    if m in ("fcompp", "fucompp"):
        return (2, -2)
    if m in ("fcomi", "fucomi"):
        return (max(1, hi), 0)
    if m in ("fcomip", "fucomip"):
        return (max(1, hi), -1)
    if m == "fxch":
        return (max(2, hi), 0)
    if m in ("fchs", "fabs", "fsqrt", "frndint", "fsin", "fcos", "ftst", "fxam", "f2xm1"):
        return (1, 0)
    if m in ("fprem", "fprem1", "fscale"):
        return (2, 0)
    if m in ("fpatan", "fyl2x", "fyl2xp1"):
        return (2, -1)
    if m in ("fsincos", "fptan", "fxtract"):
        return (1, 1)
    if m.startswith("fcmov"):
        return (max(1, hi), 0)
    return (0, 0)


class CodeView:
    """Recursive-descent view of one function's code, from a byte reader at real addresses."""

    def __init__(self, read, entry, body, prog, is_ours=False):
        self.read = read
        self.entry = entry
        self.body = body          # (lo, hi) of the function body, or None
        self.prog = prog
        self.is_ours = is_ours
        self.native = False       # (round 18) ours is clang's -O0 object (native mode)
        self.insns = {}
        self.extra_starts = set()  # function starts functions.csv misses (named by our source)
        self.jcc = []             # conditional branch addresses
        self.setcc = []           # setcc addresses (branch-free conditions count for coverage too)
        self.tables = {}          # indirect jmp addr -> [targets]
        self.table_bound = {}     # (round 15) indirect jmp addr -> number of case indices
        self.table_ranges = []    # (lo, hi) of jump tables (data inside the body)
        self._dec = {}
        self._fret = {}

    def decode(self, addr):
        i = self._dec.get(addr)
        if i is None:
            code = self.read(addr, 16)
            ci = next(self.prog.md.disasm(code, addr, 1), None)
            if ci is None:
                return None
            i = self._dec[addr] = Insn(ci, self.prog.md)
        return i

    def eax_rw(self, addr):
        """(reads eax/ax/al/ah, bits written to eax: 0, 8, 16 or 32) for one instruction."""
        c = self.__dict__.setdefault("_eaxrw", {})
        if addr not in c:
            ci = next(self.prog.md.disasm(self.read(addr, 16), addr, 1), None)
            rd, wr = False, 0
            if ci is not None:
                try:
                    r, w = ci.regs_access()
                except Exception:
                    r, w = [], []
                rn = {ci.reg_name(x) for x in r}
                wn = {ci.reg_name(x) for x in w}
                ops = ci.op_str.split(", ")
                if ci.mnemonic in ("xor", "sub", "sbb") and len(ops) == 2 and ops[0] == ops[1]:
                    rn.discard(ops[0])
                rd = bool(rn & {"eax", "ax", "al", "ah"})
                wr = 32 if "eax" in wn else 16 if "ax" in wn else 8 if wn & {"al", "ah"} else 0
                if ci.mnemonic in ("call", "ret"):
                    wr = 0
            c[addr] = (rd, wr)
        return c[addr]

    def eax_base_only(self, addr):
        """(round 8) The instruction reads eax only as the base or index of a memory operand (`cmp [eax +
        0x221c], ebx`): it dereferences the value without using it as a value."""
        i = self.decode(addr)
        if i is None or i.mem is None or not (i.mem[1] == "eax" or i.mem[2] == "eax"):
            return False
        fam = ("eax", "ax", "al", "ah")
        for k, op in enumerate(i.ops):
            if op[0] == "reg" and op[1] in fam:
                if k > 0 or i.mnemonic not in ("mov", "movzx", "movsx", "lea", "pop") and \
                        not i.mnemonic.startswith("set"):
                    return False
        ci = next(self.prog.md.disasm(self.read(addr, 16), addr, 1), None)
        try:
            r, _ = ci.regs_access()
        except Exception:
            return False
        explicit = {ci.reg_name(x) for op in ci.operands if op.type == cx.X86_OP_REG for x in (op.reg,)} | \
            {ci.reg_name(x) for op in ci.operands if op.type == cx.X86_OP_MEM for x in (op.mem.base, op.mem.index) if x}
        # an implicit read (cdq, stosd, mul, xchg's other side) uses the value
        return not ({ci.reg_name(x) for x in r} - explicit) & set(fam)

    def popped_regs(self):
        """Registers some `pop` (or `leave`, for ebp) of this function restores."""
        if "_popped" not in self.__dict__:
            if not self.insns:
                self.build()
            self._popped = {i.regs[0] for i in self.insns.values() if i.mnemonic == "pop" and i.regs} | \
                ({"ebp"} if any(i.mnemonic == "leave" for i in self.insns.values()) else set())
        return self._popped

    def write_widths(self, addr):
        """{32-bit register: bits written} for one instruction (al -> 8, ax -> 16, eax -> 32)."""
        c = self.__dict__.setdefault("_ww", {})
        if addr not in c:
            ci = next(self.prog.md.disasm(self.read(addr, 16), addr, 1), None)
            out = {}
            if ci is not None:
                try:
                    _, w = ci.regs_access()
                except Exception:
                    w = []
                for x in w:
                    n = ci.reg_name(x)
                    r32 = Program._ALIAS.get(n, n)
                    bits = 32 if n == r32 else 16 if len(n) == 2 and n.endswith(("x", "i", "p")) else 8
                    out[r32] = max(out.get(r32, 0), bits)
            c[addr] = out
        return c[addr]

    def eax_dead_after(self, addr):
        """Is the value an instruction writes to eax never read on any path (until overwritten or a return)?
        Only a return value explains such a write; a loop counter set up for a loop that didn't run is read
        on the other paths."""
        c = self.__dict__.setdefault("_eaxdead", {})
        if addr in c:
            return c[addr]
        i0 = self.decode(addr)
        if "voidflags" not in EQUIV_OFF and i0.mnemonic in ("dec", "inc", "sub", "add", "and", "or", "xor", "neg",
                                                              "shl", "shr", "sar"):
            # (round 7) `dec eax; jne` (a switch's dec chain): the value is tested through the flags, so the
            # write is read. A return value doesn't explain it
            nx = self.decode(addr + i0.size)
            if nx is not None and (nx.kind == "jcc" or nx.mnemonic.startswith(("set", "cmov", "adc", "sbb"))):
                c[addr] = False
                return False
        work, seen, steps, res = [addr + i0.size], set(), 0, True
        while work and res and steps < 400:
            a = work.pop()
            while a not in seen and steps < 400:
                seen.add(a)
                steps += 1
                i = self.decode(a)
                if i is None:
                    res = False
                    break
                rd, wr = self.eax_rw(a)
                if rd:
                    res = False
                    break
                if wr == 32 or i.kind in ("ret", "stop", "call"):
                    break
                if i.kind == "jcc":
                    if i.target is not None and self.internal_target(i.target):
                        work.append(i.target)
                elif i.kind == "jmp":
                    if i.target is not None and self.internal_target(i.target):
                        a = i.target
                        continue
                    break
                a += i.size
        c[addr] = res and steps < 400
        return c[addr]

    def in_body(self, a):
        return self.body is not None and self.body[0] <= a < self.body[1]

    def internal_target(self, a):
        """Is a jump to a part of this function (body or, for the original, an unnamed chunk)?"""
        if a == self.entry:
            return True
        if self.in_body(a):
            return True
        if self.is_ours or self.body is None:
            return False
        return (self.prog.text[0] <= a < self.prog.text[1]) and not self.prog.is_func_start(a) \
            and a not in self.extra_starts

    def build(self, limit=20000):
        work = [self.entry]
        while work and len(self.insns) < limit:
            a = work.pop()
            while a not in self.insns and len(self.insns) < limit:
                i = self.decode(a)
                if i is None:
                    break
                self.insns[a] = i
                nxt = a + i.size
                if i.mnemonic.startswith("set") and i.kind == "other":
                    self.setcc.append(a)
                if i.kind == "ret" or i.kind == "stop":
                    break
                if i.kind == "jcc":
                    self.jcc.append(a)
                    if i.target is not None and self.internal_target(i.target):
                        work.append(i.target)
                    a = nxt
                    continue
                if i.kind == "jmp":
                    if i.target is not None:
                        if self.internal_target(i.target):
                            work.append(i.target)
                    elif i.mem and i.mem[2] and not i.mem[1] and self.body is not None:
                        tgts = self._table(i)
                        self.tables[a] = tgts
                        work.extend(tgts)
                    break
                a = nxt
        if len(self.tables) > 1:
            # a table read up to the first non-code word runs on into the next table placed after it (two
            # switches): it ends where the next one starts
            bases = sorted(self.insns[j].mem[4] for j in self.tables)
            for j, tg in self.tables.items():
                b = self.insns[j].mem[4]
                nxt_b = min((x for x in bases if x > b), default=None)
                if nxt_b is not None and b + 4 * len(tg) > nxt_b:
                    self.tables[j] = tg[:(nxt_b - b) // 4]
            self.table_ranges = [(lo, min([hi] + [x for x in bases if lo < x < hi])) for lo, hi in self.table_ranges]
        self.table_bound = {j: self._table_bound(j) for j in self.tables}
        return self

    def _table_bound(self, j):
        """(round 15, caseidx) The number of indices the bounds check before a jump table lets through (`cmp esi,
        0x14; ja default; jmp [esi*4 + tab]`: 21), capped at the table read; the table's length when none is found."""
        n = len(self.tables[j])
        reg = self.insns[j].mem[2]
        prev = sorted(a for a in self.insns if j - 48 <= a < j)
        cond = None
        for a in reversed(prev):
            i = self.insns[a]
            if i.kind == "jcc" and cond is None:
                cond = i.mnemonic
                continue
            if cond and i.mnemonic == "cmp" and i.ops and i.ops[0] == ("reg", reg) and len(i.ops) == 2 and \
                    i.ops[1][0] == "imm":
                k = i.ops[1][1] + (1 if cond == "ja" else 0) if cond in ("ja", "jae") else None
                return min(n, k) if k else n
            if i.kind in ("call", "jmp", "ret") or (i.ops and i.ops[0] == ("reg", reg) and i.mnemonic != "cmp"):
                break
        return n

    def _table(self, i):
        base = i.mem[4]
        out = []
        for k in range(512):
            v = struct.unpack("<I", self.read(base + 4 * k, 4))[0]
            if not self.internal_target(v) or v in self.prog.funcs and v != self.entry:
                break
            out.append(v)
        if out:
            self.table_ranges.append((base, base + 4 * len(out)))
        return out

    def float_ret_after(self, call_addr, own_float_ret, depth0=0):
        """Does the code after this call consume st0 (i.e. the callee returns a float)? depth0: values the
        caller already keeps on the x87 stack across the call (a running sum: `fld [k]; push eax; call f;
        fadd [m]` adds to the sum, it doesn't consume a float result)."""
        key = call_addr if not depth0 else (call_addr, depth0)
        if own_float_ret:
            key = (key, "own")      # (round 28, x87conv) the answer depends on it at a pass-through call
        if key in self._fret:
            return self._fret[key]
        i0 = self.decode(call_addr)
        start = call_addr + i0.size
        res = False
        seen = set()
        stack = [(start, depth0)]
        steps = 0
        if i0.kind == "jmp":           # tail call: the result is ours
            res = own_float_ret
            stack = []
        while stack and steps < 400 and not res:
            a, d = stack.pop()
            while (a, d) not in seen and steps < 400:
                seen.add((a, d))
                steps += 1
                i = self.decode(a)
                if i is None:
                    break
                req, delta = i.x87
                if req > d:
                    res = True
                    break
                d = max(0, d + delta)
                if i.kind == "ret":
                    if own_float_ret and d == 0:
                        res = True
                    break
                if i.kind == "call" and i.target in IGNORED_CALLS and "cookie" not in EQUIV_OFF:
                    a = a + i.size          # the /GS check before the epilogue: st0 stays live across it
                    continue
                if i.kind == "call" and HELPERS.get(i.target) == "__ftol2" and d < 1 and "ftolret" not in EQUIV_OFF:
                    res = True      # (round 9) `call f; call __ftol2`: the helper converts f's float result
                    break
                if i.kind == "call" and i.target is not None and "x87cmp" not in EQUIV_OFF and \
                        d < self.prog.x87_args(i.target):
                    res = True      # (round 12) `call f; call __CIasin`: f's float result is the next call's x87 argument
                    break
                if i.kind in ("call", "stop"):
                    break
                if i.kind == "jcc":
                    if i.target is not None:
                        stack.append((i.target, d))
                elif i.kind == "jmp":
                    if i.target is not None and self.internal_target(i.target):
                        a = i.target
                        continue
                    if i.target is not None and "tailfret" not in EQUIV_OFF and i.target in self.prog.funcs:
                        # (round 19) `call f; ...; jmp g` with g a function: g's result is the return value, f's
                        # st0 is only consumed if g takes x87 arguments
                        if d < self.prog.x87_args(i.target):
                            res = True
                        break
                    if i.target is not None and own_float_ret and d == 0:
                        res = True
                    break
                a = a + i.size
        self._fret[key] = res
        return res

    def next_call_pop(self, call_addr):
        """Look ahead from an indirect call for the outer call its pending pushes belong to.

        Returns (bytes that direct call pops, bytes pushed in between), or None. Indirect calls on the
        way are taken to be argument-less nested calls (`f(a, b, obj->g(), c)`)."""
        i = self.decode(call_addr)
        a = call_addr + i.size
        later = 0
        for _ in range(40):
            j = self.decode(a)
            if j is None:
                return None
            if j.kind == "call":
                if j.target is not None:
                    pop = self.prog.callee_pop(j.target)
                    return (pop, later) if pop else None
                a += j.size
                continue
            if j.mnemonic == "push":
                later += 4
            elif j.kind != "other" or j.mnemonic in ("pop", "leave", "pushal", "popal", "pushfd", "popfd") \
                    or (j.ops and j.ops[0] == ("reg", "esp")):
                return None                     # (a store into an argument slot, [esp+n], is fine)
            a += j.size
        return None

    def pushes_vptr_object(self, call_addr):
        """(integ3, thiscallpend) `mov eax, [esi]; push esi; call [eax+N]`: the last word pushed before the virtual
        call is the object its vtable was read from (a __cdecl member, `this` on the stack; ecx may hold the same
        object by chance). Read back along the call's straight line."""
        i = self.decode(call_addr)
        if i is None or i.mem is None or not i.mem[1]:
            return True
        prev = sorted(a for a in self.insns if call_addr - 0x80 <= a < call_addr)
        push_r, obj_r = None, None
        for a in reversed(prev):
            j = self.decode(a)
            if j is None or j.kind != "other":
                break
            if j.mnemonic == "push" and push_r is None:
                push_r = j.regs[0] if j.regs and not j.mem else ""
            if j.mnemonic == "mov" and j.ops and j.ops[0] == ("reg", i.mem[1]) and j.mem is not None and \
                    j.mem[1] and not j.mem[2] and not j.mem[4] and obj_r is None:
                obj_r = j.mem[1]
        return push_r is None or (obj_r is not None and push_r == obj_r) or obj_r is None

    def direct_call_before_cleanup(self, call_addr):
        """(integ3, thiscallpend) A direct call comes after CALL_ADDR, in its straight line, before the first `add esp`
        that releases stack words."""
        i = self.decode(call_addr)
        a, seen = call_addr + i.size, False
        for _ in range(64):
            j = self.decode(a)
            if j is None or j.kind in ("jmp", "jcc", "ret", "stop"):
                return False
            if j.kind == "call" and j.target is not None:
                seen = True
            if j.mnemonic == "add" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                return seen
            a += j.size
        return False

    def pending_use(self, call_addr, npending, _depth=0):
        """Who takes the npending argument words pushed before a call of unknown arity, from what the
        caller does with the stack afterwards: ("caller", n) when a later `add esp` releases them (the
        callee leaves its arguments: a plain ret), ("callee", k) when a later call with a known `ret N`
        pops npending - k of them (they were pushed early for that call: `push 1; call thunk; push eax;
        push esi; call f(ret 4); push eax; call g(ret 12)`), ("reader", k) when such a call pops k and a
        later `add esp` releases exactly the rest (the callee pops nothing: `push eax; push K; call thunk;
        mov ecx, eax; call f(ret 4); push ...; call g; add esp, 0x10`), None when it can't tell."""
        i = self.decode(call_addr)
        a = call_addr + i.size
        depth = 0                   # bytes pushed after the call that are still on the stack
        calls = 0                   # calls between ours and the cleanup
        taken = 0                   # pending words a later call with a known `ret N` popped
        seen = set()
        # once a later call took some pending words, anything unclear means the callee popped the rest
        unsure = lambda: ("callee", npending - taken) if taken else None
        for _ in range(64):
            if a in seen:
                return unsure()
            seen.add(a)
            j = self.decode(a)
            if j is None:
                return unsure()
            m = j.mnemonic
            if m == "push":
                depth += 4
            elif m == "pop":
                if depth >= 4:
                    depth -= 4
                else:
                    return unsure()
            elif m in ("add", "sub") and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                imm = j.imms[0]
                nx = self.decode(a + j.size)
                if m == "add" and depth == 0 and _depth == 0 and nx is not None and "epilogue" not in EQUIV_OFF and \
                        (nx.kind == "ret" or (nx.mnemonic == "pop" and nx.regs and nx.regs[0] in CALLEE_SAVED)) and \
                        imm == self.frame_alloc() and imm:
                    # the epilogue releases exactly the frame the prologue reserved: nothing released the
                    # pending words, so our callee popped them (`sub esp, 0x14; ...; push x6; call [esp+0x3c];
                    # ...; add esp, 0x14; ret`)
                    return ("callee", npending - taken)
                depth += -imm if m == "add" else imm
                if depth < 0:
                    released = -depth // 4
                    if taken:
                        # the rest of the pending words released by the caller: the callee popped none
                        return ("reader", taken) if released == npending - taken else unsure()
                    if -depth > 4 * npending:
                        return None     # releases more than the pending words: the frame (an epilogue)
                    if calls and released < npending and _depth == 0 and \
                            self._pending_unclaimed(a, npending - released):
                        # a deferred cleanup after later cdecl calls that leaves some pending words on the
                        # stack, with nothing after it taking them: our call popped them (`push 0; push 0x103;
                        # call [vt+0x164] (ret 4); push eax; call f; push 8; call g; add esp, 0x18`)
                        return ("callee", npending - released)
                    return ("caller", npending)
            elif j.kind == "call":
                if j.target in IGNORED_CALLS:
                    return unsure()
                calls += 1
                pop = self.prog.callee_pop(j.target) if j.target is not None else None
                if pop is None:
                    if j.target is not None or (j.mem is not None and not j.mem[1] and not j.mem[2]):
                        return unsure()     # (a thunk, or an import through its IAT slot: stdcall, likely)
                    # another virtual call: what its own pushed words become decides its pop (the same
                    # question, one call later); otherwise it pops what was pushed for it (thiscall)
                    sub = self.pending_use(a, depth // 4, _depth + 1) if depth and _depth < 3 else None
                    pop = depth if sub is None else (4 * sub[1] if sub[0] == "callee" else 0)
                if pop == 0 and j.target is not None and not taken:
                    reads = self.prog.callee_stack_args(j.target)
                    if reads is not None and 4 * reads > depth:
                        # a caller-cleaned call that also reads words pushed before ours: they are its
                        # arguments, pushed early (`push &t; call [vt+0x40]; push eax; ...; call f; add esp`)
                        used = min(npending, (4 * reads - depth + 3) // 4)
                        cl = self.cleanup_after(j.addr)
                        if cl is not None and used < npending and cl == depth + 4 * used:
                            # its cleanup releases only the words it reads: the rest were ours, and our
                            # callee popped them (`push 0; push T; push S; push 0; push 0; call [vt+0x48]
                            # (ret 4); push eax; call __RTDynamicCast; add esp, 0x14`)
                            return ("callee", npending - used)
                        return ("reader", npending - used)
                depth -= pop
                if depth < 0:
                    used = min(npending - taken, -depth // 4)
                    if _depth or taken + used >= npending:
                        return ("callee", npending - taken - used)
                    # some pending words remain: see whether the caller releases them later
                    taken += used
                    depth = 0
            elif j.kind == "jmp":
                if j.target is not None and self.internal_target(j.target):
                    a = j.target
                    continue
                return unsure()
            elif j.kind in ("ret", "stop") or m in ("leave", "pushal", "popal", "pushfd", "popfd") or \
                    (j.ops and j.ops[0] == ("reg", "esp")):
                return unsure()
            a += j.size
        return unsure()

    def join_balance(self, call_addr, npending):
        """Who pops the npending words pushed before a call of unknown arity, from the stack depth where a
        branch taken before the pushes joins the code after the call (`test eax, eax; je L; push 0; push T;
        push S; push 0; push 0; call [vt+0x48]; push eax; call __RTDynamicCast; add esp, 0x14; L:`): both
        paths reach L with the same depth, which leaves one way for the words to go. ("callee", k) when our
        callee pops k of them, or None."""
        if npending <= 0 or call_addr not in self.insns:
            return None
        prev = self.__dict__.get("_prev")
        if prev is None:
            prev = self._prev = {a + i.size: a for a, i in self.insns.items()}

        def plain(j):
            return j.kind == "other" and j.mnemonic not in ("pop", "push", "leave", "pushal", "popal", "pushfd",
                                                              "popfd", "enter") and \
                not (j.ops and j.ops[0] == ("reg", "esp")) and "esp" not in (j.regs[:1] if j.mnemonic in
                                                                              ("xchg", "lea", "mov") else [])
        a, n = call_addr, 0
        while n < npending:
            a = prev.get(a)
            if a is None:
                return None
            j = self.insns[a]
            if j.mnemonic == "push":
                n += 1
            elif not plain(j):
                return None
        jcc = None
        b = a
        for _ in range(16):
            b = prev.get(b)
            if b is None:
                break
            j = self.insns[b]
            if j.kind == "jcc" and j.target is not None and j.target > call_addr:
                jcc = j
                break
            if not plain(j):
                break
        if jcc is None:
            return None
        depth = 4 * npending              # (our callee taken to pop nothing)
        a = call_addr + self.insns[call_addr].size
        seen = set()
        for _ in range(64):
            if a == jcc.target:
                if depth % 4 or not 0 <= depth <= 4 * npending:
                    return None
                k = depth // 4
                # (k == 0: our callee pops nothing, but the words may still be a later call's, popped by its
                # `ret N`: pending_use decides how many are ours to read)
                return ("callee", k) if k else None
            if a in seen:
                return None
            seen.add(a)
            j = self.decode(a)
            if j is None:
                return None
            m = j.mnemonic
            if m == "push":
                depth += 4
            elif m == "pop":
                depth -= 4
            elif m in ("add", "sub") and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                depth += -j.imms[0] if m == "add" else j.imms[0]
            elif j.kind == "call":
                if j.target is None or j.target in IGNORED_CALLS:
                    return None
                pop = self.prog.callee_pop(j.target)
                if pop is None:
                    return None
                depth -= pop
            elif j.kind == "jmp":
                if j.target is not None and self.internal_target(j.target):
                    a = j.target
                    continue
                return None
            elif j.kind in ("ret", "stop") or m in ("leave", "pushal", "popal", "pushfd", "popfd", "enter") or \
                    (j.ops and j.ops[0] == ("reg", "esp")):
                return None
            a += j.size
        return None

    def _pending_unclaimed(self, addr, nleft):
        """After the cleanup at addr, nleft argument words are still on the stack: True when the code
        reaches an epilogue (pop, leave, ret, a frame release) before anything releases or pops them."""
        r = self.pending_use(addr, nleft, 1)
        if r is not None:
            return False
        a = addr
        seen = set()
        for _ in range(64):
            if a in seen:
                return False
            seen.add(a)
            j = self.decode(a)
            if j is None:
                return False
            j_next = a + j.size
            if a != addr:
                m = j.mnemonic
                if m == "pop" or m == "leave" or j.kind == "ret" or \
                        (m == "add" and j.ops and j.ops[0] == ("reg", "esp")):
                    return True
                if m == "push" or (j.kind == "call" and j.target is not None and self.prog.callee_pop(j.target)):
                    return False
                if j.kind == "jmp":
                    if j.target is not None and self.internal_target(j.target):
                        a = j.target
                        continue
                    return False
                if j.kind == "stop" or (j.ops and j.ops[0] == ("reg", "esp")):
                    return False
            a = j_next
        return False

    def frame_alloc(self):
        """Bytes the prologue reserves with `sub esp, N` (before any call), or 0."""
        if "_frame_alloc" not in self.__dict__:
            n, a = 0, self.entry
            for _ in range(12):
                j = self.decode(a)
                if j is None or j.kind != "other":
                    break
                if j.mnemonic == "sub" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                    n = j.imms[0]
                    break
                a += j.size
            self._frame_alloc = n
        return self._frame_alloc

    def cleanup_after(self, call_addr):
        """Bytes the caller pops after a call (cdecl cleanup), or None.

        MSVC may defer the cleanup of several cdecl calls into one `add esp, N`; pushes for later
        calls in between are subtracted (and known callee pops added back)."""
        i = self.decode(call_addr)
        a = call_addr + i.size
        later = 0          # bytes pushed after our call that the same cleanup also removes
        # (round 7: 48 instructions, not 24: four calls through a writer callback, 4 words each, share one
        # `add esp, 0x40` 31 instructions on: Lua's DumpHeader)
        for k in range(48 if "cleanwin" not in EQUIV_OFF else 24):
            j = self.decode(a)
            if j is None:
                return None
            if j.mnemonic == "add" and j.op_str.startswith("esp,") and j.imms:
                nx = self.decode(a + j.size)
                if j.imms[0] - later > 0x100 and nx is not None and (
                        nx.kind == "ret" or (nx.mnemonic == "pop" and nx.regs and nx.regs[0] in CALLEE_SAVED)):
                    return None         # the epilogue releasing a big frame, not argument cleanup
                n = j.imms[0] - later
                if nx is not None and (nx.kind == "ret" or (nx.mnemonic == "pop" and nx.regs and
                                                              nx.regs[0] in CALLEE_SAVED)):
                    # an epilogue: the frame the prologue allocated (`sub esp, 0x10`) is part of it
                    # (round 20, cleanframe) ... unless the frame is released on its own after the pops
                    # (`add esp, 0x40; pop ebx; add esp, 8; ret`): then this `add` is only argument cleanup
                    k_ = nx
                    kb_ = a + j.size
                    while "cleanframe" not in EQUIV_OFF and k_ is not None and k_.mnemonic == "pop" and k_.regs and \
                            k_.regs[0] in CALLEE_SAVED:
                        kb_ += k_.size
                        k_ = self.decode(kb_)
                    own_ = k_ is not None and k_.mnemonic == "add" and k_.op_str.startswith("esp,") and k_.imms and \
                        k_.imms[0] == self.frame_alloc() and "cleanframe" not in EQUIV_OFF
                    if not own_:
                        n -= self.frame_alloc()
                return n if n > 0 else None
            if j.mnemonic == "pop" and j.regs == ["ecx"] and later == 0:
                n = 0
                while j is not None and j.mnemonic == "pop" and j.regs == ["ecx"] and n < 8:
                    n += 4
                    a += j.size
                    j = self.decode(a)
                # /O1 cleans 4 or 8 bytes with pop ecx; an epilogue pops more registers and returns
                if j is None or j.kind == "ret" or j.mnemonic in ("pop", "leave") or \
                        (j.mnemonic == "mov" and j.op_str == "esp, ebp"):
                    return None
                return n
            if j.mnemonic == "push":
                later += 4
            elif j.kind == "call":
                if j.target in IGNORED_CALLS:
                    return None         # the /GS check: the frame is released next
                # a later call of unknown arity is taken to be cdecl too: the shared cleanup then has to
                # cover its pushes as well, which the subtraction below checks
                pop = self.prog.callee_pop(j.target) if j.target is not None else 0
                later -= pop or 0
            elif j.kind != "other" or j.mnemonic in ("pop", "sub", "leave", "pushal", "popal", "pushfd",
                                                    "popfd") or (j.ops and j.ops[0] == ("reg", "esp")):
                return None             # (a store into an argument slot, [esp+n], is fine)
            a += j.size
        return None

    def frame_of(self, call_addr):
        """(round 18, native) The frame bytes the prologue of the function holding CALL_ADDR reserves: `sub esp, N`, or a
        `push eax/ecx` for a 4-byte frame (clang's small helpers: `push eax; ...; add esp, 4`)."""
        starts = [a for a in getattr(self, "fn_starts", ()) if a <= call_addr]
        entry = max(starts) if starts else self.entry
        n, a = 0, entry
        for _ in range(8):
            j = self.decode(a)
            if j is None or j.kind != "other":
                break
            if j.mnemonic == "sub" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                return n + j.imms[0]
            if j.mnemonic == "push" and j.regs and j.regs[0] in ("eax", "ecx") and a != entry:
                n += 4
            a += j.size
        return n

    def clang_adjusted(self, call_addr):
        """(integ3, clangadj) clang reserves the outgoing-argument area in the prologue unless the function can't (a
        variable-sized object, an opaque esp adjustment: such frames address locals through a base pointer, `and esp,
        -8; sub esp, N; mov esi, esp`). Then it opens and releases an area around each call instead. Told apart by the
        function's own code: with a reserved area the only `sub esp` after the prologue's is the one right after a call
        whose callee popped its words. Returns (the function's instructions, the index of CALL_ADDR) for a function
        that adjusts esp around its calls, else None."""
        starts = sorted(getattr(self, "fn_starts", ()))
        lo = max([a_ for a_ in starts if a_ <= call_addr], default=self.entry)
        cache = self.__dict__.setdefault("_clangadj", {})
        if lo not in cache:
            hi = min([a_ for a_ in starts if a_ > lo], default=None)
            seq, a, adj = [], lo, False
            while (hi is None or a < hi) and len(seq) < 40000:
                j = self.decode(a)
                if j is None or (hi is None and j.mnemonic == "int3"):
                    break
                seq.append(j)
                a += j.size
            subs = [k for k, j in enumerate(seq) if j.mnemonic == "sub" and j.ops and j.ops[0] == ("reg", "esp")]
            if subs and subs[0] < 8:
                subs = subs[1:]             # the prologue's frame
            adj = any(seq[k - 1].kind != "call" for k in subs)
            cache[lo] = (seq, {j.addr: k for k, j in enumerate(seq)}) if adj else None
        c_ = cache[lo]
        if c_ is None or call_addr not in c_[1]:
            return None
        return c_[0], c_[1][call_addr]

    def clang_pop_after(self, call_addr):
        """(round 18, native) clang -O0 reserves the outgoing-argument area in the prologue and stores arguments
        with `mov [esp+k], x`. A callee that pops its arguments (thiscall, stdcall) is followed by `sub esp, N`
        that re-reserves them, or, when the epilogue comes next, by an `add esp, X` that is the frame minus N.
        Returns N (what our declaration says the callee pops), or None when nothing says so (cdecl, no stack
        arguments, a `leave`/`mov esp, ebp` epilogue)."""
        i = self.decode(call_addr)
        a = call_addr + i.size if i is not None else None
        adj_ = self.clang_adjusted(call_addr) if a is not None and "clangadj" not in EQUIV_OFF else None
        if adj_ is not None:
            # (integ3, clangadj) a function without a reserved argument area (see clang_adjusted): each call opens its
            # own with `sub esp, N` (or pushes) before it and, when the callee leaves them, releases them with
            # `add esp, N` right after it. A `sub esp` after a call opens the NEXT call's area: 0x00081b20's
            # `call [eax+0x2c]` (no arguments) then `sub esp, 4; mov [esp], eax; call FUN_00284820` had the virtual
            # taken for popping 4 bytes
            seq_, k_ = adj_
            if k_ + 1 < len(seq_) and seq_[k_ + 1].mnemonic == "add" and seq_[k_ + 1].ops and \
                    seq_[k_ + 1].ops[0] == ("reg", "esp"):
                return None                 # the caller releases the words: the callee pops none
            n_ = 0
            for j in reversed(seq_[max(0, k_ - 64):k_]):
                if j.kind != "other" or j.mnemonic in ("leave", "pop") or \
                        (j.mnemonic == "add" and j.ops and j.ops[0] == ("reg", "esp")):
                    break                   # the previous call (or its clean-up), a branch: no area of this call's
                if j.mnemonic == "push":
                    n_ += 4
                elif j.mnemonic == "sub" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                    n_ += j.imms[0]
                    break
            return n_ if 0 < n_ <= 0x400 and n_ % 4 == 0 else None
        for _ in range(10 if a is not None else 0):
            j = self.decode(a)
            if j is None:
                return None
            if j.mnemonic == "sub" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                return j.imms[0] if 0 < j.imms[0] <= 0x400 and j.imms[0] % 4 == 0 else None
            if j.mnemonic == "add" and j.ops and j.ops[0] == ("reg", "esp") and j.imms:
                nx = self.decode(a + j.size)
                f = self.frame_of(call_addr)
                if nx is not None and (nx.kind == "ret" or nx.mnemonic == "pop") and 0 < j.imms[0] < f:
                    return f - j.imms[0]
                return None
            if j.kind != "other" or j.mnemonic in ("push", "pop", "leave") or (j.ops and j.ops[0] == ("reg", "esp")):
                return None
            a += j.size
        return None

    def bool_after(self, call_addr):
        """(round 18, native) The call's result is used as a bool by clang's convention: `test al, 1` / `and al, 1`
        (bit 0 only) right after the call (or after a store of al)."""
        i = self.decode(call_addr)
        a = call_addr + i.size if i is not None else None
        for _ in range(3 if a is not None else 0):
            j = self.decode(a)
            if j is None:
                return False
            if j.mnemonic in ("test", "and") and j.op_str.replace(" ", "") in ("al,1", "al,0x1"):
                return True
            if j.kind != "other" or (j.mnemonic not in ("mov", "movzx", "movsx") and not j.op_str.startswith("al")):
                return False
            if "boolafter" not in EQUIV_OFF and j.mnemonic in ("mov", "movzx", "movsx") and j.ops and \
                    j.ops[0][0] == "reg" and j.ops[0][1] in ("al", "ax", "eax"):
                # (tri1, boolafter) a load into al/eax in between replaces the result: the `and al, 1` after it is a
                # bool argument of the next call (`f()->g(special)`: `call f; mov ecx, eax; mov al, [special]; and al,
                # 1`, 0x000a97e0), not this call's result, which stays a pointer
                return False
            a += j.size
        return False

    def sret_after(self, call_addr):
        """(round 19, sretret) The code right after the call reads memory through the returned eax before writing it
        (`call eax; mov ecx, [eax]; mov edx, [eax+4]`): the callee returns a struct through a hidden pointer and
        returns that pointer in eax (the MSVC convention; clang's caller reads the sret slot and ignores eax)."""
        i = self.decode(call_addr)
        a = call_addr + i.size if i is not None else None
        alias = {"eax"}
        for _ in range(8 if a is not None else 0):
            j = self.decode(a)
            if j is None or j.kind != "other":
                return False
            if j.mem and j.mnemonic != "lea" and (j.mem[1] in alias or j.mem[2] in alias):
                if "sretvt" not in EQUIV_OFF and j.mnemonic == "mov" and len(j.ops) == 2 and j.ops[0][0] == "reg" and \
                        j.mem[1] in alias and not j.mem[2] and j.mem[4] == 0:
                    # (round 25, nf5, sretvt) `mov edx, [eax]; mov ecx, eax; call [edx]`: the first word of the result is a
                    # vtable it dispatches through, so eax is an object pointer (`Ref *r = f(); r->AddRef()`), not a struct
                    # returned through a hidden pointer
                    vt_ = j.ops[0][1]
                    b_ = a + j.size
                    for _ in range(4):
                        n_ = self.decode(b_)
                        if n_ is None:
                            break
                        if n_.kind == "call" and n_.mem is not None and n_.mem[1] == vt_:
                            return False
                        b_ += n_.size
                return True
            if j.mnemonic == "mov" and len(j.ops) == 2 and j.ops[0][0] == "reg" and j.ops[1] == ("reg", "eax"):
                alias.add(j.ops[0][1])
            elif j.ops and j.ops[0][0] == "reg" and j.ops[0][1] == "eax" and j.mnemonic in (
                    "mov", "lea", "xor", "movzx", "movsx", "pop", "sub", "and"):
                return False
            a += j.size
        return False

    def pop_ret_cleanup(self, call_addr):
        """(round 13, popret) Bytes `pop ecx` (once or twice) right after a call releases when a `ret` follows
        them, else None. Whether they are the call's cleanup or the frame's release is for the caller to tell
        (cleanup_after leaves this shape alone)."""
        i = self.decode(call_addr)
        if i is None:
            return None
        a, n = call_addr + i.size, 0
        j = self.decode(a)
        while j is not None and j.mnemonic == "pop" and j.regs == ["ecx"] and n < 8:
            n += 4
            a += j.size
            j = self.decode(a)
        return n if n and j is not None and j.kind == "ret" else None

    def immediate_cleanup(self, call_addr):
        """(round 8) Bytes an `add esp, N` releases right after a call, with only plain instructions in
        between (no push, pop, call, jump or other esp change), when it isn't part of an epilogue (the next
        instruction isn't ret, jmp, pop, leave or `mov esp, ebp`). None otherwise. The strict form of
        cleanup_after: no deferred cleanups shared with later calls are guessed."""
        i = self.decode(call_addr)
        if i is None:
            return None
        a = call_addr + i.size
        for _ in range(16):
            j = self.decode(a)
            if j is None or j.kind != "other":
                return None
            if j.mnemonic == "add" and j.op_str.startswith("esp,") and j.imms:
                nx = self.decode(a + j.size)
                if nx is None or nx.kind in ("ret", "jmp", "stop") or nx.mnemonic in ("pop", "leave", "popal") or \
                        (nx.mnemonic == "mov" and nx.op_str == "esp, ebp"):
                    return None
                return j.imms[0]
            if j.mnemonic in ("push", "pop", "pushal", "popal", "pushfd", "popfd", "leave", "enter") or \
                    (j.ops and j.ops[0] == ("reg", "esp")) or "esp" in j.regs and j.mnemonic not in ("mov", "lea") or \
                    (j.mnemonic in ("mov", "lea") and j.ops and j.ops[0] == ("reg", "esp")):
                return None
            a += j.size
        return None

    def prologue(self):
        """Addresses of prologue instructions whose pushes are not call arguments."""
        out = set()
        a = self.entry
        prev = None
        for _ in range(16):
            i = self.decode(a)
            if i is None:
                break
            m, ops = i.mnemonic, i.op_str
            nxt = self.decode(a + i.size)
            ok = False
            if m == "push" and i.regs and i.regs[0] in ("ebp", "ebx", "esi", "edi"):
                ok = True
            elif m == "push" and i.regs and i.regs[0] in ("ecx", "eax", "edx") and nxt is not None \
                    and nxt.kind != "call" and not (prev and prev.mnemonic == "mov" and "fs:" in prev.op_str):
                ok = True
            elif m == "push" and i.regs and i.regs[0] == "eax" and prev is not None and "fs:" in prev.op_str:
                ok = True
            elif m == "push" and i.imms and (i.imms[0] == M32 or (prev is not None and prev.mnemonic == "push"
                                                                  and prev.imms and prev.imms[0] == M32)):
                ok = True
            elif m == "mov" and (ops == "ebp, esp" or "fs:" in ops):
                ok = True
            elif m in ("sub", "and") and ops.startswith("esp,"):
                ok = True
            elif m == "mov" and ops.startswith("eax,") and i.imms and nxt is not None and nxt.kind == "call":
                ok = True   # mov eax, N; call __chkstk
            elif m == "mov" and i.mem is not None and not i.mem[1] and not i.mem[2] and i.mem[4] == SECURITY_COOKIE:
                ok = True   # mov eax, [__security_cookie] (the /GS prologue)
            elif m == "call" and prev is not None and prev.mnemonic == "mov" and prev.op_str.startswith("eax,") \
                    and prev.imms and prev.addr in out:
                ok = True
            if not ok:
                break
            out.add(a)
            prev = i
            a += i.size
        return out


# ---------------------------------------------------------------------------------------------
# COFF object (keeps what linking needs: section flags, sizes, all relocations).
class Obj:
    def __init__(self, path):
        d = self.data = open(path, "rb").read()
        _, nsec, _, symoff, nsym, opthdr, _ = struct.unpack_from("<HHIIIHH", d, 0)
        strtab = symoff + nsym * 18
        self.sections = []
        for i in range(nsec):
            o = 20 + opthdr + i * 40
            name = d[o:o + 8].rstrip(b"\0").decode("latin1")
            _, _, size, raw, relptr, _, nrel, _, flags = struct.unpack_from("<IIIIIIHHI", d, o + 8)
            relocs = [struct.unpack_from("<IIH", d, relptr + j * 10) for j in range(nrel)]
            if name.startswith("/"):
                off = int(name[1:])
                name = d[strtab + off:d.index(b"\0", strtab + off)].decode("latin1")
            self.sections.append({"name": name, "size": size, "raw": d[raw:raw + size] if raw else None,
                                  "relocs": relocs, "flags": flags})
        self.syms = {}
        i = 0
        while i < nsym:
            o = symoff + i * 18
            if d[o:o + 4] == b"\0\0\0\0":
                off, = struct.unpack_from("<I", d, o + 4)
                name = d[strtab + off:d.index(b"\0", strtab + off)].decode("latin1")
            else:
                name = d[o:o + 8].rstrip(b"\0").decode("latin1")
            value, secnum, typ, cls, naux = struct.unpack_from("<IhHBB", d, o + 8)
            self.syms[i] = (name, value, secnum, typ, cls)
            i += 1 + naux

    def functions(self):
        return [s for s in self.syms.values() if s[2] > 0 and s[3] == 0x20]

    def func_extent(self, sym):
        name, value, secnum, _, _ = sym
        ends = sorted(s[1] for s in self.functions() if s[2] == secnum and s[1] > value)
        sec = self.sections[secnum - 1]
        end = ends[0] if ends else sec["size"]
        return secnum, value, end


def _linkable(sec):
    f = sec["flags"]
    if f & 0x800 or f & 0x200:          # LNK_REMOVE / LNK_INFO (.drectve)
        return False
    if sec["name"].startswith(".debug"):
        return False
    return sec["size"] > 0


# ---------------------------------------------------------------------------------------------
# Signatures from MSVC mangled names.
FLOAT_T = {"float": "f32", "double": "f64", "long double": "f64"}


def _kind_of(t):
    t = t.strip()
    if t.endswith("*") or t.endswith("&") or "(__" in t:
        return "ptr"
    if t in FLOAT_T:
        return FLOAT_T[t]
    if t == "void":
        return "void"
    if t == "bool":
        return "b8"
    if t in ("char", "signed char", "unsigned char"):
        return "i8"
    if t in ("short", "unsigned short", "wchar_t"):
        return "i16"
    if t in ("__int64", "unsigned __int64"):
        return "i64"
    if t.startswith(("class ", "struct ", "union ")):
        return "struct"
    return "i32"


CONV_LOCS = ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp", "stack")


def decl_layout(sig):
    """Where our declaration puts its arguments, in order (['ecx', 'stack', ...]), and the bytes the
    callee pops; (None, None) when the signature is unknown or has a struct passed by value."""
    if not sig or sig.get("params") is None:
        return None, None
    words = [1] if sig.get("ret") == "struct" else []
    for k in sig["params"]:
        if k == "struct":
            return None, None
        words.append(2 if k in ("f64", "i64") else 1)
    locs = ["ecx"] if sig.get("this") else []
    regs = ["ecx", "edx"] if sig.get("cc") == "fastcall" else []
    nstack = 0
    for i, w in enumerate(words):
        if regs and w == 1 and not (sig.get("ret") == "struct" and i == 0):
            locs.append(regs.pop(0))
        else:
            locs.extend(["stack"] * w)
            nstack += w
    return locs, (0 if sig.get("cc") == "cdecl" else 4 * nstack)


def parse_signature(mangled):
    """{'cc', 'this', 'ret', 'params': [kinds]} from a mangled name, or a partial dict for C names."""
    if mangled.startswith("?"):
        try:
            s = mangled
            special = None
            if s.startswith("??"):
                code = s[2]
                if code == "_":
                    code = s[2:4]
                    rest = s[4:]
                else:
                    rest = s[3:]
                special = code
                p = _Parser(rest)
            else:
                p = _Parser(s[1:])
            p.qualified_name()
            acc = p.take()
            if acc in "YZ":
                has_this = False
            elif acc in "CDKLST":
                has_this = False
            elif acc in "ABEFIJMNQRUV":
                has_this = True
                p.take()     # this cv
            else:
                return None
            cc = {"A": "cdecl", "E": "thiscall", "G": "stdcall", "I": "fastcall"}.get(p.take(), "cdecl")
            if p.peek() == "@":
                p.take()
                ret = "ptr" if special in ("0", "_G", "_E") else "void"
            else:
                if p.peek(2) == "?A":
                    p.take(2)
                ret = _kind_of(p.type())
            params, types = [], []
            varargs = False
            if p.peek() == "X":
                p.take()
            else:
                p.types = []           # argument back-references count top-level argument types only
                while p.peek() not in ("@", "Z", ""):
                    start, saved = p.i, list(p.types)
                    t = p.type()
                    p.types = saved
                    if p.i - start > 1 and len(p.types) < 10:
                        p.types.append(t)
                    types.append(t)
                    params.append(_kind_of(t))
                varargs = p.peek() == "Z"         # `...`: the list ends in Z instead of @
            return {"cc": cc, "this": has_this, "ret": ret, "params": params, "param_types": types,
                    "varargs": varargs}
        except (DemangleError, IndexError, StopIteration):
            return None
    m = re.match(r"^([_@])(.+?)(?:@(\d+))?$", mangled)
    if m:
        n = int(m.group(3)) // 4 if m.group(3) else None
        cc = "fastcall" if m.group(1) == "@" else ("stdcall" if m.group(3) else "cdecl")
        return {"cc": cc, "this": False, "ret": None, "params": ["i32"] * n if n is not None else None}
    return None


_DECL_KINDS = {"void": "void", "bool": "b8", "char": "i8", "unsigned char": "i8", "short": "i16", "unsigned short": "i16",
               "short int": "i16", "unsigned short int": "i16", "wchar_t": "i16", "float": "f32", "double": "f64",
               "long double": "f64", "__int64": "i64", "unsigned __int64": "i64", "long long": "i64",
               "unsigned long long": "i64", "int": "i32", "unsigned": "i32", "unsigned int": "i32", "long": "i32",
               "unsigned long": "i32", "long int": "i32", "unsigned long int": "i32"}


OURS_CODE = {}      # (tri1, codewdata) id(Ours.image) -> ([(lo, hi)] of its code sections at OURS, the image's end)
TREE_EXTERNAL = set()   # (merge-once) the other functions of a tree TU: separate functions, never run as part of ours
TREE_ADDR = []      # (merge-once) the address of the function under test while a tree TU is checked
TREE_TEXT = {}      # (merge-once) tree TU -> the text a function's own declarations are read from (tools/tree_tu.py)


def decl_c_signature(src, symbol, types=False, varargs=None):
    """(round 27, cdeclret) (return kind, [parameter kinds] or None) of a C-linkage function (`_name`, `_name@N`,
    `@name@N`: the symbol carries no types) from our own source's top-level declarations or definition of it, as a
    C++ name's come from its mangling. Kinds as parse_signature's ('void', 'b8', 'i8', 'i16', 'i32', 'i64', 'f32',
    'f64', 'ptr', 'struct'). (None, None) when there is no such declaration or two disagree; a type it can't say (a
    typedef it can't follow) makes that part None. types=True: also the parameter types as parse_signature spells
    them (`param_types`: 'struct Vec3 *', 'const float *'; None for one it can't say), for pointee_sizes."""
    none = (None, None, None) if types else (None, None)
    m = re.match(r"^[_@]([A-Za-z_]\w*?)(?:@\d+)?$", symbol or "")
    if not m or not src or not os.path.exists(src):
        return none
    try:
        import cxx_items
        items = cxx_items.parse(TREE_TEXT.get(src) or open(src, errors="replace").read())
    except (OSError, ValueError, ImportError):
        return none
    td, classes, enums = {}, set(), set()
    for it in items:
        vs = [t.v for t in it.toks]
        if it.kind == "typedef" and not it.scope and len(vs) >= 4 and vs[-2] == it.name and "(" not in vs \
                and "{" not in vs:
            td[it.name] = [w for v in vs[1:-2] for w in td.get(v, [v])]
        elif it.kind == "class" and it.name:
            classes.add(it.name)
        elif it.kind == "enum" and it.name:
            enums.add(it.name)

    def tname(ts):
        """parse_signature's spelling of a type ('struct Vec3 *', 'const float *', 'int') for pointee_sizes, or None."""
        words = [w for t in ts for w in td.get(t, [t]) if w not in ("volatile", "register", "struct", "class", "union",
                                                                   "enum")]
        if "(" in words or "[" in words or "&" in words or "::" in words:
            return None
        if "*" not in words:
            return " ".join(w for w in words if w != "const")
        k = words.index("*")
        base = [w for w in words[:k] if w != "const"]
        const = "const " if "const" in words[:k] else ""
        stars = " *" * words[k:].count("*")
        if len(base) == 1 and base[0] in classes:
            return "%sstruct %s%s" % (const, base[0], stars)
        b = " ".join(w for w in base if w != "signed") or "int"
        if b in _DECL_KINDS or b == "void":
            return "%s%s%s" % (const, b, stars)
        return None

    def kind(ts):
        words = [w for t in ts for w in td.get(t, [t]) if w not in ("const", "volatile", "register", "struct", "class",
                                                                   "union", "enum")]
        if "*" in words or "&" in words:
            return "ptr"
        if "(" in words or "[" in words or "::" in words:
            return None
        if len(words) == 1 and words[0] in enums:
            return "i32"
        if len(words) == 1 and words[0] in classes:
            return "struct"
        t = " ".join(w for w in words if w != "signed") or "int"
        return _DECL_KINDS.get(t)
    sigs = set()
    for it in items:
        if it.kind not in ("func", "funcdef") or it.scope or it.name != m.group(1) or not it.c_linkage:
            continue
        vs = [t.v for t in it.toks]
        try:
            k = vs.index(it.name)
            rp = cxx_items._match(it.toks, k + 1, "(", ")")
        except ValueError:
            return none
        ret, j = [], 0
        while j < k:
            if vs[j] == "__declspec" and j + 1 < k and vs[j + 1] == "(":
                j = cxx_items._match(it.toks, j + 1, "(", ")") + 1
                continue
            if vs[j] not in ("extern", '"C"', "static", "inline", "__inline", "__forceinline", "__cdecl", "_cdecl",
                             "__stdcall", "__fastcall"):
                ret.append(vs[j])
            j += 1
        params, cur, depth = [], [], 0
        for v in vs[k + 2:rp]:
            if v in ("(", "[", "<"):
                depth += 1
            elif v in (")", "]", ">"):
                depth -= 1
            if v == "," and depth == 0:
                params.append(cur)
                cur = []
            else:
                cur.append(v)
        if cur:
            params.append(cur)
        if params == [["void"]]:
            params = []
        pk, pt = [], []
        va_ = False
        if varargs is not None and params and params[-1] == ["..."] and "cvarargs" not in EQUIV_OFF:
            # (tri1, cvarargs) `f(S *s, const char *fmt, ...)`: the fixed parameters, and the caller learns it is varargs
            params, va_ = params[:-1], True
        for p_ in params:
            if "..." in p_ or "=" in p_:
                pk = None
                break
            if len(p_) > 1 and re.fullmatch(r"[A-Za-z_]\w*", p_[-1]) and p_[-1] not in cxx_items.KEYWORDS \
                    and p_[-2] not in ("struct", "class", "union", "enum", "::") and p_[-1] not in td:
                p_ = p_[:-1]              # (the parameter's name)
            pk.append(kind(p_))
            pt.append(tname(p_))
        if pk is not None and None in pk:
            pk = None
        sigs.add((kind(ret), tuple(pk) if pk is not None else None, tuple(pt) if pk is not None else None, va_))
    if len(sigs) != 1:
        return (None, None, None) if types else (None, None)
    r, ps, ts_, va_ = sigs.pop()
    if varargs is not None:
        varargs.append(va_)
    if types:
        return r, (list(ps) if ps is not None else None), (list(ts_) if ts_ is not None else None)
    return r, (list(ps) if ps is not None else None)


def ghidra_ret_kind(addr):
    if "noghidra" in EQUIV_OFF:
        return None             # (what a host without build/farm/ghidra_c sees: regression cases)
    p = os.path.join(GHIDRA_C, "0x%08x.c" % addr)
    if not os.path.exists(p):
        return None
    for line in open(p, errors="replace"):
        line = line.strip()
        if not line or line.startswith("/") or line.startswith("*"):
            continue
        m = re.match(r"^(\w[\w\s\*]*?)\s+(__\w+\s+)?[\w:<>~]+\s*\(", line)
        if not m:
            return None
        t = m.group(1).strip()
        if t.endswith("*"):
            return "ptr"
        return {"void": "void", "float": "f32", "double": "f64", "float10": "f64", "bool": "b8",
                "char": "i8", "byte": "i8", "undefined1": "i8", "uchar": "i8", "short": "i16", "ushort": "i16",
                "undefined2": "i16", "longlong": "i64", "ulonglong": "i64", "undefined8": "i64"}.get(t, "i32")
    return None


PRIM_SIZE = {"char": 1, "signed char": 1, "unsigned char": 1, "bool": 1, "short": 2, "unsigned short": 2,
             "wchar_t": 2, "int": 4, "unsigned int": 4, "long": 4, "unsigned long": 4, "float": 4, "double": 8,
             "long double": 8, "__int64": 8, "unsigned __int64": 8}


def _pointee(t):
    """'const class Foo *' -> 'class Foo'; None if t is not a pointer/reference."""
    t = t.strip()
    if not (t.endswith("*") or t.endswith("&")) or "(__" in t:
        return None
    t = t[:-1].strip()
    for cv in ("const volatile ", "const ", "volatile "):
        if t.startswith(cv):
            t = t[len(cv):]
    return t


def pointee_sizes(src, flags, names):
    """{mangled callee name: {stack arg index: sizeof(*arg)}} for our callees' pointer parameters.

    Primitive pointees are sized directly; class types by compiling a sizeof probe appended to SRC.
    """
    want = {}
    classes = set()
    for n in names:
        sig = parse_signature(n)
        if sig and not sig.get("param_types") and not n.startswith("?") and sig.get("cc") == "cdecl" \
                and "cdeclret" not in EQUIV_OFF:
            # (round 27, cdeclret) a C-linkage callee: the pointee types of our declaration, as a C++ callee's mangling
            # gives them (a local passed by pointer is compared over sizeof(*arg), not to the next local)
            # A pointer to a builtin (`char *`, `float *`) often stands for an array: those locals stay compared whole,
            # as before (the C++ path sizes them by the element; it is not loosened here)
            r_, p_, t_ = decl_c_signature(src, n, types=True)
            if t_ is not None:
                sig = dict(sig, ret=r_, param_types=[t if t and ("struct " in t or t.count("*") > 1) else "?"
                                                     for t in t_])
        if not sig or not sig.get("param_types"):
            continue
        idx = 1 if sig.get("ret") == "struct" else 0
        for k, t in enumerate(sig["param_types"]):
            pt = _pointee(t)
            if pt is None:
                continue
            if pt in PRIM_SIZE:
                want.setdefault(n, {})[idx + k] = PRIM_SIZE[pt]
            elif pt.startswith(("class ", "struct ", "union ")):
                want.setdefault(n, {})[idx + k] = pt.split(" ", 1)[1]
                classes.add(pt.split(" ", 1)[1])
            elif pt.endswith("*"):
                want.setdefault(n, {})[idx + k] = 4
    sizes = {}
    if classes and src and os.path.exists(src):
        sizes = _probe_sizes(src, flags, sorted(classes))
    out = {}
    for n, d in want.items():
        for k, v in d.items():
            v = (sizes.get(v), "class") if isinstance(v, str) else v
            if v and (not isinstance(v, tuple) or v[0]):
                out.setdefault(n, {})[k] = v
    return out


_TREE_NS = re.compile(r"(?<![A-Za-z0-9_])fn_[0-9a-fA-F]{8}::")


def _safe_dname(k):
    from msvc_demangle import demangle_type_name
    try:
        return demangle_type_name(k)
    except Exception:   # noqa: BLE001
        return None


def _tree_key(mangled):
    """A mangled name without the `fn_<addr>` namespace a merged source-tree object wraps it in
    (tools/build_tree.py): (qualified name, signature), comparable with the standalone source's name.
    Back-references in mangled names are positional, so the namespace can't just be cut out of the text."""
    q = _qualified(mangled)
    if q is None and "treespecial" not in EQUIV_OFF:
        q = _qualified_special(mangled)
    if q is None:
        return None
    sig = parse_signature(mangled)
    return _TREE_NS.sub("", q), _TREE_NS.sub("", repr(sorted(sig.items()))) if sig else None


def _qualified_special(mangled):
    """(round 15, `treespecial`) '??0DrawableBase@pure3d@@QAE@XZ' -> '??0 pure3d::DrawableBase': the qualified name
    of a constructor, destructor, operator or template function (`??$`), with its special code, so `_tree_key`
    translates equiv-map lines for them too (native10's stop 17: the base constructor fell back to pairing)."""
    try:
        if mangled.startswith("??$"):
            return "??$ " + _Parser(mangled[1:]).qualified_name()
        if mangled.startswith("??_"):
            code, rest = mangled[2:4], mangled[4:]
        elif mangled.startswith("??"):
            code, rest = mangled[2], mangled[3:]
        else:
            return None
        if code in ("_7", "_8", "_R", "__"):       # vftables, vbtables, RTTI, dynamic initializers: bound elsewhere
            return None
        return "??%s %s" % (code, _Parser(rest).qualified_name())
    except (DemangleError, IndexError):
        return None


def _tree_names(obj, names):
    """{name in the standalone source: name in OBJ} for mangled names that OBJ has only inside a
    `namespace fn_<addr>` (explicit equiv-map lines and equiv-conv names of a wrapped function)."""
    have = {s[0] for s in obj.syms.values()}
    want = [n for n in names if n.startswith("?") and n not in have]
    if not want or "treens" in EQUIV_OFF:
        return {}
    keyed = defaultdict(list)
    for n in have:
        if "fn_" in n and n.startswith("?"):
            k = _tree_key(n)
            if k:
                keyed[k].append(n)
    out = {}
    for n in want:
        hits = keyed.get(_tree_key(n)) or []
        if len(hits) > 1 and TREE_ADDR:
            # (merge-once) a tree TU: several wrapped blocks declare the name in their own fn_<addr> namespace; the
            # function's own block's is the one its line means
            own = [h for h in hits if "@fn_%08x@" % TREE_ADDR[-1] in h] or \
                [h for h in hits if re.search(r"@fn_f[0-9a-f]{7}@", h)]     # (else the TU namespace's, a merged block's)
            hits = own or hits
        if len(hits) == 1:
            out[n] = hits[0]
    return out


def _probe_sizes(src, flags, classes):
    text = open(src, errors="replace").read()
    res = {}
    strip = "treens" not in EQUIV_OFF and not re.search(r"namespace\s+fn_[0-9a-fA-F]{8}", text)

    def attempt(cls):
        # (round 7: a merged source-tree object wraps a function's source in `namespace fn_<addr>`
        # (tools/build_tree.py); its mangled names say `fn_00040550::Link`, the standalone SRC says `Link`)
        body = text + "\nextern \"C\" const unsigned equiv_sizeof_probe[] = {%s};\n" % ", ".join(
            "sizeof(%s)" % (_TREE_NS.sub("", c) if strip else c) for c in cls)
        with tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build")) as d:
            p = os.path.join(d, "probe.cpp")
            open(p, "w").write(body)
            try:
                obj = Obj(compile_obj(p, DEFAULT_FLAGS + list(flags), d))
            except CompileError:
                return None
            for name, value, secnum, _, _ in obj.syms.values():
                if name == "_equiv_sizeof_probe" and secnum > 0:
                    raw = obj.sections[secnum - 1]["raw"] or b""
                    return list(struct.unpack_from("<%dI" % len(cls), raw, value))
        return None
    vals = attempt(classes)
    if vals is not None:
        return dict(zip(classes, vals))
    for c in classes[:8]:            # some type is incomplete: probe one by one
        v = attempt([c])
        if v:
            res[c] = v[0]
    return res


MATH1 = {"sin": math.sin, "cos": math.cos, "tan": math.tan, "sqrt": math.sqrt, "exp": math.exp, "log": math.log,
         "log10": math.log10, "fabs": abs, "floor": math.floor, "ceil": math.ceil, "atan": math.atan,
         "asin": math.asin, "acos": math.acos, "sinh": math.sinh, "cosh": math.cosh, "tanh": math.tanh}
MATH2 = {"atan2": math.atan2, "pow": math.pow, "fmod": math.fmod}
# (round 18, x87math) the inline x87 sequences MSVC 7.1 (/Oi) emits for these library calls, and the native build's
# crt_glue.cpp runs the same: executed by Unicorn's own x87 (at the game's control word, 53-bit precision) in a
# scratch machine, so ours computes with the instructions the original's inline code runs instead of Python's libm.
# The result keeps the full 64-bit mantissa (st0 is returned to our code unrounded, as the original's inline code
# leaves it). pow, log & co. are library routines in the original (`__CIpow`: a callee, stubbed), still Python.
X87_SEQ = {
    "sin": b"\xd9\xfe",                                              # fsin
    "cos": b"\xd9\xff",                                              # fcos
    "tan": b"\xd9\xf2\xdd\xd8",                                      # fptan; fstp st(0)
    "atan": b"\xd9\xe8\xd9\xf3",                                     # fld1; fpatan
    "sqrt": b"\xd9\xfa",                                             # fsqrt
    # fldl2e; fmulp; fld st0; frndint; fxch st1; fsub st0, st1; f2xm1; fld1; faddp; fscale; fstp st1
    "exp": b"\xd9\xea\xde\xc9\xd9\xc0\xd9\xfc\xd9\xc9\xd8\xe1\xd9\xf0\xd9\xe8\xde\xc1\xd9\xfd\xdd\xd9",
}
X87_SEQ2 = {"atan2": b"\xd9\xf3"}                                     # fld y; fld x; fpatan
_X87_M = {}


def x87_math(name, args):
    """st0 (10 bytes, extended) after the x87 sequence for NAME over the double ARGS, or None if NAME has none."""
    seq = X87_SEQ.get(name) if len(args) == 1 else X87_SEQ2.get(name)
    if seq is None or "x87math" in EQUIV_OFF:
        return None
    from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
    from unicorn import x86_const as u
    m = _X87_M.get("uc")
    code, data = 0x10000, 0x20000
    if m is None:
        m = _X87_M["uc"] = Uc(UC_ARCH_X86, UC_MODE_32)
        m.mem_map(code, PAGE)
        m.mem_map(data, PAGE)
        m.mem_write(data, struct.pack("<H", 0x027F))
    # fldcw [data]; fld qword [data+0x10 (+8)]...; sequence; fstp tbyte [data+0x40]; hlt
    c = b"\xd9\x2d" + struct.pack("<I", data)
    for i in range(len(args)):
        c += b"\xdd\x05" + struct.pack("<I", data + 0x10 + 8 * i)
    c += seq + b"\xdb\x3d" + struct.pack("<I", data + 0x40) + b"\xf4"
    m.mem_write(code, c)
    for i, a in enumerate(args):
        m.mem_write(data + 0x10 + 8 * i, struct.pack("<d", a))
    m.reg_write(u.UC_X86_REG_FPCW, 0x027F)
    m.reg_write(u.UC_X86_REG_FPSW, 0)
    m.reg_write(u.UC_X86_REG_FPTAG, 0xFFFF)
    try:
        m.emu_start(code, code + len(c) - 1, count=64)
    except Exception:   # noqa: BLE001 - hlt ends the run
        pass
    return bytes(m.mem_read(data + 0x40, 10))


TRACE_OURS = bool(os.environ.get("EQUIV_TRACE"))   # debugging: print every instruction address of our run
NATIVE_SRET = [0, 0]         # (round 19, nrvo) the hidden return slot of the function under test (native mode, struct return)
NATIVE_CTOR = False         # (round 19) native mode, the function under test is a constructor (`??0...`)
NATIVE_DTOR = False         # (round 18) native mode, the function under test is a destructor (`??1...`)
NATIVE_CI = {}              # (round 18, native) math name -> original address of its `__CI<name>` (x87-register-argument CRT routine)
# (round 21, natsteps) clang -O0 runs about 4-8x the instructions of MSVC's code for the same source: ours gets 8x
# the original's budget in --native (the original's budget is unchanged); 12 of 23 nf2 timeouts passed with --steps 400000.
NATIVE_STEP_MULT = 8
# (integ3, repstep) Unicorn charges one step per iteration of a rep string instruction (`rep movsd` over n words costs
# n + 1 steps), while the same copy written as a loop, or compiled by clang into one, costs a few instructions per
# element, and per byte when the loop moves bytes. The step budget stands for the work the original did, so our run
# gets, on top of its multiple of the original's budget, REP_STEP_PER_BYTE steps for every byte the original's run
# moved, stored or compared with rep string instructions (capped at REP_STEP_CAP). This is a budget, not a comparison:
# our run is still compared in full, and code that runs away still runs out of steps. A byte loop is load, store,
# two pointer steps, compare/decrement and branch: 6 instructions per byte; 8 leaves MSVC's volatile and indexed forms
# room. --wine runs (clang -O0, NATIVE_STEP_MULT) get NATIVE_STEP_MULT times as many per byte.
REP_STEP_PER_BYTE = 8
REP_STEP_CAP = 4000000
_REP_ELEM = {"b": 1, "w": 2, "d": 4, "q": 8}
NATIVE_MODE = False         # (round 18) verify(native=True) is running
NATIVE_FRAME = {}           # (wine1, natobj) the clang object's function under test, for its frame's variables (lazy)
TOUCHED_CALLS = set()     # (integ6, D159) every call / tail-jump target either side reached in this check's runs
NATIVE_NARROW = {}        # (round 19, natnarrow) original address -> {stack word index: bit width} of declared bool/char/short parameters
NATIVE_BOOL = set()         # (round 18, native) original addresses of callees our source declares to return bool
NATIVE_F64 = set()          # (round 24, fretwide) original addresses of callees our clang object declares to return double
X87_NAN = struct.unpack("<d", bytes.fromhex("000000000000f8ff"))[0]     # the x87 "indefinite" NaN
# MSVC's `vector constructor iterator` & co: our compile emits its own copy (a COMDAT), the original calls the
# XBE's one out of line (FUN_00011520), so they pair like any callee instead of running in place
VECTOR_ITERATORS = ("??_H@", "??_I@", "??_L@", "??_M@")
INTRINSIC_NAMES = {"_memcpy", "_memmove", "_memset", "_memcmp", "_strlen", "_strcmp", "_stricmp", "__stricmp",
                   "_strncmp", "__strnicmp", "_strcpy", "_strcat", "__ReadWriteBarrier"} | {"_" + k for k in MATH1} | \
    {"_" + k for k in MATH2}


# ---------------------------------------------------------------------------------------------
# The XBE's own CRT routines, found by behaviour (memcpy & co. are inlined in some code and called in
# other code; executing the real routine on both sides makes that difference disappear).
CRT_REGION = (0x340000, 0x364840)
CRT_CACHE = os.path.join(ROOT, "build/equiv/crt2.json")      # (round 18: tightened _strcmp probe)


def _crt_probe(prog, addr, args, buffers, float_args=None, steps=200000):
    """Call a cdecl function on a scratch machine; returns (eax, st0 or None, memory reader) or None."""
    from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_MEM_UNMAPPED, UcError
    from unicorn import x86_const as u
    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    mapped = set()

    def unm(uc_, access, a, size, value, _):
        pg = a & ~0xFFF
        if pg in mapped:
            return True
        mapped.add(pg)
        if IMAGE_LO <= pg < IMAGE_HI:
            uc_.mem_map(pg, PAGE)
            uc_.mem_write(pg, prog.image_page(pg))
            return True
        if 0x50000000 <= pg < 0x50100000 or pg < 0x10000:
            uc_.mem_map(pg, PAGE)
            return True
        return False
    uc.hook_add(UC_HOOK_MEM_UNMAPPED, unm)
    uc.mem_map(STACK_LO, STACK_HI - STACK_LO)
    uc.mem_map(TRAMP, PAGE)
    uc.mem_write(TRAMP, b"\xf4" * PAGE)
    uc.reg_write(u.UC_X86_REG_FPCW, 0x027F)
    for a, data in buffers.items():
        unm(uc, 0, a, 1, 0, None)
        uc.mem_write(a, data)
    words = list(args)
    stack = struct.pack("<I", SENTINEL) + b"".join(struct.pack("<I", w & M32) for w in words) + bytes(64)
    uc.mem_write(ENTRY_ESP, stack)
    uc.reg_write(u.UC_X86_REG_ESP, ENTRY_ESP)
    try:
        uc.emu_start(addr, SENTINEL, count=steps)
    except UcError:
        return None
    if uc.reg_read(u.UC_X86_REG_EIP) != SENTINEL or uc.reg_read(u.UC_X86_REG_ESP) != ENTRY_ESP + 4:
        return None
    top = (uc.reg_read(u.UC_X86_REG_FPSW) >> 11) & 7
    st0 = _x87_value(uc.reg_read(u.UC_X86_REG_FP0 + top)) if (8 - top) % 8 else None
    return uc.reg_read(u.UC_X86_REG_EAX), st0, (lambda a, n: bytes(uc.mem_read(a, n)))


def _dwords(d):
    return list(struct.unpack("<II", struct.pack("<d", d)))


def _is_crt(prog, addr, name):
    A, B = 0x50000100, 0x50000800
    try:
        if name in ("_memcpy", "_memmove"):
            src = bytes(range(1, 40))
            r = _crt_probe(prog, addr, [A, B, 37], {B: src, A: b"\xee" * 64})
            return bool(r) and r[0] == A and r[2](A, 38) == src[:37] + b"\xee"
        if name == "_memset":
            r = _crt_probe(prog, addr, [A, 0x1AB, 37], {A: b"\x11" * 64})
            return bool(r) and r[0] == A and r[2](A, 38) == b"\xab" * 37 + b"\x11"
        if name == "_strlen":
            r = _crt_probe(prog, addr, [A], {A: b"hello world\0"})
            r2 = _crt_probe(prog, addr, [A], {A: b"\0"})
            return bool(r and r2) and r[0] == 11 and r2[0] == 0
        if name in ("_strcmp", "__stricmp", "_strncmp"):
            n3 = [3] if name == "_strncmp" else []
            a1 = _crt_probe(prog, addr, [A, B] + n3, {A: b"abcx\0", B: b"abcy\0"})
            a2 = _crt_probe(prog, addr, [A, B] + n3, {A: b"abd\0", B: b"abc\0"})
            a3 = _crt_probe(prog, addr, [A, B] + n3, {A: b"ABC\0", B: b"abc\0"})
            if not (a1 and a2 and a3):
                return False
            if "crtprobe" not in EQUIV_OFF:
                # (round 18, crtprobe) equal one-byte strings with different bytes behind their NUL: a wide-character
                # compare (0x346e5a, `_wcscmp`) passed the three probes above and was bound as `_strcmp`
                a4 = _crt_probe(prog, addr, [A, B] + n3, {A: b"a\0zzzzz\0", B: b"a\0yyyyy\0"})
                if not a4 or a4[0] != 0:
                    return False
            sgn = lambda v: 0 if v == 0 else (-1 if v & 0x80000000 else 1)
            want = {"_strcmp": (-1, 1, -1), "__stricmp": (-1, 1, 0), "_strncmp": (0, 1, -1)}[name]
            return (sgn(a1[0]), sgn(a2[0]), sgn(a3[0])) == want
        if name in ("_strcpy", "_strcat"):
            r = _crt_probe(prog, addr, [A, B], {A: b"xy\0zzzzzz", B: b"abc\0"})
            want = b"abc\0" if name == "_strcpy" else b"xyabc\0"
            return bool(r) and r[0] == A and r[2](A, len(want)) == want
        if name[1:] in MATH1:
            for x in (0.375, 2.75, -1.625):
                try:
                    want = MATH1[name[1:]](x)
                except ValueError:
                    continue
                r = _crt_probe(prog, addr, _dwords(x), {})
                if not (r and r[1] is not None and _feq(r[1], want, 1e-9, 1e-12)):
                    return False
            return True
        if name[1:] in MATH2:
            for x, y in ((0.375, 1.5), (2.75, -0.5), (7.0, 2.5)):
                try:
                    want = MATH2[name[1:]](x, y)
                except ValueError:
                    continue
                r = _crt_probe(prog, addr, _dwords(x) + _dwords(y), {})
                if not (r and r[1] is not None and _feq(r[1], want, 1e-9, 1e-12)):
                    return False
            return True
    except Exception:
        return False
    return False


def crt_table(prog):
    """{CRT name: address} for the XBE's CRT routines, cached in build/equiv/crt.json."""
    if os.path.exists(CRT_CACHE):
        return json.load(open(CRT_CACHE))
    found = {}
    names = ["_memcpy", "_memset", "_strlen", "_strcmp", "__stricmp", "_strncmp", "_strcpy", "_strcat",
             "_memmove"] + ["_" + k for k in MATH1 if k != "fabs"] + ["_" + k for k in MATH2]
    cands = sorted(a for a in prog.funcs if CRT_REGION[0] <= a < CRT_REGION[1] and prog.callee_pop(a) == 0)
    for name in names:
        for a in cands:
            if a in found.values() and name != "_memmove":
                continue
            if _is_crt(prog, a, name):
                found[name] = a
                break
    os.makedirs(os.path.dirname(CRT_CACHE), exist_ok=True)
    json.dump({k: v for k, v in found.items()}, open(CRT_CACHE, "w"), indent=1)
    return found


# ---------------------------------------------------------------------------------------------
# Deterministic fuzz values.
def mix(*xs):
    h = 0x9E3779B97F4A7C15
    for x in xs:
        h ^= x & M64
        h = (h * 0xBF58476D1CE4E5B9) & M64
        h ^= h >> 31
        h = (h * 0x94D049BB133111EB) & M64
        h ^= h >> 29
    return h


FLOATS = [0.0, 1.0, 0.5, -1.0, 2.0, 10.0, 100.0, 0.25, 3.14159, -0.5, 1000.0, 0.001, 0.75, -2.0, 5.0, 64.0]


def f32bits(f):
    return struct.unpack("<I", struct.pack("<f", f))[0]


def fuzz_value(h, kind="any"):
    """A 32-bit value shaped like real data: zero, small ints, heap pointers, floats, flags."""
    sel = h & 15
    r = h >> 4
    if kind == "ptr":
        return 0 if sel == 0 else HEAP + ((r % HEAP_SIZE) & ~3)
    if kind == "f32":
        return f32bits(FLOATS[r % len(FLOATS)] * (1.0 if sel < 12 else (1 + (r >> 8) % 1000) / 37.0))
    if kind == "b8":
        return r & 1
    if kind in ("i8", "i16", "i32") and sel < 9:
        return 0 if sel < 4 else r % 8
    if kind == "tame":         # mostly small numbers and pointers: loop bounds stay small
        if sel <= 3:
            return 0
        if sel <= 6:
            return HEAP + ((r % HEAP_SIZE) & ~3)
        if sel <= 12:
            return r % 16
        return f32bits(FLOATS[r % len(FLOATS)])
    if sel <= 2:
        return 0
    if sel <= 5:
        return HEAP + ((r % HEAP_SIZE) & ~3)
    if sel <= 7:
        return r % 8
    if sel == 8:
        return r % 256
    if sel == 9:
        return M32
    if sel <= 11:
        return f32bits(FLOATS[r % len(FLOATS)])
    if sel == 12:
        return 1
    if sel == 13:
        return r & M32
    if sel == 14:
        return (r % 64) * 4
    return 1 << (r % 32)


_TEMPLATES = None


def templates():
    global _TEMPLATES
    if _TEMPLATES is None:
        _TEMPLATES = [struct.pack("<1024I", *[fuzz_value(mix(0x7E57, t, i), "any" if t < 32 else "tame")
                                              for i in range(1024)]) for t in range(64)]
    return _TEMPLATES


# ---------------------------------------------------------------------------------------------
class Fault(Exception):
    pass


class Machine:
    """Initial memory state for one input: a deterministic function of (seed, epoch, address)."""

    def __init__(self, prog, seed, globals_, pristine=False, dictionary=(), pointers=(), overlay=None, sentinels=(),
                 granges=None, oranges=None, rawplant=None):
        self.overlay = overlay or {}       # {(epoch, addr): bytes} forced by directed inputs
        self.granges = granges or {}       # (integ4, D152b) {global word: range cond}: drawn inside it, per epoch
        # (integ7, item 8; rev5 (b)) {object word: range cond}: the words of the object in ecx a range item names, drawn
        # inside it in every epoch (each stubbed call's havoc redraws memory: the word stays in range on both sides)
        self.oranges = oranges or {}
        self.rawplant = rawplant or {}      # (integ7) tests/test_orange_pair.py: words of later epochs' raw draws
        # (round 7) values a runaway walk compared its links against (`&tree.nil`): half the words of every
        # data page hold one of them, in every epoch, so list and tree walks end within a few links
        self.sentinels = tuple(sentinels)
        # memory modes: "narrow" folds every heap pointer into 512 bytes (begin/end ranges stay short);
        # "noise" fills memory with random bytes (copies and byte loads see distinct values)
        self.narrow = seed % 5 == 3
        self.noise = seed % 4 == 3
        # "stable": callees change no memory (a loop that calls something per element re-reads the same
        # bound every round, so it can end)
        self.stable = seed % 8 == 6
        self.prog = prog
        self.seed = seed
        self.globals = sorted(globals_)
        self.pristine = pristine
        self.dictionary = list(dictionary)
        self.pointers = list(pointers)
        self._cache = {}

    def page(self, page, epoch):
        if self.stable:
            epoch = 0
        key = (page, epoch)
        b = self._cache.get(key)
        if b is not None:
            return b
        if page < NULL_HI:
            b = bytes(PAGE)
        elif IMAGE_LO <= page < IMAGE_HI:
            b = self.prog.image_page(page)
            if not self.pristine:
                gs = [g for g in self.globals if page - 16 < g < page + PAGE]
                if gs:
                    buf = bytearray(b)
                    for g in gs:
                        for k in range(4):
                            a = g + 4 * k
                            if page <= a and a + 4 <= page + PAGE:
                                buf[a - page:a - page + 4] = struct.pack("<I", fuzz_value(mix(self.seed, epoch, a)))
                                if a in self.granges:
                                    # (integ4, D152b; rev5) a global a range item names: redrawn every epoch as any
                                    # global (a callee may write it), inside the range (the same on both sides)
                                    nb_ = _pre_range_fix(mix(self.seed, epoch, a), a, bytes(buf[a - page:a - page + 4]), 4,
                                                         self.granges[a], False)
                                    if nb_ is not None:
                                        buf[a - page:a - page + 4] = nb_
                    b = bytes(buf)
        elif self.noise and mix(self.seed, page, 0x401) & 1:     # half the pages: structured fields elsewhere
            import random
            b = random.Random(mix(self.seed, epoch, page, 0x9015E)).randbytes(PAGE)
        else:
            b = templates()[mix(self.seed, epoch, page) % 32 + (32 if self.seed % 2 else 0)]
            if self.narrow:
                w = list(struct.unpack("<1024I", b))
                b = struct.pack("<1024I", *[(HEAP + (v & 0x1FC)) if HEAP <= v < HEAP + HEAP_SIZE else v for v in w])
            if self.dictionary:
                # plant interesting values (the input's pointers, constants the code compares against)
                import random
                buf = bytearray(b)
                rnd = random.Random(mix(self.seed, epoch, page, 0xD1C7))
                for i, v in zip(rnd.choices(range(1024), k=192), rnd.choices(self.dictionary, k=192)):
                    struct.pack_into("<I", buf, 4 * i, v)
                if self.pointers:
                    # a small object graph: fields point back at the input objects (and just past them)
                    for i, v in zip(rnd.choices(range(1024), k=320), rnd.choices(self.pointers, k=320)):
                        struct.pack_into("<I", buf, 4 * i, v)
                b = bytes(buf)
        if self.sentinels and not IMAGE_LO <= page < IMAGE_HI:
            import array
            pat = self.__dict__.get("_sent_pat")
            if pat is None:
                # (the same positions on every page and epoch: drawing them per page made every remap slow)
                import random
                rnd = random.Random(mix(self.seed, 0x5E77))
                pat = self._sent_pat = [(i, self.sentinels[rnd.randrange(len(self.sentinels))])
                                        for i in range(1024) if rnd.random() < 0.5]
            arr = array.array("I", b)
            rot = mix(page, 0x5E78) % 1024           # (shifted per page, so a field offset isn't always one)
            for i, v in pat:
                arr[(i + rot) & 1023] = v
            b = arr.tobytes()
        if self.rawplant and epoch >= 1:
            rp_ = [(a, v) for a, v in self.rawplant.items() if page <= a and a + 4 <= page + PAGE]
            if rp_:
                buf = bytearray(b)
                for a, v in rp_:
                    buf[a - page:a - page + 4] = struct.pack("<I", v)
                b = bytes(buf)
        if self.oranges:
            hits_ = [a for a in self.oranges if page <= a and a + 4 <= page + PAGE]
            if hits_:
                # (integ7, item 8) after every other fill (sentinels too), before the overlay (a trap check's plant wins)
                buf = bytearray(b)
                for a in hits_:
                    cond_, guard_ = self.oranges[a]
                    if guard_ is not None:
                        # (rev5 (b)) the pair is drawn together each epoch: the word is repaired only where the guard
                        # (as this epoch draws it) holds; a guard on another page is read from that page's draw
                        ga_, gc_ = guard_
                        gb_ = bytes(buf[ga_ - page:ga_ - page + 4]) if page <= ga_ and ga_ + 4 <= page + PAGE else \
                            self._guard_bytes(ga_, epoch)
                        if not _pre_in(_pre_val(gb_, 4, gc_[5]), gc_):
                            continue
                    nb_ = _pre_range_fix(mix(self.seed, epoch, a, 0x0A7), a, bytes(buf[a - page:a - page + 4]), 4,
                                         cond_, False)
                    if nb_ is not None:
                        buf[a - page:a - page + 4] = nb_
                b = bytes(buf)
        if self.overlay:
            hits = [(a, v) for (e, a), v in self.overlay.items()
                    if (e == epoch or e == "*" or (isinstance(e, tuple) and epoch > e[1] and
                                                  (len(e) < 3 or epoch <= e[2]))) and page <= a < page + PAGE]
            if hits:
                buf = bytearray(b)
                for a, v in hits:
                    n = min(len(v), page + PAGE - a)
                    buf[a - page:a - page + n] = v[:n]
                b = bytes(buf)
        if len(self._cache) > 4096:
            self._cache.clear()
        self._cache[key] = b
        return b

    def _guard_bytes(self, ga, epoch):
        """(integ7, rev5 (b)) The guard word's 4 bytes in EPOCH, from its own page (a cycle reads it unrepaired)."""
        busy = self.__dict__.setdefault("_gbusy", set())
        if ga in busy:
            return bytes(4)
        busy.add(ga)
        try:
            return bytes(self.byte(ga + i, epoch) for i in range(4))
        finally:
            busy.discard(ga)

    def byte(self, addr, epoch):
        p = addr & ~0xFFF
        return self.page(p, epoch)[addr - p]


def _reserved(a):
    return any(lo <= a < hi for lo, hi in RESERVED)


def _plant_words():
    """(integ7, rev5) [(kind, index or offset, word)] of EQUIV_ON's `plant:sK=0xV` (stack word K of the input) and
    `plant:this+0xOFF=0xV` (the word of the object in ecx, every epoch) entries: regress cases only."""
    out = []
    for x in EQUIV_ON:
        m = re.match(r"^plant:(?:s(\d+)|this\+0x([0-9a-fA-F]+))=(0x[0-9a-fA-F]+|\d+)$", x)
        if m:
            out.append(("s", int(m.group(1)), int(m.group(3), 0) & M32) if m.group(1) is not None else
                       ("this", int(m.group(2), 16), int(m.group(3), 0) & M32))

    return out


def _obj_word_ok(a):
    """(integ7, item 8) Is the word at A one the Machine draws per epoch (so a range item on it can be kept)?"""
    return a >= NULL_HI and a + 4 <= (1 << 32) and not STACK_LO <= a < STACK_HI and \
        not STACK_LO <= a + 3 < STACK_HI and not OURS <= a < OURS + OURS_SIZE and \
        not OURS <= a + 3 < OURS + OURS_SIZE and not _reserved(a) and not _reserved(a + 3)


def _oranges(pre, ecx):
    """(integ7, item 8) {address: range cond (with its type)} of the object-word range items for an input whose ecx is
    ECX (the words outside the drawn memory left out: their inputs are set aside)."""
    out = {}
    for it_ in pre or ():
        if it_[1] == "othis":
            a_ = (ecx + it_[3]) & M32
            if _obj_word_ok(a_):
                # (integ7, rev5 (b)) a guarded word carries its guard (address, cond): repaired only where it holds
                out[a_] = (it_[5], ((ecx + it_[4][0]) & M32, it_[4][1]) if it_[4] else None)
    return out


def _x87_value(mant_exp):
    mant, exp = mant_exp
    sign = -1.0 if exp & 0x8000 else 1.0
    e = exp & 0x7FFF
    if e == 0x7FFF:
        return float("nan") if mant & ((1 << 63) - 1) else sign * float("inf")
    if mant == 0:
        return 0.0 * sign
    try:
        return sign * math.ldexp(mant, e - 16383 - 63)
    except OverflowError:
        return sign * float("inf")


X87_STORES = ("fst", "fstp", "fist", "fistp", "fisttp", "fbstp", "fnstcw", "fstcw", "fnstsw", "fstsw", "fnstenv",
              "fstenv", "fnsave", "fsave")
HIGH_BYTE = {"ah": ("eax", "ax"), "ch": ("ecx", "cx"), "dh": ("edx", "dx"), "bh": ("ebx", "bx")}
LOW_PART = {"eax": ("al", "ax"), "ecx": ("cl", "cx"), "edx": ("dl", "dx"), "ebx": ("bl", "bx")}
FARITH = ("fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp", "fmul", "fmulp", "fdiv", "fdivp", "fdivr", "fdivrp")
FCMP = ("fcom", "fcomp", "fucom", "fucomp", "fcompp", "fucompp", "fcomi", "fcomip", "fucomi", "fucomip", "ftst")


class Run:
    """One execution of one function (original or ours) on one input."""

    def __init__(self, prog, view, machine, inp, ours_image=None, sig=None, max_steps=50000,
                 own_float_ret=False, coverage=None, helpers=None):
        self.prog, self.view, self.m, self.inp = prog, view, machine, inp
        self.ours_image = ours_image
        self.ours_code = OURS_CODE.get(id(ours_image[1])) if ours_image is not None and "codewdata" not in EQUIV_OFF else None
        self.sig = sig
        self.max_steps = max_steps
        self.own_float_ret = own_float_ret
        self.coverage = coverage
        self.helpers = helpers or {}
        self.calls = []
        self.x87_under = None       # (round 28, x87conv) (address, calls made) of the first read of an empty x87 register
        self.x87_full = None        # (round 28) the epoch (no call since) in which the last x87 instruction left all 8 registers full
        self.segments = []          # per call boundary: {addr: byte}
        self.seg_stores = set()     # (round 22, stackval) non-stack bytes the code stored since the last call
        self.seg_stack_written = set()  # ... and stack bytes
        self.seg_fpu = []           # per segment: {dword addr: size} written by fst/fstp
        self.cur_fpu = {}
        self.epoch = 0
        self.mapped = set()
        self.stack_fpu = {}
        self.tracked = set()
        self.save_slots = set()     # stack slots holding saved callee-saved registers
        self.stack_written = set()  # stack bytes written since entry (uninitialised bytes are not compared)
        self.func_stack_written = set()
        self.reg_width = {}         # register -> bits its last write set (8 for setcc al, ...)
        self.reg_dirty = set()      # registers some instruction other than a pop has written
        self.push_width = {}        # stack slot -> bits of the register pushed there
        self.array_written = set()  # stack bytes stored like array elements (indexed, via a pointer, rep)
        self.fill_byte = {}         # stack byte -> (call, argument, -1, start) of a byte out-parameter fill
        self.spec_fill = set()      # (round 18) words only a stub's speculative window fill wrote
        self.fill_src = {}          # stack word -> (call, argument, offset) of the stub fill that wrote it
        self.fill_owner = {}        # stack word -> the out-parameter pointer whose fill wrote it  # ... by the function itself (not by a stub's out-param write)
        self.helper_ret = None
        self.prev_jcc = None
        self.fault = None
        self.bool_ub = False        # (round 18) a `testb $1` over a byte that is neither 0 nor 1
        self.bool_fix = 0           # (chk1, boolexpl) a counterfactual run of ours: such a byte read as a bool (1: true, 2: raw)
        self.bool_fix_at = None     # ... (address of the next instruction, what to set there, the byte's value)
        self.ub_at = {}             # (chk1) UB kind -> calls the run had made when it was first seen (time order)
        self.code_write = None      # first store into code (ours or the original's .text): self-modifying
        self.copy_ub = None         # (wine1, intrub) an inlined strcpy/strcat call whose strings overlap
        self.ro_write = None        # (wine1, rowrite) first store into the original's .rdata (a string literal)
        self.frame_escape = None    # (wine1, fescape) a frame array indexed out of the whole stack region
        self.cur_insn = None
        self.edges = set()
        self.executed = set()
        self.loads = {r: (("entry", r), 4, 0, r, (), None) for r in ("eax", "ecx", "edx", "ebx", "esi", "edi")}
        # register -> (address, size, epoch) it was last loaded from; entry registers are inputs too
        self.last_cmp = None
        self.prev_set = None
        self.cmp_obs = {}           # jcc -> observation of the comparison that fed it
        self.cmp_obs2 = {}          # ... the second time (a loop's next iteration)
        self.str_obs = []           # compares of a buffer with a literal in .rdata (directed inputs plant it)
        self.modelled = 0           # (integ10, D181) stub calls run as SNPRINTF_MODELS' behaviour
        self.memfwd = 0             # (integ1, rev4) overlapping memcpy calls of ours performed as a forward copy (memfwd)
        self.str_eq = []            # (integ1, strcase) our strcmp-family calls: (epoch, first string's address, second string)
        self.deref_obs = []         # (round 13, objptr) [(pointer key, its source, disp)] (directed inputs)
        self.byte_bufs = {}         # byte compare site -> (address, epoch) of the first byte it compared
        self.byte_seq = []          # constants chars were compared with, in order
        self.copy_src = {}          # stack byte -> (heap/global byte it was copied from, epoch, stack byte)
        self._str_seen = {}         # (site, literal address) -> recorded; site -> (esi, edi, ecx) of the last rep cmps
        self._str_walks = []        # (literal lo, hi, buffer - literal) of each compare recorded
        self.term_kill = {}         # (x64t10, strterm) stack word -> its stub fill a `buf[n] = 0` store replaced, and n's source
        self.jcc_count = Counter()  # jcc -> times executed (hot loops of a run that timed out)
        self.varargs = set()        # callees our source declares with `...`
        self.local_entries = set()  # functions of our own object entered so far (their prologues are known)
        self.loop_limits = None     # jcc -> most rounds before the run counts as timed out (runaway loops)
        self.loop_abort = False
        self.nsteps = 0             # instructions executed (the step-budget probe sizes long loops by it)
        self.rep_bytes = 0          # (integ3, repstep) bytes rep string instructions moved, stored or compared
        self.noreturn = False       # the run ended in a call to a function that never returns
        self.abs_loads = set()      # addresses read as fixed addresses (`fld [0x3f32e0]`)
        self.stack_src = {}         # stack word -> source of the register stored there (directed inputs)
        self.fstack = []            # x87 stack: where each value was loaded from (None: computed)
        self.fpu_cmp = None         # the last float comparison (read back by fnstsw/sahf or fcomi)
        self.fmem = {}              # (round 9) address -> (x87 stack entry, size, store insn) of a steerable float stored there
        self.fmem_keep = None       # (insn address, address) of a store that keeps the fmem entry (fabs in memory)
        self.ftol_pending = None    # (round 9) the steerable float a running __ftol2 converts
        self.float_loads = []       # (round 9) (epoch, address, size) of floats the x87 read from memory
        self.eq_links = {}          # (round 9) input source -> another one this run found equal to it
        self.prefill_src = {}       # (round 9) stack byte -> (call, argument) of a byte out-parameter the function had set
        self.load_pc = {}           # (round 9) register -> (instruction, address) of its last load from memory
        self.stack_pc = {}          # (round 9) stack word -> the load of the value stored there (stack_src)
        self.addr_pc = {}           # (round 9) address -> the instruction that loaded a register from it
        self.out_ptrs = []          # (round 9) (call, argument, frame address) of each local passed by pointer
        self.idx_fills = set()      # (round 10) (call, argument, offset) of stub-filled words used as a stack-array index
        self.count_pcs = None       # (round 9) loads of loop counts: a discovery run plants small values there
        self.count_plants = {}      # (round 9) (epoch, address) -> bytes planted by those loads
        self.count_diffs = {}       # (round 10) `sub end, begin` of a loop bound -> the transforms after it (discovery runs)
        self.sub_pc = {}            # (round 10) register -> (sub instruction, index of its step, source) of `end - begin`
        self.count_walks = {}       # (round 10) compare of a runaway walk -> the operand holding the sentinel (or "zero")
        self.count_tiny = False     # (round 10) discovery runs plant counts of 0 or 1 (a pair loop over everything collected)
        self.walk_rounds = Counter()    # (round 10) compare -> rounds since its last plant (discovery runs)
        self.walk_heads = {}        # (round 11, walkheads) the top test of a walk (`cmp eax, edx; je` before it) -> its compare
        self.walk_seen = {}         # (round 11) (epoch, address) of every link a walk compare loaded -> the walk that did
        self.walk_inst = Counter()  # (round 11) walk compare -> walks it ran so far (a new one at its top test or a plant)
        self.walk_prev = {}         # (round 11) walk compare -> the node its link register held at the last round
        self.walk_disp = {}         # (round 11) walk compare -> offset of the link in a node (`mov eax, [eax+0xc]`)
        self.const_src = {}         # (round 9) register -> the compare that decided the constant it holds (`mov bl, 1` after a jne)
        self.last_jcc_obs = None    # (round 9) the compare the latest jcc branched on
        self.since_jcc = 99         # (round 9) instructions since the latest jcc
        self.prologue = view.prologue()
        self.pointee_sizes = {}     # callee address -> {arg index: bytes}
        self.intrinsics = {}        # unresolved CRT symbol address -> name, executed semantically
        self.local_code = None      # (lo, hi) of our object's own code, executed rather than stubbed
        self.slot_arity = None      # (unused)
        self.ecx_dirty = False      # ecx written since entry or the last call
        self.last_insn = None       # (address, eflags) of the previous instruction hook
        self.cur_dec = None         # (chk1) the instruction the last hook decoded, and the one before it
        self.last_dec = None
        self.rmw_undo = None        # (round 14, rmwundo) (insn address, [(address, old bytes)]) of a read-modify-write's stores
        self.prev_esp = ENTRY_ESP
        self.convs = {}             # callee address -> argument locations (// equiv-conv)
        self.orig_entry = None      # the original's address of the function under test
        self.addr_taken = set()     # stack addresses the function computed with lea (starts of its objects)
        self.self_alias = None      # our run: the original's address of the function under test
        self.huge_rep = False       # a rep string instruction ran with a count over 4 MB
        self.big_rep = False        # (round 18) ... or over 2048: clang's -O0 loops need 8x the steps of one rep
        self.max_mapped = 0         # most pages mapped at once (memory-hungry runs)
        self.vcall_mismatch = None  # (cl4) (call index, bytes our indirect call takes, bytes the original's takes)
        self.abi_mismatch = None    # (call index, callee, bytes our declaration pops, bytes it really pops)
        self.cookies = set()        # values read from the /GS cookie global
        self.cdecl_site = False     # (round 8) the current call is proven cdecl by the caller's cleanup
        self.smashed = None         # (round 8) where a store overran into the return address or a saved register
        self.smash_words = set()    # (chk1, smashexpl) stack words an overrun store wrote (not written since)
        self.smash_kind = None      # (chk1, smashexpl) what it hit: "ret" (the return address), "save" (a live saved slot),
                                    # "arg" (an incoming argument word, smasharg)
        self.xl_last = {}           # (round 20, xlocal) stack byte (tri1; word with EQUIV_OFF=xlbyte) -> (kind of the last store, 'idx' or 'plain', insn)
        self.xl_pending = {}        # ... words both kinds of store wrote: word -> kind of the latest store
        self.xl_fill = set()        # (tri1, xlfill) frame bytes a string instruction (`rep stos`/`movs`) wrote: an array's
        self.xlocal = None          # ... the instruction that read such a word back with the other kind of access
        self.uninit_read = None     # (round 20, uninitmask) the instruction that read a frame word nothing wrote
        self.uninit_vals = set()    # ... the values it read (the caller's ecx in a reserved slot, stale stack)
        self.cdecl_slots = set()    # (operand, address) of the fields indirect calls proven cdecl went through
        self.eax_def = None         # what last set eax: ("call" | "insn", bits), and whether code read it since
        self.eax_read = False
        self.eax_vread = False      # (round 8) ... read as a value, not only dereferenced
        self.cookie_bad = None      # the cookie check got something else in ecx (before call #n)
        self.decls = {}             # callee address -> our declaration's signature (our run only)
        self.caller_cleans = set()  # callees with a plain ret whose original callers pop the arguments
        self.ax_status = False      # ax's upper bytes last came from fnstsw (a float branch's status word)
        self.wild_check = False     # stop at control flow that leaves known code (fault:wild_jump/wild_call)
        self.rep_obs = None         # the first rep string instruction with a huge count: where ecx came from
        self.fill_pre = {}          # (call, arg, offset) -> the function's own word a callee-extent fill replaced
        self.x87_range = False      # (round 21, x87range) the original ran fptan/fsin/fcos on an operand beyond +-2^63
        self.ambig_calls = {}       # (round 22, vsplit) indirect call -> words pending before it, its pop a guess
        self.cpop = None
        self.vp = {}                # (round 21, vptrkeep) register -> (word address, value, epoch, calls so far, base entry)
        self.vp_until = {}          # (integ3, objkeep end) word address -> the last epoch a kept object pointer holds in
        self.vp_havoc = {}          # ... word address -> (value, epoch) of a pointer-word the stubs' memory havoc changed under a register
        self.fill_watch = {}        # stack byte -> such a fill, until the function rewrites it
        self.fill_readback = set()  # fills whose replaced word the function read back before rewriting it

    # -- setup ---------------------------------------------------------------------------------
    def _setup(self):
        from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED, \
            UC_HOOK_MEM_WRITE, UC_HOOK_INTR
        from unicorn import x86_const as u
        uc = self.uc = Uc(UC_ARCH_X86, UC_MODE_32)
        _fast_uc(uc)

        def desc(base, limit, access, flags):
            return struct.pack("<HHBBBB", limit & 0xFFFF, base & 0xFFFF, (base >> 16) & 0xFF, access,
                               ((limit >> 16) & 0xF) | (flags << 4), (base >> 24) & 0xFF)
        uc.mem_map(GDT, PAGE)
        gdt = b"\0" * 8 + desc(0, 0xFFFFF, 0x9A, 0xC) + desc(0, 0xFFFFF, 0x92, 0xC) + desc(TIB, 0xFFF, 0x92, 0x4)
        uc.mem_write(GDT, gdt)
        uc.reg_write(u.UC_X86_REG_GDTR, (0, GDT, len(gdt) - 1, 0))
        uc.reg_write(u.UC_X86_REG_FS, 3 * 8)
        for seg in ("SS", "DS", "ES"):
            uc.reg_write(getattr(u, "UC_X86_REG_" + seg), 2 * 8)
        uc.mem_map(TIB, PAGE)
        uc.mem_write(TIB, struct.pack("<I", M32) + b"\0" * (PAGE - 4))
        uc.mem_map(STACK_LO, STACK_HI - STACK_LO)
        uc.mem_write(STACK_LO, struct.pack("<I", STACK_FILL) * ((STACK_HI - STACK_LO) // 4))
        # trampolines: [p/4*16] ret p ; [0x800 + p/4*16] fld dword [FSLOT]; ret p
        tr = bytearray(b"\xf4" * PAGE)
        for k in range(64):
            tr[k * 16:k * 16 + 3] = b"\xc2" + struct.pack("<H", 4 * k)
            tr[0x400 + k * 16:0x400 + k * 16 + 9] = b"\xdd\x05" + struct.pack("<I", FSLOT) + b"\xc2" + \
                struct.pack("<H", 4 * k)
            tr[0x800 + k * 16:0x800 + k * 16 + 9] = b"\xd9\x05" + struct.pack("<I", FSLOT) + b"\xc2" + \
                struct.pack("<H", 4 * k)
        tr[0xD00:0xD07] = b"\xdb\x2d" + struct.pack("<I", FSLOT) + b"\xc3"    # (round 18) fld tbyte [FSLOT]; ret
        # (round 11, x87args) [0xC00 + 2 * (3 - n)]: n x `fstp st(0)` (a callee's x87 register arguments), then on
        # to the trampoline whose address is at FSLOT + 0x10
        tr[0xC00:0xC0C] = b"\xdd\xd8" * 3 + b"\xff\x25" + struct.pack("<I", FSLOT + 0x10)
        uc.mem_map(TRAMP, PAGE)
        uc.mem_write(TRAMP, bytes(tr))
        if self.ours_image is not None:
            base, img = self.ours_image
            uc.mem_map(OURS, OURS_SIZE)
            uc.mem_write(base, img)
        uc.reg_write(u.UC_X86_REG_FPCW, 0x027F)
        inp = self.inp
        for r, v in inp["regs"].items():
            uc.reg_write(getattr(u, "UC_X86_REG_" + r.upper()), v)
        esp = ENTRY_ESP
        uc.mem_write(esp, struct.pack("<I", SENTINEL) + struct.pack("<%dI" % len(inp["stack"]), *inp["stack"]))
        uc.reg_write(u.UC_X86_REG_ESP, esp)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._on_unmapped)
        uc.hook_add(UC_HOOK_MEM_WRITE, self._on_write)
        uc.hook_add(UC_HOOK_CODE, self._on_code)
        uc.hook_add(UC_HOOK_INTR, self._on_intr)
        self.u = u

    # -- hooks ---------------------------------------------------------------------------------
    def _on_unmapped(self, uc, access, addr, size, value, _):
        WORKN["unmapped"] += 1
        page = addr & ~0xFFF
        if _reserved(addr):
            self.fault = self.fault or ("bad_access", addr)
            return False
        if len(self.mapped) > 1000:
            self.fault = self.fault or ("too_many_pages", addr)
            return False
        try:
            uc.mem_map(page, PAGE)
        except Exception:
            self.fault = self.fault or ("map_failed", addr)
            return False
        uc.mem_write(page, self.m.page(page, self.epoch))
        self.mapped.add(page)
        # an access straddling two pages
        if (addr + size - 1) & ~0xFFF != page and (addr + size - 1) & ~0xFFF not in self.mapped:
            p2 = (addr + size - 1) & ~0xFFF
            if not _reserved(p2):
                uc.mem_map(p2, PAGE)
                uc.mem_write(p2, self.m.page(p2, self.epoch))
                self.mapped.add(p2)
        return True

    def _on_write(self, uc, access, addr, size, value, _):
        WORKN["writes"] += 1
        ci0 = self.cur_insn
        if size > 1 and addr & (size - 1) and ci0 is not None and ci0.mnemonic in RMW_MNEMS and ci0.mem is not None and \
                "rmwundo" not in EQUIV_OFF:
            # (round 14, rmwundo) the unaligned store of a read-modify-write instruction: remember the bytes it replaces.
            # Unicorn can restart such an instruction after its store (the code hook fires again for the same address,
            # 0x0025b970's `inc dword [0x27]`): the re-execution would apply `inc` twice (_on_code puts them back).
            # Unaligned only: it is the one case seen, and a read of the old bytes at every aligned `add [m], r` slows
            # the Bink decoder (0x003341e0) by a third
            try:
                old_ = bytes(uc.mem_read(addr, size))
            except Exception:   # noqa: BLE001
                old_ = None
            if old_ is not None:
                if self.rmw_undo is None or self.rmw_undo[0] != ci0.addr:
                    self.rmw_undo = (ci0.addr, [])
                self.rmw_undo[1].append((addr, old_))
        if self.fmem:
            # (round 9, fprov) a stored steerable float overwritten by anything but its own store (or a fabs
            # mask applied in memory, `and dword [esp+4], 0x7fffffff`) is no longer that value
            ci = self.cur_insn
            for x in [x for x, e in self.fmem.items() if x < addr + size and addr < x + e[1]]:
                if ci is not None and (ci.addr == self.fmem[x][2] or self.fmem_keep == (ci.addr, x)):
                    continue
                self.fmem.pop(x, None)
        if not STACK_LO <= addr < STACK_HI and size <= 8:
            self.seg_stores.update(range(addr, addr + size))
        elif size <= 16:
            self.seg_stack_written.update(range(addr, addr + size))
        if STACK_LO <= addr < STACK_HI:
            ci = self.cur_insn
            sw_ = False         # (chk1) this store is an overrun: its words are the overrun's (smash_words)
            if self.cookies and ci is not None and "gs_overrun" not in self.ub_at and addr < ENTRY_ESP and \
                    ci.mnemonic not in ("push", "call") and (ci.mnemonic.startswith(("rep", "stos", "movs")) or
                                                             (ci.mem is not None and (ci.mem[2] or ci.mem[1] not in ("esp", "ebp")))):
                # (wprove1, gsfail) an array-style store over the frame word holding the /GS cookie: the overrun the
                # cookie check will see, from this call on
                try:
                    if any(self._read_u32(w_) in self.cookies for w_ in range(addr & ~3, addr + size, 4)):
                        self.ub_at["gs_overrun"] = len(self.calls)
                except Exception:   # noqa: BLE001
                    pass
            if ci is not None and ci.mnemonic not in ("push", "call", "pushal", "pushfd") \
                    and "smash" not in EQUIV_OFF and addr < ENTRY_ESP + 4 and \
                    (ci.mnemonic.startswith(("rep", "stos", "movs")) or
                     (ci.mem is not None and (ci.mem[2] or ci.mem[1] not in ("esp", "ebp")))):
                # (round 8, smash) an array-style store (indexed, through a pointer, a string instruction) over
                # the return address or a live saved-register slot: a buffer overrun (`buf[len] = 0` with a
                # fuzzed len), undefined behaviour no real input causes. (Plain `mov [esp+k]` stores are left
                # alone: an argument word pushed once and rewritten for the next call can look like a save.)
                hit = range(addr & ~3, addr + size, 4)
                if any(x == ENTRY_ESP or (x in self.save_slots and x >= self.reg("esp")) for x in hit):
                    sw_ = True
                    if self.smashed is None:
                        self.smashed = ci.addr
                        self.smash_kind = "ret" if any(x == ENTRY_ESP for x in hit) else "save"
                        self.ub_at.setdefault("smash", len(self.calls))
            if ci is not None and ci.mem is not None and ci.mem[2] and \
                    ci.mem[1] in ("esp", "ebp") and not ci.mnemonic.startswith(("rep", "stos", "movs")) and \
                    ENTRY_ESP + 4 <= addr < ENTRY_ESP + 0x104 and "smasharg" not in EQUIV_OFF and \
                    (self.reg(ci.mem[1]) + _sx(ci.mem[4])) & M32 < ENTRY_ESP:
                # (x64t10, smasharg) the same overrun past the return address: an indexed store whose base is a local of
                # the frame (`tag[n] = 0`, tag at esp+0x34, n a fuzzed byte) landing in the incoming argument words.
                # Clang's frame puts its saved ebp where the original's argument word is, so the two differ there
                sw_ = True
                if self.smashed is None:
                    self.smashed = ci.addr
                    self.smash_kind = "arg"
                    self.ub_at.setdefault("smash", len(self.calls))
            if sw_:
                self.smash_words.update(range(addr & ~3, addr + size, 4))
            elif self.smash_words:
                self.smash_words.difference_update(range(addr & ~3, addr + size, 4))
            if ci is not None and ci.kind == "call" and self.helper_ret is None:
                self.save_slots.update(range(addr & ~3, addr + size, 4))   # a return address: never data
            elif self.helper_ret is not None:
                pass        # _chkstk/_ftol scratch: not data the function wrote
            elif not (ci is not None and ci.mnemonic == "push" and ci.addr in self.prologue):
                if ci is not None and ci.mnemonic not in ("push", "call") and addr < ENTRY_ESP and "xlocal" not in EQUIV_OFF:
                    # (round 20, xlocal) which kind of store wrote each word: through an index or a pointer (an array
                    # element), or at a plain frame offset (a named local); see the read check in _on_code
                    kind_ = "idx" if (ci.mnemonic.startswith(("rep", "stos", "movs")) or
                                      (ci.mem is not None and (ci.mem[2] or ci.mem[1] not in ("esp", "ebp")))) else "plain"
                    if kind_ == "idx" and ci.mem is not None and ci.mem[2] and ci.mem[1] in ("esp", "ebp") and \
                            not ci.mnemonic.startswith(("rep", "stos", "movs")) and self.reg(ci.mem[2]) == 0:
                        kind_ = "plain"     # element 0 of a frame array is in the array's extent: it is the array's own word
                    elif kind_ == "idx" and ci.mem is not None and not ci.mem[2] and ci.mem[1] not in ("esp", "ebp") and \
                            not ci.mnemonic.startswith(("rep", "stos", "movs")) and (addr & ~3) in self.addr_taken:
                        kind_ = "plain"     # `lea ebx, [esp+0x10]; mov [ebx], esi`: the local itself, through its address
                    # (tri1, xlbyte) per byte, not per word: `char buf[N] = {0}` is `mov byte [esp+k], 0` (plain) then
                    # `rep stosd` from esp+k+1 (idx), and `mov cl, [esp+k]` (plain) reads back the byte the plain store
                    # wrote, not the idx bytes beside it (0x00233c50, 0x000ba040, 0x00320540: every input was marked)
                    # (tri1, xlfill) a byte a string instruction of the function filled (`char *argv[64] = {0}`: `rep
                    # stosd`) is an array's own: a store by name into it (`argv[1] = p`, `mov [esp+0x1c], edx`) is an
                    # element store, as element 0's is (0x0008fca0: argv[1] set by name and read as argv[edi-1])
                    strfill_ = ci.mnemonic.startswith(("rep", "stos", "movs"))
                    for w_ in (range(addr & ~3, addr + size, 4) if "xlbyte" in EQUIV_OFF else range(addr, addr + size)):
                        if strfill_ and "xlfill" not in EQUIV_OFF:
                            self.xl_fill.add(w_)
                        k_ = "idx" if kind_ == "plain" and w_ in self.xl_fill else kind_
                        prev_ = self.xl_last.get(w_)
                        if w_ in self.xl_pending or (prev_ is not None and prev_[0] != k_ and prev_[1] != ci.addr):
                            self.xl_pending[w_] = k_
                        self.xl_last[w_] = (k_, ci.addr)
                self.stack_written.update(range(addr, addr + size))    # (prologue pushes allocate/save)
                self.func_stack_written.update(range(addr, addr + size))
                if ci is not None and ci.mnemonic not in ("push", "call") and (
                        ci.mnemonic.startswith(("rep", "stos", "movs")) or
                        (ci.mem is not None and (ci.mem[2] or ci.mem[1] not in ("esp", "ebp")))):
                    self.array_written.update(range(addr, addr + size))     # indexed/pointer/string store
                if "strterm" not in EQUIV_OFF:
                    self._note_term(ci, addr, size, value)
                for x in range(addr & ~3, addr + size, 4):
                    self.fill_src.pop(x, None)
                for x in range(addr, addr + size):
                    self.fill_byte.pop(x, None)
                    if self.prefill_src:
                        self.prefill_src.pop(x, None)
                if self.fill_watch:
                    for x in range(addr, addr + size):
                        self.fill_watch.pop(x, None)
            if self.cur_insn is not None and self.cur_insn.is_fpu_store:
                self.stack_fpu[addr] = size
            else:
                for a in range(addr & ~3, addr + size, 4):
                    self.stack_fpu.pop(a, None)
            return
        if TIB <= addr < TIB + PAGE:
            return
        if self.code_write is None and ((OURS <= addr < OURS + OURS_SIZE and (self.ours_code is None or any(
                lo_ <= addr < hi_ for lo_, hi_ in self.ours_code[0]) or addr >= self.ours_code[1]))
                or self.prog.text[0] <= addr < self.prog.text[1]):
            self.code_write = addr      # a fuzzed pointer into code: the store changes one side's instructions
        if self.ro_write is None and NATIVE_MODE and IMAGE_LO <= addr < IMAGE_HI and "rowrite" not in EQUIV_OFF and \
                any(lo_ <= addr < hi_ for lo_, hi_ in self.prog.rdata_ranges()):
            # (wine1, rowrite) a store through a fuzzed pointer into read-only data (an argument the input points at a
            # string literal the function references, `out` of luaO_chunkid): no real input writes a literal
            self.ro_write = addr
            self.ub_at.setdefault("ro_write", len(self.calls))
        if self.cur_insn is not None and self.cur_insn.is_fpu_store and size in (4, 8):
            self.cur_fpu[addr] = size

    def _on_intr(self, uc, intno, _):
        self.fault = self.fault or ("interrupt_%d" % intno, uc.reg_read(self.u.UC_X86_REG_EIP))
        uc.emu_stop()

    def reg(self, name):
        return self.uc.reg_read(_uc_regs()[name])

    def _ea(self, mem):
        seg, base, index, scale, disp, _ = mem
        a = disp
        if base:
            a += self.reg(base)
        if index:
            a += self.reg(index) * scale
        if seg == "fs":
            a += TIB
        return a & M32

    def _read_u32(self, a):
        if a > M32 - 3:
            # wraps around like the CPU's own access (Unicorn's mem_read doesn't: `call [ebx]` with ebx -1
            # read a different word than ours' `mov ebx, [ebx]`)
            return struct.unpack("<I", self._mem(a, 4))[0]
        try:
            return struct.unpack("<I", self.uc.mem_read(a, 4))[0]
        except Exception:
            # force a lazy map through an emulated-style access
            p = a & ~0xFFF
            if _reserved(a):
                self.fault_detail = a
                raise Fault("bad_access")
            for pg in {p, (a + 3) & ~0xFFF}:
                if pg not in self.mapped:
                    self.uc.mem_map(pg, PAGE)
                    self.uc.mem_write(pg, self.m.page(pg, self.epoch))
                    self.mapped.add(pg)
            return struct.unpack("<I", self.uc.mem_read(a, 4))[0]

    def _close_segment(self):
        """Snapshot every byte that differs from the segment's initial state (non-stack memory)."""
        snap = {}
        uc = self.uc
        pages = [(p, self.m.page(p, self.epoch)) for p in self.mapped]
        if self.ours_image is not None:
            base, img = self.ours_image
            for off in range(0, len(img), PAGE):
                chunk = img[off:off + PAGE]
                pages.append((base + off, chunk))
        for p, exp in pages:
            cur = bytes(uc.mem_read(p, len(exp)))
            if cur == exp:
                continue
            for c in range(0, len(exp), 64):
                if cur[c:c + 64] != exp[c:c + 64]:
                    for i in range(c, min(c + 64, len(exp))):
                        if cur[i] != exp[i]:
                            snap[p + i] = cur[i]
        self.segments.append(snap)
        self.seg_fpu.append(self.cur_fpu)
        self.cur_fpu = {}

    def _perturb(self):
        """After a stubbed call: the callee may have changed any non-stack memory."""
        self.max_mapped = max(self.max_mapped, len(self.mapped))
        if self.m.stable:
            return
        self.epoch += 1
        if self.fmem:       # (round 9) floats stored outside the stack are fresh memory now
            self.fmem = {x: e for x, e in self.fmem.items() if STACK_LO <= x < STACK_HI}
        keep = set()
        for p in self.mapped:
            if self.prog.text[0] <= p < self.prog.text[1]:
                keep.add(p)     # never touch code pages
            else:
                self.uc.mem_unmap(p, PAGE)    # remapped with the new epoch's contents on next touch
        self.mapped = keep

    def _mem(self, a, n, data=None):
        """Read (or write) n bytes, mapping lazily like an emulated access would."""
        if a + n > (1 << 32):                      # wraps around like the CPU's own string ops
            k = (1 << 32) - a
            if data is None:
                return self._mem(a, k) + self._mem(0, n - k)
            self._mem(a, k, data[:k])
            self._mem(0, n - k, data[k:])
            return None
        if POISON < a + n and a < POISON + 0x10000:     # the only unmapped reserved range
            raise Fault("intrinsic_access")
        if n > PAGE * (1000 - len(self.mapped)):
            raise Fault("too_many_pages")          # the original's inline loop would run out of pages too
        for pg in range(a & ~0xFFF, ((a + max(n, 1) - 1) & ~0xFFF) + PAGE, PAGE):
            if pg not in self.mapped and not any(lo <= pg < hi for lo, hi in RESERVED):
                self.uc.mem_map(pg, PAGE)
                self.uc.mem_write(pg, self.m.page(pg, self.epoch))
                self.mapped.add(pg)
        if data is None:
            return bytes(self.uc.mem_read(a, n))
        self.uc.mem_write(a, data)

    def _cstr(self, a, limit=1 << 16):
        out = bytearray()
        while len(out) < limit:
            chunk = self._mem(a + len(out), min(64, PAGE - ((a + len(out)) & 0xFFF)))
            k = chunk.find(b"\0")
            if k >= 0:
                return bytes(out + chunk[:k])
            out += chunk
        raise Fault("intrinsic_access")

    def _strcmp_lazy(self, a, b, n=None, fold=False):
        """(tri3, strlazy) strcmp / strncmp (N) / stricmp (FOLD: ASCII case, as bytes.lower) of the strings at A and B, reading
        byte by byte only up to the first difference or terminator: -1 (as M32), 0 or 1 by the first differing byte, unsigned."""
        i = 0
        while n is None or i < n:
            if i >= 1 << 16:
                raise Fault("intrinsic_access")
            ca, cb = self._mem((a + i) & M32, 1)[0], self._mem((b + i) & M32, 1)[0]
            if fold:
                ca += 32 if 65 <= ca <= 90 else 0
                cb += 32 if 65 <= cb <= 90 else 0
            if ca != cb:
                return M32 if ca < cb else 1
            if ca == 0:
                return 0
            i += 1
        return 0

    def _memcmp_lazy(self, a, b, n):
        """(tri3, strlazy) memcmp of N bytes at A and B, reading byte by byte only up to the first difference. (integ1)
        In chunks that stay within the pages of the bytes already reached on both sides (a page the byte loop would map
        anyway: no new fault), then by byte at the difference: a huge fuzzed n no longer costs a Python step per byte."""
        i = 0
        while i < n:
            pa, pb = (a + i) & M32, (b + i) & M32
            k = min(n - i, PAGE - (pa & (PAGE - 1)), PAGE - (pb & (PAGE - 1)), 256)
            ba, bb = self._mem(pa, k), self._mem(pb, k)
            if ba != bb:
                j = next(j for j in range(k) if ba[j] != bb[j])
                return M32 if ba[j] < bb[j] else 1
            i += k
        return 0

    def _str_overlap(self, n, d, s_):
        """(wine1, intrub) Whether strcpy/strcat(d, s_) reads source bytes it also reads or writes as the destination, from
        the memory as it is at the call (the source string with its terminator against the destination string, for strcat,
        and the bytes written after it)."""
        try:
            ls = len(self._cstr(s_)) + 1
            ld = len(self._cstr(d)) if n == "strcat" else 0
        except Fault:
            return False
        return s_ < d + ld + ls and d < s_ + ls

    def _own_struct_param(self, v):
        """(integ2, argfill) Is V the first stack word of one of the function's own by-value class parameters, by its
        signature (counted from the first stack argument, the hidden struct-return pointer first; only while every
        parameter before it is a scalar of known width)?"""
        sig = self.sig or {}
        params = sig.get("params")
        if not params:
            return False
        wi = 1 if sig.get("ret") == "struct" else 0
        for k in params:
            if k == "struct":
                return v == ENTRY_ESP + 4 + 4 * wi
            if k not in ("i32", "ptr", "f32", "b8", "i8", "i16", "f64", "i64"):
                return False
            wi += 2 if k in ("f64", "i64") else 1
        return False

    def _note_stack_write(self, dst, n):
        """(round 25, nf5, intrwrite) bytes an inlined CRT routine (memcpy, memset) wrote into the frame count as written, as the
        original's `rep movsd` does through the write hook: a local the function filled that way is not free room a later
        stub may fill (the vext rule); ours (clang copies structs through memcpy) otherwise looked unwritten"""
        if "intrwrite" in EQUIV_OFF or n <= 0 or n > 0x1000 or not (STACK_LO <= dst and dst + n <= STACK_HI):
            return
        rng = range(dst, dst + n)
        self.stack_written.update(rng)
        self.func_stack_written.update(rng)

    def _intrinsic(self, insn, name, tail):
        """A CRT routine the original inlined: do what it does, without a call-trace entry."""
        u = self.u
        esp = self.reg("esp")
        base = esp + 4 if tail else esp
        w = [self._read_u32(base + 4 * i) for i in range(4)]
        n = name.lstrip("_")
        eax, fres, fext = 0, None, None
        dbl = lambda i: struct.unpack("<d", struct.pack("<II", w[i], w[i + 1]))[0]
        if n in ("memcpy", "memmove"):
            # (integ2, D78) the ranges overlap on the 32-bit address circle: a copy that wraps around address 0
            # (memcpy(0, 0xffffffe6, 0x66), fuzzed pointers) overlaps as much as any other, and `rep movsd` wraps too
            ovl_ = n == "memcpy" and w[2] and w[0] != w[1] and NATIVE_MODE and \
                (((w[0] - w[1]) & M32) < w[2] or ((w[1] - w[0]) & M32) < w[2])
            if ovl_ and "memfwd" not in EQUIV_OFF and w[2] <= 1 << 20:
                # (integ1, rev4, memfwd) our memcpy over overlapping ranges runs as the original's inline copy does: forward,
                # dword by dword, then the remaining bytes (MSVC 7.1's `rep movsd; rep movsb`, and its unrolled struct
                # copies load/store pairs in the same order), each read after the stores before it. The input is then
                # compared as any other (memub set it aside, which hid later differences on such inputs: rev4's
                # 0x002233e0_native_memub_hidden). Over 1 MB: memub's set-aside as before
                nd_ = w[2] & ~3
                self.memfwd += 1
                for i_ in range(0, nd_, 4):
                    self._mem((w[0] + i_) & M32, 4, self._mem((w[1] + i_) & M32, 4))
                for i_ in range(nd_, w[2]):
                    self._mem((w[0] + i_) & M32, 1, self._mem((w[1] + i_) & M32, 1))
                self._note_stack_write(w[0], w[2])
                eax = w[0]
                ovl_ = None
            if ovl_ is None:
                pass
            elif n == "memcpy" and w[2] and w[0] != w[1] and self.copy_ub is None and NATIVE_MODE and \
                    "memub" not in EQUIV_OFF and "intrub" not in EQUIV_OFF and \
                    w[0] < (w[1] + w[2]) & M32 and w[1] < (w[0] + w[2]) & M32:
                # (tri3, memub) the source's own memcpy (clang's struct copies: `*a = *b`, `temp = *second`) with
                # overlapping ranges (C99 7.21.2.1: undefined; MSVC inlines it as a forward `rep movsd`, which reads what
                # it has written): the input proves nothing about either side, as intrub (see run_input)
                self.copy_ub = insn.addr
                self.ub_at.setdefault("copy_overlap", len(self.calls))
            if ovl_ is not None:
                self._mem(w[0], w[2], self._mem(w[1], w[2])) if w[2] else None
                self._note_stack_write(w[0], w[2])
                eax = w[0]
        elif n == "memset":
            if w[2]:
                self._mem(w[0], w[2], bytes([w[1] & 0xFF]) * w[2])
                self._note_stack_write(w[0], w[2])
            eax = w[0]
        elif n == "strlen":
            eax = len(self._cstr(w[0]))
        elif n == "memcmp" and "memcmp" not in EQUIV_OFF:
            # (x64t9, memcmp) MSVC 7.1 inlines memcmp (`repe cmpsb`, the sign by `sbb`): the original never calls it,
            # clang's object calls the CRT routine. Compared as the C library does, n bytes, the sign of the first
            # difference as unsigned bytes (0x002f4eb0's unit names)
            if "strlazy" not in EQUIV_OFF:
                # (tri3, strlazy) byte by byte to the first difference, as MSVC's inline `repe cmpsb` reads them: a whole
                # n-byte read faulted ours where the original stopped at the first differing byte (0x0033caa0)
                eax = self._memcmp_lazy(w[0], w[1], w[2])
            else:
                a_, b_ = self._mem(w[0], w[2]) if w[2] else b"", self._mem(w[1], w[2]) if w[2] else b""
                eax = 0 if a_ == b_ else (M32 if a_ < b_ else 1)
        elif n in ("strcmp", "stricmp", "strncmp", "strnicmp") and \
                "strlazy" not in EQUIV_OFF:
            # (tri3, strlazy) as the C library (and MSVC's inline `repe cmpsb`-free byte loop) does: byte by byte up to the
            # first difference or terminator (or n), reading nothing past it. Reading both strings whole first faulted
            # ours (`intrinsic_access`, no terminator in 64 KB of a fuzzed string) where the original stopped at byte 0
            eax = self._strcmp_lazy(w[0], w[1], w[2] if n in ("strncmp", "strnicmp") else None,
                                    n in ("stricmp", "strnicmp"))
            if "strcase" not in EQUIV_OFF and len(self.str_eq) < 8:
                # (integ1, rev4, strcase) a directed input plants the second string, in the other case, over the first
                try:
                    s_ = self._cstr(w[1], limit=256)
                except Fault:
                    s_ = b""
                if s_ and s_.swapcase() != s_ and _fuzzed_heap(w[0]):
                    self.str_eq.append((self.epoch, w[0], s_))
        elif n in ("strcmp", "stricmp", "strncmp", "strnicmp"):
            a_, b_ = self._cstr(w[0]), self._cstr(w[1])
            if n in ("strncmp", "strnicmp"):
                a_, b_ = a_[:w[2]], b_[:w[2]]
            if n in ("stricmp", "strnicmp"):
                a_, b_ = a_.lower(), b_.lower()
            eax = 0 if a_ == b_ else (M32 if a_ < b_ else 1)
            if os.environ.get("X87DBG"):
                print("intrinsic", n, a_, b_, eax, file=sys.stderr)
        elif n in ("strcpy", "strcat"):
            if self.copy_ub is None and NATIVE_MODE and "intrub" not in EQUIV_OFF and self._str_overlap(n, w[0], w[1]):
                # (wine1, intrub) the source's own strcpy/strcat with overlapping strings (C99 7.21.3: undefined; the
                # original inlines it as `repne scasb; rep movs` over the length it measured first, a byte loop goes
                # on through what it writes): the input proves nothing about either side (see run_input)
                self.copy_ub = insn.addr
                self.ub_at.setdefault("copy_overlap", len(self.calls))
            s_ = self._cstr(w[1]) + b"\0"
            dst = w[0] + (len(self._cstr(w[0])) if n == "strcat" else 0)
            self._mem(dst, len(s_), s_)
            self._note_stack_write(dst, len(s_))
            eax = w[0]
        elif (n in X87_SEQ and "x87math" not in EQUIV_OFF) or (n in X87_SEQ2 and "x87math" not in EQUIV_OFF):
            fext = x87_math(n, [dbl(0)] if n in X87_SEQ else [dbl(0), dbl(2)])
            fres = 0.0
            if os.environ.get("X87DBG"):
                print("x87", n, dbl(0), fext.hex(), file=sys.stderr)
        elif n in MATH1 or n in MATH2:
            x = dbl(0)
            try:
                fres = MATH1[n](x) if n in MATH1 else MATH2[n](x, dbl(2))
            except OverflowError:
                fres = float("inf")
            except (ValueError, ZeroDivisionError):
                fres = float("-inf") if n in ("log", "log10") and x == 0 else X87_NAN
        elif n in ("ReadWriteBarrier", "_ReadWriteBarrier"):
            pass
        else:
            raise Fault("intrinsic_unknown")
        uc = self.uc
        uc.reg_write(u.UC_X86_REG_EAX, eax & M32)
        if not tail:
            esp -= 4
            uc.mem_write(esp, struct.pack("<I", insn.addr + insn.size))
            uc.reg_write(u.UC_X86_REG_ESP, esp)
        if fext is not None:
            uc.mem_write(FSLOT, fext)
            uc.reg_write(u.UC_X86_REG_EIP, TRAMP + 0xD00)         # fld tbyte [FSLOT]; ret
        elif fres is not None:
            uc.mem_write(FSLOT, struct.pack("<d", fres))
            uc.reg_write(u.UC_X86_REG_EIP, TRAMP + 0x400)
        else:
            uc.reg_write(u.UC_X86_REG_EIP, TRAMP)

    def _is_virtual_on_ecx(self, insn):
        """call [reg+disp] where reg holds ecx's vptr: a virtual call, so ecx is its `this`."""
        if insn.mem is None or insn.mem[1] in (None, "esp", "ebp") or insn.mem[2] is not None:
            return False
        ecx = self.reg("ecx")
        if not (self.ecx_dirty or ecx == self.inp["regs"]["ecx"]):
            return False        # ecx is a leftover (e.g. from the previous stub), not a receiver
        try:
            # (integ1, D52) a lookup, not an access of the code's: no page mapped for it (`_read_u32` maps outside the
            # 1000-page limit, as vptrkeep's tracker did before vptrread)
            rd_ = self._read_u32 if "vcallread" in EQUIV_OFF else self._vp_read
            return self.reg(insn.mem[1]) == rd_(ecx)
        except Exception:
            return False

    def _indirect_pop(self, target, tail):
        """The callee's pop for a call through a pointer (None: the call site's cleanup decides). Trace replay overrides it."""
        return None

    def _stub(self, insn, target, tail, x87_override=None):
        u = self.u
        uc = self.uc
        self.cpop = None
        self.own_words = None
        esp = self.reg("esp")
        self.save_slots = {x for x in self.save_slots if x >= esp}     # slots below esp are dead
        self.cdecl_site = False
        # Callee facts only for real call sites: a target read from fuzzed memory is just a number.
        known = insn.target is not None or (insn.mem is not None and insn.mem[1] is None and insn.mem[2] is None)
        # (tri2, ptrfacts) a call through a fixed pointer in writable data (`call [0x4de948]`): the word is fuzzed, so the
        # code its value happens to address (0x00200000, a thiscall function) says nothing about the real callee: no
        # register inputs, reach, purity or arity of that code are its facts (ptrfuzz did this for the pop alone)
        fuzzed_ptr = bool(insn.target is None and insn.mem is not None and insn.mem[1] is None and insn.mem[2] is None
                          and "ptrfacts" not in EQUIV_OFF and self.prog.section_name(insn.mem[4]) in (".data", ".bss"))
        p = self.prog.callee_pop(target) if known else self._indirect_pop(target, tail)
        if tail:
            argbase = esp + 4
            if p is None:
                p = 4 * len(self.inp.get("own_args", [])) if self.inp.get("own_pop") is None else self.inp["own_pop"]
            nargs = p // 4 if p else len(self.inp.get("own_args", []))
            if NATIVE_MODE and known and not p and "tailarity" not in EQUIV_OFF:
                # (round 19, tailarity) `jmp g` with g a cdecl function that reads more stack words than the wrapper
                # declares: g reads the wrapper's frame (the caller's words), so those words are g's arguments. Ours
                # (clang, a real call) passes the words our declaration says: the rest is what the source dropped.
                sem_ = self.prog.callee_stack_args(target)
                if sem_:
                    nargs = max(nargs, min(sem_, 32))
            tailx87 = known and "tailx87" not in EQUIV_OFF and self.prog.x87_args(target) > 0
            if tailx87 and not p and self.prog.callee_stack_args(target) == 0:
                # (round 20, tailx87) `jmp __CIfmod`: MSVC jumps to a CRT helper that takes its arguments in x87 registers
                # and reads no stack word, where the original calls it and returns. The wrapper's own stack words are
                # not the helper's arguments (the original passes none)
                nargs = 0
            if self.convs.get(self.orig_entry) and "tailconv" not in EQUIV_OFF:
                # (round 7) a tail call out of an equiv-conv function: each side passes on its own incoming
                # stack words (ours has the C++ declaration's, the original the annotation's), so as many as
                # the original's call passes are compared
                learned_t = self.inp.setdefault("tail_arity", {})
                if self.coverage:
                    learned_t[len(self.calls)] = nargs
                elif len(self.calls) in learned_t:
                    nargs = learned_t[len(self.calls)]
            stack_words = nargs
        else:
            argbase = esp
            cleanup = self.view.cleanup_after(insn.addr)
            if cleanup is None and "popret" not in EQUIV_OFF:
                # (round 13, popret) `call [eax]; pop ecx; ret 4` (fx14 0x0026dc20): cleanup_after takes
                # `pop ecx` before a ret for an epilogue, and an unknown-arity call was then assumed to pop its
                # words, so the pop took the return address and every input went wild. When the pops land
                # exactly on this run's return-address slot with the call's words left on the stack, they
                # are the cdecl cleanup (a callee-popped call would leave the pops short of it: a `push ecx`
                # frame released by the same pop)
                n_ = self.view.pop_ret_cleanup(insn.addr)
                if n_ and esp + n_ == ENTRY_ESP:
                    cleanup = n_
            tracked = sorted(s for s in self.tracked if s >= esp)
            self.own_words = len(tracked)   # (integ3, msplit) the words this side's own code has pending at the call
            if self.view.native and self.view.is_ours and not tracked and cleanup is not None and "clangpop" not in EQUIV_OFF:
                cleanup = None      # (round 18) clang pushed nothing for this call: a later `add esp` is its frame's epilogue
            if not known and tracked and "ccall" not in EQUIV_OFF:
                # (round 8) an indirect call whose caller releases every word pushed for it right after the
                # call (`push esi; call [ecx+0xc]; add esp, 4`): the callee left its arguments on the stack.
                # Only cdecl does that (thiscall, stdcall and fastcall pop theirs; a member function with
                # `...` is cdecl with `this` pushed), so the callee doesn't take ecx. Were it callee-popped,
                # the `add esp` would release words below the frame's pending pushes, which MSVC never emits.
                ic = self.view.immediate_cleanup(insn.addr)
                self.cdecl_site = ic is not None and ic == 4 * len(tracked)
                # A call through the same field (the same operand, `call [esi+4]` again, at the same address,
                # not on the stack, whose slots are reused) has the same pointer type, whatever value it
                # holds now (memory is re-read after each call): the proof carries over to a call through it
                # whose cleanup is shared with the next call's (Lua's DumpFunction: `call [esi+4]; ...;
                # push x4; call [esi+4]; add esp, 0x20`).
                slot = None
                if insn.mem is not None and insn.mem[1] not in ("esp", "ebp") and insn.mem[0] is None:
                    ea_ = self._ea(insn.mem)
                    if not STACK_LO <= ea_ < STACK_HI:
                        slot = (insn.mem[1:5], ea_)
                if slot is not None:
                    if self.cdecl_site:
                        self.cdecl_slots.add(slot)
                    elif slot in self.cdecl_slots:
                        self.cdecl_site = True
            else:
                self.cdecl_site = False
            if TRACE_OURS and self.view.is_ours:
                print("pre ours target=%x p=%s cleanup=%s tracked=%d known=%s" % (target, p, cleanup, len(tracked), known), file=sys.stderr)
            semantic = self.prog.callee_stack_args(target) if known else None
            # (round 11, ptrpop) a call through a fixed function pointer (`call [0x4de948]`) whose target is not
            # code (a fuzzed global): the pointer's other call sites tell its stack use. With `push 0; call
            # [g]; push ecx; ...; call [esi+0x18]` the 0 is the virtual call's second argument when g takes none
            ptrkind = None
            if known and insn.target is None and insn.mem is not None and "ptrpop" not in EQUIV_OFF and \
                    (p is None or ("ptrfuzz" not in EQUIV_OFF and
                                   self.prog.section_name(insn.mem[4]) in (".data", ".bss"))):
                # (round 25, nf5, ptrfuzz) a pointer in writable data holds a fuzzed number; when that number happens to be an
                # address inside the image (0x20000, a `ret 4` function) callee_pop() read the pop of code the original's
                # pointer never runs. The pointer type, from its call sites, decides, as for any other value
                ptrkind = self.prog.ptr_call_pop(insn.mem[4])
                if ptrkind is not None:
                    p = 0
                    if "ptrfuzz" not in EQUIV_OFF and self.prog.section_name(insn.mem[4]) in (".data", ".bss"):
                        semantic = None         # nor does it read the stack words of the code its fuzzed value happens to address
            # unknown arity: what the caller does with the pushed words afterwards decides (released by a
            # later `add esp`: caller-cleaned; popped or read by a later call they were pushed for)
            pu = None
            if p is None and tracked:
                pu = (self.view.join_balance(insn.addr, len(tracked)) if "join" not in EQUIV_OFF else None) or \
                    self.view.pending_use(insn.addr, len(tracked))
            if ptrkind == "noargs":
                nargs = 0
            elif p is not None and p > 0:
                nargs = p // 4
            elif p == 0 or (cleanup and pu is None):
                p = 0
                if cleanup:
                    nargs = min(cleanup // 4, len(tracked)) if tracked else cleanup // 4
                    if known and tracked and target in self.varargs and "varcleanup" not in EQUIV_OFF and \
                            not (self.view.native and self.view.is_ours) and insn.target is not None and \
                            cleanup // 4 < len(tracked):
                        # (round 21, varcleanup) a call of a function our source declares with `...`, whose caller releases fewer
                        # words than it pushed (`push n; push fmt; push 0x20; push buf; call f; add esp, 4`: the other three
                        # slots are reused as the next call's arguments). The callee takes every word pushed for it, the
                        # variadic payload included: it is what the variadic callers compare (clang pushes none to count)
                        nargs = len(tracked)
                else:
                    nargs = len(tracked)
                    # nobody pops after this call: pending pushes that the next call pops belong to it
                    # (`push eax; call <ret 0>; push eax; call <ret 8>`)
                    nxt = self.view.next_call_pop(insn.addr)
                    if nargs and nxt is not None and nxt[0] >= 4 * nargs + nxt[1]:
                        nargs = 0
            else:
                nargs = len(tracked)
                p = 4 * nargs
                if pu is not None and pu[0] == "caller" and "thiscallpend" not in EQUIV_OFF and \
                        self.coverage is not None and self._is_virtual_on_ecx(insn) and \
                        not self.view.pushes_vptr_object(insn.addr) and self.view.direct_call_before_cleanup(insn.addr):
                    # (integ3, thiscallpend) a virtual call with `this` in ecx is __thiscall, and a __thiscall callee
                    # pops its own stack arguments (a member that leaves them to its caller is __cdecl and gets `this`
                    # pushed, not in ecx). So the words a later `add esp` releases after a direct cdecl call were never
                    # this call's: they were pushed early for that call (0x002b2040: `push [esi+0x3c]; call
                    # [edx+0x4c]` (IsFrozen, no argument); ...; call FUN_002899e0; add esp, 0x20 releases the 8 words
                    # FUN_002899e0 takes, the early one included). The call takes none
                    nargs, p, pu = 0, 0, ("callee", 0)
                    self.inp.setdefault("arity_none", {})[len(self.calls)] = True
                if pu is not None:
                    if pu[0] == "caller":
                        p = 0
                    elif pu[0] == "reader":
                        nargs, p = pu[1], 0
                    else:
                        nargs = pu[1]
                        p = 4 * nargs
                else:
                    nxt = self.view.next_call_pop(insn.addr)
                    if nargs and nxt is not None and nxt[0] >= p + nxt[1]:
                        nargs, p = 0, 0          # the pending pushes belong to the outer call (it pops them all)
                    elif self.coverage and not known and "vsplit" not in EQUIV_OFF:
                        # (round 22, vsplit) nothing in the original's code says who takes these words (`push 1;
                        # call [vt+0x40]; push eax; push edi; call f; add esp, 8; push eax; push x; call [vt+0xc]`:
                        # the 1 is this call's argument, or the later virtual's, pushed early); the guess is that
                        # this callee pops them all. A re-run may take the split our declaration makes (run_input)
                        self.ambig_calls[len(self.calls)] = nargs
                        ov_ = self.inp.get("arity_override", {}).get(len(self.calls))
                        if ov_ is not None:
                            p, nargs = ov_
                # an indirect call of unknown arity: our k-th call reuses what the original's k-th call
                # did on the same input, so argument pushes interleaved with an outer call in our code
                # don't change the count (if the traces differ, they fail on the target anyway). Where our
                # own code shows who takes the words, that decides our stack instead.
                k_call = len(self.calls)
                learned = self.inp.setdefault("arity_by_call", {})
                if self.coverage:                   # the original's run
                    learned[k_call] = (p, nargs)
                elif k_call in learned:
                    # our stack follows our own code (a virtual call we declare as a thiscall member pops its
                    # arguments where the original's caller cleaned them up: the target is unknown either
                    # way); compare as many words as the original's call took
                    nargs = learned[k_call][1]
                    if "vcall" not in EQUIV_OFF and learned[k_call][0] > 0 and p > learned[k_call][0] and \
                            not self.view.native:
                        # (cl4, vcall) our call takes more stack words than the original's k-th call, which
                        # takes some (an indirect call: the words pushed for it are decided by the code around
                        # the call, on both sides). Declared with extra words that the next call passes again
                        # (0x2f2fc0: slot 4 with 3 arguments where the callee pops 1 and the transform call takes
                        # the other two) the bytes are identical, but natively the callee pops only its own.
                        # Not for an original call that takes none (`p` 0 is also "its words are the next
                        # call's" or "popped by the callee, with the next call's words in preset slots": the two
                        # look the same in the original, 0x0013d7b0 vs 0x0024da50).
                        self.vcall_mismatch = self.vcall_mismatch or (len(self.calls), p, learned[k_call][0])
                    elif "vcall" not in EQUIV_OFF and p > 0 and k_call in self.inp.get("arity_none", ()) and \
                            not self.view.native:
                        # (integ3, thiscallpend) the original's k-th call is a __thiscall virtual that takes no word
                        # (the words pending at it were a later call's): ours passes it some
                        self.vcall_mismatch = self.vcall_mismatch or (len(self.calls), p, 0)
            # a caller-cleaned callee takes only the words it reads: pushes above them are pending for a
            # later call (`push eax; call getter; push eax; ...; call snprintf; add esp, 0x14`)
            take = min(nargs, semantic) if semantic is not None and p == 0 else nargs
            self.tracked -= set(tracked[:take])
            stack_words = nargs           # the words this call site passes (varargs: per call site)
            if semantic is not None and p is not None:
                nargs = semantic          # compare what the callee actually reads
            if self.view.is_ours and insn.target is not None and target in self.decls:
                dl, dpop = decl_layout(self.decls[target])
                real = self.prog.callee_pop(target)
                if dpop is not None and target in self.convs:
                    p = dpop          # a declared convention (equiv-conv): our stack follows our declaration
                    if not tail and dl:
                        # the stack words our declaration passes are this call's, even where the real
                        # callee reads none of them (a register argument we pass on the stack): not pending
                        # words for the next call when our cleanup is deferred
                        self.tracked -= set(tracked[:dl.count("stack")])
                elif dpop is not None and real is not None and dpop != real:
                    # Our declaration pops differently from the real callee: linked against the real
                    # function, our stack would drift (e.g. `this` in ecx plus caller-popped arguments,
                    # declared as an ordinary thiscall member). The real callee decides.
                    self.abi_mismatch = self.abi_mismatch or (len(self.calls), target, dpop, real)
                    p = real
            if self.view.native and self.view.is_ours and insn.target is not None and target in self.decls and \
                    "clangpop" not in EQUIV_OFF:
                # (round 18, native) a direct call in clang's object: nothing was pushed (arguments are stored into
                # the reserved area), so the words it passes are those of our declaration
                dl_, dp_ = decl_layout(self.decls[target])
                if dl_ is not None and dp_ is not None and self.prog.callee_pop(target) is None and \
                        target not in self.convs:
                    p = dp_      # the callee's pop is unknown (a thunk, a computed jump): clang's code follows our declaration
                if dl_ is not None:
                    stack_words = len([x for x in dl_ if x == "stack"])
                    nargs = semantic if semantic is not None and p is not None else stack_words
                    lrn2_ = self.inp.get("nargs_by_call", {}).get(len(self.calls))
                    if lrn2_ is not None and lrn2_ < nargs and p == 0 and not self.decls[target].get("varargs") \
                            and target not in self.varargs:
                        # a caller-cleaned callee the original passes fewer words than our declaration: the extra ones
                        # are words it never reads (a declaration with parameters the callee ignores)
                        stack_words = nargs = lrn2_
                    if (self.decls[target].get("varargs") or target in self.varargs) and \
                            len(self.calls) in self.inp.get("nargs_by_call", {}):
                        # `...`: as many words as the original's call site passes (clang pushes nothing to count)
                        stack_words = nargs = max(stack_words, self.inp["nargs_by_call"][len(self.calls)])
                elif len(self.calls) in self.inp.get("nargs_by_call", {}):
                    stack_words = nargs = self.inp["nargs_by_call"][len(self.calls)]      # C name: as the original
            elif self.view.native and self.view.is_ours and insn.target is not None \
                    and len(self.calls) in self.inp.get("nargs_by_call", {}) and target not in self.decls:
                stack_words = nargs = self.inp["nargs_by_call"][len(self.calls)]
            if self.view.native and self.view.is_ours and insn.target is None and (p is None or not known) \
                    and "clangpop" not in EQUIV_OFF:
                # (round 18, native) an indirect call in clang's object: the `sub esp, N` after it says how many
                # bytes the callee pops; the words compared are as many as the original's k-th call took
                cp_ = self.view.clang_pop_after(insn.addr)
                p = cp_ or 0
                self.cpop = p
                lrn_ = self.inp.get("arity_by_call", {}).get(len(self.calls))
                nargs = lrn_[1] if lrn_ is not None else self.inp.get("nargs_by_call", {}).get(len(self.calls), p // 4)
                stack_words = nargs
                if lrn_ is not None and "vcall" not in EQUIV_OFF and lrn_[0] > 0 and p > lrn_[0]:
                    self.vcall_mismatch = self.vcall_mismatch or (len(self.calls), p, lrn_[0])
                if cp_ is not None and "vstatic" not in EQUIV_OFF:
                    # (crash2, vstatic) the bytes the original's callee can pop, from a stack-depth model of the whole
                    # original function (tools/vcall_scan.py: every `ret` at depth 0, paths agree where they join).
                    # `push a; push b; push 1.0; call [vt+0x1c]; push ecx; fstp [esp]; call f (ret 16)`: the virtual
                    # pops nothing, the pushes are f's; declared with 3 arguments, clang's caller re-reserves 12
                    # bytes the callee never popped and its esp-relative frame is read 12 bytes off (0x0013d7b0)
                    oa_ = self.inp.get("icall_addr_by_call", {}).get(len(self.calls))
                    feas_ = _static_icall_pops(self.inp.get("orig_entry")).get(oa_) if oa_ is not None else None
                    if feas_ and cp_ not in feas_:
                        self.vcall_mismatch = self.vcall_mismatch or (len(self.calls), cp_, min(feas_))
        if self.coverage and not tail:
            self.inp.setdefault("nargs_by_call", {})[len(self.calls)] = nargs      # (round 18) for native mode's ours
            if insn.target is None:
                # (crash2, vstatic) where the original's k-th call is: its feasible pops for native mode's ours
                self.inp.setdefault("icall_addr_by_call", {})[len(self.calls)] = insn.addr
                self.inp["orig_entry"] = self.view.entry
        args, argw = [], []
        arg_unw = set()
        for k in range(min(nargs, 32)):
            a = argbase + 4 * k
            v = self._read_u32(a)
            args.append((v, self.stack_fpu.get(a)))
            argw.append(self.push_width.get(a, 32))
            if v == STACK_FILL and a + 4 <= ENTRY_ESP and not any(x in self.stack_written for x in range(a, a + 4)):
                arg_unw.add(k)      # (round 22, uninitarg) a word of the call's argument area nothing ever wrote
        conv = self.convs.get(target) if known else None
        if conv:
            # a declared convention: compare the arguments as a list, wherever each side passes them
            if self.view.is_ours:
                layout = (decl_layout(self.decls.get(target))[0] if insn.target is not None else None) or []
                layout = (layout + ["stack"] * len(conv))[:len(conv)]
            else:
                layout = conv
            args, si = [], 0
            argw = []
            for li, loc in enumerate(layout):
                if loc == "stack":
                    a = argbase + 4 * si
                    si += 1
                    args.append((self._read_u32(a), self.stack_fpu.get(a)))
                    argw.append(self.push_width.get(a, 32) if "partreg" not in EQUIV_OFF else 32)
                else:
                    args.append((self.reg(loc), None))
                    # (round 7) a byte flag passed in cl over whatever the caller left in the high bytes: as
                    # many bits as the real callee reads of the register the original passes it in
                    creg = conv[li] if li < len(conv) else None
                    argw.append(self.prog.reg_read_width(target, creg) if creg in Program._SUBREGS and
                                "partreg" not in EQUIV_OFF else 32)
            # words this call passes beyond the annotated ones (a callee we declare varargs): as many as the
            # original's call site passes (its pushes), compared word by word
            n_extra = 0
            if target in self.varargs and not tail:
                learned_x = self.inp.setdefault("extra_by_call", {})
                if self.coverage:
                    n_extra = learned_x[len(self.calls)] = max(0, min(stack_words, 32) - si)
                else:
                    n_extra = learned_x.get(len(self.calls), 0)
            for k_ in range(si, si + n_extra):
                a = argbase + 4 * k_
                args.append((self._read_u32(a), self.stack_fpu.get(a)))
        k = len(self.calls)
        # locals passed by pointer: the callee may read them, so their contents are part of the call
        # our frame, including the incoming argument slots (MSVC reuses dead parameters as locals)
        arg_hi = ENTRY_ESP + 4 + 4 * len(self.inp["stack"])
        in_frame = lambda v: esp <= v < ENTRY_ESP or ENTRY_ESP + 4 <= v < arg_hi
        # (register arguments too, e.g. a constant vector in edx; not `this` in ecx, whose stack slot is
        # often scratch reused from dead locals before the object is set up by the callee)
        sp = sorted({v for v, _ in args if in_frame(v)} |
                    {self.reg(r) for r in ("eax", "edx") if in_frame(self.reg(r))})
        declared = self.pointee_sizes.get(target, {})
        argidx = {}
        for j, (v, _) in enumerate(args):
            argidx.setdefault(v, j)
        def snap(v, size, is_class, depth=0, seg_only=False):
            limit = min([POINTEE_WINDOW, (ENTRY_ESP if v < ENTRY_ESP else arg_hi) - v] +
                        [x - v for x in self.save_slots if x > v])
            # an array grows at most up to the next local whose address the function takes (another object)
            grow = min([limit] + [x - v for x in self.addr_taken if x > v] + [x - v for x in sp if x > v])
            # extent: a class is compared over exactly its sizeof. A scalar or unknown pointer may point at
            # an array: grow over words the function itself wrote (a callee's out-param writes don't
            # count, so neighbouring out-parameters stay out)
            ext = 0
            if not is_class:
                if "ptrext" not in EQUIV_OFF:
                    # (round 17, ptrext) the first words of the object are filled by a callee (`id.FUN_0027af00()`:
                    # a constructor stub), the rest stored by the function itself (`ev.type = -1; ev.value = 0`) and
                    # the whole is passed by pointer to the first: the callee reads them all. The growth below
                    # started only at a word the function wrote, so it stopped at once and compared one word.
                    sk = 0
                    while sk + 4 <= grow and not any(x in self.func_stack_written for x in range(v + sk, v + sk + 4)) \
                            and any(x in self.stack_written for x in range(v + sk, v + sk + 4)) and sk < ARRAY_WINDOW:
                        sk += 4
                    if sk and sk + 4 <= grow and any(x in self.func_stack_written for x in range(v + sk, v + sk + 4)):
                        ext = sk
                # past ARRAY_WINDOW only over words stored like array elements: neighbouring scalars written
                # at fixed frame offsets are other locals, laid out differently in ours
                while ext + 4 <= grow and any(x in (self.func_stack_written if ext < ARRAY_WINDOW else
                                                    self.array_written) for x in range(v + ext, v + ext + 4)):
                    ext += 4
            data = bytes(self.uc.mem_read(v, limit))
            n_ = min(limit, max(size, ext))
            nested = {}
            if depth < 2:
                # a local that holds a pointer to another local (desc.format = &fmt): the callee reads that too
                for off in range(0, n_ - 3, 4):
                    w = struct.unpack_from("<I", data, off)[0]
                    if in_frame(w) and w != v and any(x in self.func_stack_written for x in range(v + off, v + off + 4)):
                        nested[off] = snap(w, DEFAULT_POINTEE, False, depth + 1)
            return (data, {a - v: sz for a, sz in self.stack_fpu.items() if v <= a < v + limit},
                    {a - v for a in range(v, v + limit) if a in self.stack_written and not (
                        NATIVE_MODE and a in self.spec_fill and a not in self.func_stack_written) and not (
                        seg_only and a - v >= 4 and a not in self.seg_stack_written)}, n_, nested,
                    0 if is_class else size)
        pointees = {}
        for n, v in enumerate(sp):
            size = declared.get(argidx.get(v), DEFAULT_POINTEE)
            is_class = isinstance(size, tuple)
            pointees[v] = snap(v, size[0] if is_class else size, is_class)
        fdepth = 0
        if "fdepth" not in EQUIV_OFF:
            fdepth = (8 - ((uc.reg_read(u.UC_X86_REG_FPSW) >> 11) & 7)) % 8
        # (round 11, x87args) a callee that takes x87 register arguments (`fld x; fld e; call __CIpow`) replaces
        # them with its result: they were not values kept across the call, and the code after it uses the result
        tailx87 = tail and known and "tailx87" not in EQUIV_OFF and "x87args" not in EQUIV_OFF and self.prog.x87_args(target) > 0
        x87n = min(self.prog.x87_args(target), fdepth) if known and (not tail or tailx87) and "x87args" not in EQUIV_OFF else 0
        fret = True if x87n else self.view.float_ret_after(insn.addr, self.own_float_ret, fdepth)
        fret_view = fret
        if "x87conv" not in EQUIV_OFF and not x87n:
            # (round 28, x87conv) whether a callee returns a float in st(0) is the callee's convention, the same for both
            # sides: the original's code says it. Our side used to read it off our own code after the call, so a
            # declaration that gets it wrong (a float-returning normalize declared void, a void one declared float)
            # agreed with itself: the Wine build then leaked a register per call or popped an empty one. Ours now gets
            # the original's answer for the same call; what our code then does with the x87 stack (a register left at
            # return, an underflow) is compared
            if self.coverage is not None:
                if fret != self.view.float_ret_after(insn.addr, not self.own_float_ret, fdepth):
                    # a pass-through call (`call g; ret`, a tail jump): the answer was the function's own declared return.
                    # The callee's code says it where it can: a direct target's own paths, or the implementations of a
                    # virtual's vtable slot that pop the same bytes (0x001050d0 returns its behaviour's bool)
                    conv_ = None
                    if insn.target is not None:
                        conv_ = self.prog.callee_fret(target)
                    elif isinstance(p, int) and insn.mem is not None and self._is_virtual_on_ecx(insn):
                        conv_ = self.prog.vslot_fret(insn.mem[4], p)
                    if conv_ is None and not tail and self.prog.eax_read_after(self.view, insn.addr):
                        conv_ = False       # (`call [edx+0x24]; cmp eax, 4; je <ret>`: an integer result)
                    if conv_ is not None:
                        fret = conv_
                self.inp.setdefault("fret_by_call", {})[len(self.calls)] = (target, fret)
            else:
                rec_ = self.inp.get("fret_by_call", {}).get(len(self.calls))
                if rec_ is not None and rec_[0] == target:
                    fret = rec_[1]
        # (round 12, x87cmp) the x87 register arguments themselves (`fld x; call __CIasin`): inputs of the call like
        # its stack words, compared with the float tolerance; an argument the caller never loaded is None
        x87a = []
        if x87_override is not None:
            x87a = list(x87_override)
        elif known and (not tail or tailx87) and "x87cmp" not in EQUIV_OFF:
            x87a = [self._st_val(i) if i < fdepth else None for i in range(self.prog.x87_args(target))]
        h = mix(self.inp["seed"], 0xCA11, k)
        d = self.inp.get("dictionary")
        mode = self.inp.get("stub_mode")
        sx_ = self.inp.get("stubexit")
        if sx_ is not None and self.coverage is not None and not tail and insn.addr in sx_["sites"] and \
                k not in self.inp.get("ret_override", {}):
            # (integ4, stubexit; rev5) a loop whose condition is this stub's result (`while (reg->Pending())`, drained
            # by real code elsewhere): the original's run decides, at its own call site, n continuing results then
            # one that ends the loop (n drawn from the seed per loop entry), and records it for call #k; ours gets
            # the same result for its call #k (ret_override, by index: identical on both sides). The body runs
            # and is compared in full on every round
            site_ = sx_["sites"][insn.addr]
            st_ = sx_["state"].setdefault(site_["group"], [0, 0, None])
            if st_[2] is None:
                st_[2] = _stubexit_n(self.inp["seed"], site_["group"], st_[0], sx_["cap"][site_["group"]])
            cont_ = st_[1] < st_[2]
            if cont_:
                st_[1] += 1
            else:
                sx_["ns"].append(st_[2])
                st_[0], st_[1], st_[2] = st_[0] + 1, 0, None
            self.inp.setdefault("ret_override", {})[k] = _stubexit_value(site_, cont_, self.inp["seed"], k)
        if k in self.inp.get("ret_override", {}):
            eax = self.inp["ret_override"][k]
        elif mode == "zero":
            eax = 0
        elif mode == "one":
            eax = 1
        else:
            eax = d[(h >> 8) % len(d)] if d and h & 1 else fuzz_value(h)
        # a constructor (or any callee that returns its incoming ecx on every path) gives back `this`:
        # `Cue *c = new (buf) Cue(...); use(c)` uses eax where the original recomputes `lea ecx, [buf]`
        # (only callees that also write through ecx: constructors. A stubbed accessor that returns its this,
        # `mov eax, ecx; ret`, keeps a stub result: a fuzzed or zero pointer lets the code after it reach
        # its empty-container paths, and both sides see the same value either way)
        # (round 22, tailthis) also through a tail `jmp` (`sub ecx, 4; jmp Base::f`, an adjustor thunk): the function's
        # result is the callee's, which returns its ecx; natively ours makes a real call and returns its result
        ret_this = insn.target is not None and (not tail or "tailthis" not in EQUIV_OFF) and "this" not in EQUIV_OFF and \
            self.prog.returns_this(target) and self.prog.callee_writes(target).get("ecx", 0) > 0
        if ret_this:
            eax = self.reg("ecx")
        elif not tail and args and in_frame(args[0][0]) and "sretret" not in EQUIV_OFF and \
                (self.view.sret_after(insn.addr) or
                 (NATIVE_MODE and self.coverage is None and "sretcall" not in EQUIV_OFF and
                  k in self.inp.get("sret_calls", ()))):
            eax = args[0][0]            # (round 19) a struct-returning callee returns its hidden pointer in eax
            if self.coverage is not None:
                # (round 25, nf5, sretcall) the original's k-th call returned its first argument: clang's caller stores eax to
                # a local before reading through it (sret_after sees nothing in ours), so the same call of ours gets the same
                # result (the model assumption was made on the original's code; a callee returns one thing)
                self.inp.setdefault("sret_calls", set()).add(k)
        elif NATIVE_MODE and not tail and args and insn.target is not None and "retarg" not in EQUIV_OFF and \
                self.prog.returns_arg0(target):
            # (round 24, retarg) the callee returns its first stack argument (`Vec3 *F(Vec3 *out, ...)`: `mov eax,
            # [esp+4]; ...; ret`): both sides get it back. sretret sees the original's `call; fld [eax]`, but clang's
            # -O0 caller stores eax to a local and reads through it later, so ours got a fuzzed pointer (11
            # chase-camera sources failed --wine on input 0)
            eax = args[0][0]
        if self.view.native and self.view.is_ours and not tail and "boolret" not in EQUIV_OFF and \
                self.view.bool_after(insn.addr):
            eax = 1 if eax & 0xFF else 0        # (round 18) `testb $1, %al` after the call: a bool, 0 or 1; same branch
        if NATIVE_BOOL and target in NATIVE_BOOL and not tail:
            # (round 18, boolret) clang tests only bit 0 of a `bool` result (`testb $1, %al`: the ABI says a bool is
            # 0 or 1), the original tests the whole byte. A callee our source declares `bool` returns a normalised
            # byte on both sides (a model assumption, listed in the report: a callee that returns other bytes in al
            # is mis-declared)
            eax = 1 if eax & 0xFF else 0
        edx = fuzz_value(mix(self.inp["seed"], 0xCA12, k))
        fv = FLOATS[mix(self.inp["seed"], 0xCA13, k) % len(FLOATS)]
        if self.inp.get("stub_floats") is not None:
            fv = _stub_float(self.inp["stub_floats"], k)
        elif target in self.inp.get("fret_unit", ()):
            h_ = mix(self.inp["seed"], 0xF7A1, k)       # (round 11, ftolunit) a fraction: 0, 1 or in between
            fv = (0.0, 1.0)[h_ & 1] if h_ % 8 == 0 else (h_ >> 8) % 1000 / 1000.0
        fwide = False
        if k in self.inp.get("fret_override", {}):
            fv = self.inp["fret_override"][k]        # a directed input's float result for this call
        elif fret and NATIVE_MODE and "fretwide" not in EQUIV_OFF and self.inp.get("stub_floats") is None and \
                target not in self.inp.get("fret_unit", ()) and fv != 0.0 and \
                (target in NATIVE_CI.values() or (target in NATIVE_F64 and self.prog.fret_wide(target))):
            # (round 24, fretwide) the callee's result carries bits beyond a float's 24, as a real CRT math routine's
            # (`__CIasin`, 53 bits at control word 0x027F) or a callee our source declares to return `hulk_freg`
            # (double natively) whose original code computes it does. With a float-exact result, a caller that rounds
            # it where the original keeps st0 (`return (float)asin(x)`, 0x000189c0) gives the same bits; on every
            # other input of the call, the result has extra low bits, the same on both sides
            h_ = mix(self.inp["seed"], 0xF7A2, k)
            if h_ & 1:
                fv = fv * (1.0 + (2 * ((h_ >> 1) % 251) + 1) * 2.0 ** -40)
                fwide = True
        rp_ = RET_POSTS_ACTIVE.get(target) if insn.target is not None and not tail and \
            "calleepost" not in EQUIV_OFF else None
        if rp_ is not None:
            # (integ8, D165; rev5) a direct call of a callee whose return postcondition is proven in this mode (an equiv
            # line, or a matches block's post line): its result is drawn inside the range, one input in twenty at the
            # range's inner bound. In this one _stub both sides share, so identical on both; a NaN never
            if fret:
                nb_ = _pre_range_fix(self.inp["seed"], mix(0xD165, k), struct.pack("<d", fv), 8, rp_ + ("f",), True)
                if nb_ is not None:
                    fv = struct.unpack("<d", nb_)[0]
                    fwide = False
            else:
                nb_ = _pre_range_fix(self.inp["seed"], mix(0xD165, k), (eax & M32).to_bytes(4, "little"), 4,
                                     rp_ + ("i",), True)
                if nb_ is not None:
                    eax = int.from_bytes(nb_, "little")
        self.calls.append({"target": target, "args": args, "regs": {r: self.reg(r) for r in Program._REGS},
                           "float_ret": fret, "fret_view": fret_view, "at": insn.addr, "tail": tail, "pointees": pointees, "known": known,
                           "ret_to": insn.addr + insn.size,
                           "conv": bool(conv), "argw": argw, "esp": esp, "arg_unw": arg_unw, "cpop": self.cpop, "own_words": self.own_words,
                           "islot": _icall_slot(insn, self.view),
                           "in_body": self.view.in_body(insn.addr),
                           "via_object": self._is_virtual_on_ecx(insn), "cdecl_site": self.cdecl_site, "fuzzed_ptr": fuzzed_ptr,
                           "x87args": x87a})
        self._close_segment()
        if "stackval" not in EQUIV_OFF:
            # (round 22, stackval) the address of a local stored into memory (`lea ecx, [esp+8]; mov [esi+0x14], ecx`: a
            # node linked into a list for the callee to find): the callee can read the local through it, so the local is
            # compared like a local passed by pointer (its contents, at this call; both modes). Natively the frames
            # differ, so the stored word itself is not compared (below, in compare_runs)
            seg_ = self.seg_stores      # (stored since the last call: an older pointer may be to a dead local)
            stored = {}
            for w0 in sorted({x - i for x in seg_ for i in range(4)}):
                if (w0 in seg_ or w0 + 3 in seg_) and len(stored) < 8:
                    try:
                        v_ = struct.unpack("<I", bytes(self.uc.mem_read(w0, 4)))[0]
                    except Exception:   # noqa: BLE001
                        continue
                    if in_frame(v_) and v_ < ENTRY_ESP and not any(w0 - 3 <= x < w0 + 4 for x in stored):
                        # (natively the frames differ and the stored local's type is unknown: past its first word only
                        # the bytes written since the last call, the object being linked in, not older neighbours)
                        stored[w0] = snap(v_, DEFAULT_POINTEE, False, seg_only=NATIVE_MODE)
            if stored:
                self.calls[-1]["stored_locals"] = stored
        self.seg_stores = set()
        self.seg_stack_written = set()
        if NATIVE_MODE and "purecall" not in EQUIV_OFF and known and target in self.prog.funcs and \
                self._frame_only_callee(target, argbase, in_frame):
            # (round 22, purecall) a callee that writes no memory but its own frame and our locals it gets pointers to
            # (`Vec3::Transform(&v, m)`, a copy constructor building a by-value argument) leaves the caller's objects as
            # they were: no memory havoc after it. The original reloads `this->slots` after such a call where clang
            # loaded it before; both read the same word
            pass
        else:
            self._perturb()
        fill_log = None
        if not tail and NATIVE_MODE and "fillsame" not in EQUIV_OFF:
            # (round 22, fillsame) record every byte the out-parameter fills below write (see the end of this block)
            fill_log = {}
            real_uc = uc

            class _FillRec:
                def __getattr__(self_, n):
                    return getattr(real_uc, n)

                def mem_write(self_, a_, d_):
                    for i_, b_ in enumerate(bytes(d_)):
                        fill_log[a_ + i_] = b_
                    real_uc.mem_write(a_, d_)
            uc = _FillRec()
        if not tail:
            # out-parameters: the callee fills any local it got a pointer to. Write the declared size (at
            # least ARRAY_WINDOW bytes), but only words the function hasn't written itself (so initialised
            # neighbours are left alone), with the same values on both sides.
            # Out-parameters. Every local passed by pointer gets its first word written. A class
            # parameter is filled over its whole sizeof. Other pointers may point at an array: words
            # up to ARRAY_WINDOW bytes are filled too, but only words nobody has written yet. Uninitialised
            # memory can't be live data, so this never clobbers a neighbour, whatever the frame layout.
            # Values depend only on (call, argument, offset), so both sides agree.
            declared = self.pointee_sizes.get(target, {})
            vext = self._vslot_room(insn, k, p, args, in_frame, sp) if "vext" not in EQUIV_OFF else {}
            # (round 22, nofill) a direct callee whose pointer use is fully known (Program.callee_reads: nothing escapes
            # through that argument) writes at most wcap[j] bytes through it: no speculative fill past that (none at all
            # for a pointer it only reads: `bool clip(Vec3 *p, ...)` left ours and the original's own values alone)
            wcap = {}
            if known and insn.target is not None and not conv and "nofill" not in EQUIV_OFF:
                cr_ = self.prog.callee_reads(target)
                if cr_ is not None:
                    for j in range(len(args)):
                        if j not in cr_[0]:
                            wcap[j] = 0
                        elif cr_[0][j] is not None:
                            wcap[j] = cr_[2].get(j, 0)
            outs = []
            for j, (v, _) in enumerate(args):
                if j in wcap and wcap[j] <= 0:
                    continue
                if in_frame(v) and v % 4 == 0:
                    sz = declared.get(j, 4)
                    if j in vext and not isinstance(sz, tuple):
                        sz = max(sz, vext[j])
                    exact_size = isinstance(sz, tuple)        # a class: its sizeof is the whole object
                    sz = sz[0] if exact_size else max(sz, ARRAY_WINDOW)
                    top = ENTRY_ESP if v < ENTRY_ESP else arg_hi
                    hi = min([v + sz, top] + [x for x in self.save_slots if x > v])
                    if j in wcap:
                        hi = min(hi, v + ((wcap[j] + 3) & ~3))
                    outs.append((j, v, hi, exact_size))

            def put(w, j, off, owner):
                h = mix(self.inp["seed"], 0x0B7, k, j) if off == 0 else mix(self.inp["seed"], 0x0B7, k, j, off)
                word = bytearray(struct.pack("<I", fuzz_value(h)))
                if self.inp.get("stub_floats") is not None:      # (directed: every stub float alike)
                    # (+v/-v by turns per filled object: two vectors filled one after the other point
                    # opposite ways)
                    order = self.__dict__.setdefault("_fill_order", {}).setdefault((k, j), len(self._fill_order))
                    word = bytearray(struct.pack("<f", _stub_float(self.inp["stub_floats"], order)))
                for (k_, j_, off_, bi, sz), val in self.inp.get("fill_override", {}).items():
                    if (k_, j_, off_) == (k, j, off):           # a directed input's value for this word
                        if NATIVE_MODE and "fillrel" not in EQUIV_OFF and bi == 0 and sz == 4:
                            # (wine1, fillrel) a directed value that points into the object the original passed (the
                            # bound of a compare `p >= b.buffer + sizeof b.buffer` is the original's frame address,
                            # luaL_Buffer in str_format's frame): the callee wrote a pointer into what it was given, so
                            # ours gets the same offset into ours (clang's frame keeps the local elsewhere)
                            vo_ = self.inp.get("fill_ptr", {}).get((k, j))
                            if self.view.is_ours and vo_ is not None and vo_ <= val < ENTRY_ESP:
                                val = (val - vo_ + owner) & M32
                        word[bi:bi + sz] = (val & ((1 << (8 * sz)) - 1)).to_bytes(sz, "little")[:4 - bi]
                uc.mem_write(w, bytes(word))
                self.fmem.pop(w, None)
                self.fmem.pop(w - 4, None)
                self.stack_written.update(range(w, w + 4))
                self.fill_owner[w] = owner
                self.fill_src[w] = (k, j, off)
            if not self.view.is_ours:
                for j, v, hi, exact_size in outs:
                    self.inp.setdefault("fill_ptr", {})[(k, j)] = v
            for j, v, hi, exact_size in outs:
                put(v, j, 0, v)
            firsts = {v for _, v, _, _ in outs}
            for j, (v, _) in enumerate(args):
                if j in wcap and wcap[j] <= 0:
                    continue
                if in_frame(v) and v % 4 and not any(x in self.func_stack_written for x in range(v, v + 1)):
                    # a byte out-parameter at an odd offset (`char found, flagA, flagB` passed by pointer):
                    # the callee writes its byte, nothing more (its neighbours are other out-parameters)
                    sz = declared.get(j, 1)
                    sz = 1 if isinstance(sz, tuple) or not 0 < sz < 4 else sz
                    if NATIVE_MODE and "natfill" not in EQUIV_OFF and sz == 1:
                        # (round 19, natfill) clang lays a `char buf[N]` out at any address; the original's aligned
                        # buffer got a whole word from the callee. Fill the bytes up to the next local whose address
                        # the function takes or a byte it stored itself (a lone `char found` keeps its one byte)
                        while sz < 4 and v + sz < ENTRY_ESP and v + sz not in self.addr_taken and v + sz not in sp \
                                and not any(x in self.func_stack_written for x in (v + sz,)) and \
                                v + sz not in self.stack_written and \
                                not any(x <= v + sz < x + 4 for x in self.save_slots):
                            sz += 1
                    b = bytearray(struct.pack("<I", fuzz_value(mix(self.inp["seed"], 0x0B7, k, j))))
                    for (k_, j_, off_, bi, n_), val in self.inp.get("fill_override", {}).items():
                        if sz > 1 and (k_, j_, off_) == (k, j, 0):      # (a widened fill takes the word's overrides)
                            b[bi:bi + n_] = (val & ((1 << (8 * n_)) - 1)).to_bytes(n_, "little")[:4 - bi]
                        if (k_, j_, off_) == (k, j, -1):          # (-1: a byte fill, bi counts from v)
                            b[bi:bi + n_] = (val & ((1 << (8 * n_)) - 1)).to_bytes(n_, "little")[:4 - bi]
                    uc.mem_write(v, bytes(b[:sz]))
                    self.stack_written.update(range(v, v + sz))
                    for x in range(v, v + sz):
                        self.fill_byte[x] = (k, j, -1, v)
                elif in_frame(v) and v % 4 and "pfill" not in EQUIV_OFF and self.coverage is not None:
                    # (round 9, pfill) a byte out-parameter the function set itself before the call (`char hit =
                    # 0; vt->query(&a, &b, &hit)`): random inputs keep its value (the callee may leave it alone),
                    # a directed input can have the callee write it, on both sides alike (below)
                    self.prefill_src[v] = (k, j)
            for j, v, hi, exact_size in outs:
                # (integ2, D78, argfill; rev5's re-review) a class object that IS one of the function's own by-value
                # parameters, `f(&input)` for `T input`: the callee fills its whole sizeof there, as it does the frame
                # copy clang makes of it (0x000c9720). Only where the signature puts a by-value class parameter's
                # first word at v (every parameter before it a scalar), and never past that parameter's end: hi is
                # already v + the class's sizeof (exact_size: the pointee is that class object), at most the arguments'
                own_ = exact_size and v >= ENTRY_ESP and "argfill" not in EQUIV_OFF and self._own_struct_param(v)
                for w in range(v + 4, hi - 3, 4):
                    if w >= ENTRY_ESP and not own_:
                        break                                   # never into the caller's argument slots
                    # free words: never written, or filled earlier for this same pointer (not the function's
                    # data, not another out-parameter's), so the result doesn't depend on the frame layout
                    free = w not in firsts and not any(x in self.func_stack_written for x in range(w, w + 4)) \
                        and (self.fill_owner.get(w, v) == v or not any(x in self.stack_written for x in range(w, w + 4)))
                    if exact_size or free:
                        put(w, j, w - v, v)
                        if not exact_size:
                            self.spec_fill.update(range(w, w + 4))
            self._callee_extent(insn, target, known, conv, k, argbase, put, in_frame, firsts)
            for (k_, j_), val in self.inp.get("pfill_override", {}).items():
                # (round 9, pfill) the byte the directed input has the callee write, whatever the pointer's
                # alignment on this side (ours may keep the flag in an aligned slot)
                if k_ == k and j_ < len(args) and in_frame(args[j_][0]):
                    uc.mem_write(args[j_][0], bytes([val & 0xFF]))
                    self.stack_written.add(args[j_][0])
            if "xfill" not in EQUIV_OFF:
                for j, (v, _) in enumerate(args):
                    if in_frame(v) and v % 4 == 0 and v < ENTRY_ESP and len(self.out_ptrs) < 256:
                        self.out_ptrs.append((k, j, v))
                for (k_, j_, off_, bi, sz), val in self.inp.get("fill_override", {}).items():
                    # (round 9, xfill) a directed input has the callee write a word past the window filled for
                    # every call (`read(&hdr, 0x1f, 4, 1)` fills 124 bytes; the fourCC at +0x48 decides a switch)
                    if k_ != k or j_ >= len(args) or off_ < ARRAY_WINDOW:
                        continue
                    v = args[j_][0]
                    if not in_frame(v) or v >= ENTRY_ESP:
                        continue
                    w = v + off_
                    room, _ = self._frame_room(v)
                    if off_ + 4 > room or self.fill_src.get(w, (None,))[0] == k:
                        continue
                    word = bytearray(self.uc.mem_read(w, 4))
                    word[bi:bi + sz] = (val & ((1 << (8 * sz)) - 1)).to_bytes(sz, "little")[:4 - bi]
                    uc.mem_write(w, bytes(word))
                    self.fmem.pop(w, None)
                    self.stack_written.update(range(w, w + 4))
                    self.fill_src[w] = (k, j_, off_)
        if not tail and known and insn.target is not None and target in SNPRINTF_MODELS and "snmodel" not in EQUIV_OFF:
            m_ = self._snprintf_model(target, args, in_frame)
            if m_ is not None:
                wr_, eax = m_
                if wr_:
                    uc.mem_write(args[0][0], wr_)
                    self.stack_written.update(range(args[0][0], args[0][0] + len(wr_)))   # (the callee's, as a fill)
                self.modelled += 1
        if fill_log is not None:
            uc = real_uc
            self._fill_same(k, args, fill_log, in_frame, sp, arg_hi)
        if conv and self.view.is_ours:
            # the callee receives its register arguments where the annotation says (as an adapter would put
            # them), so a register it preserves holds that argument afterwards, as in the original
            for li, loc in enumerate(conv):
                if loc in ("eax", "ecx", "edx") and li < len(args):     # (an adapter restores callee-saved ones)
                    uc.reg_write(_uc_regs()[loc], args[li][0])
        # a register the callee never writes keeps its value (the caller may rely on that)
        clobbers = self.prog.reg_writes(target) if known else None
        if clobbers is None:
            clobbers = {"eax", "ecx", "edx"}
        if "eax" in clobbers:
            uc.reg_write(u.UC_X86_REG_EAX, eax)
            self.eax_def, self.eax_read, self.eax_vread = ("call", 32), False, False
            self.ax_status = False
            if self.coverage and not ret_this:
                self.loads["eax"] = (("ret", k), 4, self.epoch, "eax", (), eax)     # for directed inputs
        if "edx" in clobbers:
            uc.reg_write(u.UC_X86_REG_EDX, edx)
        if "ecx" in clobbers:
            uc.reg_write(u.UC_X86_REG_ECX, fuzz_value(mix(self.inp["seed"], 0xCA14, k)))
            self.ecx_dirty = False
        if not tail:
            esp -= 4
            uc.mem_write(esp, struct.pack("<I", insn.addr + insn.size))
            uc.reg_write(u.UC_X86_REG_ESP, esp)
        if os.environ.get("EQUIV_STUBDBG"):
            print("stubret", "ours" if self.view.is_ours else "orig", "k=%d target=%x eax=%x edx=%x clob=%s fret=%s fv=%r" % (
                len(self.calls) - 1, target, eax, edx, sorted(clobbers), fret, fv if fret else None), file=sys.stderr)
        if TRACE_OURS and self.view.is_ours:
            print("stub ours target=%x p=%d nargs=%d esp=%x at=%x" % (target, p, nargs, esp, insn.addr), file=sys.stderr)
        if p % 4 or p > 0x10000:
            raise Fault("odd_pop_%d" % p)
        if fret:
            uc.mem_write(FSLOT, struct.pack("<d", fv) if fwide else struct.pack("<f", fv))
            if x87n and self.coverage is not None:
                del self.fstack[:x87n]
            if self.coverage is not None:
                # the float result lands in st0: a float comparison on it can be steered (directed inputs)
                self.fstack.insert(0, {"val": fv if fwide else struct.unpack("<f", struct.pack("<f", fv))[0],
                                       "src": (("fret", k), 4, self.epoch), "float": True})
                del self.fstack[8:]
        if p > 0xFC:
            # more than the trampolines' `ret N` covers (a struct passed by value): return to the caller
            # from here, after the trampoline's float load (if any) with a plain ret
            ret_addr = self._read_u32(esp)
            uc.mem_write(esp + p, struct.pack("<I", ret_addr))
            uc.reg_write(u.UC_X86_REG_ESP, esp + p)
            p = 0
        ftr = (0x400 if fwide else 0x800) if fret else 0        # fld qword / fld dword [FSLOT]; ret p
        if x87n:
            uc.mem_write(FSLOT + 0x10, struct.pack("<I", TRAMP + ftr + (p // 4) * 16))
            uc.reg_write(u.UC_X86_REG_EIP, TRAMP + 0xC00 + 2 * (3 - x87n))
            return
        uc.reg_write(u.UC_X86_REG_EIP, TRAMP + ftr + (p // 4) * 16)

    def _frame_only_callee(self, target, argbase, in_frame):
        """(round 22, purecall) Does this call write nothing outside the stack? callee_pure (writes only its frame), or
        Program.callee_reads: no write but through its pointer arguments, each of which points into our frame here."""
        if self.prog.callee_pure(target):
            return True
        cr = self.prog.callee_reads(target)
        if cr is None or cr[3]:
            return False
        for loc in cr[2]:
            v = self._read_u32(argbase + 4 * loc) if isinstance(loc, int) else self.reg(loc)
            if not in_frame(v):
                return False
        return True

    def _fill_same(self, k, args, fill_log, in_frame, sp, arg_hi):
        """(round 22, fillsame) The stub's out-parameter fills depend on the pointer's alignment (a word at an aligned
        address, a byte at an odd one: `char buf[32]` is at any address in clang's frame), so the same call filled
        different bytes on the two sides (`snprintf(buf, ...)` twice: the second call's buffer differed at +1). The
        original's run records, per call and argument, the bytes its fills wrote; ours writes the same bytes at the
        same offsets from its pointer, within the room ours has there (not over bytes ours wrote itself, a saved
        register or return address, or the next local whose address the function takes)."""
        ptrs = sorted({(v, j) for j, (v, _) in enumerate(args) if in_frame(v)})
        if self.coverage:
            rec = {}
            for a_, b_ in fill_log.items():
                own = [(v, j) for v, j in ptrs if v <= a_ < v + POINTEE_WINDOW]
                if own:
                    v, j = own[-1]
                    rec.setdefault(j, {})[a_ - v] = b_
            self.inp.setdefault("fill_by_call", {})[k] = rec
            return
        if not self.view.is_ours:
            return
        rec = self.inp.get("fill_by_call", {}).get(k, {})
        for j, offs in sorted(rec.items()):
            if j >= len(args) or not in_frame(args[j][0]):
                continue
            v = args[j][0]
            top = ENTRY_ESP if v < ENTRY_ESP else arg_hi
            stop = min([top] + [x for x in self.save_slots if x > v] + [x for x in self.addr_taken if x > v] +
                       [x for x in sp if x > v])
            vo_ = self.inp.get("fill_ptr", {}).get((k, j))
            if vo_ is not None and "fillrel" not in EQUIV_OFF:
                # (wine1, fillrel) a filled word that points into the object the original passed: the same offset into ours
                offs = dict(offs)
                for off in [o_ for o_ in offs if o_ % 4 == 0 and all(o_ + i in offs for i in range(1, 4))]:
                    w_ = int.from_bytes(bytes(offs[off + i] for i in range(4)), "little")
                    if vo_ <= w_ < ENTRY_ESP:
                        for i, b2_ in enumerate(((w_ - vo_ + v) & M32).to_bytes(4, "little")):
                            offs[off + i] = b2_
            for off, b_ in sorted(offs.items()):
                a_ = v + off
                if a_ >= stop:
                    break
                if any(x <= a_ < x + 4 for x in self.save_slots):
                    break
                if off >= 4 and a_ in self.func_stack_written:
                    continue            # ours's own data (the original's fill skipped its own words too)
                self.uc.mem_write(a_, bytes([b_]))
                self.stack_written.add(a_)

    def _vslot_room(self, insn, k, p, args, in_frame, sp):
        """(round 12, vext) A virtual call (`call [eax+0x14]`, eax = ecx's vptr) whose target is fuzzed: the
        implementations in that vtable slot with the same stack use write up to N bytes through a pointer
        argument (pure3d's loaders' `create` write a 64-bit id). The original's run takes, per local passed, the
        biggest extent VEXT_SHARED implementations share that fits the original's free room there
        (bytes up to the next word it wrote itself, another local whose address it took, a saved register or
        the return address); ours must have that much room before a saved register or its return address.
        {argument index: bytes}, for the out-parameter fill."""
        learned = self.inp.setdefault("vext_by_call", {})
        if self.coverage is not None:
            rec = {}
            m = insn.mem
            if insn.target is None and m is not None and m[1] not in (None, "esp", "ebp") and m[2] is None and \
                    p and self.calls[-1].get("via_object"):
                tgt = self.calls[-1]["target"]
                if tgt in self.prog.funcs:
                    # (a real target, as in trace replay: its own extent, not the slot's)
                    vs = {j: [w] * VEXT_SHARED for j, w in (self.prog.callee_writes(tgt) or {}).items()
                          if isinstance(j, int) and w}
                else:
                    vs = self.prog.vslot_writes(m[4], p)
                for j, ws in vs.items():
                    if j >= len(args) or not in_frame(args[j][0]) or args[j][0] >= ENTRY_ESP:
                        continue
                    v = args[j][0]
                    room, _ = self._frame_room(v)
                    room = min([room] + [x - v for x in self.addr_taken if x > v] + [x - v for x in sp if x > v])
                    for o in range(4, room, 4):
                        if any(x in self.func_stack_written for x in range(v + o, v + o + 4)):
                            room = o
                            break
                    ok = [w for w in ws if w <= room]
                    shared = [w for w in ok if ok.count(w) >= VEXT_SHARED]
                    if shared and max(shared) > 4:
                        rec[j] = max(shared)
            learned[k] = rec
            return rec
        rec = learned.get(k, {})
        for j, need in rec.items():
            if j < len(args) and in_frame(args[j][0]) and args[j][0] < ENTRY_ESP:
                v = args[j][0]
                room, what = self._frame_room(v)
                for o in range(4, min(room, need), 4):
                    if any(x in self.func_stack_written for x in range(v + o, v + o + 4)):
                        room, what = o, "a local it set before the call"
                        break
                if room < need:
                    self.calls[-1].setdefault("overflow", []).append((j, need, room, what))
        return rec

    def _check_readback(self, insn):
        """A read of a stack word whose own earlier value a callee-extent fill replaced (fill_watch)."""
        m = insn.mnemonic
        rngs = []
        if m.startswith(("rep", "movs", "lods", "cmps", "scas")) or m in ("movsb", "movsw", "movsd"):
            sz = {"b": 1, "w": 2, "d": 4}.get(m[-1], 4)
            n = self.reg("ecx") if m.startswith("rep") else 1
            n = min(n, 0x1000)
            if "movs" in m or "lods" in m or "cmps" in m:
                rngs.append((self.reg("esi"), sz * n))
            if "cmps" in m or "scas" in m:
                rngs.append((self.reg("edi"), sz * n))
        elif insn.mem is not None and m not in ("lea", "nop"):
            write_only = insn.ops and insn.ops[0][0] == "mem" and (
                m in ("mov", "fst", "fstp", "fist", "fistp", "fisttp", "fnstcw", "fnstsw", "fstcw", "fnsave",
                      "pop") or m.startswith("set"))
            if not write_only:
                rngs.append((self._ea(insn.mem), insn.mem[5] or 4))
            if m == "push" and insn.ops and insn.ops[0][0] == "mem":
                pass
        if m == "pop" and not (insn.ops and insn.ops[0][0] == "mem"):
            rngs.append((self.reg("esp"), 4))
        for a, n in rngs:
            for x in range(a, a + n):
                f = self.fill_watch.get(x)
                if f is not None:
                    self.fill_readback.add(f)

    def _frame_room(self, v):
        """Bytes from stack address v up to the next thing that isn't free frame space (a saved register,
        a return address, the top of our locals or of our declared arguments), and what that thing is."""
        nargs = len(self.inp.get("own_args", [])) + self.inp.get("sret_words", 0)
        if v < ENTRY_ESP:
            top, what = ENTRY_ESP, "the return address"
        else:
            top, what = ENTRY_ESP + 4 + 4 * nargs, "the caller's frame"
        above = [x for x in self.save_slots if x > v]
        if above and min(above) < top:
            top, what = min(above), "a saved register or return address"
        return top - v, what

    def _snprintf_model(self, target, args, in_frame):
        """(integ10, D181; rev5) FUN_000964a0(buf, n, fmt, ...) run as MSVC's _vsnprintf and the wrapper's terminator
        (_snprintf_effect), from a format in its side's read-only image data and the call's stack words: (bytes to
        write at buf, eax), or None to keep the generic stub (another function at the address, an unsupported
        conversion, a format outside the image's constants, a fault reading an argument, n beyond 64 KB). Both sides
        get the same bytes and return from the same format and arguments."""
        if self.__dict__.get("_snm_ok", {}).get(target) is None:
            self.__dict__.setdefault("_snm_ok", {})[target] = \
                hashlib.sha1(self.prog.read(target, 47)).hexdigest() == SNPRINTF_MODELS[target]
        if not self._snm_ok[target] or len(args) < 3:
            return None
        buf, n, fmt_a = args[0][0], args[1][0], args[2][0]
        n = n - (1 << 32) if n & 0x80000000 else n
        if n > 1 << 16:
            return None
        # a constant: ours's own literal, or the XBE's .rdata (the original's; ours's MSVC object binds its literals there)
        lit_ = (self.view.is_ours and OURS <= fmt_a < OURS + OURS_SIZE) or \
            any(lo_ <= fmt_a < hi_ for lo_, hi_ in self.prog.rdata_ranges())
        if not lit_:
            return None
        esp = self.reg("esp")
        nxt = [esp + 12]

        def word():
            a_ = nxt[0]
            nxt[0] += 4
            return self._read_u32(a_)

        def cstr(a, lim):
            out_ = bytearray()
            while lim is None or len(out_) < lim:
                if len(out_) >= 1 << 16:
                    raise Fault("intrinsic_access")
                b_ = self._mem((a + len(out_)) & M32, 1)[0]
                if b_ == 0:
                    break
                out_.append(b_)
            return bytes(out_)
        try:
            text = _fmt_msvc(self._cstr(fmt_a, limit=4096), word, cstr)
        except Exception:      # noqa: BLE001  (a fault reading the format or an argument: the generic stub)
            return None
        if text is None:
            return None
        if n > 0 and not (in_frame(buf) and in_frame(buf + n - 1)):
            return None     # (a buffer outside the frame: the generic stub, whose memory checks see every store)
        return _snprintf_effect(text, n)

    def _callee_extent(self, insn, target, known, conv, k, argbase, put, in_frame, firsts):
        """The real callee writes this far through a pointer to one of our locals (callee_writes). The
        original's frame has that much room there; check that ours does too, and write those bytes."""
        if not known or conv or insn.target is None:
            return
        learned = self.inp.setdefault("wext_by_call", {})
        if self.coverage:                       # the original's run decides the extents
            ext = self.prog.callee_writes(target)
            rec = {}
            for loc, w in ext.items():
                v = self._read_u32(argbase + 4 * loc) if isinstance(loc, int) else self.reg(loc)
                if not in_frame(v):
                    continue
                room, _ = self._frame_room(v)
                # (a partly written last word, `Key` copying 10 bytes of a 12-byte slot: its padding is stale
                # on both sides, a dead return address that differs, so the whole word is filled)
                cap = min([(w + 3) & ~3, room] + [x - v for x in firsts if x > v])
                cap &= ~3
                # offset 0 of a stack argument was filled with the other out-parameters; through a register
                # (`sub esp, 8; mov ecx, esp; push src; call copy_ctor`: a by-value argument built in place)
                # nothing filled it, and it still holds a dead return address that differs between the sides
                lo = 4 if not isinstance(loc, str) or v in firsts else 0
                if cap <= lo:
                    continue
                # every word of the extent, including words the function wrote itself before the call (a dead
                # spill slot that overlaps the object in one frame layout: the real callee overwrites it).
                # Such a word's earlier value is recorded on each side (fill_pre); an input on which the two
                # sides held different values there and either one reads the word back before rewriting it
                # is inconclusive (the static extent may cover a word the real callee doesn't write)
                offs = list(range(lo, cap, 4)) if "fill" not in EQUIV_OFF else [o for o in range(lo, cap, 4)
                        if not any(x in self.func_stack_written for x in range(v + o, v + o + 4))]
                rec[loc] = (cap, offs)
            learned[k] = rec
        else:
            rec = learned.get(k, {})
        for loc, (cap, offs) in sorted(rec.items(), key=lambda kv: str(kv[0])):
            v = self._read_u32(argbase + 4 * loc) if isinstance(loc, int) else self.reg(loc)
            if not in_frame(v):
                continue
            room, what = self._frame_room(v)
            if not self.coverage and room < cap:
                self.calls[-1].setdefault("overflow", []).append(
                    (loc, cap, room, what))
            j = 100 + loc if isinstance(loc, int) else 200 + ("eax", "ecx", "edx").index(loc)
            for o in offs:
                if o + 4 <= room:
                    w = v + o
                    if any(x in self.func_stack_written for x in range(w, w + 4)):
                        self.fill_pre[(k, j, o)] = self._read_u32(w)
                        for x in range(w, w + 4):
                            self.fill_watch[x] = (k, j, o)
                    put(w, j, o, v)

    def _not_mask(self, addr, insn):
        """(chk1) `xor al, 0xff; and al, 1` (or `not al; and al, 1`): clang's `!b`, the `and` masking the complement of a
        bool, whose other bits are set whatever b holds. Not a read of a non-bool byte."""
        p_ = self.last_dec if self.cur_dec is not None and self.cur_dec.addr == addr else self.cur_dec
        if insn.mnemonic != "and" or p_ is None or p_.op_str.split(",")[0] != insn.op_str.split(",")[0]:
            return False
        return p_.mnemonic == "not" or (p_.mnemonic == "xor" and p_.op_str.replace(" ", "").endswith(",0xff"))

    def _bool_set(self, dst_, v):
        try:
            if dst_[0] == "mem":
                self._mem(dst_[1], 1, bytes([v]))
            elif dst_[0] == "r8":
                r32_ = {"al": "eax", "bl": "ebx", "cl": "ecx", "dl": "edx"}[dst_[1]]
                self.uc.reg_write(_uc_regs()[r32_], (self.reg(r32_) & ~0xFF) | v)
            else:
                self.uc.reg_write(_uc_regs()[dst_[1]], v)
        except Exception:   # noqa: BLE001
            pass

    def _bool_fix_apply(self):
        """(chk1, boolexpl) After clang's `test/and X, 1` (or `movzx r32, r8; and r32, 1`) of a byte that is neither 0 nor
        1 ran as a bool (its operand was made 1, or 0 for bool_fix 3, before it ran): with bool_fix 1 (true, the value
        normalised) a register keeps the 1 (the movzx pattern's register gets it), with 3 (false) the 0, with 2 (true,
        passed on as it is) it gets the byte back; a byte of memory tested is always put back (the function didn't
        write it)."""
        _, dst_, bv_ = self.bool_fix_at
        self.bool_fix_at = None
        if dst_[0] == "r32":
            self._bool_set(dst_, {1: 1, 2: bv_, 3: 0}[self.bool_fix])
        elif dst_[-1] == "xor":
            pass                            # `!b`: the value it computed stays
        elif dst_[-1] == "and":
            if self.bool_fix == 2:
                self._bool_set(dst_, bv_)
        elif self.bool_fix == 2 or dst_[0] == "mem":
            self._bool_set(dst_, bv_)       # `test` (2, or a byte of memory): the byte itself is unchanged
        # (a register tested under 1 stays the 1 it was read as: `!f()` is clang's `xor al, 1` on it after the test)

    def _reg_info(self, v):
        """{val, src, xf, raw, reg} of a register operand (for directed inputs)."""
        try:
            val = self.reg(v)
        except Exception:
            val = 0
        src = self.loads.get(Program._ALIAS.get(v, v))
        # (a returned bool tested in al; the low byte or word of a loaded register: `shr ecx, 7; test cl, 1`)
        ok = src and (src[3] == v or isinstance(src[0], tuple) or v in LOW_PART.get(src[3], ()))
        if src and v in HIGH_BYTE and src[3] in HIGH_BYTE[v] and "ahbyte" not in EQUIV_OFF and src[1] >= 2:
            # (round 7) the second byte of a loaded word (`mov ax, [esp+0x3c]; cmp al, 0x42; jne; cmp ah, 0x4d`:
            # a 'BM' magic a stubbed read filled): its source shifted right by 8 (the low byte kept from raw)
            return {"val": val, "src": src[:3], "xf": tuple(src[4]) + (("shr", 8),), "raw": src[5], "reg": v,
                    "abs": src[0] in self.abs_loads}
        out = {"val": val, "src": src[:3] if ok else None, "xf": src[4] if ok else (),
               "raw": src[5] if ok else None, "reg": v, "abs": bool(ok) and src[0] in self.abs_loads}
        if not ok and self.const_src:
            via = self.const_src.get(Program._ALIAS.get(v, v))
            if via is not None:
                out["via"] = via        # (round 9) a constant a compare decided: steer that compare
        if ok and self.eq_links and out["src"] in self.eq_links:
            out["eq"] = self.eq_links[out["src"]]
        lp = self.load_pc.get(Program._ALIAS.get(v, v))
        sp_ = self.sub_pc.get(Program._ALIAS.get(v, v)) if ok and self.sub_pc else None
        if sp_ is not None and sp_[2] == src[:3] and len(src[4]) > sp_[1] and src[3] == v:
            out["dpc"] = (sp_[0], tuple(src[4][sp_[1] + 1:]))   # (round 10) a difference of two loads: `end - begin`
        if ok and lp is not None and out["src"] and lp[1] == out["src"][0]:
            out["pc"] = lp[0]           # (round 9) the instruction that loaded it (small-count steering)
        elif ok and out["src"] and isinstance(out["src"][0], int) and out["src"][0] in self.addr_pc:
            out["pc"] = self.addr_pc[out["src"][0]]     # (derived through lea/dec/copies: `lea ebx, [eax+1]`)
        return out

    def _mem_info(self, v):
        ea = self._ea(v)
        if not v[1] and not v[2]:
            self.abs_loads.add(ea)      # a fixed address (a constant or global): not reached through a pointer
        try:
            val = int.from_bytes(self.uc.mem_read(ea, v[5]), "little")
        except Exception:
            val = 0
        fb = self.fill_byte.get(ea)
        if fb is not None and fb[3] + 4 >= ea + v[5]:
            # a byte out-parameter a stub filled (see _stub)
            return {"val": val, "src": (("fill",) + fb[:3] + (ea - fb[3], v[5]), v[5], self.epoch), "xf": (),
                    "raw": val}
        if self.out_ptrs and STACK_LO <= ea < ENTRY_ESP and (ea & 3) + v[5] <= 4 and \
                (ea & ~3) not in self.fill_src and ea not in self.stack_src and ea not in self.fill_byte and \
                not any(x in self.stack_written for x in range(ea, ea + v[5])) and "xfill" not in EQUIV_OFF:
            # (round 9, xfill) a word nobody wrote, behind a local passed to a callee by pointer: the callee
            # filled it (the original reads it back), so a directed input can have the stub fill it
            cand = [(pv, pk, pj) for pk, pj, pv in self.out_ptrs if pv <= ea < pv + POINTEE_WINDOW]
            if cand:
                pv, pk, pj = max(cand)
                off = (ea & ~3) - pv
                if off >= ARRAY_WINDOW:
                    return {"val": val, "src": (("fill", pk, pj, off, ea & 3, v[5]), v[5], self.epoch), "xf": (),
                            "raw": val}
        pf = self.prefill_src.get(ea) if self.prefill_src else None
        if pf is not None and v[5] == 1:
            return {"val": val, "src": (("pfill",) + pf, 1, self.epoch), "xf": (), "raw": val}
        fs = self.fill_src.get(ea & ~3)
        if fs is not None and (ea & 3) + v[5] <= 4:
            # an out-parameter word a stub filled: a directed input can fill in another value
            return {"val": val, "src": (("fill",) + fs + (ea & 3, v[5]), v[5], self.epoch), "xf": (), "raw": val}
        st = self.stack_src.get(ea)
        if st is not None and v[5] == 4:
            # a local holding a value loaded from elsewhere (`movsx eax, byte [edx]; mov [esp+4], eax`)
            out = {"val": val, "src": st[:3], "xf": st[4], "raw": st[5]}
            if self.stack_pc.get(ea) is not None:
                out["pc"] = self.stack_pc[ea]
            return out
        out = {"val": val, "src": (ea, v[5], self.epoch), "xf": (), "raw": val, "abs": ea in self.abs_loads}
        if self.cur_insn is not None:
            out["pc"] = self.cur_insn.addr
        if self.eq_links and out["src"] in self.eq_links:
            out["eq"] = self.eq_links[out["src"]]
        return out

    def _note_term(self, ci, addr, size, value):
        """(x64t10, strterm) A string's terminator stored over a stub-filled stack word through a loaded index
        (`n = len byte; read(buf, n); buf[n] = 0`, the index a byte the same stub filled): the word's fill and the
        index's source are kept, so a directed input that plants a literal in the buffer can also have the index put
        the terminator right after it (two fills in one input, the same on both sides). Any other store forgets it."""
        for x in range(addr & ~3, addr + size, 4):
            fs_ = self.fill_src.get(x)
            if fs_ is not None and size == 1 and not value & 0xff and ci is not None and ci.mem is not None and \
                    ci.mem[2] and ci.mem[1] in ("esp", "ebp") and not ci.mnemonic.startswith(("rep", "stos", "movs")):
                ix_ = self._reg_info(ci.mem[2])
                if ix_["src"] is not None and not ix_["xf"] and isinstance(ix_["val"], int):
                    self.term_kill[x] = (fs_, addr, ix_["src"], ix_["val"], ci.mem[3] or 1)
                    continue
            self.term_kill.pop(x, None)

    def _note_str(self, site, lit, buf, n=None, psrc=None):
        """Record a compare of the buffer at `buf` with a literal in read-only data at `lit` (n bytes, or
        up to its NUL). A directed input re-runs the input with the literal written over the buffer, in the
        memory epoch it was read in (or, for a stack buffer a stub filled, as that stub's fill)."""
        prog = self.prog
        if (site, lit) in self._str_seen or len(self.str_obs) >= 64:
            return
        if not (IMAGE_LO <= lit < IMAGE_HI) or prog.section_name(lit) != ".rdata" or lit in prog.vftables:
            return
        if (buf < NULL_HI and (psrc is None or "strnull" in EQUIV_OFF)) or prog.is_code(buf) or (IMAGE_LO <= buf < IMAGE_HI and prog.section_name(buf) == ".rdata"):
            return
        fills = {}
        if buf < NULL_HI:
            pass            # (a null-page pointer the code loaded: `_plants` points its source at a buffer)
        elif STACK_LO <= buf < STACK_HI:
            fills = {w: self.fill_src[w] for w in range(buf & ~3, buf + 256, 4) if w in self.fill_src}
            if (buf & ~3) not in fills and (buf & ~3) not in self.term_kill:
                return
        elif _reserved(buf) or (OURS <= buf < OURS + OURS_SIZE):
            return
        if n is None:
            data = prog.read(lit, 256)
            k = data.find(b"\0")
            if k <= 0:
                return
            data = data[:k + 1]
        else:
            data = prog.read(lit, min(n, 256))
            if not data:
                return
        if any(lo <= lit < hi and d == buf - lit for lo, hi, d in self._str_walks):
            return          # the same two strings, further along (an inline loop's next byte pair)
        term = None
        if self.term_kill and STACK_LO <= buf < STACK_HI and "strterm" not in EQUIV_OFF:
            # (x64t10, strterm) words of the literal's extent whose fill the terminator store replaced: planted
            # through their fill, with the store's index moved to put the terminator right after the literal
            for w in range(buf & ~3, buf + len(data), 4):
                tk_ = self.term_kill.get(w)
                if w not in fills and tk_ is not None:
                    fills[w] = tk_[0]
                    term = term or tk_[1:]
            if (buf & ~3) not in fills:
                return
        self._str_walks.append((lit, lit + len(data), buf - lit))
        self._str_seen[(site, lit)] = True
        self.str_obs.append({"site": site, "lit": data, "buf": buf, "epoch": self.epoch, "fills": fills,
                             "psrc": psrc, "term": term})

    def _null_psrc(self, reg, v):
        """Where a null-page pointer in `reg` was loaded from (a plain word, no arithmetic), else None."""
        if not 0 <= v < NULL_HI:
            return None
        info = self._reg_info(reg)
        return info["src"] if info["src"] and not info["xf"] else None

    def _note_rep_cmps(self, insn):
        """`repe cmpsb` of a buffer against a literal (once per execution: Unicorn may re-enter the hook
        for each round with esi/edi advanced)."""
        size = {"b": 1, "w": 2, "d": 4}.get(insn.mnemonic[-1], 1)
        esi, edi, ecx = self.reg("esi"), self.reg("edi"), self.reg("ecx")
        last = self._str_seen.get(insn.addr)
        self._str_seen[insn.addr] = (esi, edi, ecx)
        if last and 0 < last[2] - ecx and esi - last[0] == edi - last[1] == (last[2] - ecx) * size:
            return
        if 0 < ecx <= 256:
            self._note_str(insn.addr, edi, esi, ecx * size, self._null_psrc("esi", esi))
            self._note_str(insn.addr, esi, edi, ecx * size, self._null_psrc("edi", edi))

    def _observe_x87(self, insn):
        """Where the x87 stack's values were loaded from, and float comparisons (for directed inputs)."""
        m = insn.mnemonic
        fs = self.fstack
        if m in ("fnstsw", "fstsw"):
            self.loads.pop("eax", None)
        if insn.mem is not None and "memfloats" not in EQUIV_OFF and len(self.float_loads) < 64 and \
                m not in X87_STORES and m not in ("fild", "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr",
                                                  "ficom", "ficomp", "fldcw", "fnldcw", "fbld", "frstor", "fldenv") \
                and insn.mem[5] in (4, 8):
            try:
                ea = self._ea(insn.mem)
                if not STACK_LO <= ea < STACK_HI and not _reserved(ea) and \
                        _patchable(ea, not insn.mem[1] and not insn.mem[2]) and \
                        all(x[1] != ea for x in self.float_loads):
                    self.float_loads.append((self.epoch, ea, insn.mem[5]))
            except Exception:   # noqa: BLE001
                pass
        if m in FCMP:
            a = fs[0] if fs else None
            sts = [_st_index(r) for r in insn.regs if _st_index(r) is not None]
            if m == "ftst":
                b = {"val": 0.0, "src": None, "float": True}
            elif insn.mem is not None:
                b = self._float_info(insn.mem)
            else:
                k = max([x for x in sts if x] or [1])
                b = fs[k] if k < len(fs) else None
            a = a or {"val": None, "src": None, "float": True}
            b = b or {"val": None, "src": None, "float": True}
            if a.get("fxf") and a.get("val") is None:
                try:
                    u = self.u
                    top = (self.uc.reg_read(u.UC_X86_REG_FPSW) >> 11) & 7
                    a = dict(a, val=_x87_value(self.uc.reg_read(u.UC_X86_REG_FP0 + top)))
                except Exception:   # noqa: BLE001
                    a = {"val": None, "src": None, "float": True}
            if "fprov" not in EQUIV_OFF:
                # (round 9) a computed operand's value (`fld [k]; fmul [4.0]; fcompp` against a stub's float):
                # the other side can still be steered to just above or below it
                try:
                    if a.get("val") is None:
                        a = dict(a, val=self._st_val(0))
                    if b.get("val") is None and insn.mem is None and m != "ftst":
                        kk = max([x for x in sts if x] or [1])
                        b = dict(b, val=self._st_val(kk))
                except Exception:   # noqa: BLE001
                    pass
                for o_ in (a, b):
                    if isinstance(o_.get("val"), float) and (math.isnan(o_["val"]) or math.isinf(o_["val"])) and \
                            o_.get("src") is None:
                        o_["val"] = None
            self.fpu_cmp = {"addr": insn.addr, "mnemonic": "fcmp", "ops": [a, b]}
            if self.float_loads:
                self.fpu_cmp["floads"] = tuple(self.float_loads)
                if self.calls:
                    self.fpu_cmp["stubs"] = True     # (stub floats may be what decides it: they go first)
            if m in ("fcomi", "fcomip", "fucomi", "fucomip"):
                self.last_cmp = self.fpu_cmp
        fprov = "fprov" not in EQUIV_OFF
        if fprov and m in X87_STORES and insn.mem is not None and self.stack_src:
            # (round 9) an x87 store ends what a stack word held before (`mov [esp+0x8c], eax` ... `fstp [esp+0x8c]`:
            # the integer copy's source no longer explains the word)
            try:
                ea = self._ea(insn.mem)
                for x in range(ea - 3, ea + max(insn.mem[5] or 4, 1)):
                    self.stack_src.pop(x, None)
            except Exception:   # noqa: BLE001
                pass
        if fprov and m in ("fst", "fstp") and insn.mem is not None and insn.mem[5] in (4, 8):
            # (round 9, fprov) a steerable float stored to memory (`call f; fstp [esp+0x40]` ... `fld
            # [esp+0x40]; fucompp`): the reload keeps its source and transforms
            try:
                ea = self._ea(insn.mem)
            except Exception:   # noqa: BLE001
                ea = None
            if ea is not None:
                for x in [x for x in self.fmem if ea - 7 <= x < ea + insn.mem[5]]:
                    self.fmem.pop(x, None)
                if fs and fs[0] is not None and fs[0].get("src") is not None:
                    self.fmem[ea] = (dict(fs[0]), insn.mem[5], insn.addr)
        if fprov and m == "fabs" and fs and fs[0] is not None and fs[0].get("src") is not None:
            fs[0] = dict(fs[0], val=None, fxf=tuple(fs[0].get("fxf", ())) + (("fabs", None),))
            return
        if fprov and insn.mem is None and m in FARITH:
            if self._fprov_arith(insn):
                return
        if m in ("fld",) and insn.mem is not None:
            fs.insert(0, self._float_info(insn.mem))
        elif m == "fxch":
            sts = [_st_index(r) for r in insn.regs if _st_index(r)]
            k = sts[0] if sts else 1
            while len(fs) <= k:
                fs.append(None)
            fs[0], fs[k] = fs[k], fs[0]
        elif fs and fs[0] is not None and fs[0].get("src") is not None and \
                (fprov or not isinstance(fs[0]["src"][0], tuple)) and "fxf" not in EQUIV_OFF and \
                (m == "fchs" or (m in ("fadd", "fsub", "fsubr", "fmul") + (("fdiv", "fdivr") if fprov else ()) and
                                 insn.mem is not None and len(insn.ops) == 1)):
            # (round 7) a loaded float plus/minus/times a constant from memory (`fld [g]; fadd [k]; fcomp [0.95]`):
            # the compare can still be steered through g, the transform inverted
            c = None
            if m != "fchs":
                c = self._float_info(insn.mem)["val"]
            if m == "fchs" or (c is not None and not math.isnan(c) and not math.isinf(c) and (m not in ("fmul", "fdivr") or c)):
                fs[0] = dict(fs[0], val=None, fxf=tuple(fs[0].get("fxf", ())) + ((m, c),))
            else:
                fs[0] = None
        elif fprov and fs and (fs[0] is None or fs[0].get("src") is None) and insn.mem is not None and \
                len(insn.ops) == 1 and m in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
            # (round 9) a value computed from constants, plus/minus/times a steerable float in memory (`fmul st(1);
            # fadd [ecx+0x218]; fst [ecx+0x218]`): the result is steered through that float, the computed part
            # taken as the constant it is now
            mi = self._float_info(insn.mem)
            try:
                c = self._st_val(0)
            except Exception:   # noqa: BLE001
                c = None
            t = None
            if mi.get("src") is not None and c is not None and not (math.isnan(c) or math.isinf(c)) and \
                    (not isinstance(mi["src"][0], int) or _patchable(mi["src"][0], mi.get("abs", True))):
                t = {"fadd": ("fadd", c), "fmul": ("fmul", c), "fsub": ("fsubr", c), "fsubr": ("fsub", c),
                     "fdiv": ("fdivr", c), "fdivr": ("fdiv", c)}[m]
                if t[0] in ("fmul", "fdiv") and not c:
                    t = None
            fs[0] = dict(mi, val=None, fxf=tuple(mi.get("fxf", ())) + (t,)) if t is not None else None
        elif fprov and m == "fld" and insn.mem is None:
            sts = [_st_index(r) for r in insn.regs if _st_index(r) is not None]
            k = sts[0] if sts else 0
            fs.insert(0, dict(fs[k]) if k < len(fs) and fs[k] is not None else None)     # (`fld st(0)`: a copy)
        else:
            req, delta = insn.x87
            if delta < 0:
                del fs[:-delta]
            elif delta > 0:
                for _ in range(delta):
                    fs.insert(0, None)
            elif req and m not in FCMP and not m.startswith(("fst", "fist")):
                if fs:
                    fs[0] = None          # st0 computed: no longer a plain load
        del fs[8:]

    def _st_val(self, i):
        """The value of st(i) now (Unicorn's FP0..7 are the physical registers)."""
        u = self.u
        top = (self.uc.reg_read(u.UC_X86_REG_FPSW) >> 11) & 7
        return _x87_value(self.uc.reg_read(u.UC_X86_REG_FP0 + ((top + i) & 7)))

    def _fprov_arith(self, insn):
        """(round 9, fprov) `fsubr st(1)`, `fmulp st(1)`, `fadd st(0), st(2)`: a register-form x87 operation
        between a steerable value and another whose value is known now (a constant, or anything a patch of
        the steerable one's source leaves alone) keeps the steerable one's source, with the operation as a
        transform (inverted by directed inputs). Decided by the opcode bytes (assemblers disagree on the
        names of the reversed forms). True when handled."""
        try:
            b0, b1 = self.view.read(insn.addr, 2)
        except Exception:   # noqa: BLE001
            return False
        if b0 not in (0xD8, 0xDC, 0xDE) or b1 < 0xC0:
            return False
        i = b1 & 7
        grp = (b1 >> 3) & 7         # 0 add, 1 mul, 4/5 sub/subr, 6/7 div/divr (D8: st0 = st0 op sti)
        if grp in (2, 3):
            return False            # (fcom forms: handled as compares)
        fs = self.fstack
        while len(fs) <= i:
            fs.append(None)
        d, s = (0, i) if b0 == 0xD8 else (i, 0)     # destination, other operand
        if d == s:
            fs[0] = None            # (st0 with itself: no constant operand)
            return True
        # D8: dst = st0, sub: st0 - sti, subr: sti - st0. DC/DE: dst = sti, grp 4 (E0+i) is subr: st0 - sti,
        # grp 5 (E8+i) is sub: sti - st0; grp 6 (F0+i) divr: st0 / sti, grp 7 (F8+i) div: sti / st0
        if b0 == 0xD8:
            op = {0: "add", 1: "mul", 4: "dst-src", 5: "src-dst", 6: "dst/src", 7: "src/dst"}[grp]
        else:
            op = {0: "add", 1: "mul", 4: "src-dst", 5: "dst-src", 6: "src/dst", 7: "dst/src"}[grp]
        ed, es = fs[d], fs[s]

        def steer(e):
            # (a constant at a fixed address in read-only data is no input: `fld [pi/2]; fsubr st(1)`)
            return e is not None and e.get("src") is not None and len(e.get("fxf", ())) < 6 and \
                (not isinstance(e["src"][0], int) or _patchable(e["src"][0], e.get("abs", True)))

        try:
            vd, vs = self._st_val(d), self._st_val(s)
        except Exception:   # noqa: BLE001
            return False
        res = None
        if steer(ed) or steer(es):
            mine, c, mine_is_dst = (ed, vs, True) if steer(ed) else (es, vd, False)
            if not (math.isnan(c) or math.isinf(c)):
                if op in ("add", "mul"):
                    t = ("fadd" if op == "add" else "fmul", c)
                elif op == "dst-src":
                    t = ("fsub", c) if mine_is_dst else ("fsubr", c)
                elif op == "src-dst":
                    t = ("fsubr", c) if mine_is_dst else ("fsub", c)
                elif op == "dst/src":
                    t = ("fdiv", c) if mine_is_dst else ("fdivr", c)
                else:
                    t = ("fdivr", c) if mine_is_dst else ("fdiv", c)
                if t[0] not in ("fmul", "fdiv") or c:
                    res = dict(mine, val=None, fxf=tuple(mine.get("fxf", ())) + (t,))
        fs[d] = res
        if b0 == 0xDE:
            del fs[0]
        del fs[8:]
        return True

    def _float_info(self, mem):
        ea = self._ea(mem)
        size = mem[5]
        try:
            b = bytes(self.uc.mem_read(ea, size))
            val = struct.unpack("<f" if size == 4 else "<d", b)[0] if size in (4, 8) else None
        except Exception:
            val = None
        fm = self.fmem.get(ea)
        if fm is not None and fm[1] == size and val is not None and "fprov" not in EQUIV_OFF:
            # (round 9) a steerable float stored here (fst/fstp) and not overwritten since
            return dict(fm[0], val=val)
        st = self.stack_src.get(ea)
        if val is not None and size == 4 and st is not None and st[1] == 4 and isinstance(st[0], int) and \
                "fabs" not in EQUIV_OFF and all(op[0] == "and" for op in st[4]):
            # (round 7) a float word stored to a local from a loaded value, masked (`mov eax, [arg]; and eax,
            # 0x7fffffff; mov [esp+0x14], eax; fld [esp+0x14]`: fabs): steered through the load, the mask kept
            return {"val": val, "src": st[:3], "ixf": tuple(st[4]), "raw": st[5], "float": True}
        fs = self.fill_src.get(ea)
        if val is not None and size == 4 and fs is not None and not ea & 3 and "ffill" not in EQUIV_OFF:
            # (round 7) a float a stubbed callee filled in through a pointer (`v.z == 0` after FUN_0022d240
            # filled the vector): a directed input can fill in another value, an exact 0 included
            return {"val": val, "src": (("fill",) + fs + (0, 4), 4, self.epoch), "float": True}
        if val is None or STACK_LO <= ea < STACK_HI and not ENTRY_ESP < ea < ENTRY_ESP + 0x100:
            return {"val": val, "src": None, "float": True}
        out = {"val": val, "src": (ea, size, self.epoch), "float": True}
        if "fprov" not in EQUIV_OFF:
            out["abs"] = not mem[1] and not mem[2]
        return out

    def _track_const(self, insn):
        """(round 9, via) A register set to a constant on one side of a branch (`cmp eax, [g]; jne L; mov bl, 1;
        jmp M; L: xor bl, bl`) or by a setcc holds what that compare decided: a later `test bl, bl; je` that has
        no source of its own is steered through it (bl == 1 needs eax == [g])."""
        m, ops = insn.mnemonic, insn.ops
        A = Program._ALIAS
        cs = self.const_src
        self.since_jcc += 1
        if insn.kind == "jcc":
            self.last_jcc_obs = self.last_cmp
            self.since_jcc = 0
            return
        if insn.kind == "call":
            for r in ("eax", "ecx", "edx"):
                cs.pop(r, None)
            return
        if insn.kind != "other":
            return
        dst = ops[0] if ops else None
        if dst is not None and dst[0] == "reg":
            r32 = A.get(dst[1], dst[1])
            via = None
            if m.startswith("set"):
                via = self.last_cmp
            elif (m == "mov" and len(ops) == 2 and ops[1][0] == "imm" or
                  m in ("xor", "sub") and len(ops) == 2 and ops[0] == ops[1]) and self.since_jcc <= 3:
                # (right at the start of a branch side: what the branch decided, not an initialisation)
                via = self.last_jcc_obs
            elif m in ("mov", "movzx", "movsx") and len(ops) == 2 and ops[1][0] == "reg":
                via = cs.get(A.get(ops[1][1], ops[1][1]))
            elif m in ("test", "cmp"):
                return
            if via is not None:
                for r in self.view.write_widths(insn.addr):
                    cs.pop(r, None)
                cs[r32] = via
                return
        for r in self.view.write_widths(insn.addr):
            cs.pop(r, None)

    def _note_deref(self, insn):
        """(round 13, objptr) A field access `[reg + disp]` through a pointer loaded as is from an input (memory, a
        stub's fill or result, a stack argument) where the words beside the field hold the same value (the null
        page, a run of zeros): reading a neighbouring field instead reads the same thing, so an offset error in
        the source can't show (fx15's 0x002e22c0: `D->f18` read at +0x1c, D a constructor stub's field in the null
        page). Recorded for a directed input that points the pointer at an object whose words all differ."""
        mem = insn.mem
        base = mem[1]
        if not base or mem[2] or base in ("esp", "ebp") or len(self.deref_obs) >= 16 or insn.mnemonic == "lea":
            return
        disp = mem[4]
        if not 0 <= disp < OBJ_SIZE - 8:
            return
        cur = self.loads.get(base)
        if cur is None or cur[3] != base or cur[4] or cur[1] != 4 or \
                (isinstance(cur[0], tuple) and cur[0][0] not in ("ret", "fill")):
            return
        v = self.reg(base)
        # (one per pointer: where it was loaded, else the stub result or fill it is; every field read through it
        # then reads the object)
        lp = self.load_pc.get(base)
        key = ("pc", lp[0]) if lp is not None and lp[1] == cur[0] else cur[0]
        if OBJ_BASE <= v < OBJ_BASE + OBJ_SIZE * OBJ_DEPTH or any(x[0] == key for x in self.deref_obs):
            return
        ea = (v + disp) & M32
        if ea < 4 or ea > M32 - 8 or any(_reserved(x) for x in (ea - 4, ea, ea + 4)) or STACK_LO <= ea < STACK_HI:
            return
        try:
            w = [struct.unpack("<I", self.uc.mem_read(x, 4))[0] for x in (ea - 4, ea, ea + 4)]
        except Exception:
            w = [struct.unpack("<I", bytes(self.m.byte(x + i, self.epoch) for i in range(4)))[0]
                 for x in (ea - 4, ea, ea + 4)]
        if w[1] != w[0] and w[1] != w[2]:
            return
        self.deref_obs.append((key, cur[:3], disp))

    def _observe(self, insn):
        """Track where registers were loaded from and what each cmp/test compared (for directed inputs).

        A register's source is (where it was loaded from, size, epoch, register, transforms, raw value):
        add/sub/inc/dec/shifts/and/neg/not of a loaded value are followed (`mov ecx, [eax+0xc]; dec ecx;
        sub ecx, 4; je` compares the loaded type with 5), and so are flag-setting arithmetic instructions
        that act as comparisons (`sub eax, [ecx]` before a jcc compares end with begin)."""
        m = insn.mnemonic
        ops = insn.ops
        A = Program._ALIAS
        if m.startswith("f"):
            self._observe_x87(insn)
            return
        if "via" not in EQUIV_OFF:
            self._track_const(insn)
        if self.fmem and m == "and" and len(ops) == 2 and ops[0][0] == "mem" and "fprov" not in EQUIV_OFF and \
                (ops[1] == ("imm", 0x7FFFFFFF) or ops[1][0] == "reg" and self.reg(ops[1][1]) == 0x7FFFFFFF):
            # (round 9, fprov) `fstp [esp+4]; and dword [esp+4], 0x7fffffff; fld [esp+4]`: fabs in memory (the
            # high word of a double, or a float)
            ea_ = self._ea(ops[0][1])
            for key_, sz_ in ((ea_, 4), (ea_ - 4, 8)):
                fm_ = self.fmem.get(key_)
                if fm_ is not None and fm_[1] == sz_:
                    self.fmem[key_] = (dict(fm_[0], val=None, fxf=tuple(fm_[0].get("fxf", ())) + (("fabs", None),)),
                                       sz_, fm_[2])
                    self.fmem_keep = (insn.addr, key_)
        if m == "test" and ops and ops[0] == ("reg", "ah") and self.fpu_cmp is not None:
            self.last_cmp = self.fpu_cmp          # fnstsw ax; test ah, 0x41: the float comparison decides
            return
        if m == "sahf" and self.fpu_cmp is not None:
            self.last_cmp = self.fpu_cmp
            return
        if insn.kind == "jmp" and insn.addr in self.view.tables and insn.mem is not None and insn.mem[2]:
            idx = insn.mem[2]
            info = self._reg_info(idx)
            if self.coverage is not None and info["src"] and isinstance(info["src"][0], int) and \
                    info["src"][1] == 1 and info.get("xf") and info["xf"][-1][0] == "btab" and \
                    "alphaxf" not in EQUIV_OFF:
                # (round 9) a switch through a byte table on a loaded char (`movzx edx, byte [eax + map]; jmp
                # [edx*4 + tab]`, a Lua binding's signature letters): one char per case joins the alphabet of
                # planted strings, and the buffer is where they go
                adj = _char_adjust(info["xf"][:-1])
                if adj is not None:
                    tab = Program.get().read(info["xf"][-1][1], 256)
                    ncase = len(self.view.tables[insn.addr])
                    for ci in sorted(set(tab[:256])):
                        if ci < ncase and len(self.byte_seq) < 64:
                            self.byte_seq.append((tab.index(ci) - adj) & 0xFF)
                    ea_ = info["src"][0]
                    if not STACK_LO <= ea_ < STACK_HI and insn.addr not in self.byte_bufs:
                        self.byte_bufs[insn.addr] = (ea_, info["src"][2])
            old_ = self.cmp_obs.get(insn.addr)
            if info["src"] and (old_ is None or ("obslater" not in EQUIV_OFF and not _obs_steerable(old_, via=False) and
                                                 _obs_steerable({"ops": [info]}, via=False))):
                # the jump-table index came straight from memory or an input: cases can be patched in
                # (round 9, obslater: a later round's index from fuzzed data replaces a first one read from the
                # byte table itself, `mov al, 0x76` past the end of a signature string)
                self.cmp_obs[insn.addr] = {"addr": insn.addr, "mnemonic": "table", "ops": [info],
                                           "cases": list(self.view.tables[insn.addr])}
            return
        if insn.kind == "jcc" or (m.startswith("set") and insn.kind == "other"):
            if self.last_cmp is not None:
                if insn.addr not in self.cmp_obs:
                    self.cmp_obs[insn.addr] = self.last_cmp
                elif "obslater" not in EQUIV_OFF and insn.addr not in self.cmp_obs2 and \
                        not _obs_steerable(self.cmp_obs[insn.addr], via=False) and _obs_steerable(self.last_cmp, via=False):
                    # (round 9, obslater) the first round compared constants (a loop's first element, a default),
                    # a later one data an input can change: keep that one
                    self.cmp_obs[insn.addr] = self.last_cmp
                elif insn.addr not in self.cmp_obs2 and self.last_cmp is not self.cmp_obs[insn.addr]:
                    self.cmp_obs2[insn.addr] = self.last_cmp      # the second time round (a loop's step)
            if insn.kind == "jcc":
                self.jcc_count[insn.addr] += 1
                if self.loop_limits and self.jcc_count[insn.addr] > self.loop_limits.get(insn.addr, 1 << 30):
                    # a loop that already ran away on another input: stop early, the run is repaired instead
                    self.loop_abort = True
                    raise Fault("loop_limit")
                return
        if m in ("cmp", "test") and ops:
            info = []
            for kind, v in ops:
                if kind == "reg":
                    info.append(self._reg_info(v))
                elif kind == "mem":
                    info.append(self._mem_info(v))
                else:
                    info.append({"val": v, "src": None, "imm": v})
            if len(info) == 2 and info[0].get("reg") and info[0].get("reg") == info[1].get("reg"):
                info[1]["same"] = True
            if m == "cmp" and len(info) == 2 and "eqlink" not in EQUIV_OFF and info[0]["src"] and info[1]["src"] and \
                    not info[0].get("xf") and not info[1].get("xf") and info[0]["src"] != info[1]["src"] and \
                    info[0]["val"] == info[1]["val"] and len(self.eq_links) < 64:
                # (round 9, eqlink) two inputs found equal (`cmp eax, [ebx+0xc]; jne` after a stub returned eax):
                # a later compare of one of them (`add eax, -8; cmp eax, 4; ja`) moves both, or the first compare
                # no longer holds
                self.eq_links[info[0]["src"]] = info[1]["src"]
                self.eq_links[info[1]["src"]] = info[0]["src"]
            if m == "cmp" and len(info) == 2 and self.coverage is not None:
                # an inline string compare (`mov al, [ecx]; cmp al, [edx]`) with one side in .rdata
                sa, sb = info[0]["src"], info[1]["src"]
                if sa and sb and isinstance(sa[0], int) and isinstance(sb[0], int) and sa[1] == sb[1] \
                        and not info[0].get("xf") and not info[1].get("xf"):
                    self._note_str(insn.addr, sa[0], sb[0])
                    self._note_str(insn.addr, sb[0], sa[0])
            if m == "cmp" and len(info) == 2 and self.coverage is not None and "alpha" not in EQUIV_OFF:
                for x_, y_ in ((info[0], info[1]), (info[1], info[0])):
                    sa = x_["src"]
                    adj = _char_adjust(x_.get("xf")) if "alphaxf" not in EQUIV_OFF else (0 if not x_.get("xf") else None)
                    if not (sa and isinstance(sa[0], int) and sa[1] == 1 and adj is not None) or \
                            y_.get("src") is not None or y_.get("val") is None or \
                            (y_["val"] > 0xFF if not x_.get("xf") else not -0x100 < _sx(y_["val"]) < 0x100):
                        continue
                    # a char compared with a constant (an immediate, or `mov al, 's'; cmp cl, al`): the
                    # constants make up the alphabet planted strings use, in the order compared ("class")
                    # (round 9: also a char minus a constant, `movsx eax, al; add eax, -0x56; cmp eax, 0x20`)
                    if len(self.byte_seq) < 64:
                        self.byte_seq.append((y_["val"] - adj) & 0xFF)
                    ea = sa[0]
                    if STACK_LO <= ea < STACK_HI:
                        ea = self.copy_src.get(ea)       # a stack copy of a heap string: plant the original
                        if ea is None:
                            continue
                        ea = (ea[0], ea[1])
                    else:
                        ea = (ea, sa[2])
                    if insn.addr not in self.byte_bufs:
                        self.byte_bufs[insn.addr] = ea
            self.last_cmp = {"addr": insn.addr, "mnemonic": m, "ops": info}
            return
        dst = ops[0] if ops else None
        if m == "mov" and dst is not None and dst[0] == "mem" and dst[1][5] == 1 and len(ops) == 2 and \
                ops[1][0] == "reg" and self.coverage is not None and "alpha" not in EQUIV_OFF:
            ea_d = self._ea(dst[1])
            if STACK_LO <= ea_d < STACK_HI:
                sr = self.loads.get(A.get(ops[1][1], ops[1][1]))
                if sr is not None and isinstance(sr[0], int) and sr[1] == 1 and not sr[4] and \
                        not STACK_LO <= sr[0] < STACK_HI:
                    self.copy_src[ea_d] = (sr[0], sr[2], ea_d)
                else:
                    self.copy_src.pop(ea_d, None)
        if dst is not None and dst[0] == "mem" and dst[1][1] in ("esp", "ebp"):
            ea = self._ea(dst[1])
            src = self.loads.get(A.get(ops[1][1], ops[1][1])) if m == "mov" and len(ops) == 2 and \
                ops[1][0] == "reg" else None
            if src is not None and src[3] == ops[1][1] and dst[1][5] == 4:
                self.stack_src[ea] = src
                lp_ = self.load_pc.get(A.get(ops[1][1], ops[1][1]))
                if lp_ is not None and lp_[1] == src[0]:
                    self.stack_pc[ea] = lp_[0]      # (round 9) where the value was loaded from memory
                else:
                    self.stack_pc.pop(ea, None)
            else:
                for x in range(ea - 3, ea + (dst[1][5] or 4)):
                    self.stack_src.pop(x, None)
        # flag-setting arithmetic that a jcc may test, as the comparison it amounts to
        if m in ("sub", "add", "dec", "inc", "and") and dst is not None and \
                not (dst[0] == "reg" and A.get(dst[1], dst[1]) in ("esp", "ebp")):
            a = self._reg_info(dst[1]) if dst[0] == "reg" else self._mem_info(dst[1]) if dst[0] == "mem" else None
            b = None
            if m == "dec":
                b = {"val": 1, "src": None, "imm": 1}
            elif m == "inc":
                b = {"val": M32, "src": None, "imm": M32}
            elif len(ops) == 2:
                kind, v = ops[1]
                if kind == "imm" and m == "add" and 4 <= v < 0x10000:
                    b = None        # `add eax, 0x58; je`: a base-class pointer's null check, not a value test
                elif kind == "imm":
                    b = {"val": v if m != "add" else (-v) & M32, "src": None, "imm": v}
                elif m == "sub" and kind == "reg":
                    b = self._reg_info(v)
                elif m == "sub" and kind == "mem":
                    b = self._mem_info(v)
            if a is not None and b is not None:
                self.last_cmp = {"addr": insn.addr, "mnemonic": "test" if m == "and" else "cmp", "ops": [a, b]}
            else:
                self.last_cmp = None        # the flags are this instruction's now
        elif m == "or" and len(ops) == 2 and ops[0] == ops[1] and dst[0] == "reg":
            a = self._reg_info(dst[1])
            self.last_cmp = {"addr": insn.addr, "mnemonic": "test", "ops": [a, dict(a, same=True)]}
        if dst is not None and dst[0] == "reg":
            r = dst[1]
            r32 = A.get(r, r)
            cur = self.loads.get(r32)
            tracked = cur is not None and cur[3] == r
            step = None
            if self.sub_pc and m not in ("add", "sub", "inc", "dec", "shr", "sar", "shl", "and", "neg", "not", "or",
                                         "test", "cmp", "push"):
                self.sub_pc.pop(r32, None)
            if m in ("mov", "movzx", "movsx") and len(ops) == 2 and ops[1][0] == "mem":
                size = ops[1][1][5]
                mem = ops[1][1]
                base = self.loads.get(mem[1]) if mem[1] and not mem[2] else None
                if base is None and mem[2] and not mem[1] and mem[3] == 1:
                    base = self.loads.get(mem[2])
                if m == "movzx" and size == 1 and base is not None and base[3] == (mem[1] or mem[2]) and \
                        Program.get().is_code(mem[4]):
                    # an index through a byte table in code (a switch's case map): keep the selector's source
                    self.loads[r32] = base[:3] + (r, base[4] + (("btab", mem[4]),), base[5])
                    return
                inf = self._mem_info(mem)
                if inf["xf"]:
                    self.loads[r32] = (inf["src"][0], inf["src"][1], inf["src"][2], r, inf["xf"], inf["raw"])
                    self.load_pc[r32] = (inf.get("pc", insn.addr), inf["src"][0])
                    return
                raw = inf["val"]
                if m == "movsx" and raw >> (8 * size - 1):
                    raw = (raw - (1 << (8 * size))) & M32
                # (the epoch the value was loaded from memory in: a loop counter kept in a local, `mov eax,
                # [esp+0x40]; dec eax; mov [esp+0x40], eax; jne`, was loaded before the body's calls)
                self.loads[r32] = (inf["src"][0], size, inf["src"][2] if "epoch" not in EQUIV_OFF else self.epoch, r, (), raw)
                self.load_pc[r32] = (inf.get("pc", insn.addr), inf["src"][0])
                if isinstance(inf["src"][0], int) and inf.get("pc", insn.addr) == insn.addr and len(self.addr_pc) < 4096:
                    self.addr_pc[inf["src"][0]] = insn.addr
                return
            if m in ("movzx", "movsx") and len(ops) == 2 and ops[1][0] == "reg" and r in Program._REGS:
                sr = ops[1][1]
                src = self.loads.get(A.get(sr, sr))
                if src and (src[3] == sr or sr in LOW_PART.get(src[3], ())):
                    mask = 0xFF if sr.endswith("l") else 0xFFFF
                    xf = src[4] + ((("and", mask),) if src[3] != sr else ())
                    self.loads[r] = src[:3] + (r, xf, src[5])
                else:
                    self.loads.pop(r32, None)
                return
            if m == "mov" and len(ops) == 2 and ops[1][0] == "reg":
                src = self.loads.get(A.get(ops[1][1], ops[1][1]))
                if src and src[3] == ops[1][1] and (r in Program._REGS or r32 in Program._REGS):
                    self.loads[r32] = src[:3] + (r,) + src[4:]      # (`mov cl, dl`: the byte goes along)
                else:
                    self.loads.pop(r32, None)
                return
            if m == "lea" and len(ops) == 2 and ops[1][0] == "mem" and r in Program._REGS:
                _, base, index, _, disp, _ = ops[1][1]
                src = self.loads.get(base) if base else None
                if src and src[3] == base and not index:
                    self.loads[r] = src[:3] + (r, src[4] + (("addp", disp),), src[5])     # (an address)
                else:
                    self.loads.pop(r32, None)
                return
            if m in ("imul", "mul", "idiv", "div") and len(ops) == 1:
                # one-operand forms: edx:eax = eax * r (a magic-number division), eax = edx:eax / r
                other = self.loads.get("eax")
                mine = cur if tracked else None
                if m in ("imul", "mul"):
                    if mine is not None and r32 != "eax":
                        self.loads["edx"] = mine[:3] + ("edx", mine[4] + (("mulhi", self.reg("eax")),), mine[5])
                    elif other is not None and other[3] == "eax" and r32 != "eax":
                        self.loads["edx"] = other[:3] + ("edx", other[4] + (("mulhi", self.reg(r)),), other[5])
                    else:
                        self.loads.pop("edx", None)
                    self.loads.pop("eax", None)
                else:
                    d_ = self.reg(r)
                    if other is not None and other[3] == "eax" and d_ and r32 not in ("eax", "edx"):
                        self.loads["eax"] = other[:4] + (other[4] + (("sdiv" if m == "idiv" else "udiv",
                                                                       _sx(d_) if m == "idiv" else d_),), other[5])
                    else:
                        self.loads.pop("eax", None)
                    self.loads.pop("edx", None)
                return
            if tracked and m == "add" and len(ops) == 2 and ops[1][0] == "reg":
                o2 = self.loads.get(A.get(ops[1][1], ops[1][1]))
                if o2 is not None and o2[:3] == cur[:3] and cur[4] == o2[4] + (("shr", 31),):
                    # `mov eax, edx; shr eax, 31; add eax, edx`: the sign fix-up of a signed division
                    self.loads[r32] = cur[:4] + (o2[4], cur[5])
                    return
            if tracked and len(ops) == 2 and m in ("add", "sub"):
                kind, v = ops[1]
                val = v if kind == "imm" else self._reg_info(v)["val"] if kind == "reg" else \
                    self._mem_info(v)["val"] if kind == "mem" else None
                if val is not None and not (kind == "reg" and A.get(v, v) == r32):
                    step = ("add", val if m == "add" else (-val) & M32)
                    if m == "sub" and kind in ("reg", "mem") and not cur[4] and len(self.sub_pc) < 256 and \
                            "diffcount" not in EQUIV_OFF:
                        # (round 10, diffcount) `mov edx, [ecx+4]; sub edx, [ecx]` (end - begin of a vector):
                        # small-count steering plants end = begin + a few elements here, in the epoch it was read
                        self.sub_pc[r32] = (insn.addr, 0, cur[:3])
            elif tracked and m in ("inc", "dec"):
                step = ("add", 1 if m == "inc" else M32)
            elif tracked and m in ("shr", "sar", "shl") and len(ops) == 2 and ops[1][0] == "imm":
                step = (m, ops[1][1] & 31)
            elif tracked and m == "and" and len(ops) == 2 and ops[1][0] == "imm":
                step = ("and", ops[1][1])
            elif tracked and m in ("neg", "not"):
                step = (m,)
            elif tracked and m in ("or", "test") and len(ops) == 2 and ops[0] == ops[1]:
                return
            if step is not None and len(cur[4]) < 8:
                self.loads[r32] = cur[:4] + (cur[4] + (step,), cur[5])
            elif m != "push":
                self.loads.pop(r32, None)
                self.sub_pc.pop(r32, None)
        if insn.kind == "call":
            for r in ("eax", "ecx", "edx"):
                self.loads.pop(r, None)
                self.sub_pc.pop(r, None)

    def _plant_walk(self, insn):
        """(round 10, walkend) A discovery run at the compare of a runaway list or tree walk (`mov eax, [ebp]; cmp eax,
        ecx; jne` with ecx = &tree.nil, or `mov ebp, [ebp]; test ebp, ebp; jne`): after one to three rounds the link
        just loaded (a plain load, in this memory epoch) is planted as the sentinel the compare waits for, and the
        register follows, so each walk ends after a few links, in every epoch it runs in.

        (round 11, walkheads) Many walks at one compare (127 circular bins `for (c = bin->next; c != bin; c =
        c->next)`, each with its own sentinel): fuzzed nodes alias, so a link one walk got planted with its
        sentinel is another walk's path, and the input with the plants ran away where the discovery run did not. A
        link some walk already loaded is never planted (the input then reads what the discovery run read); a
        walk's first node whose link was loaded before ends the walk at its head instead (the top test, `cmp eax,
        edx; je` before the loop, gets the sentinel: an empty bin), and a walk ends at the latest at the link
        before one loaded before."""
        A = Program._ALIAS
        pc = insn.addr
        heads = "walkheads" not in EQUIV_OFF
        head_of = self.walk_heads.get(pc) if heads else None
        side = self.count_walks[pc]
        ops = insn.ops
        if len(ops) != 2:
            return
        if head_of is None:
            self.walk_rounds[pc] += 1
        try:
            if side == "zero":
                if insn.mnemonic != "test" or ops[0] != ops[1] or ops[0][0] != "reg":
                    return
                link, sv = ops[0], 0
            else:
                link, sent = ops[1 - side], ops[side]
                sv = self.reg(sent[1]) if sent[0] == "reg" else sent[1] if sent[0] == "imm" else \
                    int.from_bytes(self.uc.mem_read(self._ea(sent[1]), 4), "little")
        except Exception:   # noqa: BLE001
            return
        if link[0] == "mem":
            ea = self._ea(link[1])
            if (link[1][5] or 4) != 4:
                return
            reg32 = None
        elif link[0] == "reg" and link[1] in Program._REGS:
            reg32 = A.get(link[1], link[1])
            src = self.loads.get(reg32)
            if src is None or src[3] != link[1] or src[4] or not isinstance(src[0], int) or src[1] != 4 or \
                    src[2] != self.epoch:
                return
            ea = src[0]
            try:
                if int.from_bytes(self.uc.mem_read(ea, 4), "little") != self.reg(reg32):
                    return
            except Exception:   # noqa: BLE001
                return
        else:
            return
        if heads:
            cur = int.from_bytes(self.uc.mem_read(ea, 4), "little")
            key = (self.epoch, ea)
            wpc = head_of if head_of is not None else pc
            if head_of is not None:
                self.walk_inst[wpc] += 1
            inst = (wpc, self.walk_inst[wpc])
            # (a link this same walk loaded before is fine: planting it only ends the walk sooner in the input)
            seen_before = self.walk_seen.get(key, inst) != inst
            self.walk_seen.setdefault(key, inst)
            ok_at = lambda a: not (STACK_LO <= a < STACK_HI or _reserved(a) or self.prog.is_code(a) or
                                   not _patchable(a, False))
            if head_of is not None:
                # the top test: a new walk starts at this node
                self.walk_prev[head_of] = cur
                self.walk_rounds[head_of] = 0
                disp = self.walk_disp.get(head_of)
                if seen_before or disp is None or cur == (sv & M32) or not ok_at(ea):
                    return
                nxt = (cur + disp) & M32
                if (self.epoch, nxt) not in self.walk_seen and ok_at(nxt):
                    return          # its first link is fresh: the walk runs, and ends at the compare
            else:
                prev = self.walk_prev.get(pc)
                if prev is not None and pc not in self.walk_disp and 0 <= ea - prev < 0x1000:
                    self.walk_disp[pc] = ea - prev
                self.walk_prev[pc] = cur
                if seen_before:
                    return          # another walk (or this one) loaded it before: planting it changes that walk
                want = 1 + mix(self.inp["seed"], pc, len(self.count_plants), 0x3A1) % 3
                disp = self.walk_disp.get(pc)
                nxt = (cur + disp) & M32 if disp is not None else None
                last = nxt is not None and ((self.epoch, nxt) in self.walk_seen or not ok_at(nxt))
                if self.walk_rounds[pc] < want and not last:
                    return
        elif self.walk_rounds[pc] < 1 + mix(self.inp["seed"], pc, len(self.count_plants), 0x3A1) % 3:
            return
        if STACK_LO <= ea < STACK_HI or _reserved(ea) or self.prog.is_code(ea) or not _patchable(ea, False):
            return
        bs = (sv & M32).to_bytes(4, "little")
        self.uc.mem_write(ea, bs)
        if reg32 is not None:
            self.uc.reg_write(_uc_regs()[reg32], sv & M32)
        self.count_plants[(self.epoch, ea)] = bs
        if head_of is None:
            self.walk_rounds[pc] = 0
            self.walk_inst[pc] += 1

    def _plant_diff(self, insn):
        """(round 10, diffcount) A discovery run at `sub end, begin` of a runaway loop's bound: one of the two words is
        planted so that the transforms after the sub (`sar edx, 2`) turn the difference into a count of 1-4, and the
        register follows. The end word when it is a plain load (in this memory epoch, or a stack argument:
        `nfixargs - actual`), else the begin word. A bound re-read after every call gets one in every epoch, each
        relative to the other word as that epoch has it."""
        A = Program._ALIAS
        ops = insn.ops
        if insn.mnemonic != "sub" or len(ops) != 2 or ops[0][0] != "reg":
            return
        r = ops[0][1]
        r32 = A.get(r, r)
        try:
            e = self.reg(r32)
            kind, v = ops[1]
            if kind == "reg":
                b = self.reg(v)
            elif kind == "mem":
                b = int.from_bytes(self.uc.mem_read(self._ea(v), 4), "little")
            else:
                return
        except Exception:   # noqa: BLE001
            return
        xa = self.count_diffs[insn.addr]
        c = (e - b) & M32
        for op in xa:
            c = _apply_xf(op, c)
        if c <= (1 if self.count_tiny else 16):
            return              # (already a small count)
        h_ = mix(self.inp["seed"], insn.addr, len(self.count_plants), 0x5C1)
        k = 1 + h_ % 4
        if "diffwide" not in EQUIV_OFF and (h_ >> 8) % 4 == 0:
            # (round 11, diffwide) one plant in four is 5-12 elements: a tie-break network over the elements of a
            # vector (0x00039c60) needs more than four of them in a row to reach its later compares
            k = 5 + (h_ >> 16) % 8
        if self.count_tiny:
            k = 1 if mix(self.inp["seed"], insn.addr, len(self.count_plants), 0x5C2) % 4 == 0 else 0
        d = _invert_xf(xa, (e - b) & M32, k)
        if d is None:
            return
        c = d
        for op in xa:
            c = _apply_xf(op, c)
        if c != k:
            return

        def word(ea):
            try:
                return int.from_bytes(self.uc.mem_read(ea, 4), "little")
            except Exception:   # noqa: BLE001
                return None

        def mem_ok(ea, ep):
            return not STACK_LO <= ea < STACK_HI and not _reserved(ea) and not self.prog.is_code(ea) and \
                _patchable(ea, False) and ep == self.epoch
        nst = len(self.inp["stack"])
        src = self.loads.get(r32)
        if src is not None and src[3] == r and not src[4] and isinstance(src[0], int) and src[1] == 4 and \
                word(src[0]) == e:
            ea, ne = src[0], (b + d) & M32
            if mem_ok(ea, src[2]):
                key = (self.epoch, ea)
            elif ENTRY_ESP + 4 <= ea < ENTRY_ESP + 4 + 4 * nst and (ea - ENTRY_ESP - 4) % 4 == 0:
                key = ("stack", (ea - ENTRY_ESP - 4) // 4)       # (an argument: `nfixargs - (top - base)/8`)
            else:
                key = None
            if key is not None:
                self.uc.mem_write(ea, ne.to_bytes(4, "little"))
                self.uc.reg_write(_uc_regs()[r32], ne)
                self.count_plants[key] = ne.to_bytes(4, "little") if key[0] != "stack" else ne
                return
        # the begin word instead (`sub eax, [esi+8]`, or a register loaded plainly from memory)
        nb = (e - d) & M32
        if kind == "mem":
            ea = self._ea(v)
            if (v[5] or 4) == 4 and mem_ok(ea, self.epoch):
                self.uc.mem_write(ea, nb.to_bytes(4, "little"))
                self.count_plants[(self.epoch, ea)] = nb.to_bytes(4, "little")
            return
        v32 = A.get(v, v)
        s2 = self.loads.get(v32)
        if s2 is not None and s2[3] == v and not s2[4] and isinstance(s2[0], int) and s2[1] == 4 and \
                word(s2[0]) == b and mem_ok(s2[0], s2[2]):
            self.uc.mem_write(s2[0], nb.to_bytes(4, "little"))
            self.uc.reg_write(_uc_regs()[v32], nb)
            self.count_plants[(self.epoch, s2[0])] = nb.to_bytes(4, "little")

    def _vptr_track(self, insn):
        """(round 21, vptrkeep) A pointer word (an object's vptr) the original loaded into a register before a stubbed call
        and used after it (`mov esi, [item]; call F; call [esi+0x24]`). Every stub replaces all non-stack memory
        (`_perturb`), so a source that loads the vptr after the call (clang; MSVC when the order of evaluation is left
        open) reads a fuzzed word where the original used the real one: stub havoc, not behaviour. The words found
        here are kept across the stubs (an overlay, see run_input) when no call in between can write them: the callee
        is a known function that writes nothing outside its frame or none of its pointer arguments' written extents
        (`callee_writes`: a constructor's vptr store covers its `this`) covers the word; a virtual call writes no vptr.
        A register's entry is (word address it was loaded from, value, epoch, calls so far, entry of the base register of
        that load); a `call [R+k]` uses R's word, a `call Q` with Q loaded from `[R+k]` uses R's word."""
        A = Program._ALIAS
        vp = self.vp
        m = insn.mnemonic
        ops = insn.ops
        if insn.kind in ("call", "jmp"):
            ent = None
            if insn.target is None and insn.mem is not None and insn.mem[1] and not insn.mem[2]:
                ent = vp.get(A.get(insn.mem[1], insn.mem[1]))
            elif insn.target is None and insn.mem is None and insn.regs:
                ent = vp.get(A.get(insn.regs[0], insn.regs[0]))
                ent = ent[4] if ent is not None else None
            if ent is not None:
                self._vptr_use(ent)
                if insn.target is None and insn.mem is not None and insn.mem[1] and not insn.mem[2] and \
                        "vslotkeep" not in EQUIV_OFF:
                    # (round 22, vslotkeep) the slot word too (`mov edi, [obj]; call g; call [edi+0x20]`): a vtable never
                    # changes, but the vptr points into fuzzed memory that the stub's havoc replaced; clang read the slot
                    # (a member-function pointer from the table) before the call
                    try:
                        self._vslot_keep(ent, self._ea(insn.mem))
                    except Exception:   # noqa: BLE001
                        pass
            if insn.kind == "call":
                for r_ in ("eax", "ecx", "edx"):
                    vp.pop(r_, None)
            return
        dst = ops[0] if ops else None
        for r_ in self.view.write_widths(insn.addr):
            if not (m == "mov" and dst is not None and dst[0] == "reg" and A.get(dst[1], dst[1]) == r_):
                vp.pop(r_, None)
        if m == "mov" and len(ops) == 2 and dst[0] == "reg" and dst[1] in Program._REGS:
            r = dst[1]
            if ops[1][0] == "mem" and ops[1][1][5] == 4:
                mem = ops[1][1]
                base = vp.get(mem[1]) if mem[1] and not mem[2] else None
                vp.pop(r, None)
                if mem[1] in ("esp", "ebp"):
                    return
                try:
                    ea = self._ea(mem)
                    if STACK_LO <= ea < STACK_HI or _reserved(ea) or self.prog.is_code(ea):
                        return
                    vp[r] = (ea, self._vp_read(ea), self.epoch, len(self.calls), base)
                except Exception:   # noqa: BLE001
                    pass
            elif ops[1][0] == "reg" and ops[1][1] in vp:
                vp[r] = vp[ops[1][1]]
            else:
                vp.pop(r, None)

    def _vp_read(self, a):
        """(integ1, D43 vptrread) vptrkeep's own reads of a word (when a register is loaded, at a later call) must not change
        the run: `_read_u32` maps a page it finds unmapped, outside `_on_unmapped`'s 1000-page limit, so in a loop walking
        memory without any call (0x00106290 `p = *list++; p->f_8`) the original mapped every page through the tracker
        first and returned where ours (no tracker) stopped at `too_many_pages`, a failure no stub explains. Read an
        unmapped page's bytes from what mapping it would write (the machine's page for this epoch) and map nothing.
        EQUIV_OFF=vptrread restores the mapping read."""
        if "vptrread" in EQUIV_OFF:
            return self._read_u32(a)
        uc = self.uc
        if a <= M32 - 3:
            try:
                return struct.unpack("<I", uc.mem_read(a, 4))[0]
            except Exception:   # noqa: BLE001
                pass
        b = bytearray()
        for i in range(4):
            x = (a + i) & M32
            try:
                b += uc.mem_read(x, 1)
            except Exception:   # noqa: BLE001
                if _reserved(x):
                    raise Fault("bad_access")
                b.append(self.m.page(x & ~0xFFF, self.epoch)[x & 0xFFF])
        return struct.unpack("<I", bytes(b))[0]

    def _vslot_keep(self, ent, slot):
        """(round 22, vslotkeep) Keep the vtable slot word a `call [R+k]` reads at its value from the epoch R was loaded in."""
        _, _, ep, _, _ = ent
        if ep == self.epoch or slot in self.vp_havoc or STACK_LO <= slot < STACK_HI or _reserved(slot) or \
                self.prog.is_code(slot) or IMAGE_LO <= slot < IMAGE_HI:
            return
        old = int.from_bytes(bytes(self.m.byte(slot + i, ep) for i in range(4)), "little")
        if old != self._vp_read(slot):
            self.vp_havoc[slot] = (old, ep)

    def _vptr_use(self, ent):
        a, val, ep, nc, base = ent
        if ep == self.epoch:
            return
        self._vp_keep(a, val, ep, nc)
        if base is not None and "objkeep" not in EQUIV_OFF:
            # (integ1, D53, objkeep; NOT ADOPTED until reviewed: on only with EQUIV_ON=objkeep) the object pointer the
            # vptr was read through, itself loaded from memory (`mov esi, [this+0x20]; mov eax, [esi]; call f; mov ecx,
            # [this+0x20]; call [eax+k]`: MSVC reads the vptr before the call that computes an argument and re-reads the
            # object pointer for `this` after it; clang reads both after). The stub's havoc replaced the pointer word, so
            # `this` was fuzzed on one side only. Kept at its value from the epoch it was loaded in, as the vptr word: the
            # real callee leaves it alone unless it can write it (same test). Only for a virtual call whose own vptr load
            # came before the stub (this entry)
            ba, bval, bep, bnc, _ = base
            if bep <= ep and "objkeep" in EQUIV_ON:
                had_ = ba in self.vp_havoc
                self._vp_keep(ba, bval, bep, bnc)
                if not had_ and ba in self.vp_havoc:
                    # (integ3, objkeep end) only up to this virtual call: the object pointer is kept for `this` of the
                    # call whose vptr was read before the stub, not for the calls after it (an ("after", ep) overlay
                    # pinned it for every later epoch, and 0x000e8790_native_objkeep_pin's re-read after
                    # FUN_002998d0 passed)
                    self.vp_until[ba] = self.epoch

    def _vp_keep(self, a, val, ep, nc):
        """Keep word A (VAL, read in epoch EP after NC calls) at its value across the stubs since, when no call in between
        can write it (vptrkeep's test)."""
        if ep == self.epoch or a in self.vp_havoc:
            return
        try:
            cur = self._vp_read(a)
        except Exception:   # noqa: BLE001
            return
        if cur == val:
            return
        for c in self.calls[nc:]:
            if c["tail"]:
                return
            if not c["known"] or c.get("fuzzed_ptr") or (self.prog.callee_pure(c["target"]) and "vptrpure" not in EQUIV_OFF):
                continue            # (a virtual call writes no vptr; a getter writes nothing outside its frame)
            ext = self.prog.callee_writes(c["target"]) or {}
            argv = [(w[0] if isinstance(w, tuple) else w) for w in c["args"]]
            locs = [(c["regs"].get(r_), ext[r_]) for r_ in ("ecx", "edx", "eax") if r_ in ext] + \
                [(v_, ext[i_]) for i_, v_ in enumerate(argv) if i_ in ext]
            for v_, e_ in locs:
                if isinstance(v_, int) and v_ >= NULL_HI and v_ <= a < v_ + e_ + 4:
                    return          # the callee writes there (a constructor stores its vptr): stays modelled as before
        self.vp_havoc[a] = (val, ep)

    def _fyl2x_fix(self, m):
        """(round 22, fyl2x) Unicorn 2.1.4 (QEMU 5) runs `fyl2x` only for st(0) > 0 (`fyl2xp1`: st(0) + 1 > 0): otherwise it sets
        C2 and leaves the stack alone, where the x87 pops and leaves NaN (invalid operand), -inf/+inf (log of zero) or the
        NaN operand in st(1). MSVC inlines log() as `fldln2; fxch; fyl2x`, so a fuzzed negative argument shifted the
        original's x87 stack for the rest of the run. Put in the x87's result: st(1) = R and st(0) = 2 (1 for fyl2xp1), so
        the instruction computes R * 1 and pops, as the hardware does."""
        uc, X = self.uc, self.u
        try:
            sw = uc.reg_read(X.UC_X86_REG_FPSW)
            top = (sw >> 11) & 7
            r0, r1 = X.UC_X86_REG_FP0 + top, X.UC_X86_REG_FP0 + (top + 1) % 8
            t0, t1 = uc.reg_read(r0), uc.reg_read(r1)
            x, y = _x87_value(t0), _x87_value(t1)
        except Exception:   # noqa: BLE001
            return
        arg = x if m == "fyl2x" else x + 1.0
        if arg > 0 or (math.isinf(arg) and arg > 0):
            return                  # in Unicorn's domain: it computes this itself
        indef = (0xC000000000000000, 0xFFFF)
        if math.isnan(x):
            res = (t0[0] | (1 << 62), t0[1])
        elif math.isnan(y):
            res = (t1[0] | (1 << 62), t1[1])
        elif arg == 0:
            if y == 0:
                res = indef
            else:
                res = (0x8000000000000000, 0xFFFF if y > 0 else 0x7FFF)      # y * log2(0) = -inf * sign(y)
        else:
            res = indef             # log of a negative number: invalid, the default NaN
        uc.reg_write(r1, res)
        uc.reg_write(r0, (0x8000000000000000, 0x4000) if m == "fyl2x" else (0x8000000000000000, 0x3FFF))

    def _on_code(self, uc, addr, size, _):
        self.nsteps += 1
        if self.bool_fix_at is not None and addr == self.bool_fix_at[0]:
            self._bool_fix_apply()
        if TRACE_OURS and self.view.is_ours:
            print("trace ours %x" % addr, file=sys.stderr)
        if TRACE_OURS and addr in (0x346e5a,):
            e_ = self.reg("esp")
            print("strcmp", "ours" if self.view.is_ours else "orig", [hex(self._read_u32(e_ + 4 + 4 * i)) for i in range(2)],
                  [self._mem(self._read_u32(e_ + 4 + 4 * i), 6) for i in range(2)], file=sys.stderr)
        try:
            if TRAMP <= addr < TRAMP + PAGE:
                return
            if self.helper_ret is not None:
                if addr != self.helper_ret:
                    return
                self.helper_ret = None
                if self.ftol_pending is not None:
                    # (round 9, ftolsrc) `call __ftol2` on a steerable float: eax is that float truncated, and an
                    # integer compare on it (`cmp eax, 8; jge`) is steered through the float's source
                    e_ = self.ftol_pending
                    self.ftol_pending = None
                    v_ = self.reg("eax")
                    key_ = ("ftol", e_["src"], tuple(e_.get("fxf") or ()), tuple(e_.get("ixf") or ()), e_.get("raw"),
                            e_.get("abs", True))
                    self.loads["eax"] = (key_, 4, self.epoch, "eax", (), v_)
                    if self.fstack:
                        del self.fstack[0]      # (the helper popped it)
            if self.wild_check and not self.view.in_body(addr) and addr not in self.view.insns and \
                    not (self.local_code and self.local_code[0] <= addr < self.local_code[1]):
                # control left the function's code: a return address, saved register or function pointer
                # the run overwrote through a wild pointer, or a fuzzed code pointer. The real game never
                # gets here; stop before running junk (whose effects depend on each side's layout)
                self.fault = self.fault or ("wild_jump", addr)
                uc.emu_stop()
                return
            insn = self.view.decode(addr)
            if insn is not None and insn.mnemonic.startswith("rep") and self.reg("ecx"):
                # (integ3, repstep) one iteration of a rep string instruction: one emulator step that moves, stores or
                # compares one element. See REP_STEP_PER_BYTE
                self.rep_bytes += _REP_ELEM.get(insn.mnemonic[-1], 4)
            if insn is not None and (insn.x87[0] or insn.x87[1]) and "x87conv" not in EQUIV_OFF:
                # (round 28, x87conv) an x87 instruction that reads below the stack's top: an empty register (the
                # hardware's stack fault; Unicorn just moves TOP, so it is checked here). `fstp st(0)` after a callee
                # that returns nothing (declared float), or a value popped twice. TOP alone can't tell a full stack from
                # an empty one: depth 8 is the previous x87 instruction's depth plus its push
                dep_ = (8 - ((uc.reg_read(self.u.UC_X86_REG_FPSW) >> 11) & 7)) % 8
                if dep_ == 0 and self.x87_full == self.epoch:
                    dep_ = 8
                if insn.x87[0] > dep_ and self.x87_under is None:
                    self.x87_under = (addr, len(self.calls))
                self.x87_full = self.epoch if dep_ + insn.x87[1] == 8 else None
            if NATIVE_MODE and self.view.native and self.view.is_ours and insn is not None and \
                    (insn.mnemonic in ("test", "and") or (insn.mnemonic == "xor" and self.bool_fix)) and \
                    insn.op_str.endswith(", 1") and "boolub" not in EQUIV_OFF \
                    and (insn.op_str.startswith("byte ptr") or insn.op_str.split(",")[0] in ("al", "bl", "cl", "dl")) \
                    and not self._not_mask(addr, insn):
                # (round 18, boolub) clang reads a bool with `testb $1, mem`: a byte other than 0 and 1 (fuzzed memory) is
                # undefined behaviour natively, not a bool; the original tests the whole byte
                try:
                    if insn.op_str.startswith("byte ptr") and insn.mem is not None:
                        bv_ = self._mem(self._ea(insn.mem), 1)[0]
                        dst_ = ("mem", self._ea(insn.mem), insn.mnemonic)
                    else:
                        r8_ = insn.op_str.split(",")[0]
                        bv_ = self.reg({"al": "eax", "bl": "ebx", "cl": "ecx", "dl": "edx"}[r8_]) & 0xFF
                        dst_ = ("r8", r8_, insn.mnemonic)
                    if bv_ > 1:
                        # ((chk1) `xor al, 1`, clang's `!b`, only in the counterfactual runs below: it never makes an
                        # input inconclusive by itself, as it never did)
                        self.bool_ub = self.bool_ub or insn.mnemonic != "xor"
                        if self.bool_fix:
                            # (the operand is made 1 before the instruction runs, so its flags are a true bool's;
                            # writing EFLAGS from a hook does not reach Unicorn's lazily computed flags)
                            self._bool_set(dst_, 0 if self.bool_fix == 3 else 1)
                            self.bool_fix_at = (addr + insn.size, dst_, bv_)
                except Exception:   # noqa: BLE001
                    pass
            if NATIVE_MODE and self.view.native and self.view.is_ours and insn is not None and \
                    insn.mnemonic == "movzx" and len(insn.ops) == 2 and insn.ops[0][0] == "reg" and \
                    insn.ops[1][0] == "reg" and insn.ops[1][1] in ("al", "bl", "cl", "dl") and "boolub" not in EQUIV_OFF:
                # (round 19, boolub) clang normalises a bool it passes on: `movzx esi, bl; and esi, 1`
                nx_ = self.view.decode(addr + insn.size)
                if nx_ is not None and nx_.mnemonic == "and" and nx_.ops[:1] == [insn.ops[0]] and nx_.imms == [1]:
                    try:
                        bv_ = self.reg({"al": "eax", "bl": "ebx", "cl": "ecx", "dl": "edx"}[insn.ops[1][1]]) & 0xFF
                        if bv_ & 0xFE:
                            self.bool_ub = True
                            if self.bool_fix:
                                self.bool_fix_at = (addr + insn.size + nx_.size, ("r32", insn.ops[0][1]), bv_)
                    except Exception:   # noqa: BLE001
                        pass
            # Unicorn sometimes restarts an instruction (the code hook fires again for the same address)
            # and loses lazily computed flags on the way (a cmp; mov [m], r; jb then branches differently
            # in two runs of identical code). Put back the flags it had the first time.
            fl = self.uc.reg_read(self.u.UC_X86_REG_EFLAGS)
            if self.last_insn is not None and self.last_insn[0] == addr and insn is not None \
                    and not insn.op_str.startswith(("byte ptr es:", "dword ptr es:")) \
                    and not insn.mnemonic.startswith(("rep", "cmps", "scas", "movs", "stos", "lods")) \
                    and not (insn.kind in ("jmp", "jcc", "call") and insn.target == addr):
                if fl != self.last_insn[1]:
                    self.uc.reg_write(self.u.UC_X86_REG_EFLAGS, self.last_insn[1])
                    fl = self.last_insn[1]
            if self.rmw_undo is not None:
                if self.last_insn is not None and self.last_insn[0] == addr and self.rmw_undo[0] == addr and insn is not None and \
                        not insn.mnemonic.startswith(("rep", "cmps", "scas", "movs", "stos", "lods")):
                    # (round 14, rmwundo) the same read-modify-write delivered again after its store went through
                    for a_, old_ in reversed(self.rmw_undo[1]):
                        uc.mem_write(a_, old_)
                    self.rmw_undo_n = getattr(self, "rmw_undo_n", 0) + 1
                self.rmw_undo = None
            self.last_insn = (addr, fl)
            if self.cur_dec is None or self.cur_dec.addr != addr:
                self.last_dec = self.cur_dec
            self.cur_dec = insn
            if insn is not None and insn.mem is not None and insn.mem[1] is None and insn.mem[2] is None \
                    and insn.mem[4] == SECURITY_COOKIE and insn.mnemonic != "lea":
                try:
                    self.cookies.add(self._read_u32(SECURITY_COOKIE))
                except Exception:
                    pass
            self.cur_insn = insn
            if insn is not None and insn.mnemonic in ("fyl2x", "fyl2xp1") and "fyl2x" not in EQUIV_OFF:
                self._fyl2x_fix(insn.mnemonic)
            if insn is not None and insn.mem is not None and insn.mem[2] and insn.mem[1] and self.frame_escape is None \
                    and NATIVE_MODE and not self.view.is_ours and insn.mnemonic not in ("lea", "nop") and "fescape" not in EQUIV_OFF:
                # (wine1, fescape) an access whose base is a frame address and whose index carries it out of the whole
                # stack region (`mov ecx, [esp+eax*4+0x2c]` with eax from a stubbed callee: numuse's nums[luaO_log2(k)+1]).
                # No frame object reaches that far: an out-of-bounds index, undefined behaviour whose address is the frame
                # layout's (clang's frame puts the array elsewhere, so ours writes another wild address)
                try:
                    b_ = self.reg(insn.mem[1])
                    ea_ = self._ea(insn.mem) if STACK_LO <= b_ < STACK_HI else None
                except Exception:   # noqa: BLE001
                    ea_ = None
                if ea_ is not None and not STACK_LO <= ea_ < STACK_HI:
                    self.frame_escape = addr
                    self.ub_at.setdefault("frame_escape", len(self.calls))
            if insn is not None and insn.mem is not None and insn.mem[1] in ("esp", "ebp") and \
                    not insn.mem[2] and "uninitmask" not in EQUIV_OFF and \
                    insn.mnemonic not in ("lea", "nop", "ret", "call") and not insn.mnemonic.startswith(("rep", "movs", "stos")) \
                    and not (insn.ops[0][0] == "mem" and (insn.mnemonic in ("mov", "fst", "fstp", "fist", "fistp") or
                                                          insn.mnemonic.startswith("set"))):
                # (round 20, uninitmask) the function reads a word of its own frame that nothing wrote: not an argument,
                # not a saved register, not a word a stub filled. Its value is stale stack (the prologue's `push ecx` that
                # reserves a slot holds the caller's ecx), undefined behaviour; see the diff filter in run_input
                try:
                    ea_ = self._ea(insn.mem)
                except Exception:   # noqa: BLE001
                    ea_ = None
                if ea_ is not None and STACK_LO <= ea_ < ENTRY_ESP:
                    sz_ = insn.mem[5] or 4
                    ws_ = range(ea_, ea_ + sz_)
                    if not any(x in self.stack_written or x in self.fill_byte or x in self.prefill_src or x in self.spec_fill or
                               (x & ~3) in self.fill_src or (x & ~3) in self.save_slots for x in ws_):
                        self.uninit_read = self.uninit_read or addr
                        if sz_ == 4 and len(self.uninit_vals) < 16:
                            self.uninit_vals.add(self._read_u32(ea_))
            if self.smash_words and insn is not None and insn.mem is not None and "smash_read" not in self.ub_at and \
                    insn.mnemonic not in ("lea", "nop") and not insn.mnemonic.startswith(("rep", "movs", "stos")) and \
                    not (insn.ops[0][0] == "mem" and (insn.mnemonic in ("mov", "fst", "fstp", "fist", "fistp") or
                                                      insn.mnemonic.startswith("set"))):
                # (chk1, smashexpl) a read of a stack word an overrun store replaced (an incoming argument clang reloads
                # from its slot, a spilled local): what the run does from here on is the overrun's
                try:
                    ea_ = self._ea(insn.mem)
                    if any(w_ in self.smash_words for w_ in range(ea_ & ~3, ea_ + (insn.mem[5] or 4), 4)):
                        self.ub_at["smash_read"] = len(self.calls)
                except Exception:   # noqa: BLE001
                    pass
            if self.xl_pending and insn is not None and insn.mem is not None and self.xlocal is None and \
                    insn.mnemonic not in ("lea", "nop") and not insn.mnemonic.startswith(("rep", "movs", "stos")) and \
                    not (insn.ops[0][0] == "mem" and (insn.mnemonic in ("mov", "fst", "fstp", "fist", "fistp") or
                                                      insn.mnemonic.startswith("set"))):
                # (round 20, xlocal) a read of a frame word that both kinds of store wrote, with the kind of access
                # that did not write it last. The original wrote an array element, a named local overwrote it, and
                # an access through the array reads the local back (or the reverse): an index beyond the array's
                # extent, into a slot MSVC uses for something else. Undefined behaviour whose result is the frame
                # layout's, not a behaviour our source must have: the input is inconclusive, never equal.
                try:
                    ea_ = self._ea(insn.mem)
                except Exception:   # noqa: BLE001
                    ea_ = None
                if ea_ is not None and STACK_LO <= ea_ < ENTRY_ESP:
                    rk_ = "idx" if (insn.mem[2] or insn.mem[1] not in ("esp", "ebp")) else "plain"
                    if rk_ == "idx" and insn.mem[2] and insn.mem[1] in ("esp", "ebp") and self.reg(insn.mem[2]) == 0:
                        rk_ = "plain"       # (element 0, as for the stores)
                    elif rk_ == "idx" and not insn.mem[2] and insn.mem[1] not in ("esp", "ebp") and (ea_ & ~3) in self.addr_taken:
                        rk_ = "plain"       # (a local through its address, as for the stores)
                    for w_ in (range(ea_ & ~3, ea_ + (insn.mem[5] or 4), 4) if "xlbyte" in EQUIV_OFF else
                               range(ea_, ea_ + (insn.mem[5] or 4))):
                        pk_ = self.xl_pending.get(w_)
                        if pk_ is not None and pk_ != ("idx" if rk_ == "plain" and w_ in self.xl_fill else rk_):
                            self.xlocal = addr
                            self.ub_at.setdefault("xlocal", len(self.calls))
                            break
            if self.coverage is not None and insn is not None:
                rd, wr = self.view.eax_rw(addr)
                if rd:
                    self.eax_read = True
                    if "derefonly" in EQUIV_OFF or not self.view.eax_base_only(addr):
                        self.eax_vread = True
                if wr:
                    self.eax_def, self.eax_read = ("insn", wr, addr), False
                    if insn is not None and insn.mnemonic in ("fnstsw", "fstsw"):
                        self.ax_status = True       # ax holds the x87 status word (no source form)
                    elif wr > 8:
                        self.ax_status = False
            if insn is not None and insn.mem is not None and insn.mnemonic not in ("lea", "nop"):
                # Map the operand's page before the instruction runs. A lazy map from the fault hook
                # restarts the instruction, and Unicorn can lose lazily computed flags across that restart
                # (a cmp; mov [unmapped], x; jb sequence then branches differently between two runs).
                ea = self._ea(insn.mem)
                for pg in {ea & ~0xFFF, (ea + max(insn.mem[5] or 4, 1) - 1) & ~0xFFF}:
                    if pg not in self.mapped and not any(lo <= pg < hi for lo, hi in RESERVED) \
                            and len(self.mapped) <= 1000:
                        try:
                            uc.mem_map(pg, PAGE)
                        except Exception:
                            continue                    # already mapped (stack, our image, ...)
                        uc.mem_write(pg, self.m.page(pg, self.epoch))
                        self.mapped.add(pg)
            if insn is None:
                raise Fault("undecodable")
            if self.count_walks and addr in self.count_walks:
                self._plant_walk(insn)
            elif self.count_diffs and addr in self.count_diffs:
                self._plant_diff(insn)
            elif self.count_pcs and addr in self.count_pcs and insn.mem is not None and insn.mnemonic != "lea":
                # (round 9, smallcount) a discovery run: a load that fed a runaway loop's bound reads a small count
                ea = self._ea(insn.mem)
                sz = insn.mem[5] or 4
                if sz in (1, 2, 4) and not STACK_LO <= ea < STACK_HI and not _reserved(ea) and \
                        not self.prog.is_code(ea) and _patchable(ea, False):
                    try:
                        cur = int.from_bytes(uc.mem_read(ea, sz), "little")
                    except Exception:   # noqa: BLE001
                        cur = None
                    if self.count_tiny and cur is not None and 1 < cur:
                        # (round 10, tinycount) counts of 0 or 1, from every count word not already that small
                        b_ = (1 if mix(self.inp["seed"], ea, 0x5C2) % 4 == 0 else 0).to_bytes(sz, "little")
                        uc.mem_write(ea, b_)
                        self.count_plants[(self.epoch, ea)] = b_
                    elif cur is not None and 16 < cur < (1 << (8 * sz)) - 16:
                        b_ = (1 + mix(self.inp["seed"], ea, 0x5C0) % 4).to_bytes(sz, "little")
                        uc.mem_write(ea, b_)
                        self.count_plants[(self.epoch, ea)] = b_
            if self.coverage is not None and insn.mem is not None and insn.mem[1] in ("esp", "ebp") and insn.mem[2] \
                    and insn.mem[2] not in ("esp", "ebp") and "idxfill" not in EQUIV_OFF and len(self.idx_fills) < 16:
                # (round 10, idxfill) `mov eax, [esp+0xa0]; shl eax, 4; fstp [esp+eax+0x20]`: a word a stub filled
                # (a count in a Lay object FUN_000f7fe0 builds) indexes an array in the frame
                ix_ = self.loads.get(Program._ALIAS.get(insn.mem[2], insn.mem[2]))
                if ix_ is not None and isinstance(ix_[0], tuple) and ix_[0][0] == "fill" and len(ix_[0]) >= 4 and \
                        ix_[0][3] >= 0:
                    self.idx_fills.add(tuple(ix_[0][1:4]))
            if self.fill_watch:
                self._check_readback(insn)
            if self.coverage is not None and "vptrkeep" not in EQUIV_OFF:
                self._vptr_track(insn)
            if self.coverage is not None and insn.mnemonic in ("fptan", "fsin", "fcos", "fsincos") and "x87range" not in EQUIV_OFF \
                    and not self.x87_range:
                # (round 21, x87range) the operand is beyond +-2^63: the instruction sets C2 and leaves the stack alone (fptan
                # pushes nothing), so MSVC's code that pops the result runs on a shifted x87 stack. Undefined in the original
                # (no real angle is that big); see run_input
                try:
                    top_ = (self.uc.reg_read(self.u.UC_X86_REG_FPSW) >> 11) & 7
                    if (8 - top_) % 8:
                        v_ = _x87_value(self.uc.reg_read(self.u.UC_X86_REG_FP0 + top_))
                        if not (abs(v_) < 9.223372036854775808e18):      # (NaN and inf too)
                            self.x87_range = True
                            self.ub_at.setdefault("x87_range", len(self.calls))
                except Exception:   # noqa: BLE001
                    pass
            if insn.mnemonic.startswith("rep") and self.reg("ecx") > 0x100000:
                self.huge_rep = True
            if insn.mnemonic.startswith("rep") and self.reg("ecx") > 0x800:
                self.big_rep = True
            if insn.mnemonic.startswith("rep") and self.reg("ecx") > 0x2000 and "rep" not in EQUIV_OFF:
                if self.coverage is not None and self.rep_obs is None:
                    # a fill or copy of a fuzzed, absurd size (`rep stosd` over count*4 bytes): loop repair
                    # patches the count's source down to a few elements, as for a loop bound
                    info = self._reg_info("ecx")
                    if info["src"]:
                        self.rep_obs = {"addr": addr, "mnemonic": "cmp",
                                        "ops": [info, {"val": 8, "src": None, "imm": 8}]}
            if self.coverage is not None:
                self.executed.add(addr)
                if self.prev_jcc is not None:
                    self.edges.add((self.prev_jcc, addr))
                self.prev_jcc = addr if insn.kind == "jcc" or addr in self.view.tables else None
                if addr in self.view.tables and insn.mem is not None and insn.mem[2] and "caseidx" not in EQUIV_OFF:
                    # (round 15) the case index, not only the target: two indices sharing a target are two cases
                    self.edges.add((addr, ("idx", self.reg(insn.mem[2]))))
                if self.prev_set is not None:
                    pa, pr = self.prev_set
                    try:
                        v_ = self.uc.mem_read(pr[1], 1)[0] if isinstance(pr, tuple) else self.reg(pr)
                        self.edges.add((pa, "set%d" % (v_ & 1)))
                    except Exception:
                        pass
                    self.prev_set = None
                if insn.mnemonic.startswith("set") and insn.regs:
                    self.prev_set = (addr, insn.regs[0])
                elif insn.mnemonic.startswith("set") and insn.mem is not None and "setmem" not in EQUIV_OFF:
                    # (round 8) `sete byte ptr [esp + 0x1c]`: the outcome is the byte it stores (it was never
                    # counted, so both sides of such a setcc stayed uncovered)
                    try:
                        self.prev_set = (addr, ("mem", self._ea(insn.mem)))
                    except Exception:
                        pass
                if insn.mnemonic.startswith(("repe cmps", "repz cmps")):
                    self._note_rep_cmps(insn)
                if insn.mem is not None and "objptr" not in EQUIV_OFF:
                    self._note_deref(insn)
                self._observe(insn)
            if insn.ops and insn.ops[0][0] == "reg" and insn.ops[0][1] in ("ecx", "cx", "cl", "ch") and \
                    insn.mnemonic not in ("cmp", "test", "push"):
                self.ecx_dirty = True
            esp = self.reg("esp")
            if esp > self.prev_esp and esp - self.prev_esp <= 0x10000:
                # stack released (pop, add esp, ret): what was written there is dead; if alloca or a later
                # push reuses it, it isn't data the function wrote
                for x in range(self.prev_esp, esp):
                    self.stack_written.discard(x)
                    self.func_stack_written.discard(x)
                    self.array_written.discard(x)
                    self.fill_watch.pop(x, None)
            if esp != self.prev_esp and self.save_slots:
                # a return address or saved register below esp is dead: once `sub esp` reuses the slot (a
                # by-value argument built in place) it is free space, not a frame boundary
                self.save_slots = {x for x in self.save_slots if x >= esp}
            self.prev_esp = esp
            if insn.mnemonic == "lea" and insn.mem is not None and insn.mem[1] in ("esp", "ebp") \
                    and not insn.mem[2] and addr not in self.prologue:
                ta = self._ea(insn.mem)
                if ta % 4 == 0 and STACK_LO <= ta < STACK_HI:
                    self.addr_taken.add(ta)
            if self.tracked:
                self.tracked = {t for t in self.tracked if t >= esp}
            m = insn.mnemonic
            if m == "push" and insn.regs:
                # an argument pushed from a register only partly written (`setcc al; push eax`): a bool or char
                # whose upper bytes are garbage
                self.push_width[esp - 4] = self.reg_width.get(insn.regs[0], 32)
            # (`mov edi, edi` / `lea esi, [esi]`: alignment padding, not a write; a lazy `push edi` after it
            # is still a register save)
            nop_move = insn.mem is None and m in ("mov", "xchg") and len(insn.regs) == 2 and \
                insn.regs[0] == insn.regs[1] or m == "lea" and len(insn.regs) == 1 and insn.mem is not None and \
                insn.mem[1] == insn.regs[0] and not insn.mem[2] and not insn.mem[4]
            for r_, b_ in self.view.write_widths(addr).items():
                self.reg_width[r_] = b_
                if m != "pop" and not nop_move:
                    self.reg_dirty.add(r_)
            if NATIVE_MODE and not self.view.is_ours and m == "mov" and len(insn.ops) == 2 and insn.ops[0][0] == "reg" \
                    and insn.ops[0][1] in ("eax", "ecx", "edx", "ebx", "esi", "edi") and insn.mem is not None \
                    and insn.mem[5] == 4 and insn.mem[1] in ("esp", "ebp") and not insn.mem[2] and \
                    "natnarrow" not in EQUIV_OFF:
                # (round 19, natnarrow) `mov [esp+16], dl; mov edx, [esp+16]; push edx`: a dword load of a stack slot
                # the function wrote only partly: the upper bytes are stale, the callee reads a byte or a word
                ea_ = self._ea(insn.mem)
                wr_ = self.func_stack_written | self.stack_written
                nb_ = 0
                while nb_ < 4 and ea_ + nb_ in wr_:
                    nb_ += 1
                if 0 < nb_ < 3:
                    self.reg_width[insn.ops[0][1]] = 8 * nb_
            if m == "push":
                # (not a register the function set itself that happens to hold its entry value: `xor edi, edi;
                # push edi` with edi 0 on entry, as a recorded game state has it)
                if insn.regs and insn.regs[0] in CALLEE_SAVED and self.reg(insn.regs[0]) == self.inp["regs"][insn.regs[0]] \
                        and insn.regs[0] not in self.reg_dirty and insn.regs[0] in self.view.popped_regs():
                    # a (possibly lazy) save of a callee-saved register; without a matching pop somewhere it is
                    # an argument (an LTCG register argument passed on, e.g. esi)
                    self.save_slots.add(esp - 4)
                elif addr not in self.prologue:
                    self.tracked.add(esp - 4)
            elif m == "sub" and insn.op_str.startswith("esp,") and insn.imms and addr not in self.prologue \
                    and insn.imms[0] <= 64 and (self.calls or self.tracked or esp != ENTRY_ESP) \
                    and not (self.view.native and self.view.is_ours):
                # (round 18: not in clang's object: its `sub esp, N` re-reserves what a callee popped)
                # (sub esp, N before anything was pushed or called is the frame, even after a few movs)
                self.tracked.update(range(esp - insn.imms[0], esp, 4))
            if insn.kind == "call":
                if insn.target is not None:
                    target = insn.target
                elif insn.mem is not None:
                    target = self._read_u32(self._ea(insn.mem))
                else:
                    target = self.reg(insn.regs[0])
                TOUCHED_CALLS.add(target)       # (integ6, D159) what the run reached: a proof's touched callees
                if target in self.helpers:
                    if self.coverage is not None and self.helpers[target] == "__ftol2" and self.fstack and \
                            self.fstack[0] is not None and self.fstack[0].get("src") is not None and \
                            "ftolsrc" not in EQUIV_OFF:
                        self.ftol_pending = dict(self.fstack[0])
                    if self.coverage is not None and self.helpers[target] in STRCMP_HELPERS:
                        a0, a1, a2 = (self._read_u32(esp + 4 * i) for i in range(3))
                        n = a2 if self.helpers[target] == "_strncmp" else None
                        self._note_str(addr, a1, a0, n)
                        self._note_str(addr, a0, a1, n)
                    if self.helpers[target] in STRCMP_HELPERS and "strcase" not in EQUIV_OFF and len(self.str_eq) < 8:
                        # (integ1, rev4, strcase) the XBE's own strcmp / _stricmp / strncmp run for real: as for the
                        # intrinsic, a directed input plants the second string in the other case over the first
                        try:
                            a0, a1 = (self._read_u32(esp + 4 * i) for i in range(2))
                            s_ = self._cstr(a1, limit=256)
                        except Exception:   # noqa: BLE001
                            s_ = b""
                        if s_ and s_.swapcase() != s_ and _fuzzed_heap(a0):
                            self.str_eq.append((self.epoch, a0, s_))
                    if os.environ.get("X87DBG") and self.helpers[target] in STRCMP_HELPERS:
                        a0, a1 = (self._read_u32(esp + 4 * i) for i in range(2))
                        print("helper", self.helpers[target], "ours" if self.view.is_ours else "orig", hex(a0), hex(a1),
                              self._mem(a0, 8), self._mem(a1, 8), file=sys.stderr)
                    self.helper_ret = addr + size
                    self.eax_def, self.eax_read = ("helper", 32), False      # CRT helper: not ours to return
                    self.ax_status = False
                    return
                if self.view.in_body(target) and target != self.view.entry:
                    if insn.target is None and self.wild_check:
                        # a function pointer read from fuzzed memory that lands inside the function itself
                        # (an unaligned read of a heap pointer and a small int spells 0x0013400c): one side
                        # runs its own code from there, the other (whose code is elsewhere) stubs a call
                        self.fault = self.fault or ("wild_call", target)
                        uc.emu_stop()
                    return
                direct = insn.target is not None      # a relocated call, not a pointer from fuzzed memory
                if direct and target in IGNORED_CALLS:
                    if self.reg("ecx") not in self.cookies:
                        self.cookie_bad = self.cookie_bad or len(self.calls) + 1
                    esp = self.reg("esp") - 4
                    uc.mem_write(esp, struct.pack("<I", addr + size))
                    uc.reg_write(self.u.UC_X86_REG_ESP, esp)
                    uc.reg_write(self.u.UC_X86_REG_EIP, TRAMP)       # ret
                    return
                if direct and self.self_alias is not None and target == self.view.entry:
                    self._stub(insn, self.self_alias, tail=False)      # recursion: stubbed like the original's
                    return
                if direct and self.local_code and self.local_code[0] <= target < self.local_code[1]:
                    # a function of our own object: executes in place, like inlined code (its prologue's
                    # register saves aren't arguments of the calls it makes)
                    if target not in self.local_entries:
                        self.local_entries.add(target)
                        self.prologue |= CodeView(self.view.read, target, None, self.prog, is_ours=True).prologue()
                    self.tracked = set()      # the words pushed for it are its arguments
                    return
                if direct and target in self.intrinsics:
                    nm_ = self.intrinsics[target].lstrip("_")
                    if self.view.is_ours and self.view.native and nm_ in NATIVE_CI and "natci" not in EQUIV_OFF:
                        # (round 18, natci) the original calls `__CI<name>` with its argument(s) in x87 registers and
                        # takes the result from st(0); clang calls `<name>(double)` on the stack. Same call: the
                        # stack doubles are its x87 arguments (st0 = the last pushed)
                        e_ = self.reg("esp")
                        dd_ = [struct.unpack("<d", struct.pack("<II", self._read_u32(e_ + 8 * i), self._read_u32(e_ + 8 * i + 4)))[0]
                               for i in range(2 if nm_ in MATH2 else 1)]
                        self._stub(insn, NATIVE_CI[nm_], False, x87_override=list(reversed(dd_)))
                        return
                    self._intrinsic(insn, self.intrinsics[target], tail=False)
                    return
                self._stub(insn, target, tail=False)
                if direct and self.prog.noreturn(target):
                    # a callee that never returns (longjmp, an error throw): the run ends here on both sides
                    self.noreturn = True
                    uc.emu_stop()
            elif insn.kind == "jmp":
                if insn.target is not None:
                    target = insn.target
                    if self.view.internal_target(target) and target != self.view.entry:
                        return
                elif insn.mem is not None:
                    if addr in self.view.tables:
                        return
                    target = self._read_u32(self._ea(insn.mem))
                    # (a jump through a pointer read from memory is a tail call: a fuzzed vtable entry
                    # that happens to point into some unnamed chunk of .text isn't part of the function)
                    if self.view.in_body(target) and target != self.view.entry:
                        return
                else:
                    target = self.reg(insn.regs[0])
                    if self.view.in_body(target) and target != self.view.entry:
                        return
                direct = insn.target is not None
                TOUCHED_CALLS.add(target)       # (integ6, D159)
                if direct and target in IGNORED_CALLS and "gstail" not in EQUIV_OFF:
                    # (round 21, gstail) `pop esi; mov ecx, [esp]; add esp, 4; jmp __security_check_cookie`: the check is the
                    # function's last act and returns for it. Skipped like the call form, the cookie it got is still checked
                    if self.reg("ecx") not in self.cookies:
                        self.cookie_bad = self.cookie_bad or len(self.calls) + 1
                    uc.reg_write(self.u.UC_X86_REG_EIP, TRAMP)       # ret
                    return
                if direct and self.self_alias is not None and target == self.view.entry:
                    self._stub(insn, self.self_alias, tail=True)
                    return
                if direct and self.local_code and self.local_code[0] <= target < self.local_code[1]:
                    # a tail jump into another function of our object (`jmp ??1SimpleChannel` ending a derived
                    # destructor): it runs in place, and its prologue's register saves aren't arguments
                    if target not in self.local_entries and "localjmp" not in EQUIV_OFF:
                        self.local_entries.add(target)
                        self.prologue |= CodeView(self.view.read, target, None, self.prog, is_ours=True).prologue()
                    return
                if direct and target in self.intrinsics:
                    self._intrinsic(insn, self.intrinsics[target], tail=True)
                    return
                if direct and target in self.helpers and "tailhelper" not in EQUIV_OFF:
                    # (round 7) a tail jump to a CRT helper (`jmp _ftol`, the float still in st0): it runs for
                    # real, as a call to it does, and returns to our caller. Stubbed, its float operand was
                    # never compared, and the incoming arguments counted as its stack words (an equiv-conv
                    # function under test has other stack words on each side)
                    self.helper_ret = self._read_u32(self.reg("esp"))
                    self.eax_def, self.eax_read = ("helper", 32), False
                    self.ax_status = False
                    return
                self._stub(insn, target, tail=True)
                if direct and self.prog.noreturn(target):
                    self.noreturn = True
                    uc.emu_stop()
        except Fault as e:
            self.fault = self.fault or (str(e), addr)
            uc.emu_stop()
        except Exception as e:  # never let a hook exception escape silently
            self.fault = self.fault or ("hook_error:" + repr(e)[:80], addr)
            uc.emu_stop()

    # -- run -----------------------------------------------------------------------------------
    def run(self, entry):
        from unicorn import UcError
        self._setup()
        err = None
        try:
            self.uc.emu_start(entry, SENTINEL, count=self.max_steps)
        except UcError as e:
            err = str(e)
        WORK[0] += WORK_RUN + WORK_STEP * self.nsteps + WORK_CALL * len(self.calls)
        WORKN["runs"] += 1
        WORKN["steps"] += self.nsteps
        WORKN["calls"] += len(self.calls)
        eip = self.reg("eip")
        out = {"status": "ret"}
        if self.fault:
            out["status"] = "fault:" + self.fault[0]
            out["fault_at"] = self.fault[1]
        elif err:
            out["status"] = "fault:" + err.split("(")[0].strip().replace(" ", "_")
            out["fault_at"] = eip
        elif self.noreturn:
            out["noreturn"] = True          # ended in a call that never returns: compared up to there
        elif eip != SENTINEL:
            out["status"] = "timeout"
        if self.loop_abort:
            out["status"] = "timeout"
        self._close_segment()
        u = self.u
        out["eax"] = self.reg("eax")
        out["edx"] = self.reg("edx")
        out["esp"] = self.reg("esp")
        out["saved"] = {r: self.reg(r) for r in CALLEE_SAVED}
        fpsw = self.uc.reg_read(u.UC_X86_REG_FPSW)
        top = (fpsw >> 11) & 7
        out["fdepth"] = (8 - top) % 8
        if self.x87_under is not None:
            out["x87_under"] = (self.x87_under[0] - self.view.entry, self.x87_under[1])
        out["st0"] = _x87_value(self.uc.reg_read(u.UC_X86_REG_FP0 + top)) if out["fdepth"] else None
        # (round 17, ftolexact) the register's full 64-bit mantissa (a float result stays in st0 with more bits than
        # the double above keeps), and the control word the run ends with (53-bit precision, 0x027F, on both sides)
        out["st0raw"] = tuple(self.uc.reg_read(u.UC_X86_REG_FP0 + top)) if out["fdepth"] else None
        out["fpcw"] = self.uc.reg_read(u.UC_X86_REG_FPCW)
        if NATIVE_MODE and NATIVE_SRET[1] and "nrvo" not in EQUIV_OFF:
            out["sret"] = bytes(self.uc.mem_read(NATIVE_SRET[0], NATIVE_SRET[1] - NATIVE_SRET[0]))
            out["sret_w"] = {a - NATIVE_SRET[0] for a in self.func_stack_written if NATIVE_SRET[0] <= a < NATIVE_SRET[1]}
        out["calls"] = self.calls
        out["cookie_bad"] = self.cookie_bad
        out["abi_mismatch"] = self.abi_mismatch
        out["vcall_mismatch"] = self.vcall_mismatch
        # eax holds a value the function means to leave there: a callee's result the function used and then
        # kept (`p = alloc(); if (p) ...; return p`), or a write it never reads back on any path (only a
        # return value explains a dead write). A callee's result left unread is ambiguous (`g();` and
        # `return g();` compile alike), so it doesn't count.
        d = self.eax_def
        # an x87 status word left in ax by a float branch (`fnstsw ax; test ah, 0x41; ...; mov al, 1; ret`):
        # bytes no source can produce, so only what was written after it (al) is a result
        out["eax_fnstsw"] = None
        if self.ax_status and d and d[0] == "insn":
            out["eax_fnstsw"] = 8 if d[1] == 8 else 0
            if d[1] != 8:
                d = None
        # (round 8, derefonly) A callee's result that was only dereferenced (`f()->state == 1`, `cmp [eax +
        # 0x221c], ebx`) is as ambiguous: `use(f()->x)` and `p = f(); use(p->x); return p` compile alike
        out["eax_defined"] = d[1] if d and ((d[0] == "call" and self.eax_read and self.eax_vread) or (d[0] == "insn" and not self.eax_read and
                                                                self.view.eax_dead_after(d[2]))) else None
        out["eax_untouched"] = self.eax_def is None     # (round 22, noeaxret) nothing on this path wrote eax
        out["entry"] = self.orig_entry
        out["segments"] = self.segments
        out["seg_fpu"] = self.seg_fpu
        out["epochs"] = self.epoch
        out["max_mapped"] = max(self.max_mapped, len(self.mapped))
        out["huge_rep"] = self.huge_rep
        out["big_rep"] = self.big_rep
        out["bool_ub"] = self.bool_ub
        out["steps"] = self.nsteps
        out["rep_bytes"] = self.rep_bytes
        return out


# ---------------------------------------------------------------------------------------------
# Linking our object at OURS, with externals bound to original addresses.
def _normkey(i):
    if i.kind in ("call", "jmp", "jcc"):
        return i.mnemonic + (" ind" if i.target is None else "")
    return re.sub(r"0x[0-9a-f]{5,}", "ADDR", "%s %s" % (i.mnemonic, i.op_str))


class Ours:
    """Our compiled object, laid out at OURS. Symbol addresses come from `resolved` or the layout."""

    def __init__(self, obj, func_sym):
        self.obj = obj
        self.func_sym = func_sym
        self.sec_addr = {}
        cur = OURS
        for i, s in enumerate(obj.sections, 1):
            if _linkable(s):
                cur = (cur + 15) & ~15
                self.sec_addr[i] = cur
                cur += s["size"]
        self.end = cur
        secnum, value, end = obj.func_extent(func_sym)
        raw = obj.sections[secnum - 1]["raw"] or b""
        body = strip_padding(raw[value:end])
        self.func_addr = self.sec_addr[secnum] + value
        self.func_len = len(body)
        self.func_secnum = secnum
        self.func_off = value
        # relocations inside our function: (offset, symbol name, type, addend)
        self.relocs = []
        sec = obj.sections[secnum - 1]
        for va, si, typ in sec["relocs"]:
            if value <= va < value + max(self.func_len, 1) + 0:
                sym = obj.syms.get(si)
                addend, = struct.unpack_from("<i", raw, va)
                self.relocs.append((va - value, sym, typ, addend))
        self.image = None
        self.unresolved_used = []

    def local_relocs(self):
        """[(offset, sym, type, addend)] of functions defined in our object that our function reaches."""
        out, seen = [], {self.func_sym[0]}
        work = [s for _, s, _, _ in self.relocs if s is not None and s[2] > 0 and s[3] == 0x20 and s[0] not in TREE_EXTERNAL]
        while work:
            fs = work.pop()
            if fs[0] in seen:
                continue
            seen.add(fs[0])
            secnum, value, end = self.obj.func_extent(fs)
            sec = self.obj.sections[secnum - 1]
            raw = sec["raw"] or b""
            for va, si, typ in sec["relocs"]:
                if value <= va < end:
                    sym = self.obj.syms.get(si)
                    if sym is None or (sym[2] == secnum and not sym[0].startswith(("?", "_"))
                                       and sym[0] not in TREE_EXTERNAL):
                        continue
                    out.append((va - value, sym, typ, struct.unpack_from("<i", raw, va)[0]))
                    if sym[2] > 0 and sym[3] == 0x20 and sym[0] not in TREE_EXTERNAL:
                        work.append(sym)
        return out

    def sym_local_addr(self, sym):
        name, value, secnum, _, _ = sym
        if secnum > 0 and secnum in self.sec_addr:
            return self.sec_addr[secnum] + value
        return None

    def link(self, resolved):
        img = bytearray(self.end - OURS)
        poison = {}
        for i, s in self.sec_addr.items():
            sec = self.obj.sections[i - 1]
            if sec["raw"]:
                img[s - OURS:s - OURS + sec["size"]] = sec["raw"]
        for i, s in self.sec_addr.items():
            sec = self.obj.sections[i - 1]
            for va, si, typ in sec["relocs"]:
                sym = self.obj.syms.get(si)
                if sym is None:
                    continue
                name = sym[0]
                if name in resolved and sym != self.func_sym:
                    S = resolved[name]
                elif sym == self.func_sym and typ == DIR32 and getattr(self, "orig_addr", None) is not None:
                    S = self.orig_addr      # &self (a stored function pointer): the original's own address
                else:
                    S = self.sym_local_addr(sym)
                    if S is None:
                        S = poison.setdefault(name, POISON + 16 * len(poison))
                P = s + va
                o = P - OURS
                A, = struct.unpack_from("<I", img, o)
                if typ == DIR32:
                    v = A + S
                elif typ == REL32:
                    v = A + S - (P + 4)
                elif typ == 0x07:      # DIR32NB
                    v = A + S - OURS
                else:
                    continue
                struct.pack_into("<I", img, o, v & M32)
        self.image = bytes(img)
        # (tri1, codewdata) our object's code sections: a store into its data (a function-local static's guard and value,
        # `static Key k = f(...)`) is no store into code
        OURS_CODE[id(self.image)] = ([(self.sec_addr[i], self.sec_addr[i] + s["size"]) for i, s in enumerate(self.obj.sections, 1)
                                      if i in self.sec_addr and s["flags"] & 0x20000020], self.end)
        self.poison = {v: k for k, v in poison.items()}
        return self

    def bytes_at(self, addr, resolved):
        """Our function's bytes as if linked at the original address (for a byte-identity check)."""
        sec = self.obj.sections[self.func_secnum - 1]
        raw = bytearray(sec["raw"][self.func_off:self.func_off + self.func_len])
        for va, si, typ in sec["relocs"]:
            off = va - self.func_off
            if not 0 <= off <= len(raw) - 4:
                continue
            sym = self.obj.syms.get(si)
            if sym is None:
                continue
            if sym == self.func_sym:
                S = addr
            elif sym[0] in resolved:
                S = resolved[sym[0]]
            elif sym[2] == self.func_secnum:
                S = addr + sym[1] - self.func_off
            else:
                S = self.sym_local_addr(sym) or POISON
            A, = struct.unpack_from("<I", raw, off)
            if typ == DIR32:
                v = A + S
            elif typ == REL32:
                v = A + S - (addr + off + 4)
            else:
                continue
            struct.pack_into("<I", raw, off, v & M32)
        return bytes(raw)

    def read(self, va, n):
        if OURS <= va < self.end:
            o = va - OURS
            b = self.image[o:o + n]
            return b + b"\0" * (n - len(b))
        return Program.get().read(va, n)


# ---------------------------------------------------------------------------------------------
# References and symbol resolution (level 2).
def _in_image(v):
    return IMAGE_LO <= v < IMAGE_HI


def original_refs(prog, view, size):
    """Original references: [(insn addr, kind, target)]; kinds call / data / imm / float."""
    body = (view.entry, view.entry + size)
    out = []
    for a in sorted(view.insns):
        i = view.insns[a]
        if i.kind in ("call", "jmp") and i.target is not None:
            # (a call is a call even to an address functions.csv doesn't list as a function)
            if not view.internal_target(i.target) or (i.kind == "call" and not view.in_body(i.target)) \
                    or (i.kind == "call" and i.target == view.entry):
                out.append((a, "call", i.target))
            continue
        if i.kind == "jcc":
            continue
        if i.mem is not None:
            seg, base, index, scale, disp, msize = i.mem
            if _in_image(disp) and not (body[0] <= disp < body[1]) and a not in view.tables:
                if base and base != "esp":
                    kind = "imm"          # [reg + 0x1e820] may be a struct offset, not an address
                else:
                    kind = "float" if i.mnemonic.startswith("f") and not index else "data"
                out.append((a, kind, disp))
        for v in i.imms:
            if _in_image(v) and not (body[0] <= v < body[1]) and i.kind not in ("call", "jmp"):
                out.append((a, "imm", v))
    return out


def _qualified(mangled):
    """'?vfunc_5@CAction@@QAEXXZ' -> 'CAction::vfunc_5' (None for special names)."""
    if not mangled.startswith("?") or mangled.startswith("??"):
        return None
    try:
        p = _Parser(mangled[1:])
        return p.qualified_name()
    except (DemangleError, IndexError):
        return None


HEX_NAME = re.compile(r"(?:FUN|DAT|PTR|LAB|SUB|UNK|BYTE|WORD|DWORD|FLOAT|thunk_FUN|g|s|data|func)_(?:0x)?([0-9a-fA-F]{8})(?![0-9a-fA-F])")


def vftable_by_name(prog, name):
    """'??_7File@core@@6BIMutable@1@@' -> the vftable of core::File's IMutable subobject (None if unknown).

    A class with several vftables is only bound when the base qualifier names one of its RTTI bases;
    otherwise the vftable is left to instruction pairing (invented base names are common)."""
    try:
        p = _Parser(name[4:])
        cls = p.qualified_name()
        base = None
        if p.peek(2) == "6B":
            p.take(2)
            if p.peek() != "@":
                base = p.qualified_name()
    except (DemangleError, IndexError):
        return None
    from msvc_demangle import demangle_type_name
    keys = [prefix + name[4:].split("@6B")[0] + "@" for prefix in (".?AV", ".?AU")]
    if "fn_" in name and not any(k in prog.rtti for k in keys) and "treens" not in EQUIV_OFF:
        # (round 7: a class declared inside the `namespace fn_<addr>` of a merged source-tree object: look
        # its RTTI up by the demangled name without that namespace)
        idx = getattr(prog, "_rtti_by_dname", None)
        if idx is None:
            idx = prog._rtti_by_dname = {}
            for k_ in prog.rtti:
                try:
                    idx.setdefault(demangle_type_name(k_), k_)
                except Exception:   # noqa: BLE001 - an odd RTTI name: not indexed
                    pass
        hit = idx.get(_TREE_NS.sub("", cls))
        keys = [hit] if hit else []
        base = _TREE_NS.sub("", base) if base else base
    for mang in keys:
        c = prog.rtti.get(mang)
        if c is None:
            continue
        vts = c["vtables"]
        if len(vts) == 1:
            return vts[0]["address"]
        if base is None:
            return None
        for b in c.get("bases", []):
            try:
                bname = demangle_type_name(b["name"])
            except DemangleError:
                continue
            if bname == base or bname.split("::")[-1] == base.split("::")[-1] and bname.endswith(base):
                for vt in vts:
                    if vt["offset"] == b["mdisp"]:
                        return vt["address"]
        return None
    return None


def name_address(prog, name):
    """An original address encoded in, or looked up by, a symbol name; None if the name says nothing."""
    if name in BUILTIN_NAMES:
        return BUILTIN_NAMES[name], "builtin"
    crt = crt_table(prog)
    if name in crt:
        return crt[name], "crt"
    if len(prog.names.get(name, [])) == 1:          # functions.csv keeps some names mangled (the CRT's undname)
        return prog.names[name][0], "name"
    q = _qualified(name)
    if q and TREE_ADDR and "treens" not in EQUIV_OFF:
        # (merge-once) a tree TU's namespaces (fn_<addr> of a wrapped block, fn_f<7 hex> of the TU) are not part of the
        # name: `fn_001bb0b0::thunk_FUN_000fc1b0` is the thunk the functions table names, not FUN_000fc1b0. Only while a
        # tree TU is checked: the Wine build's binding map (wine_link) reads names its own way and must not move
        q = re.sub(r"(?:^|(?<=::))fn_f?[0-9a-f]{7,8}::", "", q)
    base = q or re.sub(r"^[_@]|@\d+$", "", name)
    if len(prog.names.get(base, [])) == 1:          # exact Ghidra/RTTI name (thunk_FUN_x is not FUN_x)
        return prog.names[base][0], "name"
    m = HEX_NAME.search(base.split("::")[-1])
    if m:
        return int(m.group(1), 16), "name"
    if "sufname" not in EQUIV_OFF:
        # (clean2, sufname) a meaningful function name keeps the address as a suffix, `SetArc_000480a0`
        # (tools/addr_names.py): read from the leaf only, and only for an address in .text
        a_ = addr_names.suffix_address(base.split("::")[-1])
        if a_ is not None and prog.text[0] <= a_ < prog.text[1]:
            return a_, "name"
    if not q and base in prog.xbsyms:
        return prog.xbsyms[base], "xdk"
    return None


def literal_bytes(obj, sym):
    _, value, secnum, _, _ = sym
    if secnum <= 0:
        return None
    raw = obj.sections[secnum - 1]["raw"] or b""
    if "literalfull" not in EQUIV_OFF:
        return raw[value:]      # (cl4, literalfull) the literal's whole extent: embedded NULs, a wide terminator
    if sym[0].startswith("??_C@_1"):      # wide string: up to a 00 00 pair
        k = value
        while k + 1 < len(raw) and raw[k:k + 2] != b"\0\0":
            k += 2
        return raw[value:k + 2]
    end = raw.find(b"\0", value)
    return raw[value:end + 1] if end >= 0 else raw[value:]


def resolve_symbols(prog, ours, oview, orefs, explicit=None, use_names=True, local_ordered=False, native=False):
    """Map each external/data symbol our function uses to an original address.

    Order: explicit map > content (strings, floats, vftables) > names > alignment with the original.
    Returns (resolved {name: addr}, how {name: method}, conflicts [..]).
    """
    explicit = explicit or {}
    resolved, how, conflicts = {}, {}, []
    by_target = defaultdict(set)
    for a, k, t in orefs:
        by_target[t].add(k)
    # pairing by alignment: our reloc site -> original value at the same spot
    pair_votes = defaultdict(Counter)
    oinsns = [oview.insns[a] for a in sorted(oview.insns)]
    our_view = CodeView(ours.read, ours.func_addr, (ours.func_addr, ours.func_addr + ours.func_len), prog,
                        is_ours=True).build()
    rinsns = [our_view.insns[a] for a in sorted(our_view.insns)]
    import difflib
    sm = difflib.SequenceMatcher(None, [_normkey(i) for i in oinsns], [_normkey(i) for i in rinsns],
                                 autojunk=False)
    pairs = []
    for op, i1, i2, j1, j2 in sm.get_opcodes():
        if op == "equal" or (op == "replace" and i2 - i1 == j2 - j1):
            pairs.extend(zip(oinsns[i1:i2], rinsns[j1:j2]))
    rel_at = {}
    for off, sym, typ, addend in ours.relocs:
        rel_at[ours.func_addr + off] = (sym, typ, addend)
    strong_votes = defaultdict(Counter)    # from pairs whose bytes agree outside the relocated field
    for oi, ri in pairs:
        if oi.size != ri.size or oi.mnemonic != ri.mnemonic:
            continue
        ob, rb = prog.read(oi.addr, oi.size), ours.read(ri.addr, ri.size)
        masked = {i for site in rel_at for i in range(site - ri.addr, site - ri.addr + 4) if 0 <= site - ri.addr < ri.size}
        strong = all(ob[i] == rb[i] for i in range(oi.size) if i not in masked)
        for k in range(ri.size - 3):
            site = ri.addr + k
            if site not in rel_at:
                continue
            sym, typ, addend = rel_at[site]
            if sym is None:
                continue
            orig = prog.u32(oi.addr + k)
            if typ == REL32:
                t = (oi.addr + k + 4 + struct.unpack("<i", struct.pack("<I", orig))[0] - addend) & M32
            elif typ == DIR32:
                t = (orig - addend) & M32
            else:
                continue
            pair_votes[sym[0]][t] += 1
            if strong:
                strong_votes[sym[0]][t] += 1
    exact = len(oinsns) == len(rinsns) and all(_normkey(a) == _normkey(b) and a.size == b.size
                                               for a, b in zip(oinsns, rinsns))
    oaddrs = {t for _, _, t in orefs}
    syms = []
    for off, sym, typ, addend in ours.relocs:
        if sym is None or sym == ours.func_sym:
            continue
        if sym[2] == ours.func_secnum and not sym[0].startswith("?") and not sym[0].startswith("_") \
                and sym[0] not in TREE_EXTERNAL:
            continue      # local labels / own section (switch tables); (tri2) not another block of a tree TU in
            # clang's one .text: a __fastcall block's `@NAME@n` is a function bound to its address, not a label
        if sym[0] not in [s[0] for s in syms]:
            syms.append(sym)
    # symbols used only by our own helper functions (code the original inlined): no pairing for those
    for off, sym, typ, addend in ours.local_relocs():
        if sym[0] not in [s[0] for s in syms] and sym != ours.func_sym:
            syms.append(sym)
    for sym in syms:
        name = sym[0]
        cand = None
        if name in explicit:
            cand = (explicit[name], "explicit")
        elif name.startswith("??_C@"):
            lit = literal_bytes(ours.obj, sym)
            hits = sorted((t for t in oaddrs if lit and prog.read(t, len(lit)) == lit),
                          key=lambda t: (t not in pair_votes.get(name, {}), prog.section_name(t) != ".rdata", t))
            cand = (hits[0], "string") if hits else None
            if cand is None and lit and lit.rstrip(b"\0") and len(lit.rstrip(b"\0")) < len(lit):
                # a char array without its terminator in the original (`L"()"` packed among other pairs:
                # "()[]{}"): the bytes the code reads still match
                body = lit.rstrip(b"\0")
                body += b"\0" * (len(body) % 2 if name.startswith("??_C@_1") else 0)
                hits = sorted((t for t in oaddrs if prog.read(t, len(body)) == body),
                              key=lambda t: (t not in pair_votes.get(name, {}), prog.section_name(t) != ".rdata", t))
                cand = (hits[0], "string") if hits else None
            if cand is None:
                cand = (None, "string_not_in_original")
        elif name.startswith("__real@"):
            want = bytes.fromhex(name[len("__real@"):])[::-1]
            # (read-only data only: a writable global that happens to hold 0.0 in the image is a variable)
            hits = sorted((t for t in oaddrs if prog.read(t, len(want)) == want
                           and prog.section_name(t) in (".rdata", ".text")),
                          key=lambda t: (t not in pair_votes.get(name, {}), prog.section_name(t) != ".rdata", t))
            cand = (hits[0], "float") if hits else (None, "float_local")
        elif name.startswith("??_7"):
            v = vftable_by_name(prog, name)
            if v is not None:
                cand = (v, "vftable")
        elif name.startswith("??_R0?") and name.endswith("@8"):
            # an RTTI type descriptor (dynamic_cast's source/target type), by class name: with two casts in
            # one function, pairing by position can swap them
            v = prog.typedescs.get("." + name[5:-2])
            if v is None and "fn_" in name and "treens" not in EQUIV_OFF:
                # (round 7: a class inside a merged tree object's `namespace fn_<addr>`)
                from msvc_demangle import demangle_type_name
                try:
                    want = _TREE_NS.sub("", demangle_type_name("." + name[5:-2]))
                    v = next((a_ for k_, a_ in prog.typedescs.items() if _safe_dname(k_) == want), None)
                except Exception:   # noqa: BLE001 - unparsable: left to the other rules
                    v = None
            if v:
                cand = (v, "rtti")
        if cand is None and use_names and not (sym[2] > 0 and sym[3] == 0x20 and "?1??" in name and
                                               "localscope" not in EQUIV_OFF):
            # (round 18, localscope: a member of a class local to the function, `??0Locals@?1??FUN_0009d1b0@...`,
            # that our object defines has the function's address in its name only as the scope: it runs in place)
            na = name_address(prog, name)
            if na:
                cand = na
                if native and name in INTRINSIC_NAMES and na[0] not in oaddrs and "natintr" not in EQUIV_OFF:
                    # (round 25, nf5, natintr) clang -O0 copies a struct through `memcpy` (and zeroes through `memset`) where the
                    # original has the copy inline (`rep movsd`) and never calls the CRT routine: the call is not one of the
                    # original's, so it runs semantically like any other inlined CRT routine, not as the XBE's own code
                    cand = None
        votes = pair_votes.get(name)
        if cand is None and sym[2] > 0 and sym[3] == 0x20 and not name.startswith(VECTOR_ITERATORS):
            votes = None      # a function defined in our object (e.g. not inlined here): it runs in place
        if name in INTRINSIC_NAMES and cand is None:
            votes = None      # a CRT routine the XBE doesn't have out of line: runs semantically
        if name.startswith(("__real@", "??_C@", "__xmm@", "__ymm@")):
            votes = None      # constants bind by content only, never by position
        if votes:
            t, n = votes.most_common(1)[0]
            # Pairing is evidence against a name only when the whole function is byte-identical; in other
            # code the alignment can pair different statements of the same shape (a[0] vs a[1]).
            sv = strong_votes.get(name)
            if exact and sv and cand is not None and cand[0] is not None and cand[1] not in ("string", "float"):
                st, _ = sv.most_common(1)[0]
                if st != cand[0] and cand[0] not in sv:
                    conflicts.append({"symbol": name, "claimed": "0x%08x" % cand[0], "code": "0x%08x" % st,
                                      "how": cand[1]})
                    if exact and cand[1] != "explicit":
                        cand = (st, "paired")
            if cand is None:
                cand = ((sv or votes).most_common(1)[0][0], "paired")
            if exact and sv and len(sv) > 1:
                conflicts.append({"symbol": name, "inconsistent": ["0x%08x" % v for v in sv]})
        if cand is not None and cand[0] is not None:
            resolved[name] = cand[0]
        how[name] = cand[1] if cand else "unresolved"
    # order-based fallback for whatever is still unresolved
    left = [s for s in syms if s[0] not in resolved and how[s[0]] == "unresolved"]
    if left:
        claimed = set(resolved.values())
        rel_kind = {}
        for off, sym, typ, addend in ours.relocs + (ours.local_relocs() if local_ordered else []):
            if sym is not None:
                rel_kind.setdefault(sym[0], "call" if typ == REL32 else "data")
        for kind in ("call", "data"):
            ls = [s[0] for s in left if rel_kind.get(s[0]) == kind and s[0] not in INTRINSIC_NAMES
                  and not (s[2] > 0 and s[3] == 0x20)]
            os_ = []
            for a, k, t in orefs:
                kk = "call" if k == "call" else "data"
                if kk == kind and t not in claimed and t not in os_:
                    os_.append(t)
            if ls and len(ls) == len(os_):
                for n, t in zip(ls, os_):
                    resolved[n] = t
                    how[n] = "ordered"
    return resolved, how, conflicts, exact


def our_refs(ours, resolved, rview):
    """Our references after resolution: [(kind, addr or None, symbol)] plus plain immediates."""
    out = []
    rel_sites = set()
    for k, (off, sym, typ, addend) in enumerate(ours.relocs + ours.local_relocs()):
        if sym is None:
            continue
        if sym == ours.func_sym:
            if typ == REL32 and getattr(ours, "orig_addr", None) is not None:
                out.append(("call", ours.orig_addr, sym[0]))      # a recursive call
            continue
        if k < len(ours.relocs):
            rel_sites.update(range(ours.func_addr + off, ours.func_addr + off + 4))
        if sym[2] > 0 and sym[3] == 0x20 and sym[0] not in resolved:
            continue          # our own helper function: it runs in place, its references count instead
        name = sym[0]
        if name in resolved:
            t = resolved[name]
        else:
            loc = ours.sym_local_addr(sym)
            if loc is not None and sym[2] == ours.func_secnum:
                continue          # own section: jump tables, local labels
            t = None
        kind = "call" if typ == REL32 else "data"
        out.append((kind, t if t is None else (t + (addend if typ == DIR32 else 0)) & M32, name))
    imms = set()
    ours.imm_floats = set()
    for a, i in rview.insns.items():
        if any(s in rel_sites for s in range(a, a + i.size)):
            continue
        imms.update(i.imms)
        ours.imm_floats |= _imm_floats(i)
        if i.mem is not None:
            imms.add(i.mem[4])
    return out, imms


def level2(prog, orefs, oview, ours, resolved, how, rview):
    refs, imms = our_refs(ours, resolved, rview)
    issues = []
    o_calls = {t for _, k, t in orefs if k == "call"}
    o_data = {t for _, k, t in orefs if k == "data"}
    o_float = {t for _, k, t in orefs if k == "float"}
    o_imm = {t for _, k, t in orefs if k == "imm"}
    r_calls = {t for k, t, _ in refs if k == "call" and t is not None}
    r_data = {t for k, t, _ in refs if k == "data" and t is not None}

    def near_ours(t):        # the middle of something we reference (a string read in pieces, a struct field)
        return any(0 < abs(t - x) < 16 for x in r_data)
    # 2^32, the bias of an unsigned-to-float conversion (`fild; test; jge; fadd [2^32]`): the original's
    # float and our build's double are the same constant
    two32 = {"__real@41f0000000000000", "__real@4f800000"}
    two32_ours = any(t is None and n in two32 for k, t, n in refs)
    two32_orig = {t for t in o_float if prog.read(t, 4) == struct.pack("<f", 4294967296.0) or
                  prog.read(t, 8) == struct.pack("<d", 4294967296.0)}
    for k, t, n in refs:
        if t is None and n in two32 and two32_orig:
            continue
        if t is None:
            if n in INTRINSIC_NAMES:
                issues.append({"kind": "intrinsic_call", "symbol": n})       # executed semantically in level 3
            elif n.startswith("__real@"):
                issues.append({"kind": "float_constant_not_in_original", "symbol": n})
            else:
                issues.append({"kind": "unresolved_symbol", "symbol": n, "how": how.get(n)})
    for t in sorted(o_calls - r_calls):
        issues.append({"kind": "missing_call", "target": "0x%08x" % t, "name": prog.funcs.get(t, (0, None))[1]})
    for t in sorted(r_calls - o_calls):
        n = [x for k, tt, x in refs if tt == t]
        issues.append({"kind": "extra_call", "target": "0x%08x" % t, "symbol": n[0] if n else None})
    for t in sorted(o_data - r_data - imms):     # (a literal address in our source is fine too)
        kind = "missing_data_ref_interior" if near_ours(t) else "missing_data_ref"
        issues.append({"kind": kind, "target": "0x%08x" % t, "section": prog.section_name(t)})
    for t in sorted(o_float - r_data):
        if t in two32_orig and two32_ours:
            continue
        issues.append({"kind": "missing_float_constant", "target": "0x%08x" % t})
    for t in sorted(r_data - o_data - o_float - o_imm - {oview.entry}):     # (&self: the original's too)
        n = [x for k, tt, x in refs if tt == t]
        interior = any(0 < abs(t - x) < 16 for x in o_data | o_imm)     # e.g. one byte of a global
        # (or another element of a global the original references too: a loop's induction base at a
        # different field of the same object; level 3 checks the accesses)
        interior = interior or any(resolved.get(x) in (o_data | o_imm) for x in n)
        issues.append({"kind": "extra_data_ref_interior" if interior else "extra_data_ref",
                       "target": "0x%08x" % t, "symbol": n[0] if n else None})
    for t in sorted(o_imm - r_data - imms - o_data):
        issues.append({"kind": "missing_address_constant", "target": "0x%08x" % t, "section": prog.section_name(t)})
    if "addrlit" not in EQUIV_OFF and getattr(ours, "orig_addr", None) is not None:
        # (adr1) an address the original references (tools/addr_literal.py decides from its instruction) that our
        # object has only as a plain immediate: the same value on 32-bit, a bogus pointer in the 64-bit image
        import addr_literal
        for t in sorted((addr_literal.original_addresses(ours.orig_addr) & imms) - r_data):
            issues.append({"kind": "address_as_integer", "target": "0x%08x" % t, "section": prog.section_name(t)})
    if "fconst" not in EQUIV_OFF:
        o_imm_f = set()
        if "immfloat" not in EQUIV_OFF:
            for i in oview.insns.values():
                o_imm_f |= _imm_floats(i)
        issues += _float_const_diffs(prog, oview, refs, o_float - r_data, o_imm_f,
                                     getattr(ours, "imm_floats", set()) if "immfloat" not in EQUIV_OFF else set())
    return issues


def _imm_floats(i):
    """(round 15, `immfloat`) The immediates of a `mov`/`push` that read as normal floats (`mov dword [esi+0x38],
    0x3e32b8c3`, `push 0x3f800000`): a float literal stored without a constant in memory. Addresses in the image,
    small integers and denormal patterns aren't floats."""
    if i.mnemonic not in ("mov", "push") or not i.imms:
        return set()
    if i.mem is not None and i.mem[5] != 4:
        return set()          # a byte or word store
    out = set()
    for v in i.imms:
        e = (v >> 23) & 0xff
        if v > 0xffff and 0 < e < 0xff and not _in_image(v):
            out.add(v)
    return out


FCONST_TOL = 1e-4       # (round 13, fconst) relative: what a mistyped literal looks like (3-7 digits right)


def _float_const_diffs(prog, oview, refs, o_left, o_imm=(), r_imm=()):
    """(round 13, fconst) A float constant of ours the original doesn't have, when the original reads a constant
    it doesn't share with us that is nearly the same value: `0.0174533f` (0x3c8efa39) where the original has
    pi/180 = 0x3c8efa35, `0.003921569f` for 1/255 (0x3b808081). Level 3 compares floats with a relative
    tolerance, so these pass every input (equivalent/0x000d6b20, 0x001c52f0, 0x001fbd00 byte-match the original
    but for the constant's bits). Values compare as the loads read them (a float, or a double), so a double of
    the same value isn't a difference."""
    sizes = {}
    for i in oview.insns.values():
        if i.mem is not None and i.mnemonic.startswith("f") and not i.mem[1] and not i.mem[2] and i.mem[4] in o_left:
            sizes.setdefault(i.mem[4], set()).add(i.mem[5])
    orig = []
    for t in sorted(o_left):
        for sz in sorted(sizes.get(t) or (4,)):
            if sz in (4, 8):
                w = struct.unpack("<f" if sz == 4 else "<d", prog.read(t, sz))[0]
                if math.isfinite(w):
                    orig.append((t, sz, w))
    # (round 15, immfloat) immediates: the original's float bit patterns we don't store, and ours it doesn't. An
    # integer that only looks like a float compares here too; it is flagged only when the original has no such
    # immediate and has a float within FCONST_TOL of it with the same exponent (a few ulps: a mistyped literal)
    imm_o = sorted(set(o_imm) - set(r_imm))
    for v in imm_o:
        w = struct.unpack("<f", struct.pack("<I", v))[0]
        orig.append(("imm", 4, w))
    mine = []
    for k, t, n in refs:
        if t is not None or not n.startswith("__real@"):
            continue
        hx = n[len("__real@"):]
        if len(hx) not in (8, 16):
            continue
        mine.append((n, struct.unpack("<f" if len(hx) == 8 else "<d", bytes.fromhex(hx)[::-1])[0], None))
    for v in sorted(set(r_imm) - set(o_imm)):
        mine.append(("0x%08x" % v, struct.unpack("<f", struct.pack("<I", v))[0], v))
    out = []
    for n, v, bits in mine:
        if not math.isfinite(v) or any(w == v for _, _, w in orig) or any(x["symbol"] == n for x in out):
            continue
        near = [(abs(w - v) / max(abs(w), abs(v)), t_, sz, w) for t_, sz, w in orig if w and v]
        near = [x for x in near if x[0] <= FCONST_TOL]
        if bits is not None:           # ours an immediate: the same exponent as the original's float
            near = [x for x in near if x[2] == 4 and
                    (struct.unpack("<I", struct.pack("<f", x[3]))[0] >> 23) == (bits >> 23)]
        if near:
            _, t_, sz, w = min(near)
            out.append({"kind": "float_immediate_differs" if bits is not None or t_ == "imm" else
                        "float_constant_differs", "symbol": n, "ours": repr(v), "original": repr(w),
                        "target": t_ if t_ == "imm" else "0x%08x" % t_, "size": sz})
    return out


# ---------------------------------------------------------------------------------------------
# Level 3 driver.
def make_input(seed, sig, prog_globals, ptr_pool=(), int_pool=(), strides=(), min_words=0):
    kinds = []
    cc = sig.get("cc") if sig else None
    params = (sig or {}).get("params")
    if sig and sig.get("ret") == "struct":
        kinds.append("ptr")
    if params:
        kinds.extend(params)
    words, words_kind = [], []
    for i, k in enumerate(kinds):
        h = mix(seed, 0xA4, i)
        if k == "f64":
            d = FLOATS[h % len(FLOATS)] * (1 if (h >> 8) & 3 else 3.7)
            lo, hi = struct.unpack("<II", struct.pack("<d", d))
            words += [lo, hi]
            words_kind += ["f64", "f64"]
        elif k == "i64":
            words += [fuzz_value(h, "i32"), 0 if h & 0x100 else M32 * ((h >> 9) & 1)]
            words_kind += ["i64", "i64"]
        elif k == "struct":
            words += [fuzz_value(mix(h, j)) for j in range(4)]
            words_kind += ["any"] * 4
        elif k in ("i32", "i16", "i8") and int_pool and h & 0x100:
            words.append(int_pool[(h >> 9) % len(int_pool)])          # boundary values from the code
            words_kind.append(k)
        elif k == "ptr" and ptr_pool and seed % 3 == 2 and h & 0x100:
            words.append(ptr_pool[(h >> 9) % len(ptr_pool)])         # e.g. a string the code compares with
            words_kind.append(k)
        elif k == "ptr" and seed % 8 == 5 and strides and i > 0 and "ptr" in words_kind:
            # an iterator range: a later pointer a few elements past the first one, in a step the code
            # advances by (`add esi, 0x44`): `[first, last)` over fuzzed pointers is millions of elements
            first = words[words_kind.index("ptr")]
            st_ = strides[(h >> 8) % len(strides)]
            words.append((first + st_ * ((h >> 12) % 9)) & M32)
            words_kind.append(k)
        elif k == "ptr" and seed % 4 == 1:
            words.append(HEAP + 0x20000 + 0x40 * i + 4 * (h % 8))     # nearby, ascending pointers
            words_kind.append(k)
        else:
            words.append(fuzz_value(h, k) if not (seed == 0 and k == "ptr") else HEAP + 0x1000 * (i + 1))
            words_kind.append(k)
    if "struct" in kinds and len(words) < min(min_words, 1024) and "bigstruct" not in EQUIV_OFF:
        # (round 7) a struct passed by value is more than the 4 words guessed: as many as the function's own
        # `ret N` pops or its code reads (a type char at +0x2b0 of a 0x2c0-byte argument)
        words += [fuzz_value(mix(seed, 0xA6, i)) for i in range(len(words), min(min_words, 1024))]
        words_kind += ["any"] * (len(words) - len(words_kind))
    regs = {}
    for j, r in enumerate(("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp")):
        regs[r] = HEAP + ((mix(seed, 0x4E6, j) % HEAP_SIZE) & ~0xF) if seed else HEAP + 0x10000 * (j + 1)

    own_args = list(words)
    if cc == "fastcall" and params is not None:
        if words:
            regs["ecx"] = words.pop(0)
        if words:
            regs["edx"] = words.pop(0)
    stack = words + [fuzz_value(mix(seed, 0xA5, i)) for i in range(16)]
    own_pop = None
    if sig and params is not None:
        own_pop = 0 if cc == "cdecl" else 4 * len(words)
    return {"seed": seed, "regs": regs, "stack": stack, "own_args": words, "own_pop": own_pop}


FTOL = (1e-5, 1e-6)


def _feq(a, b, rel=None, ab=None):
    """Float equality.  (Round 17, ftolexact) Exact by default: the original runs the x87 at 53-bit precision (control
    word 0x027F) and so do both emulated runs, so a compiler that spells the same arithmetic gets the same bits; a
    1-ULP difference is a precision bug the native build reproduces (docs/native-float.md).  EQUIV_OFF=ftolexact
    restores the old tolerance FTOL; an explicit rel/ab (directed-input searches) is always a tolerance."""
    if a is None or b is None:
        return a is b
    if math.isnan(a) or math.isnan(b):
        if math.isnan(a) and math.isnan(b) and struct.pack("<d", a) != struct.pack("<d", b):
            _NAN_EQ[0] += 1     # (integ1, measure only) two NaNs that differ in sign or payload, taken as equal
        return math.isnan(a) and math.isnan(b)
    if rel is None and ab is None:
        if "ftolexact" not in EQUIV_OFF:
            return a == b and (a != 0 or math.copysign(1.0, a) == math.copysign(1.0, b))
        rel, ab = FTOL
    if math.isinf(a) or math.isinf(b):
        return a == b
    return abs(a - b) <= max(ab, rel * max(abs(a), abs(b)))


_NAN_SIGN = [0]
_NAN_EQ = [0]


_PRE_ITEM = re.compile(r"(notnan64|notnan|defnan|range|gt|ge|lt|le)\(([^()]*)\)")
_PRE_RANGE = ("range", "gt", "ge", "lt", "le")     # (integ3, D152) range contracts: (lo, hi, lo inclusive, hi inclusive)


def _pre_val(b, w, typ):
    """(integ3, D152) A contract word's value: a float (NaN as NaN) or a signed integer."""
    if typ == "f":
        return struct.unpack("<f" if w == 4 else "<d", b)[0]
    return int.from_bytes(b, "little", signed=True)


def _pre_in(v, cond):
    _, lo, hi, li, hi_i = cond[:5]
    if v != v:
        return False        # (a NaN is outside every range: the macros' comparisons are false for it)
    return (v >= lo if li else v > lo) and (v <= hi if hi_i else v < hi)


def _pre_pack(v, w, typ):
    if typ == "f":
        return struct.pack("<f" if w == 4 else "<d", v)
    return (int(v) & ((1 << (8 * w)) - 1)).to_bytes(w, "little")


def _pre_inner(cond, w, side):
    """The extreme value inside the range at SIDE ("lo"/"hi"): the bound when inclusive, else its neighbour inward."""
    _, lo, hi, li, hi_i, typ = cond
    import math
    b_, inc_ = (lo, li) if side == "lo" else (hi, hi_i)
    if math.isinf(b_):
        return None
    if typ == "i":
        return int(b_) if inc_ else int(b_) + (1 if side == "lo" else -1)
    if inc_:
        return b_
    if w == 4:
        f_ = struct.unpack("<f", struct.pack("<f", b_))[0]
        return float(np_next32(f_, side == "lo"))
    return math.nextafter(b_, math.inf if side == "lo" else -math.inf)


def np_next32(f, up):
    """The float32 next to F upward (UP) or downward."""
    u = struct.unpack("<I", struct.pack("<f", f))[0]
    if f == 0.0:
        u = 0x00000001 if up else 0x80000001
    elif (f > 0) == up:
        u += 1
    else:
        u -= 1
    return struct.unpack("<f", struct.pack("<I", u & 0xFFFFFFFF))[0]


def _pre_range_fix(seed, x, b, w, cond, plant):
    """(integ3, D152; rev5) A range word's repaired bytes, or None to keep it: a value outside (a NaN too) is replaced, a
    float by a draw inside the range, an integer by its nearest bound; with PLANT one input in twenty gets the extreme
    value inside the range at a finite bound (the bound when inclusive, its neighbour inward otherwise)."""
    typ = cond[5]
    v = _pre_val(b, w, typ)
    sides_ = [s_ for s_ in ("lo", "hi") if _pre_inner(cond, w, s_) is not None]
    if plant and sides_ and mix(seed, x, 0xD152) % 20 == 0:
        return _pre_pack(_pre_inner(cond, w, sides_[mix(seed, x, 0xD153) % len(sides_)]), w, typ)
    if _pre_in(v, cond):
        return None
    _, lo, hi, li, hi_i = cond[:5]
    import math
    if typ == "i":
        if v != v or (v < lo or (v == lo and not li)):
            return _pre_pack(_pre_inner(cond, w, "lo"), w, typ)
        return _pre_pack(_pre_inner(cond, w, "hi"), w, typ)
    lo_f = _pre_inner(cond, w, "lo")
    hi_f = _pre_inner(cond, w, "hi")
    r = (mix(seed, x, 0xD154) % 1000003) / 1000003.0
    if lo_f is not None and hi_f is not None:
        nv = lo_f + (hi_f - lo_f) * r
    elif lo_f is not None:
        nv = lo_f + abs(FLOATS[mix(seed, x, 0x9E) % len(FLOATS)] or 1.0) * r
    elif hi_f is not None:
        nv = hi_f - abs(FLOATS[mix(seed, x, 0x9E) % len(FLOATS)] or 1.0) * r
    else:
        nv = FLOATS[mix(seed, x, 0x9E) % len(FLOATS)]
    nb = _pre_pack(nv, w, typ)
    if not _pre_in(_pre_val(nb, w, typ), cond):
        nb = _pre_pack(lo_f if lo_f is not None else hi_f, w, typ)
    return nb


def pre_callers(addr):
    """(integ3, D152; rev5) Every reference in the XBE to the function at ADDR: a direct call or jump (E8 / E9 rel32 whose
    target is ADDR, at any byte of an executable section: a byte scan, so a coincidental match only asks for one more
    citation) and an absolute word holding ADDR (a vftable slot, a function-pointer datum, `push imm32`, `mov reg, imm32`)."""
    xbe = Program.get().xbe
    out = set()
    pat = addr.to_bytes(4, "little")
    for sec in xbe.sections:
        d = xbe.data[sec.raw:sec.raw + sec.rsize]
        i = d.find(pat)
        while i >= 0:
            out.add(sec.va + i)
            i = d.find(pat, i + 1)
        if not sec.executable:
            continue
        for op in (b"\xe8", b"\xe9"):
            j = d.find(op)
            while 0 <= j < len(d) - 4:
                if (sec.va + j + 5 + int.from_bytes(d[j + 1:j + 5], "little", signed=True)) & 0xFFFFFFFF == addr:
                    out.add(sec.va + j)
                j = d.find(op, j + 1)
    return sorted(out)


def _pre_census(addr, text):
    """(integ3, D152) Missing citations: the references pre_callers finds that the block's `// pre-callers:` lines don't
    cite (and whether the lines exist). Reviewers judge the trace evidence; the census is mechanical."""
    cited = set()
    seen = False
    for l in text.splitlines():
        m = re.match(r"^\s*//\s*pre-callers:\s*(.*)$", l)
        if m:
            seen = True
            cited |= {int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1))}
    found = pre_callers(addr)
    return seen, [a for a in found if a not in cited]


_CALLEE_PRE = {}


_CHECKED = [None, None]     # (integ3, D152) the source under check (path, its contracts)


def _contract_index():
    """callee_contracts plus the contracts of the source under check (a case file outside src/, or its newest text)."""
    idx = callee_contracts()
    if _CHECKED[1]:
        idx = dict(idx)
        idx.update(_CHECKED[1])
    return idx


def callee_contracts():
    """(integ3, D152; rev5 (c)) {function address: [(stack word, width, cond)]} of every tree block's range contract on
    its parameters (scanned once from src/): the arguments a caller's original passes must lie in them."""
    if _CALLEE_PRE:
        return _CALLEE_PRE
    _CALLEE_PRE["_"] = True
    for dp, _dn, fns in os.walk(os.path.join(ROOT, "src")):
        for fn in fns:
            if fn.endswith(".cpp"):
                try:
                    contracts_of_text(open(os.path.join(dp, fn), errors="replace").read(), _CALLEE_PRE)
                except OSError:
                    pass
    return _CALLEE_PRE


def pre_arg_violation(calls, index):
    """(integ3, D152) The first of CALLS (a run's call records) that passes a callee of INDEX (callee_contracts) an
    argument outside its range contract, described, or None."""
    for c_ in calls:
        for wi_, w_, cond_ in index.get(c_.get("target"), ()):
            if wi_ + w_ // 4 > len(c_.get("args") or ()):
                continue
            b_ = b"".join(struct.pack("<I", c_["args"][wi_ + k_][0] & M32) for k_ in range(w_ // 4))
            if not _pre_in(_pre_val(b_, w_, cond_[5]), cond_):
                return "call to 0x%08x word %d: %r" % (c_["target"], wi_, _pre_val(b_, w_, cond_[5]))
    return None


def contracts_of_text(text, out=None):
    """(integ3, D152) {address: [(stack word, width, cond)]} of the range contracts on parameters in TEXT's blocks (a tree
    TU's `// 0xADDR` blocks). The stack word counts the definition's parameters before it (this is in ecx for a
    __thiscall member and takes none; a double or 64-bit integer takes two)."""
    out = {} if out is None else out
    if "// pre:" not in text:
        return out
    for blk in re.split(r"\n(?=// 0x[0-9a-f]{8} )", text):
        m = re.match(r"// (0x[0-9a-f]{8}) ", blk)
        pl = re.findall(r"^\s*//\s*pre:\s*(.*)$", blk, re.M)
        if not m or not pl:
            continue
        specs, _ = _parse_pre(pl)
        rng = [(n, c) for (_w, k, n, _o, _e, c) in specs if k == "arg" and isinstance(c, tuple) and
               not _pre_relational(c)]      # (integ4: a field bound can't be read from a caller's call record)
        if not rng:
            continue
        d = _pre_definition(_strip_comments(blk))
        if not d:
            continue
        types = [p_.strip() for p_ in d.group(1).split(",")]
        ent = []
        for n, c in rng:
            if n > len(types):
                continue
            wi = sum(2 if re.match(r"^(const\s+)?(double|__int64|long long)\b", t_) else 1 for t_ in types[:n - 1])
            w_ = 8 if re.match(r"^(const\s+)?double\b", types[n - 1]) else 4
            typ = "f" if re.match(r"^(const\s+)?(float|double)\b", types[n - 1]) else "i"
            ent.append((wi, w_, c + (typ,)))
        if ent:
            out[int(m.group(1), 16)] = ent
    return out


def _pre_definition(code):
    """(integ4, D152b) The match of the definition a block's contract belongs to: the last function definition before its
    first HULK_PRE_* statement (a wrapped block defines helpers first: 0x000a38c0's AbsF), else the first definition."""
    defs = list(re.finditer(r"[\w:~<>]+\s*\(([^()]*)\)\s*(?:const\s*)?\{", code))
    if not defs:
        return None
    mac = re.search(r"\bHULK_PRE_[A-Z0-9_]+\s*\(", code)
    if mac:
        before = [d for d in defs if d.start() < mac.start()]
        if before:
            return before[-1]
    return defs[0]


def _pre_range_macros(code):
    """(integ3, D152) ({(argN, cond)}, [errors]) of the HULK_PRE_RANGE/GT/GE/LT/LE statements in CODE (a block without
    comments): the macro's first argument must be a parameter of the block's definition, by name."""
    m = _pre_definition(code)
    names = []
    if m and m.group(1).strip() not in ("", "void"):
        for p_ in m.group(1).split(","):
            t_ = re.findall(r"[A-Za-z_]\w*", p_.split("=")[0])
            names.append(t_[-1] if t_ else None)
    out, bad = set(), []
    for mm_ in re.finditer(r"\bHULK_PRE_(RANGE|GT|GE|LT|LE)\s*\(([^;]*)\)\s*;", code):
        fn_, args_ = mm_.group(1), mm_.group(2)
        # (integ7, rev5 (b)) `HULK_PRE_GUARD(FIELD OP C) HULK_PRE_GE(...)`: the check holds only where the guard does
        gm_ = re.search(r"\bHULK_PRE_GUARD\s*\(\s*([^()<>=]+?)\s*(>=|<=|>|<)\s*([^()<>=]+?)\s*\)\s*$", code[:mm_.start()])
        guard_ = None
        if gm_:
            gsub_ = gm_.group(1).replace(" ", "")
            if not _PRE_FIELD_EXPR.match(gsub_):
                bad.append("HULK_PRE_GUARD(%s): the guard's subject must be a field of the object" % gm_.group(0))
                continue
            try:
                gc_ = _pre_range_cond({">": "gt", ">=": "ge", "<": "lt", "<=": "le"}[gm_.group(2)], [gm_.group(3)])
            except (ValueError, KeyError):
                bad.append("HULK_PRE_GUARD: constant %r" % gm_.group(3))
                continue
            guard_ = (re.sub(r"^this->", "", gsub_), gc_)
        a_ = [x.strip() for x in args_.split(",")]
        mg_ = re.match(r"^\*\s*\(\s*(float|int)\s*\*\s*\)\s*&\s*DAT_([0-9a-fA-F]{8})$", a_[0])
        if mg_:
            # (integ4, D152b) a global's word through its typed address, `*(float*)&DAT_0049ec8c` (no side effect)
            try:
                c_ = _pre_range_cond(fn_.lower(), a_[1:])
            except (ValueError, KeyError, IndexError):
                bad.append("HULK_PRE_%s(%s): constants" % (fn_, args_))
                continue
            out.add((("g", int(mg_.group(2), 16)), c_[:5]))
            continue
        sub_ = a_[0].replace(" ", "")
        if _PRE_FIELD_EXPR.match(sub_) and re.match(r"^(?:this->)?([A-Za-z_]\w*)", sub_).group(1) not in names:
            # (integ7, item 8; rev5 (c)) a field of the object in ecx (`shake[0].time`): no side effect, read twice
            # alike; its 32-bit offset and type pair it with a `*this+0xOFF.f32|i32` item (_pre_field_probe)
            try:
                c_ = _pre_range_cond(fn_.lower(), a_[1:])
            except (ValueError, KeyError, IndexError):
                bad.append("HULK_PRE_%s(%s): constants" % (fn_, args_))
                continue
            if _pre_relational(c_):
                bad.append("HULK_PRE_%s(%s): a field subject takes constant bounds" % (fn_, args_))
                continue
            out.add((("field", re.sub(r"^this->", "", sub_), guard_), c_))
            continue
        if guard_ is not None:
            bad.append("HULK_PRE_GUARD before a check on %r: only a field check takes a guard" % a_[0])
            continue
        if not re.match(r"^[A-Za-z_]\w*$", a_[0]):
            # (rev5) the subject is evaluated twice (condition and value) and mapped by name: a bare parameter only
            bad.append("pre_macro_subject: HULK_PRE_%s(%s): the subject must be a parameter's name or a field of "
                       "the object (`shake[0].time`)" % (fn_, args_))
            continue
        if a_[0] not in names:
            bad.append("HULK_PRE_%s(%s): %r is not a parameter of the definition" % (fn_, args_, a_[0]))
            continue
        try:
            # (integ4, x64bounds) a bound that is a member's bare name (`HULK_PRE_LT(i, f_1c)`) states `this->f_1c`
            c_ = _pre_range_cond(fn_.lower(), ["this->" + x if re.match(r"^[A-Za-z_]\w*$", x) and x not in names
                                                 and x.lower() not in ("inf",) else x for x in a_[1:]])
        except (ValueError, KeyError, IndexError):
            bad.append("HULK_PRE_%s(%s): constants" % (fn_, args_))
            continue
        out.add((names.index(a_[0]) + 1, c_))
    return out, bad


def _pre_num(t):
    t = t.strip().lower().rstrip("f")
    if t in ("inf", "+inf"):
        return float("inf")
    if t == "-inf":
        return float("-inf")
    return float(int(t, 0)) if re.match(r"^-?(0x[0-9a-f]+|\d+)$", t) else float(t)


_PRE_FIELD = re.compile(r"^this->([A-Za-z_]\w*)$")


def _pre_bound(t):
    """(integ4, x64bounds) A range item's bound: a constant, or ("field", NAME) for `this->NAME` (a relational item: an
    integer field of the object the member function is called on, read per input)."""
    m = _PRE_FIELD.match(t.strip().replace(" ", ""))
    if m:
        return ("field", m.group(1))
    return _pre_num(t)


def _pre_relational(cond):
    """(integ4, x64bounds) Does a range cond have a field bound (`lt(arg3, this->count)`)?"""
    return isinstance(cond, tuple) and len(cond) >= 3 and any(isinstance(x, tuple) for x in cond[1:3])


def _pre_range_cond(fn, args):
    """(integ3, D152) ("range", lo, hi, lo_incl, hi_incl) of a range item's constant arguments ((integ4) a bound may be
    `this->FIELD`: ("field", FIELD))."""
    if fn == "range":
        lo, hi = _pre_bound(args[0]), _pre_bound(args[1])
        return ("range", lo, hi, True, True)
    c = _pre_bound(args[0])
    inf = float("inf")
    return {"gt": ("range", c, inf, False, True), "ge": ("range", c, inf, True, True),
            "lt": ("range", -inf, c, True, False), "le": ("range", -inf, c, True, True)}[fn]
DEFAULT_NAN = 0xFFC00000     # (integ2, D65) the x87 indefinite / SSE default NaN
# (integ2, D85) what `defnan` allows: the zero-payload quiet NaN of either sign (arm64 generates 0x7fc00000, and a
# negation flips the sign of 0xffc00000); every other NaN is outside the contract
DEFNAN_ALLOWED = (0xFFC00000, 0x7FC00000)
# (integ2, D86) NaNs outside both contracts the trap check plants per word (each must trap); notnan also the allowed two
PRE_BAD_NANS = (0xFFFFFFFF, 0xFFC00001, 0x7F800001, 0xFF800001, 0x7FC00001,
                # (rev5 re-review) even payloads too: a test on bit 0 alone (rev5's _oddpay) traps on none above
                0x7FC00002, 0xFFE00000, 0x7FA00000)
PRE_BAD_NANS64 = (0x7FF8000000000000, 0xFFFFFFFFFFFFFFFF, 0x7FF0000000000001, 0xFFF8000000000001)


def _defnan_ok(u):
    """(integ2, D85) a float word inside the defnan contract: not a NaN, or the zero-payload quiet NaN of either sign."""
    return (u & 0x7F800000) != 0x7F800000 or (u & 0x7FFFFF) == 0 or (u & 0x7FFFFFFF) == 0x7FC00000
_PRE_LOC = re.compile(r"^(?:(arg)(\d+)|\*(arg)(\d+)|\*(this))(?:\+0x([0-9a-fA-F]+))?(?:\.\.0x([0-9a-fA-F]+))?$")
# (integ4, D152b) a range item on a global word: *0xADDR.f32 / *0xADDR.i32 (the word's own type)
_PRE_GLOB = re.compile(r"^\*0x([0-9a-fA-F]+)\.(f32|i32)$")
# (integ7, item 8; rev5) a range item on a word of the object in ecx: *this+0xOFF.f32 / *this+0xOFF.i32 (the suffix is
# required: the word's own type, never a default). Its macro names the field (HULK_PRE_GE(shake[0].time, 0.0f)); a
# 32-bit offsetof probe ties the two (_pre_field_probe), and its writers are a census (_pre_field_census)
_PRE_OBJ = re.compile(r"^\*this(?:\+0x([0-9a-fA-F]+))?\.(f32|i32)$")
# a macro subject that is a field of the object: `shake[0].time`, `this->count` (constant indices only)
_PRE_FIELD_EXPR = re.compile(r"^(?:this->)?[A-Za-z_]\w*(?:\[\d+\])?(?:\.[A-Za-z_]\w*(?:\[\d+\])?)*$")


def _pre_arg_word(sig, n):
    """(integ1, rev5) The stack word index of the N-th declared parameter (1-based; a hidden struct-return pointer first),
    counting doubles and 64-bit ints as two words; None past a by-value struct (its size is not known here) or N out of
    range."""
    params = (sig or {}).get("params")
    if params is None or not 1 <= n <= len(params):
        return None
    wi = 1 if sig.get("ret") == "struct" else 0
    for k in params[:n - 1]:
        if k == "struct":
            return None
        wi += 2 if k in ("f64", "i64") else 1
    return wi


def _strip_comments(text):
    """C/C++ source TEXT without its comments (string literals are left alone well enough for a token search)."""
    return re.sub(r"//[^\n]*|/\*.*?\*/", " ", text, flags=re.S)


def _parse_pre(lines):
    """(integ1, D54) `// pre:` lines -> ([(width, kind, n, off, end, cond)], [errors]). Items: notnan(LOC) (a float, 4
    bytes) or notnan64(LOC) (a double): no NaN; (integ2, D65) defnan(LOC) (floats): any NaN is the default NaN
    0xffc00000 (DEFAULT_NAN); LOC: argN (the N-th declared parameter's stack word, 1-based; the hidden struct-return
    pointer not counted), *argN[+0xOFF][..0xEND] (the floats from pointer argument N + OFF up to + END, exclusive; one
    when no END), *this[+0xOFF][..0xEND] (through ecx). COND is "notnan" (notnan, notnan64) or "defnan"."""
    out, bad = [], []
    for l in lines:
        items = _PRE_ITEM.findall(l)
        rest = re.sub(r"\bif\b", " ", _PRE_ITEM.sub("", l)).replace(",", " ").strip()
        if not items or rest:
            bad.append("not `notnan(LOC)` items: %r" % l)
            continue
        # (integ7, rev5 (b)) `ITEM if GUARD`: the item holds wherever the guard (an object word's range) holds
        ms_ = list(_PRE_ITEM.finditer(l))
        guard_of, is_guard = {}, set()
        for k_ in range(len(ms_) - 1):
            if l[ms_[k_].end():ms_[k_ + 1].start()].strip() == "if":
                guard_of[k_] = k_ + 1
                is_guard.add(k_ + 1)
        if any(l[ms_[k_].end():ms_[k_ + 1].start()].strip() not in ("", ",", "if") for k_ in range(len(ms_) - 1)) or \
                (ms_ and l[:ms_[0].start()].strip()) or is_guard & set(guard_of):
            bad.append("guarded items: `ITEM if GUARD`, one guard per item: %r" % l)
            continue
        line_ = []
        for k_, (fn, loc) in enumerate(items):
            one_ = []
            line_.append(one_[0] if _parse_pre_one(fn, loc, one_, bad) else None)
        for k_, g_ in guard_of.items():
            it_, gd_ = line_[k_], line_[g_]
            if it_ is None or gd_ is None or it_[1] != "othis" or gd_[1] != "othis" or it_[3] == gd_[3]:
                bad.append("a guarded item and its guard are two `*this+0xOFF.f32|i32` range items: %r" % l)
                line_[k_] = None
                continue
            line_[k_] = it_[:4] + ((gd_[3], gd_[5]),) + it_[5:]
        out += [x_ for k_, x_ in enumerate(line_) if x_ is not None and k_ not in is_guard]
    return out, bad


def _parse_pre_one(fn, loc, out, bad):
    """One `// pre:` item into OUT (or an error into BAD); True when it was added."""
    rng_ = None
    if fn in _PRE_RANGE:
        parts_ = [x.strip() for x in loc.split(",")]
        if len(parts_) != (3 if fn == "range" else 2):
            bad.append("%s(LOC, ...) takes %d constants: %r" % (fn, 2 if fn == "range" else 1, loc))
            return False
        try:
            rng_ = _pre_range_cond(fn, parts_[1:])
        except ValueError:
            bad.append("%s: constants %r" % (fn, parts_[1:]))
            return False
        loc = parts_[0]
        mg_ = _PRE_GLOB.match(loc.replace(" ", ""))
        if mg_:
            # (integ4, D152b) a global's word: the item keeps its type; its census is the global's references
            out.append((4, "glob", 0, int(mg_.group(1), 16), None, rng_ + ("f" if mg_.group(2) == "f32" else "i",)))
            return True
        mo_ = _PRE_OBJ.match(loc.replace(" ", ""))
        if mo_:
            # (integ7, item 8; rev5 (a)) a word of the object in ecx: one word, its type stated (.f32 / .i32)
            out.append((4, "othis", 0, int(mo_.group(1) or "0", 16), None,
                        rng_ + ("f" if mo_.group(2) == "f32" else "i",)))
            return True
        if loc.replace(" ", "").startswith("*"):
            bad.append("%s on memory (%r): `*this+0xOFF.f32` / `*this+0xOFF.i32` (one word of the object in "
                       "ecx, its type stated), or a global `*0xADDR.f32` / `.i32`" % (fn, loc))
            return False
    m = _PRE_LOC.match(loc.replace(" ", ""))
    if not m:
        bad.append("location %r" % loc)
        return False
    w = 8 if fn == "notnan64" else 4
    cond = "defnan" if fn == "defnan" else "notnan"
    if rng_ is not None:
        if not m.group(1):
            bad.append("%s on memory (%r): only argN for now (D152)" % (fn, loc))
            return False
        cond = rng_
        w = 0       # (the parameter's own width and kind, from the signature: _pre_words)
    off = int(m.group(6), 16) if m.group(6) else 0
    end = int(m.group(7), 16) if m.group(7) else None
    if m.group(1):
        if m.group(6) or m.group(7):
            bad.append("argN takes no offset: %r" % loc)
            return False
        out.append((w, "arg", int(m.group(2)), 0, None, cond))
    elif m.group(3):
        out.append((w, "parg", int(m.group(4)), off, end, cond))
    else:
        out.append((w, "pthis", 0, off, end, cond))
    return True


POST_MIN = 50       # (integ4, post; rev5) nonzero returns of the original a promotable run checks its postcondition on
POST_PAIRS = 10     # ... with at least this many distinct (out value, bound value) pairs among them
POST_PHASE_RUNS = 600   # the post phase's runs at most
_POST_ITEM = re.compile(r"(gt|ge|lt|le)\(\s*\*arg(\d+)\s*,\s*([^()]*?)\s*\)")


RET_POSTS_ACTIVE = {}      # (integ8, D165) this run's {callee address: range} of accepted direct-callee return posts
CALLEE_POSTS = {}          # (integ8, D165) {callee address: (range, view info)} accepted for the run being prepared
_RET_POST_IDX = {}
_RET_POST_ACC = {}
_RET_POST_BUSY = set()
_RET_POST_KEYS = {}        # (integ8, rev5) the accepting post line's key, for the report only (never the view)


def ret_post_blocks():
    """(integ8, D165) {address: (TU, kind, post lines, pre lines, pin hashes)} of the tree blocks that state a return
    postcondition (src/, scanned once)."""
    if "_" not in _RET_POST_IDX:
        idx = {}
        for dp, _dn, fns in os.walk(os.path.join(ROOT, "src")):
            for f in fns:
                if not f.endswith(".cpp"):
                    continue
                p_ = os.path.join(dp, f)
                try:
                    t_ = open(p_, errors="replace").read()
                except OSError:
                    continue
                if "// post:" not in t_:
                    continue
                for blk in re.split(r"\n(?=// 0x[0-9a-f]{8} )", t_):
                    m_ = re.match(r"// (0x[0-9a-f]{8}) .*?\(\d+ B\): (matches|equivalent)", blk)
                    if not m_:
                        continue
                    pl_ = [x.strip() for x in re.findall(r"^\s*//\s*post:\s*(.+?)\s*$", blk, re.M)]
                    if not any(_POST_RET_ITEM.search(x) for x in pl_):
                        continue
                    dl_ = [x.strip() for x in re.findall(r"^\s*//\s*pre:\s*(.+?)\s*$", blk, re.M)]
                    sm_ = re.search(r"^// sym: (\S+)((?: @\S+)*)", blk, re.M)
                    idx[int(m_.group(1), 16)] = (p_, m_.group(2), pl_, dl_, sm_.group(2) if sm_ else "")
        _RET_POST_IDX["_"] = idx
    return _RET_POST_IDX["_"]


def _ret_post_range(pl):
    """(integ8) The one range of a block's return items (their intersection), or None."""
    specs, bad = _parse_post(pl)
    rs = [c for n, c in specs if n == "ret"]
    if bad or not rs or any(not isinstance(x, (int, float)) for c in rs for x in c[1:3]):
        return None
    lo, li, hi, hi_i = float("-inf"), True, float("inf"), True
    for c in rs:
        if c[1] > lo or (c[1] == lo and not c[3]):
            lo, li = c[1], c[3]
        if c[2] < hi or (c[2] == hi and not c[4]):
            hi, hi_i = c[2], c[4]
    return ("range", lo, hi, li, hi_i)


def accept_ret_post(addr, native):
    """(integ8, D165; rev5) (range, info) when a caller run in this mode may rely on ADDR's return postcondition, else
    (None, why). An equivalent block: a promotable equiv line of this mode for its pinned code whose view, with the other
    mode's, is the pin's @v (the view holds the post lines). A matches block: a live `post` line of this mode for its code
    and view as they are now, recording the block's post and domain lines as they are now. A line of the other mode never
    serves (lead's Q2)."""
    mode = "wine" if native else "msvc"
    key = (addr, mode, tuple(sorted(EQUIV_OFF)))     # (a regress worker runs cases under other switches)
    if key in _RET_POST_ACC:
        return _RET_POST_ACC[key]
    if addr in _RET_POST_BUSY:
        return None, "a cycle through its own callees"
    ent = ret_post_blocks().get(addr)
    if ent is None:
        return None, "no return postcondition"
    path, kind, pl, dl, pins = ent
    rng = _ret_post_range(pl)
    if rng is None:
        return None, "post unparsed"
    import tree_tu
    a = "0x%08x" % addr
    res = (None, "unproven in %s" % mode)
    _RET_POST_BUSY.add(addr)
    try:
        if kind == "equivalent" and "postproof" not in EQUIV_OFF:
            code, view = {"msvc": None, "wine": None}, None
            for h in pins.split():
                if h.startswith("@w"):
                    code["wine"] = h[2:]
                elif h.startswith("@v"):
                    view = h[2:]
                elif h.startswith("@"):
                    code["msvc"] = h[1:]
            led = tree_tu.ledger_index() or set()
            other = "msvc" if mode == "wine" else "wine"
            for (a_, m_, c_, v_) in led:
                if a_ != a or m_ != mode or c_ != code[mode] or not c_ or view is None:
                    continue
                vos = {vv for (a2, m2, c2, vv) in led if a2 == a and m2 == other and c2 == code[other]} \
                    if code[other] else {None}
                if any(tree_tu.view_digest(*((v_, vo) if mode == "msvc" else (vo, v_))) == view for vo in vos):
                    res = (rng, [pl, dl, "equiv", mode, c_, v_])
                    break
        elif kind == "matches" and "postproof" not in EQUIV_OFF:
            recs = tree_tu.check_tu(path)
            r = next((x for x in recs if x["addr"] == a), None)
            h = (r or {}).get("post_code_hash")
            if h and native:
                h = tree_tu.post_wine_hash(path, r)
            if h:
                import tempfile
                with tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build")) as tmp_:
                    cobj_ = tree_tu.wine_object(os.path.abspath(path), tmp_) if native else None
                    view = tree_tu.current_view(path, a, mode, recs, cobj_)[0]
                for e in tree_tu.post_lines():
                    if (e.get("addr"), e.get("mode"), e.get("code"), e.get("view")) == (a, mode, h, view) and \
                            e.get("post") == pl and (e.get("domain") or []) == dl:
                        res = (rng, [pl, dl, "post", mode, h, view])
                        _RET_POST_KEYS[key] = tree_tu.ledger_line_key(e)
                        break
        elif "postproof" in EQUIV_OFF:
            res = (rng, [pl, dl, "unproven (EQUIV_OFF=postproof)", mode])     # (regress only: proves nothing)
    except Exception as e:      # noqa: BLE001 - fail closed: no draw
        res = (None, "error: %r" % (e,))
    finally:
        _RET_POST_BUSY.discard(addr)
    _RET_POST_ACC[key] = res
    return res


def ret_post_state():
    """(integ8, D165) A digest of everything callee-post acceptance reads besides the callee's own code and view: the
    return-post blocks (address, kind, post and domain lines, pins) and the ledger and revocation lines of their
    addresses (tree_tu's view cache keys on it: a callee proved, its post edited or revoked is another caller view)."""
    import tree_tu
    idx = ret_post_blocks()
    h = hashlib.sha1(json.dumps(sorted([a, list(v[1:])] for a, v in idx.items())).encode())
    addrs = {'"0x%08x"' % a for a in idx}
    for p_ in (tree_tu.LEDGER, tree_tu.REVOKED):
        try:
            with open(p_) as f:
                for l in f:
                    if any(a in l for a in addrs):
                        h.update(l.strip().encode())
        except OSError:
            pass
    return h.hexdigest()[:16]


def _callee_post_prep(addr, native):
    """(integ8, D165) {callee: (range, info)} of the return-post blocks the original function at ADDR may call directly
    (an E8 rel32 to it in its bytes; level 2 keeps the real direct calls), each accepted in this mode. Runs before the
    caller's own tree state is set (acceptance may run a callee's view)."""
    idx = ret_post_blocks()
    if not idx or "calleepost" in EQUIV_OFF:
        return {}
    prog = Program.get()
    f_ = prog.funcs.get(addr)
    if not f_:
        return {}
    try:
        code_ = prog.read(addr, f_[0])
    except Exception:       # noqa: BLE001
        return {}
    out = {}
    for t in idx:
        if t == addr:
            continue
        hit = any(code_[i] == 0xE8 and (addr + i + 5 + int.from_bytes(code_[i + 1:i + 5], "little", signed=True)) & M32 == t
                  for i in range(len(code_) - 4))
        if hit:
            rng, info = accept_ret_post(t, native)
            if rng is not None:
                out[t] = (rng, info)
    return out


_POST_RET_ITEM = re.compile(r"(gt|ge|lt|le|range)\(\s*ret\s*,")     # (integ8, D165) a return item of a `// post:` line


def _parse_post(lines):
    """(integ4, post; rev5) `// post: ITEMS when ret` lines -> ([(n, cond)], [errors]): when the function returns
    nonzero (al for a byte result), the integer *argN lies in cond ("range", lo, hi, lo_incl, hi_incl). A bound is a
    constant or `*this+0xOFF` (("this32", OFF): the signed 32-bit word at that offset of the object in ecx, the
    original's layout; tools/equiv64.py maps it through each side's record). The callee's own runs check it on every
    input of the original; callers' stubs (equiv64) draw the out-parameter inside it."""
    out, bad = [], []
    inf = float("inf")
    for l in lines:
        mr_ = re.findall(r"(gt|ge|lt|le|range)\(\s*ret\s*,([^()]*)\)", l)
        if mr_ and not re.search(r"\bwhen\b", l):
            # (integ7, D165; rev5) `// post: ge(ret, 0)`: every return of the function lies in the range (a NaN never)
            rest_ = re.sub(r"(gt|ge|lt|le|range)\(\s*ret\s*,([^()]*)\)", "", l).replace(",", " ").strip()
            if rest_:
                bad.append("post: return items `op(ret, c)`: %r" % l)
                continue
            for fn_, args_ in mr_:
                try:
                    out.append(("ret", _pre_range_cond(fn_, [x.strip() for x in args_.split(",")])))
                except (ValueError, KeyError, IndexError):
                    bad.append("post: constants %r" % args_)
            continue
        m = re.match(r"^(.*?)\s+when\s+ret\s*$", l)
        if not m:
            bad.append("post: %r: items then `when ret`" % l)
            continue
        items = _POST_ITEM.findall(m.group(1))
        rest = _POST_ITEM.sub("", m.group(1)).replace(",", " ").strip()
        if not items or rest:
            bad.append("post: not `op(*argN, bound)` items: %r" % l)
            continue
        for fn, n, b in items:
            mb = re.match(r"^\*this\+0x([0-9a-fA-F]+)$", b.replace(" ", ""))
            try:
                c = ("this32", int(mb.group(1), 16)) if mb else _pre_num(b)
            except ValueError:
                bad.append("post: bound %r" % b)
                continue
            cond = {"gt": ("range", c, inf, False, True), "ge": ("range", c, inf, True, True),
                    "lt": ("range", -inf, c, True, False), "le": ("range", -inf, c, True, True)}[fn]
            out.append((int(n), cond))
    return out, bad


def _post_ret_check(post, sig, o):
    """(integ7, D165) The original's return against the block's `op(ret, c)` items: ("ok", value), a refutation
    (described), or "unread" (no return value of a known kind)."""
    items = [c for n, c in post if n == "ret"]
    if not items:
        return None
    rk = (sig or {}).get("ret")
    if rk in ("f32", "f64"):
        v = o.get("st0")
        if v is None:
            return "unread"
        if rk == "f32":
            v = struct.unpack("<f", struct.pack("<f", v))[0]
    elif rk == "i64":
        v = ((o.get("edx") or 0) & M32) << 32 | ((o.get("eax") or 0) & M32)
        v = v - (1 << 64) if v >> 63 else v
    elif rk in (None, "void", "struct", "ptr"):
        return "unread"
    else:
        v = (o.get("eax") or 0) & M32
        if rk in ("b8", "i8", "u8", "bool"):
            v &= 0xFF
        elif rk in ("i16", "u16"):
            v &= 0xFFFF
        elif not str(rk).startswith("u"):
            v = v - (1 << 32) if v & 0x80000000 else v
    for c in items:
        if not _pre_in(float(v), c):     # (a NaN is outside every range: refuted)
            return "ret = %r outside %r" % (v, c[1:])
    return ("ok", v)


def _post_check(post, sig, inp_o, o, read32):
    """(integ4, post) The first post item the original's return breaks, described, or None (or "unread" when a word
    can't be read). READ32(addr) -> the original's word after its run."""
    rk = (sig or {}).get("ret")
    pair = []
    eax = o.get("eax") or 0
    if not ((eax & 0xFF) if rk in ("b8", "i8", "u8", "bool") else (eax & M32)):
        return "zero"
    for n, cond in post:
        if n == "ret":
            continue        # (integ7, D165: checked by _post_ret_check)
        wi = _pre_arg_word(sig, n)
        if wi is None or wi >= len(inp_o["stack"]):
            return "unread"
        try:
            v = read32(inp_o["stack"][wi] & M32)
            b = []
            for x in cond[1:3]:
                if isinstance(x, tuple):
                    x = read32((inp_o["regs"].get("ecx", 0) + x[1]) & M32)
                    x = float(x - (1 << 32) if x & 0x80000000 else x)
                b.append(x)
        except Exception:   # noqa: BLE001
            return "unread"
        sv = v - (1 << 32) if v & 0x80000000 else v
        c = ("range", b[0], b[1], cond[3], cond[4])
        if not _pre_in(float(sv), c):
            return "*arg%d = %d outside %r" % (n, sv, c[1:])
        pair.append((n, sv, tuple(x for x in b if x not in (float("inf"), float("-inf")))))
    return ("ok", tuple(pair))


def _fuzzed_heap(a):
    """(integ1, strcase) A string the input's own memory holds (the same address on both sides): not the null page, the
    stack, the original's image or our object (a literal there has another address on the other side)."""
    return a >= NULL_HI and not STACK_LO <= a < STACK_HI and not IMAGE_LO <= a < IMAGE_HI and \
        not OURS <= a < OURS + OURS_SIZE and not _reserved(a)


def _nan_sign_only(a, b):
    """(round 19, nansign) Two float words that are NaNs with the same payload and opposite signs. MSVC 7.1 turns
    `x * -1.0f` into `fchs` (flips the sign of a NaN), clang keeps `fmul` by -1 (x87 returns the NaN operand
    unchanged): IEEE leaves the sign of an arithmetic NaN unspecified, so this is not a behaviour difference unless
    a NaN is produced, which the game does not rely on. Native mode only; the input is counted inconclusive."""
    if not NATIVE_MODE or (a & 0x7F800000) != 0x7F800000 or (a & 0x7FFFFF) == 0:
        return False
    if "nansign" not in EQUIV_OFF and (a ^ b) == 0x80000000:
        return True
    # (perf1, nanquiet) a signalling NaN the original copies as bits (`mov`) and the SSE build's code converts
    # (cvtss2sd/cvtsd2ss set the quiet bit, 0x00400000): the same NaN, quieted; the game never makes signalling NaNs
    if "nanquiet" not in EQUIV_OFF and (a ^ b) & 0x7FFFFFFF == 0x00400000 and (b & 0x7F800000) == 0x7F800000:
        return True
    # (tri2, nanquiet64) the same for the high word of a double NaN (`fld dword [x]; fstp qword [esp]` for `__isnan(x)`): the
    # emulated x87 load keeps a signalling float NaN signalling, cvtss2sd (and a real x87) quiets it, bit 0x00080000
    if "nanquiet64" not in EQUIV_OFF and (a & 0x7FF00000) == 0x7FF00000 and (a ^ b) & 0x7FFFFFFF == 0x00080000 \
            and (b & 0x00080000) != 0:
        return True
    return False


def _uninit_diff(d, vals):
    """(round 20, uninitmask) A difference that is the uninitialised word itself: ours holds the fill pattern, or the original
    holds a value it read from a frame word nothing wrote (`vals`)."""
    if re.search(r"(?:was|is) 0x5a5a5a5a, expected|unexpected write.*\(0x5a5a5a5a\)", d):
        return True
    m = re.search(r"expected (0x[0-9a-f]{8})", d)
    return bool(m) and int(m.group(1), 16) in vals


def _norm(v):
    if STACK_LO <= v < STACK_HI:
        return "stack"
    return v


def _fmt(v):
    return v if isinstance(v, str) else "0x%08x" % v


class Namer:
    """Describe addresses relative to the input's pointers (this+0x40, arg2+8, global 0x...)."""

    def __init__(self, inp, sig, prog):
        self.bases = []
        if sig and sig.get("this"):
            self.bases.append(("this", inp["regs"]["ecx"]))
        for i, w in enumerate(inp["own_args"]):
            if HEAP <= w < HEAP + HEAP_SIZE:
                self.bases.append(("arg%d" % i, w))
        self.prog = prog

    def __call__(self, a):
        best = None
        for n, b in self.bases:
            if 0 <= a - b < 0x2000 and (best is None or a - b < best[1]):
                best = (n, a - b)
        if best:
            return "%s+0x%x" % best
        if IMAGE_LO <= a < IMAGE_HI:
            return "global 0x%08x" % a
        return "0x%08x" % a


def _last_ret(calls, k, v):
    """The latest call before #k+1 that returned to v (its return address), or None."""
    for i in range(k - 1, -1, -1):
        if calls[i].get("ret_to") == v and not calls[i].get("tail"):
            return i
    return None


def _x87conv_hint(rc, upto=None):
    """(round 28, x87conv) ": call #k to X ..." for the first call (before #upto+1) whose float result our code treats
    otherwise than the original's code does (our declaration of its return type is wrong), or ""."""
    for k_, c_ in enumerate(rc[:upto] if upto is not None else rc):
        if c_.get("fret_view") is None or c_["fret_view"] == c_.get("float_ret"):
            continue
        if c_.get("float_ret"):
            return ("; call #%d to %s returns a float in st(0) (the original's code takes it), our code never pops it: "
                    "declare it to return float" % (k_ + 1, _fmt(c_["target"])))
        return ("; call #%d to %s returns nothing in st(0) (the original's code takes no float from it), our code pops "
                "one: declare it void (or the integer type it returns)" % (k_ + 1, _fmt(c_["target"])))
    return ""


def compare_runs(o, r, ret_kind, machine, namer, prog, max_report=4, esp_adjust=0, skip_saved=(), void_eax=False):
    """List of human-readable behaviour differences (empty = same)."""
    out = []
    _NAN_SIGN[0] = 0
    _NAN_EQ[0] = 0
    oc, rc = o["calls"], r["calls"]
    if r.get("cookie_bad") and not o.get("cookie_bad"):
        out.append("__security_check_cookie (before call #%d) doesn't get the cookie in ecx: it is __fastcall, "
                   "declare it `extern \"C\" void __fastcall __security_check_cookie(unsigned int)`" % r["cookie_bad"])
    if o["status"] != r["status"]:
        out.append("original %s but ours %s" % (o["status"], r["status"]))
    if r.get("x87_under") and not o.get("x87_under") and "x87conv" not in EQUIV_OFF:
        # (round 28, x87conv) ours read an empty x87 register (a stack fault on the hardware) where the original never does
        k_ = r["x87_under"][1]
        out.append("ours reads an empty x87 register at +0x%x%s%s" % (
            r["x87_under"][0], " (after call #%d to %s)" % (k_, _fmt(rc[k_ - 1]["target"])) if 0 < k_ <= len(rc) else "",
            _x87conv_hint(rc, k_)))
    o_ret = {c_["ret_to"] for c_ in oc if c_.get("ret_to") and not c_.get("tail")}
    r_ret = {c_["ret_to"] for c_ in rc if c_.get("ret_to") and not c_.get("tail")}
    for k in range(max(len(oc), len(rc))):
        if k >= len(oc):
            out.append("extra call #%d to %s (original makes %d calls)" % (k + 1, _fmt(rc[k]["target"]), len(oc)))
            break
        if k >= len(rc):
            out.append("missing call #%d to %s (ours makes %d calls)" % (k + 1, _fmt(oc[k]["target"]), len(rc)))
            break
        a, b = oc[k], rc[k]
        if a["target"] != b["target"]:
            out.append("call #%d went to %s instead of %s" % (k + 1, _fmt(b["target"]), _fmt(a["target"])))
            break
        if a.get("float_ret") != b.get("float_ret"):
            pass
        oa, ra = a["args"], b["args"]
        if len(oa) != len(ra) and NATIVE_MODE and "cdecl0" not in EQUIV_OFF and a.get("known") and not a.get("fuzzed_ptr") and \
                a["target"] in prog.funcs and prog.callee_stack_args(a["target"]) == 0 and \
                prog.callee_pop(a["target"]) == 0:
            # (round 19, cdecl0) a cdecl callee that reads no stack word (a stripped `printf`-style no-op, `ret`):
            # the words pushed to it are unobservable. The original's count is a guess when the cleanup is shared
            # with a later call; clang's is the declaration's (`...`). No words to compare.
            oa, ra = [], []
        if len(oa) != len(ra):
            out.append("call #%d to %s: %d argument words, expected %d" % (k + 1, _fmt(a["target"]), len(ra), len(oa)))
            break
        bad = False
        j = 0
        while j < len(oa):
            (ov, of), (rv, rf) = oa[j], ra[j]
            if ov != rv and "retaddr" not in EQUIV_OFF and ov in o_ret and rv in r_ret and \
                    _last_ret(oc, k, ov) == _last_ret(rc, k, rv) is not None:
                # (round 7) a stale word below the stack pointer that held the return address of the same
                # earlier call on each side (the padding of a struct passed by value): each image's own address
                j += 1
                continue
            if j in a.get("arg_unw", ()) and not a.get("conv") and "uninitarg" not in EQUIV_OFF:
                # (round 22, uninitarg) the original passes a word of its argument area that nothing wrote (the padding of a
                # by-value struct whose copy constructor fills 10 of its 16 bytes): an indeterminate value, the harness's
                # fill pattern, that no source can reproduce. Not compared
                j += 1
                continue
            w_ = min((a.get("argw") or [])[j:j + 1] + (b.get("argw") or [])[j:j + 1] + [32])
            if NATIVE_NARROW and w_ == 32:
                w_ = NATIVE_NARROW.get(a["target"], {}).get(j, 32)      # (round 19) the callee reads only its low bits
            if w_ < 32 and (ov ^ rv) & ((1 << w_) - 1) == 0:
                j += 1                  # only the low byte(s) were set on one side: the rest is garbage
                continue
            if _norm(ov) == _norm(rv):
                j += 1
                continue
            if _nan_sign_only(ov, rv):
                _NAN_SIGN[0] += 1
                j += 1
                continue
            if of == 4 and rf == 4 and _feq(*struct.unpack("<ff", struct.pack("<II", ov, rv))):
                j += 1
                continue
            if (of == 4 or rf == 4) and _feq(*struct.unpack("<ff", struct.pack("<II", ov, rv))) \
                    and not any(HEAP <= x < HEAP + HEAP_SIZE or OURS <= x < OURS + OURS_SIZE for x in (ov, rv)) \
                    and "argbit" not in EQUIV_OFF:
                # a float argument stored by fstp on one side and copied as a word on the other (`push ecx` of a
                # float local): a float, compared with the float tolerance, as documented for float arguments
                # (the x87 rounds the other side's value once more, or keeps 80 bits a step longer)
                j += 1
                continue
            if of == 8 and rf == 8 and j + 1 < len(oa):
                od = struct.unpack("<d", struct.pack("<II", ov, oa[j + 1][0]))[0]
                rd = struct.unpack("<d", struct.pack("<II", rv, ra[j + 1][0]))[0]
                if _feq(od, rd):
                    j += 2
                    continue
            out.append("call #%d to %s: argument %d is %s, expected %s" % (
                k + 1, _fmt(a["target"]), j + 1, _fmt(_norm(rv)), _fmt(_norm(ov))))
            bad = True
            break
        if bad:
            break
        xa, xb = a.get("x87args") or [], b.get("x87args") or []
        for j in range(min(len(xa), len(xb))):
            if not _feq(xa[j], xb[j]):
                out.append("call #%d to %s: x87 argument st(%d) is %s, expected %s" % (
                    k + 1, _fmt(a["target"]), j, "empty" if xb[j] is None else "%.7g" % xb[j],
                    "empty" if xa[j] is None else "%.7g" % xa[j]))
                bad = True
                break
        if bad:
            break
        if b.get("overflow"):
            loc, need, room, what = b["overflow"][0]
            out.append("call #%d to %s writes 0x%x bytes through %s (the original's local has room for them), "
                       "but ours has only 0x%x bytes there before %s: make the local as big as the callee's object"
                       % (k + 1, _fmt(a["target"]), need,
                          "argument %d" % (loc + 1) if isinstance(loc, int) else loc, room, what))
            break
        # contents of locals passed by pointer, matched by argument position
        for j, ((ov, _), (rv, _)) in enumerate(zip(oa, ra)):
            if ov in a.get("pointees", {}) and rv in b.get("pointees", {}):
                cap_ = _callee_ext(prog, a, j)
                if cap_ is None and NATIVE_MODE and b.get("in_body") and "natobj" not in EQUIV_OFF:
                    # (wine1, natobj) a callee whose reach is unknown (a function pointer: DumpConstants' D->writer(L, &x,
                    # 4, ud)): it can reach no further than the object ours passed, a C object of the size clang's
                    # debug information gives it. Past it lie other locals of each frame, laid out differently
                    cap_ = _native_obj_room(rv, b["regs"]["ebp"])
                d_ = _pointee_diff(a["pointees"][ov], b["pointees"][rv], cap=cap_)
                if d_ is not None:
                    path, off, rwv, owv = d_
                    out.append("call #%d to %s: the local passed as argument %d differs at %s+0x%x (%s, expected %s)" % (
                        k + 1, _fmt(a["target"]), j + 1, path, off, _desc(rwv), _desc(owv)))
                    bad = True
                    break
        if bad:
            break
        # (round 22, stackval) locals whose address the function stored into memory before this call
        for w0, osn in sorted((a.get("stored_locals") or {}).items()):
            rsn = (b.get("stored_locals") or {}).get(w0)
            if rsn is not None:
                d_ = _pointee_diff(osn, rsn)
                if d_ is not None:
                    out.append("call #%d to %s: the local whose address is stored at %s differs at %s+0x%x (%s, expected %s)" % (
                        k + 1, _fmt(a["target"]), namer(w0), d_[0], d_[1], _desc(d_[2]), _desc(d_[3])))
                    bad = True
                    break
        if bad:
            break
        # register inputs of the callee: this (ecx), fastcall/LTCG register arguments
        if a.get("conv"):
            continue              # a declared convention: registers were compared as arguments
        want = prog.reg_inputs(a["target"]) if a["target"] in prog.funcs and a.get("known") and not a.get("fuzzed_ptr") else None
        if want is None:
            want = {"ecx"} if a.get("via_object") and b.get("via_object") else set()
            if a.get("cdecl_site"):
                # (round 8, ccall) the original's caller released the call's pushed words right after it:
                # the target is cdecl, which doesn't take ecx (only the original's code is evidence here)
                want = set()
        bad_reg = None
        for reg in sorted(want):
            if _norm(a["regs"][reg]) != _norm(b["regs"][reg]):
                bad_reg = reg
                break
            ov, rv = a["regs"][reg], b["regs"][reg]
            if ov in a.get("pointees", {}) and rv in b.get("pointees", {}):
                d_ = _pointee_diff(a["pointees"][ov], b["pointees"][rv], cap=_callee_ext(prog, a, reg))
                if d_ is not None:
                    out.append("call #%d to %s: the local passed in %s differs at %s+0x%x" % (
                        k + 1, _fmt(a["target"]), reg, d_[0], d_[1]))
                    bad = True
                    break
        if bad:
            break
        if bad_reg:
            label = "this (ecx)" if bad_reg == "ecx" else bad_reg
            hint = ""
            if bad_reg != "ecx":
                hint = " (the callee reads %s on entry; if it takes register arguments, declare them: " \
                       "// equiv-conv: <callee> <locations, e.g. %s stack>)" % (
                           bad_reg, " ".join(sorted(want)))
            out.append("call #%d to %s: %s is %s, expected %s%s" % (
                k + 1, _fmt(a["target"]), label, _fmt(_norm(b["regs"][bad_reg])), _fmt(_norm(a["regs"][bad_reg])),
                hint))
            break
    nseg = min(len(o["segments"]), len(r["segments"]))
    if o["status"] != "ret" or r["status"] != "ret":
        nseg -= 1
    for s in range(max(0, nseg)):
        os_, rs = o["segments"][s], r["segments"][s]
        addrs = set(os_) | set(rs)
        if not addrs:
            continue
        diffs = []
        in_ret = NATIVE_MODE and NATIVE_SRET[1] and s < len(oc) and "nrvo" not in EQUIV_OFF
        for a in sorted(addrs):
            ov = os_[a] if a in os_ else machine.byte(a, s)
            rv = rs[a] if a in rs else machine.byte(a, s)
            if ov != rv and not (in_ret and NATIVE_SRET[0] <= a < NATIVE_SRET[1]):
                diffs.append(a)
        if not diffs:
            continue
        ofpu, rfpu = o["seg_fpu"][s], r["seg_fpu"][s]
        real = []
        done = set()
        for a in diffs:
            if a in done:
                continue
            ok = False
            for base in range(a - 7, a + 1):
                # (a float one side stores with fst and the other copies as a word: still a float)
                sz = ofpu.get(base) or rfpu.get(base)
                if sz and rfpu.get(base, sz) == sz and ofpu.get(base, sz) == sz and base <= a < base + sz:
                    fmt = "<f" if sz == 4 else "<d"
                    ob = bytes(os_.get(base + i, machine.byte(base + i, s)) for i in range(sz))
                    rb = bytes(rs.get(base + i, machine.byte(base + i, s)) for i in range(sz))
                    if _feq(struct.unpack(fmt, ob)[0], struct.unpack(fmt, rb)[0]):
                        ok = True
                        done.update(range(base, base + sz))
                    break
            if not ok:
                # a float rounded once more on one side (x87 precision, copied through a register): the same
                # normal float but for the last bit
                w0 = a & ~3
                ob4 = bytes(os_.get(w0 + i, machine.byte(w0 + i, s)) for i in range(4))
                rb4 = bytes(rs.get(w0 + i, machine.byte(w0 + i, s)) for i in range(4))
                ow4, rw4 = struct.unpack("<I", ob4)[0], struct.unpack("<I", rb4)[0]
                if NATIVE_DTOR and "dtorvptr" not in EQUIV_OFF and namer(w0) == "this+0x0" and \
                        ow4 in prog.vftables and (rw4 in prog.vftables or not any(w0 + i in rs for i in range(4))):
                    # (round 18, dtorvptr) a destructor's last store of the vptr (the base class's vftable): MSVC and
                    # the original write each base's, clang -O0 omits the store of a trivial `~Base() {}`. A destroyed
                    # object's vptr is not observable
                    done.update(range(w0, w0 + 4))
                    continue
                if _nan_sign_only(ow4, rw4):
                    done.update(range(w0, w0 + 4))
                    _NAN_SIGN[0] += 1
                    continue
                if NATIVE_MODE and "stackval" not in EQUIV_OFF:
                    # (round 22, stackval) both stored the address of one of their locals (at any alignment: a fuzzed
                    # object pointer): frames differ; what it points to is compared at the next call (`stored_locals`)
                    hit = None
                    for b0 in range(a - 3, a + 1):
                        if any(b0 + i in os_ for i in range(4)) and any(b0 + i in rs for i in range(4)):
                            o_ = struct.unpack("<I", bytes(os_.get(b0 + i, machine.byte(b0 + i, s)) for i in range(4)))[0]
                            r_ = struct.unpack("<I", bytes(rs.get(b0 + i, machine.byte(b0 + i, s)) for i in range(4)))[0]
                            if STACK_LO <= o_ < ENTRY_ESP and STACK_LO <= r_ < ENTRY_ESP:
                                hit = b0
                                break
                    if hit is not None:
                        done.update(range(hit, hit + 4))
                        continue
                if NATIVE_CTOR and "ctorvptr" not in EQUIV_OFF and s < len(oc) and namer(w0) == "this+0x0" and \
                        rw4 in prog.vftables and (ow4 in prog.vftables or not any(w0 + i in os_ for i in range(4))):
                    # (round 19, ctorvptr) a constructor whose base is built in the source by a comma expression
                    # (`Base((init(), *this))`): clang stores the base's vptr before evaluating the init call, MSVC
                    # and the original store each vptr after their base constructor. A later store of the class's
                    # own vftable (compared at the next segments and at the return) makes the object's final
                    # vptr the same; only the callee of that init call could see the earlier value
                    done.update(range(w0, w0 + 4))
                    continue
                if "ftolexact" in EQUIV_OFF and abs(ow4 - rw4) == 1 and 0x0C800000 <= (ow4 & 0x7FFFFFFF) < 0x72000000 and \
                        (ow4 ^ rw4) >> 23 == 0 and not (HEAP <= ow4 < HEAP + HEAP_SIZE or OURS <= ow4 < OURS + OURS_SIZE):
                    done.update(range(w0, w0 + 4))
                    continue
                real.append(a)
        if real:
            a = real[0]
            base = a & ~3
            ob = bytes(os_.get(base + i, machine.byte(base + i, s)) for i in range(4))
            rb = bytes(rs.get(base + i, machine.byte(base + i, s)) for i in range(4))
            where = "before call #%d" % (s + 1) if s < len(oc) else "before return"
            ow, rw = struct.unpack("<I", ob)[0], struct.unpack("<I", rb)[0]
            wrote_o, wrote_r = any(base + i in os_ for i in range(4)), any(base + i in rs for i in range(4))
            if wrote_o and not wrote_r:
                out.append("missing write to %s %s (expected %s)" % (namer(base), where, _desc(ow)))
            elif wrote_r and not wrote_o:
                out.append("unexpected write to %s %s (%s)" % (namer(base), where, _desc(rw)))
            else:
                out.append("write to %s %s was %s, expected %s" % (namer(base), where, _desc(rw), _desc(ow)))
            if len(real) > 4:
                out[-1] += " (+%d more bytes differ)" % (len(real) - 1)
            break
    if o.get("noreturn") != r.get("noreturn") and o["status"] == r["status"] == "ret" and not out:
        out.append("the original %s in a call that never returns, ours %s" % (
            "ends" if o.get("noreturn") else "doesn't end", "does" if r.get("noreturn") else "returns"))
    if o["status"] == "ret" and r["status"] == "ret" and not (o.get("noreturn") or r.get("noreturn")):
        if o["esp"] + esp_adjust != r["esp"]:
            out.append("stack pointer after return differs by %d (callee pop count)" % (r["esp"] - o["esp"] - esp_adjust))
        for reg in CALLEE_SAVED:
            if reg in skip_saved:
                continue
            if _norm(o["saved"][reg]) != _norm(r["saved"][reg]):
                out.append("%s not preserved the same way (%s vs %s)" % (reg, _fmt(_norm(r["saved"][reg])),
                                                                        _fmt(_norm(o["saved"][reg]))))
        if o.get("sret") is not None and r.get("sret") is not None:
            # (round 19, nrvo) the struct returned through the hidden pointer: the bytes the original wrote there
            for i_ in sorted(o["sret_w"]):
                if o["sret"][i_] != r["sret"][i_]:
                    w_ = i_ & ~3
                    ow_, rw_ = struct.unpack_from("<I", o["sret"], w_)[0], struct.unpack_from("<I", r["sret"], w_)[0]
                    if _nan_sign_only(ow_, rw_):
                        _NAN_SIGN[0] += 1
                    else:
                        out.append("the returned struct differs at +0x%x (%s, expected %s)" % (w_, _desc(rw_), _desc(ow_)))
                        break
        rk = ret_kind
        if "ftolexact" not in EQUIV_OFF and o.get("fpcw") is not None and o["fpcw"] != r.get("fpcw"):
            out.append("x87 control word at return 0x%04x, expected 0x%04x" % (r.get("fpcw") or 0, o["fpcw"]))
        if rk in ("f32", "f64"):
            if o["fdepth"] != r["fdepth"]:
                out.append("x87 stack depth at return %d, expected %d%s" % (r["fdepth"], o["fdepth"], _x87conv_hint(rc)))
            elif not _feq(o["st0"], r["st0"]):
                note = ""
                try:
                    if NATIVE_MODE and rk == "f32" and r["st0"] == struct.unpack("<f", struct.pack("<f", o["st0"]))[0]:
                        note = " (unrounded-return class: the original leaves st(0) unrounded for its caller, clang rounds a float return to 24 bits)"
                except (OverflowError, struct.error, TypeError):
                    pass
                out.append("returned %r, expected %r%s" % (r["st0"], o["st0"], note))
            elif "ftolexact" not in EQUIV_OFF and o.get("st0raw") is not None and o["st0raw"] != r.get("st0raw") \
                    and not math.isnan(o["st0"] or 0.0):
                out.append("returned st(0) %s, expected %s (same double, different 80-bit register: precision)" % (
                    "0x%x:%x" % tuple(reversed(r["st0raw"])), "0x%x:%x" % tuple(reversed(o["st0raw"]))))
        else:
            if o["fdepth"] != r["fdepth"]:
                out.append("x87 stack depth at return %d, expected %d%s" % (r["fdepth"], o["fdepth"], _x87conv_hint(rc)))
            mask = {"i8": 0xFF, "b8": 0xFF, "i16": 0xFFFF}.get(rk, M32)
            if o.get("eax_fnstsw") is not None:
                mask &= (1 << o["eax_fnstsw"]) - 1      # (status-word bytes of the original's eax: not compared)
            ri_ = prog.reg_inputs(o["entry"]) if rk is None and o.get("entry") else None
            if rk is None and o.get("eax_untouched") and "noeaxret" not in EQUIV_OFF and ri_ is not None and "eax" not in ri_:
                # (round 22, noeaxret) the return type is unknown (a C name nobody calls directly), and the original's run
                # neither wrote eax nor reads it as an argument: what it leaves in eax is its caller's, not a result
                pass
            elif rk != "void":
                ov, rv = _norm(o["eax"] & mask), _norm(r["eax"] & mask)
                if NATIVE_MODE and rk == "b8" and "natbool" not in EQUIV_OFF and ov and rv:
                    ov = rv = 1          # (round 18, natbool) a bool: clang returns 0/1, the original's flag bits (0x41)
                if ov != rv:
                    out.append("returned %s, expected %s%s" % (_fmt(rv), _fmt(ov),
                                                              "" if rk else " (return type unknown)"))
                if rk == "i64" and o["edx"] != r["edx"]:
                    out.append("returned high word %s, expected %s" % (_fmt(r["edx"]), _fmt(o["edx"])))
            elif void_eax and o.get("eax_defined"):
                m_ = (1 << o["eax_defined"]) - 1
                ov, rv = _norm(o["eax"] & m_), _norm(r["eax"] & m_)
                if ov != rv:
                    out.append("left %s in eax, expected %s: ours is void, but the original returns a value there "
                               "and it is called through a vtable or pointer, so callers may use it (declare "
                               "the return type)" % (_fmt(rv), _fmt(ov)))
    if r.get("abi_mismatch") and (out or ("argcall" not in EQUIV_OFF and r["abi_mismatch"][3])):
        # Our declaration pops differently from the real callee. Two such declarations can cancel out (a
        # push folded around a call: byte-identical code does this, `v44(t)->setFont()` for `v44()->setFont(t)`):
        # the stack words then belong to the wrong call. (round 15, argcall) That is a difference of its own: the
        # words each call takes are its callee's `ret N`, whatever the bytes (natively, the other call gets them).
        # Not for a callee that leaves its words to the caller (a plain `ret`: `this` in ecx with caller-popped
        # arguments can't be declared in C++).
        k_, t_, dpop_, real_ = r["abi_mismatch"]
        if out:
            out.insert(0, "call #%d to %s: our declaration has the callee pop %d bytes of arguments, but it really pops "
                       "%d (%s), so our stack is off by %d after it. Declare its real convention, or use "
                       "// equiv-conv if MSVC can't express it" % (
                           k_ + 1, _fmt(t_), dpop_, real_, "a plain ret: the caller pops" if real_ == 0 else
                           "ret %d" % real_, dpop_ - real_))
        else:
            out.append("call #%d to %s: our declaration passes it %d bytes of stack arguments, but it takes %d (%s): "
                       "the other %d bytes belong to another call (chained calls `X(a)->M()` for `X()->M(a)` give the "
                       "same bytes). Declare the words on the call that takes them" % (
                           k_ + 1, _fmt(t_), dpop_, real_, "a plain ret: the caller pops" if real_ == 0 else
                           "ret %d" % real_, abs(dpop_ - real_)))
    if r.get("vcall_mismatch") and not out:
        k_, dpop_, real_ = r["vcall_mismatch"]
        out.append("call #%d (indirect): our code passes it %d bytes of stack arguments, but the original's call "
                   "takes %d: the other %d bytes belong to another call (a virtual declared with extra words that "
                   "the next call passes again gives the same bytes; natively the callee pops only its own). "
                   "Declare the words on the call that takes them" % (k_ + 1, dpop_, real_, dpop_ - real_))
    if not out and _NAN_EQ[0]:
        r["nan_eq"] = _NAN_EQ[0]        # (integ1, measure only: no verdict changes)
    if not out and _NAN_SIGN[0]:
        r["nan_sign"] = True
    return out[:max_report]


_ICALL_MODEL = {}


VCLASS_PINS = {}            # (integ9, D177) this run's {original indirect call address: bytes its callee pops}


def vclass_pop(prog, entry, line):
    """(integ9, D177) `// vclass: +0xOFF CLASS EVIDENCE`: the object of the original's indirect call at ENTRY+OFF
    (`call [reg+disp]`) is a CLASS (its RTTI name) or derives from it; EVIDENCE says why (reviewed, as pre-callers).
    Checked against the XBE: every class whose RTTI lists CLASS as a non-virtual base (and CLASS itself) has a vftable
    at CLASS's subobject offset, and the function in its slot disp/4 pops the same N bytes on every `ret` (a slot whose
    function never returns, _purecall, is no object's); N must be one of the pops the original's own stack model allows
    there. Returns ((call address, N, [vftables read]), None) or (None, why)."""
    m = re.match(r"^\+0x([0-9a-fA-F]+)\s+(\.\?A[UV]\S+@@)\s+(\S.*)$", line)
    if not m:
        return None, "not `+0xOFF .?AVClass@ns@@ evidence`"
    at = entry + int(m.group(1), 16)
    cls = m.group(2)
    # (rev5) a floor under the reviewed evidence: it cites at least one address (0xADDR or FUN_ADDR), and every one is a
    # function start or a vftable of the XBE (a citation never points nowhere)
    cites = {int(x, 16) for x in re.findall(r"(?:\b0x|\bFUN_)([0-9a-fA-F]{6,8})\b", m.group(3))}
    if not cites:
        return None, "the evidence cites no address (0xADDR / FUN_ADDR of the writers or constructors it rests on)"
    bad_ = sorted(a for a in cites if a not in prog.funcs and a not in prog.vftables)
    if bad_:
        return None, "the evidence cites %s, neither a function nor a vftable" % ", ".join("0x%08x" % a for a in bad_)
    if at not in {entry + o for o in range(prog.funcs[entry][0])}:
        return None, "+0x%s is outside the function" % m.group(1)
    ins = next(prog.md.disasm(prog.read(at, 16), at), None) if hasattr(prog, "md") else None
    if ins is None:
        md_ = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        md_.detail = True
        ins = next(md_.disasm(prog.read(at, 16), at), None)
    if ins is None or ins.mnemonic != "call":
        return None, "0x%08x is not an indirect call through a register (%s)" % (
            at, ins and "%s %s" % (ins.mnemonic, ins.op_str))
    mm = re.match(r"^dword ptr \[(e[a-ds][xip]|e[sd]i)(?: \+ (0x[0-9a-f]+|\d+))?\]$", ins.op_str)
    if not mm:
        return None, "0x%08x: `%s %s` is not `call [reg+disp]`" % (at, ins.mnemonic, ins.op_str)
    disp = int(mm.group(2), 0) if mm.group(2) else 0
    if cls not in prog.rtti:
        return None, "%s is not a class of the XBE's RTTI" % cls
    pops, vts = set(), []
    for name, c in sorted(prog.rtti.items()):
        if name == cls:
            off = 0
        else:
            b = [x for x in c.get("bases") or () if x.get("name") == cls]
            if not b:
                continue
            if any(x.get("pdisp", -1) != -1 for x in b) or len({x.get("mdisp") for x in b}) != 1:
                return None, "%s reaches %s through a virtual or repeated base" % (name, cls)
            off = b[0]["mdisp"]
        vt = [v for v in c.get("vtables") or () if v.get("offset") == off]
        if len(vt) != 1:
            return None, "%s has %d vftables at %s's offset %d" % (name, len(vt), cls, off)
        sl = vt[0].get("slots") or []
        if disp % 4 or disp // 4 >= len(sl):
            return None, "%s's vftable 0x%08x has no slot at +0x%x" % (name, vt[0]["address"], disp)
        f = sl[disp // 4]
        if prog.noreturn(f) or _is_purecall(prog, f):
            continue        # (_purecall: an abstract class's slot no object has at run time)
        p_ = _ret_pops(prog, f, slots=sl)
        if p_ is None:
            return None, "the pop of %s's slot %d (0x%08x) is unknown" % (name, disp // 4, f)
        pops.add(p_)
        vts.append("0x%08x" % vt[0]["address"])
    if len(pops) != 1:
        return None, "the slot's functions pop %s" % (sorted(pops) or "nothing (no class has a callable slot)")
    n = pops.pop()
    feas = _static_icall_pops(entry).get(at)
    if feas is not None and n not in feas:
        return None, "the original's stack model allows pops %s at 0x%08x, not %d" % (sorted(feas), at, n)
    return (at, n, vts), None


def _is_purecall(prog, f):
    """(integ9, D177) The CRT's _purecall: an optional handler call through a global, then `push 0x19` (_RT_PURECALL,
    R6025) and a call of the runtime-error exit (`mov eax, [g]; test eax, eax; je; call eax; push 0x19; call X`)."""
    try:
        b = prog.read(f, 0x12)
    except Exception:   # noqa: BLE001
        return False
    return b[0] == 0xA1 and b[5:9] == bytes.fromhex("85c07402") and b[9:11] == bytes.fromhex("ffd0") and \
        b[11:14] == bytes.fromhex("6a19e8")


def _self_vjump(prog, f):
    """(integ9, D177) The vftable displacement D when function F ends in a tail jump through its own object's vftable:
    `mov R, [ecx]; ...; jmp [R+D]` with ecx never written in F and no ret or other exit (0x0031e840,
    pddiBaseContext::vfunc_16). Else None."""
    if f not in prog.funcs:
        return None
    md_ = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md_.detail = True
    ins = list(md_.disasm(prog.read(f, prog.funcs[f][0]), f))
    if not ins or sum(1 for i in ins if i.mnemonic == "jmp" or i.mnemonic.startswith(("ret", "j", "call"))) != 1:
        return None
    last = ins[-1]
    m = re.match(r"^dword ptr \[(e[a-d]x|e[sd]i) \+ (0x[0-9a-f]+)\]$", last.op_str) if last.mnemonic == "jmp" else None
    if not m:
        return None
    reg = m.group(1)
    loads = [i for i in ins[:-1] if i.mnemonic == "mov" and i.op_str == "%s, dword ptr [ecx]" % reg]
    if len(loads) != 1:
        return None
    k = ins.index(loads[0])
    for i in ins:
        _r, w_ = i.regs_access()
        if any(i.reg_name(x) == "ecx" for x in w_):
            return None
        if ins.index(i) > k and i is not last and any(i.reg_name(x) == reg for x in w_):
            return None
    return int(m.group(2), 16)


def _ret_pops(prog, f, depth=0, slots=None):
    """(integ9, D177) The bytes function F pops when every `ret` of it pops the same (a tail-only function: its tail
    callee's; with SLOTS, F's object's vftable, a tail jump through that same vftable: that slot's), else None."""
    if slots is not None and depth < 4:
        d_ = _self_vjump(prog, f)
        if d_ is not None:
            if d_ % 4 or d_ // 4 >= len(slots):
                return None
            return _ret_pops(prog, slots[d_ // 4], depth + 1, slots)
    body = (f, f + prog.funcs[f][0]) if f in prog.funcs else None
    view = CodeView(prog.read, f, body, prog)
    try:
        view.build(limit=4000)
    except Exception:   # noqa: BLE001
        return None
    rets = {i.ret_imm for i in view.insns.values() if i.kind == "ret"}
    if len(rets) == 1:
        return rets.pop()
    if not rets and depth < 4:
        ts = {i.target for i in view.insns.values() if i.kind == "jmp" and i.target is not None and
              not view.internal_target(i.target)}
        ps = {_ret_pops(prog, t, depth + 1) for t in ts}
        if len(ps) == 1:
            return ps.pop()
    return None


# (integ10, D181; rev5) Game callees the stub runs as their documented behaviour, keyed by address and guarded by the
# SHA-1 of the XBE's bytes there (a different function at the address is never modelled). FUN_000964a0 (47 B, matched in
# CUnlockablesManager.cpp): `r = _vsnprintf(buf, n, fmt, va); if (n > 0 && r == -1) buf[n - 1] = 0; return r`.
SNPRINTF_MODELS = {0x000964a0: "887ade6770b14024e9e63640a2d342a2193ee19a"}


def _fmt_msvc(fmt, word, cstr):
    """(integ10, D181) The bytes MSVC's printf family writes for FMT (bytes, without its NUL), reading the variable
    arguments in order through WORD() (the next 32-bit word) and CSTR(address, limit or None) (a string's bytes): %d %i
    %u %x %X %c %s %% with the flags - + space # 0, a width and a precision (digits or *), and the size prefixes h / l.
    None for anything else (a float, %p, %n, %o, I64, a wide string): the caller then keeps the generic stub."""
    out = bytearray()
    i, n = 0, len(fmt)
    while i < n:
        c = fmt[i]
        if c != 0x25:
            out.append(c)
            i += 1
            continue
        i += 1
        if i >= n:
            return None
        flags = set()
        while i < n and chr(fmt[i]) in "-+ #0":
            flags.add(chr(fmt[i]))
            i += 1
        width = None
        if i < n and fmt[i] == 0x2a:
            w_ = word()
            w_ = w_ - (1 << 32) if w_ & 0x80000000 else w_
            if w_ < 0:
                flags.add("-")
                w_ = -w_
            width = w_
            i += 1
        else:
            d_ = b""
            while i < n and 0x30 <= fmt[i] <= 0x39:
                d_ += fmt[i:i + 1]
                i += 1
            width = int(d_) if d_ else None
        prec = None
        if i < n and fmt[i] == 0x2e:
            i += 1
            if i < n and fmt[i] == 0x2a:
                p_ = word()
                p_ = p_ - (1 << 32) if p_ & 0x80000000 else p_
                prec = p_ if p_ >= 0 else None
                i += 1
            else:
                d_ = b""
                while i < n and 0x30 <= fmt[i] <= 0x39:
                    d_ += fmt[i:i + 1]
                    i += 1
                prec = int(d_) if d_ else 0
        if width is not None and width > 1 << 16 or prec is not None and prec > 1 << 16:
            return None
        size = None
        if i < n and chr(fmt[i]) in "hl":
            size = chr(fmt[i])
            i += 1
        if i >= n:
            return None
        conv = chr(fmt[i])
        i += 1
        if conv == "%":
            out.append(0x25)
            continue
        if conv in "di":
            v = word()
            if size == "h":
                v = (v & 0xFFFF) - (0x10000 if v & 0x8000 else 0)
            else:
                v = v - (1 << 32) if v & 0x80000000 else v
            body = b"" if prec == 0 and v == 0 else str(abs(v)).encode()
            if prec is not None:
                body = body.rjust(prec, b"0")
            sign = b"-" if v < 0 else (b"+" if "+" in flags else (b" " if " " in flags else b""))
            pre = sign
        elif conv in "uxX":
            v = word()
            if size == "h":
                v &= 0xFFFF
            body = b"" if prec == 0 and v == 0 else (str(v) if conv == "u" else "%x" % v if conv == "x" else "%X" % v).encode()
            if prec is not None:
                body = body.rjust(prec, b"0")
            pre = (b"0x" if conv == "x" else b"0X") if "#" in flags and conv != "u" and v else b""
        elif conv in "cs" and size == "l":
            return None         # (MSVC: a wide character or string)
        elif conv == "c":
            body, pre = bytes([word() & 0xFF]), b""
        elif conv == "s":
            a = word()
            body = cstr(a, prec) if a else b"(null)"[:prec if prec is not None else 6]
            if body is None:
                return None
            pre = b""
        else:
            return None
        pad = max(0, (width or 0) - len(pre) - len(body))
        if "-" in flags:
            out += pre + body + b" " * pad
        elif "0" in flags and prec is None and conv in "diuxX":
            out += pre + b"0" * pad + body
        else:
            out += b" " * pad + pre + body
        if len(out) > 1 << 16:
            return None
    return bytes(out)


def _snprintf_effect(text, n):
    """(integ10, D181) What FUN_000964a0 leaves for an output TEXT and a size N (signed): (bytes written at buf, its
    return). MSVC's _vsnprintf: len < n: the text and its NUL, len; len == n: n bytes and no NUL, n; len > n: n bytes, -1,
    and the wrapper writes a NUL at n - 1. n <= 0 writes nothing (the wrapper's `jle`): 0 for an empty text, else -1."""
    if n <= 0:
        return b"", 0 if not text and n == 0 else M32
    if len(text) < n:
        return text + b"\0", len(text)
    if len(text) == n:
        return text, n
    return text[:n - 1] + b"\0", M32


def _icall_slot(insn, view=None):
    """(integ10, D177; rev5) The slot of an indirect call through an object: the displacement of `call [reg+disp]`, or
    of the load that set the register of `call reg` (clang's -O0 code: `mov eax, [ecx+0x3c]; call eax`, found going
    back through the straight-line code before the call, the first instruction that writes the register deciding).
    None for a direct call, a call through an absolute pointer, an indexed operand, or a register set otherwise."""
    if insn.target is not None:
        return None
    m = insn.mem
    if m is not None:
        if m[1] in (None, "esp", "ebp") or m[2] is not None:
            return None
        return m[4]
    reg = insn.op_str.strip()
    if view is None or reg not in ("eax", "ebx", "ecx", "edx", "esi", "edi"):
        return None
    a = insn.addr
    for _ in range(24):
        j = None
        for back in range(1, 16):
            c_ = view.insns.get(a - back) or view.decode(a - back)
            if c_ is not None and c_.addr + c_.size == a and (a - back) in view.insns:
                j = c_
                break
        if j is None or j.kind in ("call", "ret", "jmp", "jcc") or j.mnemonic.startswith("j"):
            return None
        ops = j.op_str.split(",")
        if ops and ops[0].strip() == reg and j.mnemonic not in ("push", "cmp", "test"):
            jm = j.mem
            if j.mnemonic == "mov" and jm is not None and jm[1] not in (None, "esp", "ebp") and jm[2] is None and \
                    len(ops) == 2 and "ptr" in ops[1]:
                return jm[4]
            return None
        if (j.mnemonic == "xchg" and reg in j.op_str) or (reg in ("eax", "edx") and (j.mnemonic in (
                "cdq", "mul", "div", "idiv") or (j.mnemonic == "imul" and len(ops) == 1) or j.mnemonic.startswith(
                ("lods", "rep")) or j.mnemonic == "in")):
            return None     # (writes the register implicitly)
        a = j.addr
    return None


def _pair_icall(o_calls, r_calls, k):
    """(integ10, D177; rev5) Our call that stands for the original's k-th call, an indirect one: the n-th indirect call
    through the same slot (displacement) on each side, n counted from the start of each run. Calls of other kinds (a
    direct strcmp clang emits where MSVC inlined it, 0x000b0a50) shift raw call indices, never this pairing. None when
    the original's call is no slot call or our run has no n-th call through that slot (then no split is taken)."""
    if k >= len(o_calls):
        return None
    s_ = o_calls[k].get("islot")
    if s_ is None:
        return None
    n_ = sum(1 for c_ in o_calls[:k] if c_.get("islot") == s_)
    for j_, c_ in enumerate(r_calls):
        if c_.get("islot") == s_:
            if n_ == 0:
                return j_
            n_ -= 1
    return None


def _split_pinned(prog, calls, k, taken, pending):
    """(integ3 chk3, splitpin; rev5) After a vsplit/msplit re-run in which the k-th call took TAKEN bytes of the PENDING
    words pushed for it: the first later call whose stack arguments include a word it left is a direct call of a
    function of the image (its arity fixed by its own code), not another indirect call."""
    if k >= len(calls) or calls[k].get("esp") is None:
        return False
    if calls[k].get("at") in VCLASS_PINS and "vclass" not in EQUIV_OFF:
        # (integ9, D177) class evidence fixes this call's pop: the split is the original's when it takes exactly that
        return VCLASS_PINS[calls[k]["at"]] == taken
    e0 = calls[k]["esp"]
    left = set(range(e0 + taken, e0 + 4 * pending, 4))
    for c in calls[k + 1:]:
        if c.get("tail") or c.get("esp") is None:
            return False
        rng = set(range(c["esp"], c["esp"] + 4 * len(c.get("args") or ())))
        if left & rng:
            return bool(c.get("known")) and not c.get("fuzzed_ptr") and c.get("target") in prog.funcs
    return False


def _static_icall_pops(entry):
    """(crash2, vstatic) {original indirect call address: feasible pops} of the original function at ENTRY, from
    tools/vcall_scan.py's stack-depth model ({} when it can't resolve the function or the XBE isn't there)."""
    if entry is None:
        return {}
    key_ = (entry, "hoist" in EQUIV_OFF)     # (integ3: the model reads the switch: a regress case may set it)
    if key_ not in _ICALL_MODEL:
        res = {}
        try:
            import vcall_scan
            if "orig" not in _ICALL_MODEL:
                _ICALL_MODEL["orig"] = vcall_scan.Original()
            o = _ICALL_MODEL["orig"]
            if entry in o.funcs:
                for a, _, feas in o.model(entry) or []:
                    if feas:
                        res[a] = set(feas)
        except Exception:
            res = {}
        _ICALL_MODEL[key_] = res
    return _ICALL_MODEL[key_]


def _callee_ext(prog, call, loc):
    """(round 22, calleext) How many bytes the real callee of a call can reach through argument `loc` (a stack argument
    index or a register): Program.callee_reads over the original's callee, or None (unknown: compare as before)."""
    if "calleext" in EQUIV_OFF or not call.get("known") or call.get("fuzzed_ptr") or call.get("conv") or call["target"] not in prog.funcs:
        return None
    cr = prog.callee_reads(call["target"])
    if cr is None:
        return None
    if loc not in cr[0]:
        return 0
    e = cr[0][loc]
    if e is not None and "rdcap" not in EQUIV_OFF:
        # (round 25, nf5, rdcap) the bytes the callee can READ through the pointer: a pointer it only writes through (an out
        # parameter: `FUN_001d69f0(&w)` copies a vector into *w) passes the local's earlier contents (stale stack of the
        # original's frame, or the fill pattern in ours) to nothing that looks at them. The writes are compared after the call.
        rdm = prog.callee_rd(call["target"])
        if rdm is not None:
            return min(e, rdm.get(loc, 0))
    return e


def _native_obj_room(v, ebp):
    """(wine1, natobj) Bytes from v to the end of the frame variable of clang's function under test that holds it
    (_native_frame_vars; ebp: the frame base at the call), or None."""
    vars_ = _native_frame_vars()
    if not vars_:
        return None
    off = ((v - ebp + 0x80000000) & M32) - 0x80000000
    for vo, sz in vars_:
        if vo <= off < vo + sz:
            return vo + sz - off
    return None


def _pointee_diff(o, r, path="", cap=None):
    """(path, offset, ours, expected) of the first difference between two pointee snapshots, or None.

    (round 22, calleext) cap: the bytes the callee can reach through the pointer (Program.callee_reads); bytes past
    it are neighbouring locals of the original's frame that no code behind the call reads: not compared.

    The original decides: as many bytes as it filled in (or the declared size), and only bytes it wrote;
    ours initialising more than the original isn't a difference. Locals that a compared word points to
    (another local of the same frame) are compared too."""
    (ob, ofp, ow, oe, onest), (rb, rfp, rw, re_, rnest) = o[:5], r[:5]
    osz = o[5] if len(o) > 5 else 0
    # a word that points into the stack on both sides is a pointer to a local: frames differ, so the value
    # does (what it points to is compared below)
    ob, rb = bytearray(ob), bytearray(rb)
    for i in range(0, min(oe, len(ob), len(rb)) - 3, 4):
        ow_ = struct.unpack_from("<I", ob, i)[0]
        if (STACK_LO <= ow_ < STACK_HI and STACK_LO <= struct.unpack_from("<I", rb, i)[0] < STACK_HI) \
                or ow_ == STACK_FILL:
            # (STACK_FILL: the original copied an uninitialised stack word; garbage on both sides)
            ob[i:i + 4] = rb[i:i + 4] = b"\0\0\0\0"
    ob, rb = bytes(ob), bytes(rb)
    # past the first ARRAY_WINDOW bytes (an array behind a scalar pointer), only bytes both sides wrote: a
    # neighbouring local in the original's frame may be somewhere else (or nothing) in ours
    written = {i for i in ow if i < ARRAY_WINDOW or i in rw}
    if NATIVE_MODE and osz and "natwin" not in EQUIV_OFF:
        # (round 18, natwin) a scalar pointee (`char*`, `int*`): the bytes behind its declared size are whatever
        # neighbouring locals the original's frame holds there (clang lays locals out in another order); compared
        # only where both runs wrote them (an array the function fills is written by both)
        written = {i for i in ow if i < osz or i in rw}
    if cap is not None:
        oe = min(oe, cap)
    off = _first_diff(ob[:oe], rb[:oe], ofp, rfp, written)
    if off is not None:
        w = lambda b: struct.unpack_from("<I", b.ljust(off + 4, b"\0"), off & ~3)[0]
        return ("(in " + path.rstrip(", ") + ") ") if path else "", off, w(rb), w(ob)
    for noff, sub in sorted(onest.items()):
        if cap is not None and noff + 4 > cap:
            continue                # (the callee can't read that pointer word)
        if noff in rnest:
            d = _pointee_diff(sub, rnest[noff], path + "the local its +0x%x points to, " % noff)
            if d is not None:
                return d
    return None


def _first_diff(ob, rb, ofp, rfp, written=None):
    """First differing byte offset of two pointee snapshots (x87 stores compare with tolerance), or None.

    Only bytes the function wrote (in either run) count: an uninitialised out-parameter is garbage."""
    n = min(len(ob), len(rb))
    skip = set()
    for off, sz in ofp.items():
        if rfp.get(off) == sz and off + sz <= n:
            fmt = "<f" if sz == 4 else "<d"
            if _feq(struct.unpack_from(fmt, ob, off)[0], struct.unpack_from(fmt, rb, off)[0]):
                skip.update(range(off, off + sz))
    if NATIVE_MODE and "nansign" not in EQUIV_OFF:
        for off in range(0, n - 3, 4):
            wo_, wr_ = struct.unpack_from("<I", ob, off)[0], struct.unpack_from("<I", rb, off)[0]
            if _nan_sign_only(wo_, wr_) and (written is None or off in written):
                skip.update(range(off, off + 4))
                _NAN_SIGN[0] += 1
    for i in range(n):
        if ob[i] != rb[i] and i not in skip and (written is None or i in written):
            return i
    return None


def _desc(v):
    f = struct.unpack("<f", struct.pack("<I", v))[0]
    s = "0x%x" % v
    if v and 1e-6 < abs(f) < 1e9 and v not in range(HEAP, HEAP + HEAP_SIZE):
        s += " (%gf)" % f
    return s


_TC = {}


def _callee_is_thiscall(prog, target):
    if target not in _TC:
        name = prog.funcs.get(target, (0, ""))[1]
        _TC[target] = "::" in name and not name.startswith("FUN_")
    return _TC[target]


_SELF_FLAGS = {"je": 1, "jz": 1, "jne": 0, "jnz": 0, "jb": 0, "jc": 0, "jnae": 0, "jae": 1, "jnb": 1, "jnc": 1,
               "jbe": 1, "jna": 1, "ja": 0, "jnbe": 0, "jl": 0, "jnge": 0, "jge": 1, "jnl": 1, "jle": 1, "jng": 1,
               "jg": 0, "jnle": 0, "js": 0, "jns": 1, "jp": 1, "jpe": 1, "jnp": 0, "jpo": 0, "jo": 0, "jno": 1}


def infeasible_edges(view):
    """Branch sides that can't be taken: a jcc right after `cmp r, r` / `sub r, r` / `xor r, r` (a compiler
    artefact, `cmp eax, eax; je` after a loop), when nothing else jumps to the jcc. The flags are fixed (ZF=1,
    CF=SF=OF=0), so one side is dead; it isn't counted as uncovered."""
    cache = view.__dict__.get("_infeasible")
    if cache is not None:
        return cache
    out = set()
    if "selfcmp" not in EQUIV_OFF:
        prev = {a + i.size: a for a, i in view.insns.items()}
        targets = {i.target for i in view.insns.values() if i.target is not None} | \
            {t for tg in view.tables.values() for t in tg}
        for j in view.jcc:
            i = view.insns[j]
            p = view.insns.get(prev.get(j))
            if p is None or j in targets or i.mnemonic not in _SELF_FLAGS:
                continue
            if p.mnemonic in ("cmp", "sub", "xor") and len(p.ops) == 2 and p.ops[0][0] == "reg" and p.ops[0] == p.ops[1]:
                taken = _SELF_FLAGS[i.mnemonic]
                out.add((j, j + i.size) if taken else (j, i.target))
    if "leanull" not in EQUIV_OFF:
        out |= _lea_null_edges(view)
    if "leaflow" not in EQUIV_OFF:
        out |= _lea_null_flow(view)
    if "wrapcmp" not in EQUIV_OFF:
        out |= _wrap_edges(view)
    if "constflags" not in EQUIV_OFF:
        out |= _const_flag_edges(view)
    out |= getattr(view, "declared_dead", set())
    if out and "unreach" not in EQUIV_OFF:
        # (round 7) code reachable only through a dead side is dead too: all its branch sides, setcc
        # outcomes and switch cases
        seen, work = set(), [view.entry]
        while work:
            a = work.pop()
            while a in view.insns and a not in seen:
                seen.add(a)
                i = view.insns[a]
                nxt = a + i.size
                if i.kind in ("ret", "stop"):
                    break
                if i.kind == "jcc":
                    if i.target in view.insns and (a, i.target) not in out:
                        work.append(i.target)
                    if (a, nxt) in out:
                        break
                elif i.kind == "jmp":
                    if i.target in view.insns:
                        work.append(i.target)
                    work.extend(t for t in view.tables.get(a, ()) if t in view.insns)
                    break
                a = nxt
        for j in view.jcc:
            if j not in seen:
                i = view.insns[j]
                out |= {(j, i.target), (j, j + i.size)}
        for j in view.setcc:
            if j not in seen:
                out |= {(j, "set0"), (j, "set1")}
        for j, tg in view.tables.items():
            if j not in seen:
                out |= {(j, t) for t in tg}
    view._infeasible = out
    return out


_FLAGS_KEPT = ("mov", "lea", "push", "movzx", "movsx", "nop", "fld", "fst", "fstp", "fild", "fxch")


def _lea_null_edges(view):
    """(round 7) `lea ecx, [esi + 4]; ...; test ecx, ecx; je L`: the null check of `&this->member` (a source
    `if (&tag)`, or a base-class conversion). Zero only when esi is -4, never a pointer (esi is used as a
    memory base in the function). The zero side is dead, as directed inputs already never plant an address
    that wraps around. Straight-line code only: nothing else jumps between the lea and the jcc."""
    out = set()
    prev = {a + i.size: a for a, i in view.insns.items()}
    targets = {i.target for i in view.insns.values() if i.target is not None} | \
        {t for tg in view.tables.values() for t in tg}
    bases = {i.mem[1] for i in view.insns.values() if i.mem is not None and i.mnemonic != "lea" and i.mem[1]}
    for j in view.jcc:
        i = view.insns[j]
        if i.mnemonic not in ("je", "jz", "jne", "jnz") or j in targets:
            continue
        a, reg, ok = prev.get(j), None, False
        for _ in range(12):
            p = view.insns.get(a)
            if p is None or p.kind != "other":
                break
            if reg is None:
                if p.mnemonic in _FLAGS_KEPT:
                    if a in targets:
                        break
                    a = prev.get(a)
                    continue
                if p.mnemonic in ("test", "or") and len(p.ops) == 2 and p.ops[0] == p.ops[1] and p.ops[0][0] == "reg" \
                        and p.ops[0][1] in ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp"):
                    reg = p.ops[0][1]
                    if a in targets:
                        break
                    a = prev.get(a)
                    continue
                break
            if p.mnemonic == "lea" and p.ops and p.ops[0] == ("reg", reg) and p.mem is not None:
                _, b, ix, _, disp, _ = p.mem
                ok = b is not None and ix is None and 0 < disp < 0x10000 and b != reg and (b in bases or b == "esp")
                break
            if p.ops and p.ops[0] == ("reg", reg) or p.mnemonic in ("xchg", "cmpxchg", "xadd") or \
                    p.mnemonic.startswith(("rep", "stos", "lods", "movs", "cmps", "scas", "div", "idiv", "mul", "cdq")):
                break
            if a in targets:
                break
            a = prev.get(a)
        if ok:
            out.add((j, i.target) if i.mnemonic in ("je", "jz") else (j, j + i.size))
    return out


def _lea_null_flow(view):
    """(round 9, leaflow) The `&this->member` null check of _lea_null_edges across calls and branches: `lea edi,
    [esi + 0x1f58]; call f; ...; jne L; ...; test edi, edi; je` (FaceTargetAction: `Sub *sub = &p->sub; ...;
    if (sub != 0 && ...)`). A forward data flow keeps, per register, the lea that last set it on every path
    (copies follow it). A call ends it for eax/ecx/edx only: the original keeping the value in ebx/esi/edi/ebp
    across a call is its compiler relying on the callee preserving it."""
    regs = ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp")
    prev = {a + i.size: a for a, i in view.insns.items()}
    targets = {i.target for i in view.insns.values() if i.target is not None} | \
        {t for tg in view.tables.values() for t in tg}
    bases = {i.mem[1] for i in view.insns.values() if i.mem is not None and i.mnemonic != "lea" and i.mem[1]}
    state = {view.entry: {}}
    work = [view.entry]
    steps = 0

    def transfer(a, i, st):
        if i.kind == "call":
            return {r: v for r, v in st.items() if r not in ("eax", "ecx", "edx")}
        w = view.write_widths(a)
        if not w:
            return st
        st = dict(st)
        if i.mnemonic == "lea" and len(i.ops) == 2 and i.ops[0][0] == "reg" and i.ops[0][1] in regs and i.mem is not None:
            _, b, ix, _, disp, _ = i.mem
            for r in w:
                st.pop(r, None)
            if b is not None and ix is None and 0 < disp < 0x10000 and b != i.ops[0][1] and (b in bases or b == "esp"):
                st[i.ops[0][1]] = a
            return st
        if i.mnemonic == "mov" and len(i.ops) == 2 and i.ops[0][0] == "reg" and i.ops[1][0] == "reg" and \
                i.ops[0][1] in regs and i.ops[1][1] in regs:
            v = st.get(i.ops[1][1])
            for r in w:
                st.pop(r, None)
            if v is not None:
                st[i.ops[0][1]] = v
            return st
        for r in w:
            st.pop(r, None)
        return st

    while work and steps < 200000:
        steps += 1
        a = work.pop()
        i = view.insns.get(a)
        if i is None:
            continue
        out_st = transfer(a, i, state[a])
        if i.kind in ("ret", "stop"):
            succ = []
        elif i.kind == "jcc":
            succ = [i.target, a + i.size]
        elif i.kind == "jmp":
            succ = ([i.target] if i.target is not None else []) + list(view.tables.get(a, ()))
        else:
            succ = [a + i.size]
        for b in succ:
            if b not in view.insns:
                continue
            old = state.get(b)
            new = out_st if old is None else {r: v for r, v in old.items() if out_st.get(r) == v}
            if old is None or new != old:
                state[b] = new
                work.append(b)
    if work:
        return set()
    out = set()
    for j in view.jcc:
        i = view.insns[j]
        if i.mnemonic not in ("je", "jz", "jne", "jnz") or j in targets:
            continue
        a = prev.get(j)
        for _ in range(8):
            p = view.insns.get(a)
            if p is None or p.kind != "other":
                break
            if p.mnemonic in _FLAGS_KEPT:
                if a in targets:
                    break
                a = prev.get(a)
                continue
            if p.mnemonic in ("test", "or") and len(p.ops) == 2 and p.ops[0] == p.ops[1] and p.ops[0][0] == "reg" \
                    and p.ops[0][1] in regs and p.ops[0][1] in state.get(a, {}):
                out.add((j, i.target) if i.mnemonic in ("je", "jz") else (j, j + i.size))
            break
    return out


# (round 8) unsigned jcc -> (dead side when the compare's first operand is the lea's base, when it is the lea's
# result): True = taken, False = not taken
_WRAP_DEAD = {"jae": (True, False), "jnb": (True, False), "jnc": (True, False), "ja": (True, False),
              "jnbe": (True, False), "jb": (False, True), "jnae": (False, True), "jc": (False, True),
              "jbe": (False, True), "jna": (False, True)}


def _wrap_edges(view):
    """(round 8) `lea ecx, [ebp + 3]; cmp ebp, ecx; jae L` (`hi = p + 3; while (lo < hi)`, reverse4): ebp >= ecx
    only when p + 3 wraps past 2^32, which no object allows (computing p + 3 is undefined unless it stays
    inside p's object). That side is dead when one of the two registers is used as a memory base in the
    function (a pointer, not an integer overflow check). Straight-line code only, neither register rewritten
    between the lea and the cmp, nothing jumps in between."""
    out = set()
    prev = {a + i.size: a for a, i in view.insns.items()}
    targets = {i.target for i in view.insns.values() if i.target is not None} | \
        {t for tg in view.tables.values() for t in tg}
    bases = {i.mem[1] for i in view.insns.values() if i.mem is not None and i.mnemonic != "lea" and i.mem[1]}
    for j in view.jcc:
        i = view.insns[j]
        if i.mnemonic not in _WRAP_DEAD or j in targets:
            continue
        a, cmp_ = prev.get(j), None
        for _ in range(8):
            p = view.insns.get(a)
            if p is None or p.kind != "other":
                break
            if p.mnemonic == "cmp":
                cmp_ = p
                break
            if p.mnemonic not in _FLAGS_KEPT or a in targets:
                break
            a = prev.get(a)
        if cmp_ is None or len(cmp_.ops) != 2 or cmp_.ops[0][0] != "reg" or cmp_.ops[1][0] != "reg" or a in targets:
            continue
        ra, rb = cmp_.ops[0][1], cmp_.ops[1][1]
        if ra == rb or ra not in Program._REGS or rb not in Program._REGS:
            continue
        a = prev.get(a)
        for _ in range(12):
            p = view.insns.get(a)
            if p is None or p.kind != "other":
                break
            if p.mnemonic == "lea" and p.ops and p.ops[0][0] == "reg" and p.ops[0][1] in (ra, rb) and p.mem is not None:
                _, b, ix, _, disp, _ = p.mem
                res = p.ops[0][1]
                other = rb if res == ra else ra
                if b == other and ix is None and 0 < disp < 0x10000 and (ra in bases or rb in bases):
                    first_is_base = (ra == other)
                    dead_taken = _WRAP_DEAD[i.mnemonic][0 if first_is_base else 1]
                    out.add((j, i.target) if dead_taken else (j, j + i.size))
                break
            if p.ops and p.ops[0][0] == "reg" and p.ops[0][1] in (ra, rb) or a in targets or \
                    p.mnemonic in ("xchg", "cmpxchg", "xadd", "pop") or \
                    p.mnemonic.startswith(("rep", "stos", "lods", "movs", "cmps", "scas", "div", "idiv", "mul", "cdq")):
                break
            a = prev.get(a)
    return out


def _jcc_taken(mn, zf, cf, sf, of, pf):
    return {"je": zf, "jz": zf, "jne": not zf, "jnz": not zf, "jb": cf, "jc": cf, "jnae": cf, "jae": not cf,
            "jnb": not cf, "jnc": not cf, "jbe": cf or zf, "jna": cf or zf, "ja": not (cf or zf),
            "jnbe": not (cf or zf), "jl": sf != of, "jnge": sf != of, "jge": sf == of, "jnl": sf == of,
            "jle": zf or sf != of, "jng": zf or sf != of, "jg": not zf and sf == of, "jnle": not zf and sf == of,
            "js": sf, "jns": not sf, "jo": of, "jno": not of, "jp": pf, "jpe": pf, "jnp": not pf,
            "jpo": not pf}.get(mn)


def _const_flag_edges(view):
    """(round 8) A jcc whose flags come from `test r, r` / `cmp r, imm` / `cmp r, r2` on registers that hold
    the same constant on every path reaching it (`xor eax, eax` before a loop whose `test eax, eax; jne`
    re-reads it): one side is dead. A forward constant propagation over the function's registers (writes
    other than `xor r, r`, `sub r, r`, `mov r, imm`, `mov r, r2` make a register unknown, and so does every
    call), skipping edges it has shown dead; `test r, r; je L` makes r 0 at L."""
    regs = ("eax", "ecx", "edx", "ebx", "esi", "edi", "ebp")
    prev = {a + i.size: a for a, i in view.insns.items()}
    targets = {i.target for i in view.insns.values() if i.target is not None} | \
        {t for tg in view.tables.values() for t in tg}
    state = {view.entry: {}}
    work = [view.entry]
    dead = set()
    steps = 0

    def transfer(a, i, st):
        st = dict(st)
        if i.kind == "call":
            return {}           # (a callee may not keep the convention's saved registers: nothing survives)
        w = view.write_widths(a)
        if i.mnemonic in ("xor", "sub") and len(i.ops) == 2 and i.ops[0] == i.ops[1] and i.ops[0][0] == "reg" \
                and i.ops[0][1] in regs:
            for r in w:
                st.pop(r, None)
            st[i.ops[0][1]] = 0
            return st
        if i.mnemonic == "mov" and len(i.ops) == 2 and i.ops[0][0] == "reg" and i.ops[0][1] in regs:
            src = i.ops[1]
            for r in w:
                st.pop(r, None)
            if src[0] == "imm":
                st[i.ops[0][1]] = src[1] & M32
            elif src[0] == "reg" and src[1] in regs and src[1] in st:
                st[i.ops[0][1]] = st[src[1]]
            return st
        for r in w:
            st.pop(r, None)
        return st

    def flags_of(j):
        """(zf, cf, sf, of, pf) the jcc at j sees, or None."""
        if j in targets:
            return None
        a = prev.get(j)
        for _ in range(8):
            p = view.insns.get(a)
            if p is None or p.kind != "other" or a in targets and p.mnemonic in _FLAGS_KEPT:
                return None
            if p.mnemonic in _FLAGS_KEPT:
                a = prev.get(a)
                continue
            st = state.get(a)
            if st is None or len(p.ops) != 2 or p.ops[0][0] != "reg" or p.ops[0][1] not in st:
                return None
            x = st[p.ops[0][1]]
            if p.ops[1][0] == "imm":
                y = p.ops[1][1] & M32
            elif p.ops[1][0] == "reg" and p.ops[1][1] in st:
                y = st[p.ops[1][1]]
            else:
                return None
            if p.mnemonic in ("test", "and") or (p.mnemonic == "or" and p.ops[0] == p.ops[1]):
                v = (x & y) if p.mnemonic != "or" else x
                return v == 0, False, bool(v >> 31), False, bin(v & 0xFF).count("1") % 2 == 0
            if p.mnemonic == "cmp":
                v = (x - y) & M32
                sx, sy, sv = x >> 31, y >> 31, v >> 31
                return v == 0, x < y, bool(sv), sx != sy and sv != sx, bin(v & 0xFF).count("1") % 2 == 0
            return None
        return None

    while work and steps < 200000:
        steps += 1
        a = work.pop()
        i = view.insns.get(a)
        if i is None:
            continue
        out_st = transfer(a, i, state[a])
        succ = []
        if i.kind in ("ret", "stop"):
            pass
        elif i.kind == "jcc":
            f = flags_of(a)
            t = _jcc_taken(i.mnemonic, *f) if f is not None else None
            if t is None:
                succ = [i.target, a + i.size]
            else:
                succ = [i.target if t else a + i.size]
        elif i.kind == "jmp":
            succ = ([i.target] if i.target is not None else []) + list(view.tables.get(a, ()))
        else:
            succ = [a + i.size]
        zero_on = None          # (successor, register) known to be 0 along that edge: `test r, r; je b`
        if i.kind == "jcc" and i.mnemonic in ("je", "jz", "jne", "jnz"):
            p = view.insns.get(prev.get(a))
            if p is not None and a not in targets and len(p.ops) == 2 and p.ops[0][0] == "reg" and \
                    p.ops[0][1] in regs and (p.mnemonic in ("test", "or") and p.ops[0] == p.ops[1] or
                                             p.mnemonic == "cmp" and p.ops[1] == ("imm", 0)):
                zero_on = (i.target if i.mnemonic in ("je", "jz") else a + i.size, p.ops[0][1])
        for b in succ:
            if b not in view.insns:
                continue
            o_st = out_st
            if zero_on is not None and zero_on[0] == b:
                o_st = dict(out_st)
                o_st[zero_on[1]] = 0
            old = state.get(b)
            new = o_st if old is None else {r: v for r, v in old.items() if o_st.get(r) == v}
            if old is None or new != old:
                state[b] = new
                work.append(b)
    if work:
        return set()            # (too big to settle: claim nothing)
    for j in view.jcc:
        if j not in state:
            continue
        f = flags_of(j)
        t = _jcc_taken(view.insns[j].mnemonic, *f) if f is not None else None
        if t is not None:
            i = view.insns[j]
            dead.add((j, j + i.size) if t else (j, i.target))
    return dead


def _declared_dead(view, lines):
    """(round 7) Branch sides a source declares dead after hand review (`// equiv-dead: +0x52 taken, +0x61 not
    taken: why`), in the labels the coverage report uses. They are left out of the coverage count and
    listed in the report (coverage.declared_dead)."""
    out = set()
    for line in lines:
        for m in re.finditer(r"\+0x([0-9a-fA-F]+)\s+(not taken|taken|case\s*->\s*\+0x([0-9a-fA-F]+))", line):
            j = view.entry + int(m.group(1), 16)
            i = view.insns.get(j)
            if i is None:
                continue
            if m.group(2) == "taken" and i.kind == "jcc":
                out.add((j, i.target))
            elif m.group(2) == "not taken" and i.kind == "jcc":
                out.add((j, j + i.size))
            elif m.group(3) and j in view.tables:
                out.add((j, view.entry + int(m.group(3), 16)))
    return out


def table_cases_n(view, j):
    return (getattr(view, "table_bound", None) or {}).get(j) or len(view.tables[j])


def coverage_of(view, edges, full=False):
    total, covered, missing = 0, 0, []
    dead = infeasible_edges(view)
    # (round 8) an edge a rule calls dead that a run took anyway is a checker bug: it counts as a normal edge
    # and is reported (`dead_taken`); hand-declared ones stay out of the count
    taken_dead = {e for e in dead & set(edges) if e not in getattr(view, "declared_dead", set())}
    dead = dead - taken_dead
    for j in view.jcc:
        i = view.insns[j]
        for t, label in ((i.target, "taken"), (j + i.size, "not taken")):
            if (j, t) in dead:
                continue
            total += 1
            if (j, t) in edges:
                covered += 1
            else:
                missing.append("+0x%x %s" % (j - view.entry, label))
    for j in view.setcc:
        for v in (0, 1):
            if (j, "set%d" % v) in dead:
                continue
            total += 1
            if (j, "set%d" % v) in edges:
                covered += 1
            else:
                missing.append("+0x%x set%s %d" % (j - view.entry, view.insns[j].mnemonic[3:], v))
    for j, tg in view.tables.items():
        if "caseidx" not in EQUIV_OFF:
            # (round 15, caseidx) every index the bounds check lets through is a case: a source that maps one of them
            # to another target (or the default) differs only on that index (0x0028aea0: 21 indices, 12 targets)
            for k in range(table_cases_n(view, j)):
                if (j, tg[k]) in dead:
                    continue
                total += 1
                if (j, ("idx", k)) in edges:
                    covered += 1
                else:
                    missing.append("+0x%x case %d ->+0x%x" % (j - view.entry, k, tg[k] - view.entry))
            continue
        for t in sorted(set(tg)):
            if (j, t) in dead:
                continue
            total += 1
            if (j, t) in edges:
                covered += 1
            else:
                missing.append("+0x%x case ->+0x%x" % (j - view.entry, t - view.entry))
    out = {"edges_total": total, "edges_covered": covered, "uncovered": missing[:20], "complete": covered == total,
           # (integ3, hostcheck) which edges were missed, not only how many (the selftest compares it across hosts)
           "uncovered_hash": hashlib.sha1("\n".join(sorted(missing)).encode()).hexdigest()[:12]}
    if full:
        out["missing_all"] = sorted(missing)    # (integ5, D155c) every edge not covered, for a shard merge
    if taken_dead:
        out["dead_taken"] = sorted("+0x%x -> %s" % (j - view.entry, t if isinstance(t, str) else "+0x%x" % (t - view.entry))
                                   for j, t in taken_dead)
    if getattr(view, "declared_dead", None):
        out["declared_dead"] = sorted("+0x%x %s" % (j - view.entry, "taken" if t == view.insns[j].target else
                                                     "not taken" if j in view.insns and view.insns[j].kind == "jcc"
                                                     else "case ->+0x%x" % (t - view.entry))
                                      for j, t in view.declared_dead)
    return out


# ---------------------------------------------------------------------------------------------
def pick_symbol(obj, addr, target_bytes, symbol=None):
    funcs = obj.functions()
    if symbol:
        c = [s for s in funcs if s[0] == symbol]
        if not c and "mnret" not in EQUIV_OFF:
            # (build6, mnret) MSVC's name with a `float` return where clang's (the Wine object's: hulk_freg is double)
            # has `double`, M <-> N: a tree TU names its function by the MSVC symbol, and the TU's other functions
            # must not win the byte-similarity fallback below
            c = [s for s in funcs if len(s[0]) == len(symbol) and s[0] != symbol and
                 all(x == y or {x, y} == {"M", "N"} for x, y in zip(s[0], symbol))]
            c = c if len(c) == 1 else []
        c = c or [s for s in funcs if symbol in s[0]]
        if c:
            return c[0]
    hexa = "%08x" % addr
    c = [s for s in funcs if hexa in s[0].lower()]
    if len(c) == 1:
        return c[0]
    by_name = {f[0]: f for f in funcs}

    def flat(f, depth=0):
        """The function's bytes, followed by those of a function of our object it tail-jumps to at its end
        (`~Derived` ending in `jmp ~Base`: the original inlined ~Base, and ~Base alone can look closer to it
        than ~Derived does)."""
        secnum, value, end = obj.func_extent(f)
        sec = obj.sections[secnum - 1]
        raw = sec["raw"] or b""
        body = strip_padding(raw[value:end])
        if depth < 2 and len(body) >= 5 and body[-5] == 0xE9 and "flat" not in EQUIV_OFF:
            for va, si, typ in sec["relocs"]:
                sym = obj.syms.get(si)
                if va == value + len(body) - 4 and sym is not None and sym[0] in by_name and sym[0] != f[0]:
                    return body[:-5] + flat(by_name[sym[0]], depth + 1)
        return body
    best = None
    for s in funcs:
        d = asm_diff(target_bytes, flat(s), set())
        key = (d["matched"] / d["total"], -abs(d["target_bytes"] - d["our_bytes"]))
        if best is None or key > best[0]:
            best = (key, s)
    return best[1] if best else None


_NATIVE_CLANG_OK = {}


def _obj_callees(obj, sym):
    """Sorted names of the symbols the relocations inside function SYM of OBJ refer to."""
    secnum, lo, hi = obj.func_extent(sym)
    return sorted({obj.syms[si][0] for va, si, typ in obj.sections[secnum - 1]["relocs"] if lo <= va < hi and si in obj.syms})


def deleting_wrapper_asm(sym, dtor):
    """(round 25, nf5, dd) File-scope assembly for the scalar deleting destructor SYM (`??_GX@@UAEPAXI@Z`) clang does not
    emit: exactly what tools/wine_link.py synthesizes for the Wine build (deleting_destructors): call the complete
    destructor DTOR, `operator delete(this)` when `flags & 1`, return this."""
    q, qd = '"%s"' % sym, '"%s"' % dtor
    lines = ["\t.text", "\t.def\t%s;\t.scl\t2;\t.type\t32;\t.endef" % q, "\t.globl\t%s" % q, "\t.p2align\t4", "%s:" % q, "\tpushl\t%esi", "\tmovl\t%ecx, %esi",
             "\tcalll\t%s" % qd, "\ttestb\t$1, 8(%esp)", "\tje\t1f", "\tpushl\t%esi", '\tcalll\t"??3@YAXPAX@Z"',
             "\tpopl\t%ecx", "1:", "\tmovl\t%esi, %eax", "\tpopl\t%esi", "\tretl\t$4"]
    return "".join(l + "\\n" for l in lines)


def compile_native(src, outdir, extra=(), tail_asm=None, float_mode=None):
    """(round 18, native) SRC compiled the way the native build compiles it (tools/clang_probe.py's `msvc`
    configuration: i686-pc-windows-msvc, -O0, SSE2 or x87 (HULK_WINE_FLOAT), compat/native.h, the same dialect switches), to a COFF object in
    OUTDIR. Raises CompileError. `hulk_freg` is `double` here (include/compat/ptr.h), `float` under MSVC 7.1.
    FLOAT_MODE "x87"/"sse" overrides HULK_WINE_FLOAT for this call (test1, D127: x87_order.py models x87 only)."""
    import clang_probe as cp
    clang = cp.tool("clang++")
    if not clang:
        raise CompileError("native mode needs clang++ (clang_probe.tool): not found")
    if clang not in _NATIVE_CLANG_OK:  # Apple's clang is a different compiler: its code would not be the build's
        v = subprocess.run([clang, "--version"], capture_output=True, text=True).stdout
        _NATIVE_CLANG_OK[clang] = "Apple" not in v
    if not _NATIVE_CLANG_OK[clang]:
        raise CompileError("native mode needs LLVM's clang (Homebrew llvm, ~/llvm or $HULK_LLVM), not " + clang)
    flags = list(cp.CONFIGS["msvc"]["flags"]) + cp.COMMON + ["-Wno-everything"] + cp.tu_flags(src)   # (gx2) clang-flags
    # (perf1) the float code per call (HULK_WINE_FLOAT, `--float`; regress.py's per-case `float`): SSE2 by default
    sse = (float_mode or os.environ.get("HULK_WINE_FLOAT", "sse")) != "x87"
    swap = {"-mno-sse": "-msse2", "-mfpmath=387": "-mfpmath=sse"} if sse else {"-msse2": "-mno-sse", "-mfpmath=sse": "-mfpmath=387"}
    flags = [swap.get(f, f) for f in flags]
    obj = os.path.join(outdir, "native.obj")
    if tail_asm:
        # (nf5, dd) SRC followed by module-level assembly: the same translation unit, one more function
        wrap = os.path.join(outdir, "native_wrap.cpp")
        with open(wrap, "w") as f_:
            f_.write('#include "%s"\n__asm__("%s");\n' % (os.path.abspath(src).replace("\\", "/"), tail_asm.replace("\t", "\\t").replace('"', '\\"')))
        src = wrap
    import tree_tu
    # (merge-once) a tree TU (or a wrapper of one): its tree's include/ first, as clang_probe compiles it
    cmd_ = [clang] + flags + list(extra) + tree_tu.clang_include_flags() + ["-I" + os.path.join(ROOT, "include"), src,
                                                                           "-o", obj]
    if sse:
        # (perf1) the SSE build (HULK_WINE_FLOAT=sse) compiles through clang_probe's IR passes: check the same code
        rc_, err_ = cp.sse_compile(cmd_, obj)
        if rc_:
            raise CompileError((err_ or "")[-1500:])
        return obj
    r = subprocess.run(cmd_, capture_output=True, text=True, errors="replace", timeout=300)
    if r.returncode:
        raise CompileError((r.stderr or "")[-1500:])
    return obj


def _dwarf_frame_vars(obj_path, sym):
    """(wine1, natobj) [(ebp offset, bytes)] of every parameter and local of `sym` in a clang object compiled with
    -gdwarf-4 (llvm-dwarfdump's text: DW_OP_fbreg locations, the frame base EBP, the types' sizes followed through
    typedefs, qualifiers and arrays), or None when it can't say."""
    import clang_probe as cp
    dd = cp.tool("llvm-dwarfdump")
    if not dd:
        return None
    txt = subprocess.run([dd, "--debug-info", obj_path], capture_output=True, text=True, errors="replace").stdout
    dies, stack = {}, []
    cur = None
    for line in txt.split("\n"):
        m = re.match(r"^(0x[0-9a-f]+):(\s+)(DW_TAG_\w+|NULL)", line)
        if m:
            depth = len(m.group(2))
            while stack and stack[-1][0] >= depth:
                stack.pop()
            off = int(m.group(1), 16)
            cur = {"tag": m.group(3), "at": {}, "kids": [], "parent": stack[-1][1] if stack else None}
            if m.group(3) != "NULL":
                dies[off] = cur
                if stack:
                    dies[stack[-1][1]]["kids"].append(off)
                stack.append((depth, off))
            continue
        m = re.match(r"^\s+(DW_AT_\w+)\s+\((.*)\)\s*$", line)
        if m and cur is not None:
            cur["at"][m.group(1)] = m.group(2)

    def tref(d):
        m_ = re.match(r"(0x[0-9a-f]+)", d["at"].get("DW_AT_type", ""))
        return int(m_.group(1), 16) if m_ else None

    def num(v):
        m_ = re.match(r"(0x[0-9a-f]+|\d+)", v or "")
        return int(m_.group(1), 0) if m_ else None

    def size(off, depth=0):
        d = dies.get(off)
        if d is None or depth > 32:
            return None
        if "DW_AT_byte_size" in d["at"]:
            return num(d["at"]["DW_AT_byte_size"])
        if d["tag"] in ("DW_TAG_pointer_type", "DW_TAG_reference_type", "DW_TAG_rvalue_reference_type"):
            return 4
        if d["tag"] in ("DW_TAG_typedef", "DW_TAG_const_type", "DW_TAG_volatile_type", "DW_TAG_restrict_type"):
            return size(tref(d), depth + 1) if tref(d) is not None else None
        if d["tag"] == "DW_TAG_array_type":
            el = size(tref(d), depth + 1)
            n = 1
            for k in d["kids"]:
                sr = dies[k]
                if sr["tag"] != "DW_TAG_subrange_type":
                    continue
                if "DW_AT_count" in sr["at"]:
                    c = num(sr["at"]["DW_AT_count"])
                elif "DW_AT_upper_bound" in sr["at"]:
                    c = num(sr["at"]["DW_AT_upper_bound"])
                    c = None if c is None else c + 1
                else:
                    c = None
                if c is None:
                    return None
                n *= c
            return None if el is None else el * n
        return None

    plain = sym[1:] if sym.startswith("_") else sym
    subs = [o for o, d in dies.items() if d["tag"] == "DW_TAG_subprogram" and "DW_AT_low_pc" in d["at"] and
            (d["at"].get("DW_AT_linkage_name", "").strip('"') == sym or
             ("DW_AT_linkage_name" not in d["at"] and d["at"].get("DW_AT_name", "").strip('"') == plain))]
    if len(subs) != 1 or "DW_OP_reg5" not in dies[subs[0]]["at"].get("DW_AT_frame_base", ""):
        return None
    out = []
    todo = list(dies[subs[0]]["kids"])
    while todo:
        o = todo.pop()
        d = dies[o]
        if d["tag"] == "DW_TAG_lexical_block":
            todo.extend(d["kids"])
            continue
        if d["tag"] not in ("DW_TAG_variable", "DW_TAG_formal_parameter"):
            continue
        m = re.match(r"DW_OP_fbreg ([+-]?\d+)$", d["at"].get("DW_AT_location", ""))
        if not m:
            continue        # a static, an optimised-out or register variable: not a frame object we can bound
        sz = size(tref(d)) if tref(d) is not None else None
        if sz is None:
            return None     # a frame object of unknown size: no bound for anything near it
        out.append((int(m.group(1)), sz))
    return out


def _native_frame_vars():
    """(wine1, natobj) The frame variables of the clang object's function under test (_dwarf_frame_vars), compiled once
    more with -gdwarf-4 on first use; None unless that object's code is byte for byte the one being checked."""
    nf = NATIVE_FRAME
    if not nf or "natobj" in EQUIV_OFF:
        return None
    if "vars" not in nf:
        nf["vars"] = None
        tmp = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build") if os.path.isdir(os.path.join(ROOT, "build")) else None)
        try:
            path = compile_native(nf["src"], tmp.name, list(nf["flags"]) + ["-gdwarf-4"])
            g = Obj(path)

            def body(o):
                s_ = [x for x in o.functions() if x[0] == nf["sym"]]
                if len(s_) != 1:
                    return None
                sec, lo, hi = o.func_extent(s_[0])
                return (o.sections[sec - 1]["raw"] or b"")[lo:hi]
            b0 = body(nf["obj"])
            if b0 is not None and b0 == body(g):
                nf["vars"] = _dwarf_frame_vars(path, nf["sym"])
        except Exception:       # noqa: BLE001 - an aid: without it the comparison stays as it was
            nf["vars"] = None
        finally:
            tmp.cleanup()
    return nf["vars"]


def clang_check(src):
    """Host-clang syntax check (warning only)."""
    clang = "/usr/bin/clang++" if os.path.exists("/usr/bin/clang++") else None
    if not clang:
        return None
    r = subprocess.run([clang, "-fsyntax-only", "-target", "i686-pc-windows-msvc", "-fms-extensions",
                        "-fms-compatibility", "-fms-compatibility-version=13.10", "-w", "-I", os.path.join(ROOT, "include"),
                        src], capture_output=True, text=True)
    return {"ok": r.returncode == 0, "error": (r.stderr or "")[:600]}


# ---------------------------------------------------------------------------------------------
# (round 23, declarity) Call declarations whose stack arity is not the callee's.
#
# MSVC mode passes a source whose declaration gives a callee the wrong number of stack words when the bytes happen to
# coincide (`FUN_00240750(3000, &x); FUN_0024ace0(a, b, c, d)` with one merged cleanup: the original's
# FUN_0024ace0 reads all six words). The Wine build (clang, its own frame) breaks. This diagnostic compares, for every
# callee our function (and the local helpers it reaches) calls, the stack words our declaration passes with what the
# original's callee takes, from evidence in the XBE only:
#   - `ret N` (every ret the same): the callee pops N bytes, exactly N/4 words (stdcall, thiscall);
#   - a plain `ret` (cdecl): at least the highest argument slot it (and its tail callees) reads (callee_stack_args,
#     None for a va_list, an SEH frame or an unfollowable body), and at most the fewest words pending at any of the
#     original's direct call sites (pending_at: a call can't take words nobody pushed);
#   - a fixed function pointer `call [ea]`: a site with nothing pending says it takes none (ptr_call_pop "noargs").
# Our side: the callee symbol's decoration (a C++ name or `_f@N`), an `// equiv-conv` note's stack locations, a
# function-pointer global's mangled type; for a C name, the clang object's call sites (clang -O0 stores each
# argument to the reserved outgoing area right before its call), else nothing. Varargs, by-value structs of
# unknown size, virtual calls and unknown pointers are not judged. Report only, unless STRICT_DECL (--strict-decl).
STRICT_DECL = False


def _fnptr_signature(mangled):
    """The signature a function-pointer global's mangled name gives (`?DAT_004de948@@3P6GMH@ZA`: a stdcall
    float(int)), as parse_signature's dict; None for anything else."""
    m = re.match(r"^\?[^@]+@@3P6([AGIE])(.*)A$", mangled)
    if not m:
        return None
    sig = parse_signature("?f@@Y" + m.group(1) + m.group(2))
    return sig if sig and sig.get("params") is not None else None


def _decl_stack_words(sig, conv=None):
    """Stack words our declaration passes (None: unknown), and whether it is varargs."""
    if conv:
        return sum(1 for l_ in conv if l_ == "stack"), False
    if not sig or sig.get("params") is None:
        return None, False
    if sig.get("varargs"):
        return None, True
    locs, _ = decl_layout(sig)
    if locs is None:
        return None, False
    return sum(1 for l_ in locs if l_ == "stack"), False


def _struct_words(sig, src, flags, cache):
    """Stack words of a declaration with by-value structs, their sizes from a sizeof probe of our source (None: unknown)."""
    if not src or sig.get("varargs") or sig.get("cc") == "fastcall":
        return None
    types = sig.get("param_types") or []
    if len(types) != len(sig["params"]):
        return None
    need = sorted({t.split(" ", 1)[1] for k, t in zip(sig["params"], types) if k == "struct" and
                   t.startswith(("struct ", "class ", "union ")) and t.split(" ", 1)[1] not in cache})
    if need:
        try:
            cache.update(_probe_sizes(src, flags, need))
        except Exception:   # noqa: BLE001
            pass
        for t in need:
            cache.setdefault(t, None)
    n = 0
    for k, t in zip(sig["params"], types):
        if k == "struct":
            sz = cache.get(t.split(" ", 1)[1]) if t.startswith(("struct ", "class ", "union ")) else None
            if not sz:
                return None
            n += (sz + 3) // 4
        else:
            n += 2 if k in ("f64", "i64") else 1
    return n


def _decl_pops(sig):
    """Bytes our declaration says the callee pops (None: unknown)."""
    if not sig or sig.get("params") is None:
        return None
    _, pop = decl_layout(sig)
    return pop


def _ret_imms(prog, target):
    """Every `ret N` immediate in the callee's body (an empty set: none found / not code)."""
    cache = prog.__dict__.setdefault("_ret_imms", {})
    if target in cache:
        return cache[target]
    out = set()
    if prog.is_code(target) and target in prog.funcs:
        view = CodeView(prog.read, target, (target, target + prog.funcs[target][0]), prog)
        try:
            view.build(limit=4000)
            out = {i.ret_imm for i in view.insns.values() if i.kind == "ret"}
        except Exception:   # noqa: BLE001
            out = set()
    cache[target] = out
    return out


def _site_pending_max(prog, site):
    """Most words pending at an original call site on any path (None: unknown)."""
    cache = prog.__dict__.setdefault("_site_pend", {})
    if site in cache:
        return cache[site]
    res = None
    f = prog.containing_func(site)
    if f is not None:
        try:
            s = prog.pending_at(f[0], f[1], site, count_saves=True)
        except Exception:   # noqa: BLE001
            s = {None}
        if s and None not in s:
            res = max(s) // 4 if max(s) % 4 == 0 else None
    cache[site] = res
    return res


def _indirect_tail(prog, target, depth=0):
    """Does the function (or a function it tail-jumps to) leave through an indirect jmp that is not a switch table?"""
    if depth > 3 or target not in prog.funcs:
        return False
    view = CodeView(prog.read, target, (target, target + prog.funcs[target][0]), prog)
    try:
        view.build(limit=4000)
    except Exception:   # noqa: BLE001
        return True
    for i in view.insns.values():
        if i.kind == "jmp" and i.target is None and not (i.mem is not None and i.mem[2]):
            return True
        if i.kind == "jmp" and i.target is not None and not view.internal_target(i.target) and \
                _indirect_tail(prog, i.target, depth + 1):
            return True
    return False


def real_arity(prog, target, max_sites=24):
    """What the original's callee at TARGET takes: {'pop', 'lo', 'hi', 'sites', 'cleanup'} or None.
    lo/hi bound its stack words (hi None: no site tells); pop is the bytes it pops (one value for every ret)."""
    cache = prog.__dict__.setdefault("_real_arity", {})
    if target in cache:
        return cache[target]
    res = None
    if prog.is_code(target) and target in prog.funcs:
        rets = _ret_imms(prog, target)
        pop = prog.callee_pop(target)
        if len(rets) > 1:
            pop = None              # different ret immediates: not one convention
        reads = prog.callee_stack_args(target)
        if reads is not None and _indirect_tail(prog, target):
            reads, fwd = None, True     # `jmp [eax+0xb0]`: the words a virtual it forwards to reads are not counted
        else:
            fwd = False
        sites = [s for s in prog.call_sites(target) if prog.containing_func(s)]
        pend = []
        cleanup = collections_Counter()
        for s in sites[:max_sites]:
            p = _site_pending_max(prog, s)
            if p is not None:
                pend.append(p)
            f = prog.containing_func(s)
            v = CodeView(prog.read, f[0], (f[0], f[0] + f[1]), prog)
            c = v.immediate_cleanup(s)
            if c is not None and c % 4 == 0:
                cleanup[c // 4] += 1
        if pop is not None and pop > 0:
            lo = hi = pop // 4
        else:
            # a cdecl callee: only one whose argument reads the scan can follow is bounded above (a va_list's `lea` of
            # its last named argument, an SEH frame: the sites' pending words vary with the call, not the callee)
            lo = reads
            hi = min(pend) if pend and (reads is not None or fwd) else None
        res = {"pop": pop, "reads": reads, "lo": lo, "hi": hi, "sites": len(sites), "sites_known": len(pend),
               "pending_min": min(pend) if pend else None, "cleanup": dict(cleanup)}
    cache[target] = res
    return res


def collections_Counter():
    from collections import Counter
    return Counter()


_ESP_WRITES = ("mov", "fstp", "fst", "fistp", "fist", "fisttp", "movss", "movsd", "movq", "movd", "movaps", "movups",
               "movdqa", "movdqu", "movlps", "movhps", "movapd", "movupd", "fbstp")


def _code_calls(obj, fsyms):
    """Call sites in the object's functions FSYMS: [(function name, offset, kind, symbol name, insns since the
    previous call, the function's _esp_floor)], kind 'call' (rel32), 'ptr' (`call [sym]` or `call reg` loaded from [sym]) or 'tail' (jmp rel32)."""
    md = Program.get().md
    out = []
    for fs in fsyms:
        secnum, value, end = obj.func_extent(fs)
        sec = obj.sections[secnum - 1]
        raw = sec["raw"] or b""
        rel = {}
        for va, si, typ in sec["relocs"]:
            if value <= va < end:
                rel[va] = (obj.syms.get(si), typ)
        loaded = {}             # reg -> data symbol name it holds (mov reg, [sym])
        block = []
        insns = list(md.disasm(raw[value:end], value))
        floor = _esp_floor(insns)
        if _dynamic_frame(insns):
            floor = -1          # (clang's inalloca argument blocks, `push eax; sub esp, N` mid-body): no site is judged
        for ci in insns:
            mn = ci.mnemonic
            b0 = raw[ci.address]
            sym = None
            kind = None
            if mn == "call" and b0 == 0xE8 and (ci.address + 1) in rel:
                kind, sym = "call", rel[ci.address + 1][0]
            elif mn == "jmp" and b0 == 0xE9 and (ci.address + 1) in rel:
                kind, sym = "tail", rel[ci.address + 1][0]
            elif mn == "call" and b0 == 0xFF and raw[ci.address + 1] == 0x15 and (ci.address + 2) in rel:
                kind, sym = "ptr", rel[ci.address + 2][0]
            elif mn == "call" and len(ci.operands) == 1 and ci.operands[0].type == capstone.x86.X86_OP_REG:
                r_ = ci.reg_name(ci.operands[0].reg)
                if r_ in loaded:
                    kind, sym = "ptr", loaded[r_]
            if kind:
                out.append((fs[0], ci.address - value, kind, sym[0] if sym else None, block, floor))
            if mn == "call" or kind:
                block = []
                loaded = {}
                continue
            block.append(ci)
            # register loads of a function pointer global, invalidated by any other write to the register
            try:
                _, wr = ci.regs_access()
                written = {ci.reg_name(r_) for r_ in wr}
            except Exception:   # noqa: BLE001
                written = set()
            if mn == "mov" and b0 in (0x8B, 0xA1) and len(ci.operands) == 2 and \
                    ci.operands[0].type == capstone.x86.X86_OP_REG and ci.operands[1].type == capstone.x86.X86_OP_MEM \
                    and not ci.operands[1].mem.base and not ci.operands[1].mem.index:
                r_ = ci.reg_name(ci.operands[0].reg)
                sym_ = next((rel[a_][0] for a_ in range(ci.address + 1, ci.address + ci.size) if a_ in rel), None)
                for w_ in written:
                    loaded.pop(w_, None)
                if sym_ is not None:
                    loaded[r_] = sym_
                continue
            for w_ in written:
                loaded.pop(w_, None)
    return out


def _clang_words(block, floor=None):
    """Stack words a clang -O0 call site stores its arguments to: the words [esp+0..4n) written since the previous call
    (registers holding esp+c count: `mov eax, esp; fstp dword [eax]`), which must be all of 0..n-1. FLOOR: the lowest
    [esp+k] the function ever reads (a realigned frame, `and esp, -8`, keeps its locals above the outgoing area): words
    from there on are locals. None when the code says otherwise (a block copy, a store below esp, a gap, a push among
    the stores). A push or an esp change before any store (the prologue) starts the count again."""
    alias = {"esp": 0}
    slots = set()
    for ci in block:
        mn = ci.mnemonic
        ops = ci.operands
        if mn.startswith("rep") or mn in ("movsb", "movsw", "movsd") and not ops:
            return None
        if mn.startswith(("push", "pop")) or mn in ("leave", "enter") or \
                ops and ops[0].type == capstone.x86.X86_OP_REG and ci.reg_name(ops[0].reg) == "esp":
            if slots:
                return None             # a push among the argument stores (a dynamic frame): not clang's -O0 shape
            alias = {"esp": 0}          # the frame set-up (a prologue, `sub esp, N` after a callee-pops call)
            continue
        if ops and ops[0].type == capstone.x86.X86_OP_MEM:
            m_ = ops[0].mem
            base = ci.reg_name(m_.base) if m_.base else None
            if base in alias and mn in _ESP_WRITES:
                if m_.index:
                    return None
                off = alias[base] + m_.disp
                if off < 0:
                    return None
                if floor is None or off < floor:
                    slots.update(range(off // 4, (off + max(ops[0].size, 1) + 3) // 4))
        # esp aliases: mov r, esp / lea r, [esp + c]; any other write to r ends it
        try:
            _, wr = ci.regs_access()
            written = {ci.reg_name(r_) for r_ in wr}
        except Exception:   # noqa: BLE001
            written = set()
        new = None
        if mn == "mov" and len(ops) == 2 and ops[1].type == capstone.x86.X86_OP_REG and \
                ci.reg_name(ops[1].reg) in alias and ops[0].type == capstone.x86.X86_OP_REG:
            new = (ci.reg_name(ops[0].reg), alias[ci.reg_name(ops[1].reg)])
        elif mn == "lea" and len(ops) == 2 and ops[1].type == capstone.x86.X86_OP_MEM and ops[1].mem.base and \
                ci.reg_name(ops[1].mem.base) in alias and not ops[1].mem.index:
            new = (ci.reg_name(ops[0].reg), alias[ci.reg_name(ops[1].mem.base)] + ops[1].mem.disp)
        for w_ in written:
            if w_ != "esp":
                alias.pop(w_, None)
        if new and new[0] != "esp":
            alias[new[0]] = new[1]
    if slots and slots != set(range(max(slots) + 1)):
        return None                     # a gap: not one argument list
    return len(slots)


def _dynamic_frame(insns):
    """Is a clang -O0 function's call frame not the reserved one? Clang reserves the outgoing-argument area in the
    prologue and changes esp afterwards only to re-reserve what a callee popped (`call f; sub esp, 8`). Otherwise
    (`sub esp, 4; mov eax, esp; mov [eax], x; call f` per call, an inalloca block for a by-value class with a destructor:
    `push eax; sub esp, 0x28`, words written through a pointer kept in a local) the stores since the last call are not
    the argument list. Esp changes after the last call (the epilogue) don't count."""
    last_call = max((k for k, ci in enumerate(insns) if ci.mnemonic == "call"), default=-1)
    pro = True
    for k, ci in enumerate(insns[:last_call]):
        mn, ops = ci.mnemonic, ci.operands
        esp_w = mn.startswith(("push", "pop")) or mn in ("leave", "enter") or \
            (ops and ops[0].type == capstone.x86.X86_OP_REG and ci.reg_name(ops[0].reg) == "esp")
        if pro:
            if esp_w or (mn == "mov" and ci.op_str == "ebp, esp"):
                continue
            pro = False
        if esp_w and not (mn == "sub" and k > 0 and insns[k - 1].mnemonic == "call"):
            return True
    return False


def _esp_floor(insns):
    """The lowest [esp+k] a function's code reads (its esp-addressed locals start there), or None."""
    lo = None
    for ci in insns:
        for k, op in enumerate(ci.operands):
            if op.type != capstone.x86.X86_OP_MEM or not op.mem.base or ci.reg_name(op.mem.base) != "esp" or \
                    ci.mnemonic == "lea" or (k == 0 and ci.mnemonic in _ESP_WRITES):
                continue
            if op.mem.disp >= 0 and (lo is None or op.mem.disp < lo):
                lo = op.mem.disp
    return lo


def _reached_functions(obj, fsym):
    """Our function and the functions of the same object it reaches (local helpers, inline members)."""
    fns = {s_[0]: s_ for s_ in obj.functions()}
    seen, work, out = set(), [fsym], []
    while work:
        fs = work.pop()
        if fs[0] in seen:
            continue
        seen.add(fs[0])
        out.append(fs)
        secnum, value, end = obj.func_extent(fs)
        for va, si, typ in obj.sections[secnum - 1]["relocs"]:
            if value <= va < end:
                s_ = obj.syms.get(si)
                if s_ is not None and s_[0] in fns and s_[0] not in seen and s_[0] not in TREE_EXTERNAL:
                    work.append(fns[s_[0]])
    return out


def _clang_site_words(src, flags, names, obj=None):
    """{symbol: set of stack words clang's call sites store} for the C names NAMES (clang -O0 object of SRC)."""
    out = {}
    try:
        if obj is None:
            tmp = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build") if os.path.isdir(os.path.join(ROOT, "build")) else None)
            try:
                obj = Obj(compile_native(src, tmp.name, flags))
            finally:
                tmp.cleanup()
        for fn, off, kind, sym, block, floor in _code_calls(obj, obj.functions()):
            if sym in names and kind in ("call", "ptr"):
                out.setdefault(sym, set()).add(_clang_words(block, floor) if floor != -1 else None)
    except Exception:   # noqa: BLE001 - no clang, a compile error: the C names are not judged
        return None
    return out


def decl_arity(prog, obj, fsym, resolved, convs=None, src=None, flags=(), native=False, use_clang=True):
    """(round 23, declarity) [{callee, symbol, kind ('too_many' / 'too_few' / 'pops'), ours, real, evidence}] for the
    callees whose stack arity our declaration states wrongly (see the comment above STRICT_DECL)."""
    convs = convs or {}
    fns = _reached_functions(obj, fsym)
    own = {s_[0] for s_ in obj.functions()}
    calls = _code_calls(obj, fns)
    by_sym = {}
    for fn, off, kind, sym, block, _ in calls:
        if sym is None or sym in own or sym not in resolved:
            continue
        by_sym.setdefault(sym, []).append((fn, off, kind, block))
    out = []
    c_names = {}
    probe_cache = {}
    for sym, sites in sorted(by_sym.items()):
        a = resolved[sym]
        kinds = {k for _, _, k, _ in sites}
        if "ptr" in kinds and len(kinds) > 1:
            continue
        isptr = "ptr" in kinds
        if isptr:
            sig = _fnptr_signature(sym)
            if sig is None and not sym.startswith("?"):
                sig = {"cc": "cdecl", "params": None}      # a C name: clang's call sites tell
            ra = None
            if prog.section_name(a) is not None and not prog.is_code(a):
                pp = prog.ptr_call_pop(a)
                if pp == "noargs":
                    ra = {"pop": None, "reads": None, "lo": 0, "hi": 0, "ptr": "noargs"}
            if ra is None:
                continue
        else:
            if not prog.is_code(a) or a not in prog.funcs or a in IGNORED_CALLS or a in HELPERS or a in HELPERS64:
                continue
            sig = parse_signature(sym)
            ra = real_arity(prog, a)
            if ra is None:
                continue
        if convs.get(a):
            continue            # a register convention (`// equiv-conv`): not judged here
        how = "declaration"
        if sig and sig.get("params") is not None and sig.get("ret") == "struct":
            ours, varargs = None, bool(sig.get("varargs"))   # a struct returned (in edx:eax or by a hidden pointer)
        elif sig and sig.get("params") is not None and "struct" in sig["params"]:
            ours, varargs = _struct_words(sig, src, flags, probe_cache), bool(sig.get("varargs"))   # sizeof probe
            how = "declaration (sizeof probe)"
        else:
            ours, varargs = _decl_stack_words(sig, None)
        if varargs:
            continue
        if ours is None:
            if sig is not None and (sig.get("params") is not None or (sym.startswith("_") and not sym.startswith("__"))):
                c_names[sym] = (a, ra, sites, isptr)       # a C name, a struct: clang's call sites tell (below)
            continue
        out += [dict(d_, via="tail jump") if kinds == {"tail"} else d_ for d_ in _judge(prog, sym, a, ra, ours, how, sig, isptr)]
    if c_names and use_clang and "declclang" not in EQUIV_OFF:
        # only the C names whose real arity is bounded can be judged: compile clang's object for those
        judgeable = {s_: v for s_, v in c_names.items() if v[1].get("lo") is not None or v[1].get("hi") is not None}
        if judgeable:
            words = _clang_site_words(src, flags, set(judgeable), obj=obj if native else None) if src else None
            for s_, (a, ra, sites, isptr) in sorted(judgeable.items()):
                w = (words or {}).get(s_)
                if not w or None in w or len(w) != 1:
                    continue
                out += _judge(prog, s_, a, ra, next(iter(w)), "clang call sites", None, isptr)
    return out


def _judge(prog, sym, a, ra, ours, how, sig, isptr):
    lo, hi, pop = ra.get("lo"), ra.get("hi"), ra.get("pop")
    if lo is not None and hi is not None and hi < lo:
        return []           # the evidence disagrees with itself (a pending count the scan got wrong): no verdict
    ev = []
    if pop:
        ev.append("ret %d" % pop)
    elif ra.get("ptr"):
        ev.append("a call through the pointer has nothing pending")
    else:
        if ra.get("reads") is not None:
            ev.append("reads %d stack word%s" % (ra["reads"], "" if ra["reads"] == 1 else "s"))
        if ra.get("pending_min") is not None:
            ev.append("fewest pending at %d/%d sites: %d" % (ra["sites_known"], ra["sites"], ra["pending_min"]))
    if ra.get("cleanup"):
        ev.append("caller cleanup " + ", ".join("%d words x%d" % kv for kv in sorted(ra["cleanup"].items())))
    rec = {"callee": "0x%08x" % a, "symbol": sym, "ours": ours, "ours_from": how,
           "real": lo if lo == hi else [lo, hi], "evidence": "; ".join(ev)}
    out = []
    if lo is not None and ours < lo:
        out.append(dict(rec, kind="too_few"))
    elif hi is not None and ours > hi:
        out.append(dict(rec, kind="too_many"))
    elif sig is not None and pop is not None and not isptr and "declpops" not in EQUIV_OFF:
        dp = _decl_pops(sig)
        if dp is not None and dp != pop and ours > 0:
            out.append(dict(rec, kind="pops", ours_pops=dp, real_pops=pop))
    return out


def render_decl_arity(items):
    return ["  decl arity: %s %s (%s): ours passes %d stack word%s (%s), the original's takes %s (%s)%s" % (
        d["kind"].replace("_", " "), d["symbol"], d["callee"], d["ours"], "" if d["ours"] == 1 else "s", d["ours_from"],
        d["real"] if not isinstance(d["real"], list) else "%s..%s" % tuple("?" if x is None else x for x in d["real"]),
        d["evidence"], "; ours pops %d, the original pops %d" % (d["ours_pops"], d["real_pops"]) if d["kind"] == "pops" else "")
        for d in items]


def verify(src, addr, symbol=None, flags=(), n_inputs=64, max_inputs=256, mapping=None, max_level=3,
           max_steps=50000, use_names=True, clang=False, obj_path=None, keep_runs=False, time_budget=120,
           conventions=None, level3_fn=None, seeds=None, native=False, view_only=False, recs=None):
    """Run levels 1-3 for SRC against the original function at ADDR. Returns the report dict.

    (integ1, D42) VIEW_ONLY: stop where level 3 would start and return the report with `view` (checker_view: the inputs
    of the verdict besides the code); RECS: the tree TU's check records when the caller has them (tree_tu.views).

    (merge-once) SRC may be a tree TU (tools/tree_tu.py): the function at ADDR is checked inside the TU's object (the
    MSVC object from the tree's cache, or the TU compiled with clang under --wine), found by the tree's rules, with the
    directives of its own block only."""
    cp_ = _callee_post_prep(addr, native)      # (integ8, D165) first: acceptance may run a callee's view
    CALLEE_POSTS.clear()
    CALLEE_POSTS.update(cp_)
    try:        # (integ3, D152) the contracts the checked file itself states (a callee of the block in the same file)
        _CHECKED[:] = [src, contracts_of_text(open(src, errors="replace").read()) if src and os.path.exists(src) else {}]
    except OSError:
        _CHECKED[:] = [src, {}]
    import tree_tu
    if src and tree_tu.is_tree_tu(src):
        # (hash1) a run that can prove a code hash: the tree's own object and directives, the full checker
        plain = not flags and not mapping and obj_path is None and not seeds and not ONLY_SEEDS and level3_fn is None \
            and max_level >= 3 and use_names and conventions is None and not clang and not (EQUIV_OFF - {""}) \
            and not (EQUIV_ON - {""})
        with tree_tu.active(src):
            try:
                recs_ = recs if recs is not None else tree_tu.check_tu(src)
            except Exception as e:      # noqa: BLE001
                return {"addr": "0x%08x" % addr, "src": src, "level": 0, "status": "compile_error", "error": repr(e)[:300]}
            r_ = next((x for x in recs_ if int(x["addr"], 16) == addr), None)
            if r_ is None:
                return {"addr": "0x%08x" % addr, "src": src, "level": 0, "status": "no_function",
                        "error": "%s has no block for 0x%08x" % (src, addr)}
            symbol = symbol or r_.get("symbol")
            # the TU's other verified functions are separate functions of the original: a call to one is a call to its
            # address, as when the function is checked from its own source (where they are declared, not defined), not
            # our copy run in place. Bound by name (MSVC's mangling; clang's where it is the same); explicit lines win
            if "treeext" not in EQUIV_OFF:
                ext_ = {x["symbol"]: int(x["addr"], 16) for x in recs_
                        if x.get("symbol") and int(x["addr"], 16) != addr and x.get("symbol") != symbol}
                mapping = dict(ext_, **(mapping or {}))
                TREE_EXTERNAL.clear()
                TREE_EXTERNAL.update(ext_)
            if obj_path is None and not native:
                obj_path, err_ = tree_tu.compile_tu(src)
                if obj_path is None:
                    return {"addr": "0x%08x" % addr, "src": src, "level": 0, "status": "compile_error", "error": err_}
            # (a TU declares one name differently in different wrapped blocks: the function's own declarations are the
            # TU's shared part, before its first block, and its block)
            TREE_TEXT[src] = tree_tu.unit_text(src, addr)
            TREE_ADDR.append(addr)
            # (hash1) the code hash of the object this run checks (tools/code_hash.py): `tree_tu.py hash --proven`
            # records a block's new hash only from a run of the code as it is now
            tcode = None
            if plain and hasattr(tree_tu, "proof_code") and (not symbol or symbol == r_.get("symbol")):
                try:
                    tcode = tree_tu.proof_code(src, addr, native, recs_)
                except Exception as e:      # noqa: BLE001 - no hash: the report just can't prove a hash
                    tcode = {"error": repr(e)[:300]}
            try:
                rep_ = _verify(src, addr, symbol, flags, n_inputs, max_inputs, mapping, max_level, max_steps, use_names,
                               clang, obj_path, keep_runs, time_budget, conventions, level3_fn, seeds, native,
                               src_lines=tree_tu.block_lines(src, addr), view_only=view_only)
                if tcode is not None and isinstance(rep_, dict) and not view_only:
                    # (integ1, D37) the checker's own digest and the queue job: what the proof ledger records
                    rep_["tree_code"] = dict(tcode, n_inputs=n_inputs, checker=_checker_digest(),
                                             job=os.environ.get("JOBQ_JOB"))
                    if rep_.get("view"):
                        rep_["tree_code"]["view"] = rep_["view"]
                return rep_
            finally:
                TREE_TEXT.pop(src, None)
                TREE_ADDR.pop()
                TREE_EXTERNAL.clear()
    return _verify(src, addr, symbol, flags, n_inputs, max_inputs, mapping, max_level, max_steps, use_names, clang,
                   obj_path, keep_runs, time_budget, conventions, level3_fn, seeds, native, view_only=view_only)


def _canon(x):
    """A JSON-stable form of X (dict keys as strings, sorted; sets and tuples as lists; ints of addresses as they are)."""
    if isinstance(x, dict):
        return {str(k): _canon(v) for k, v in sorted(x.items(), key=lambda kv: str(kv[0]))}
    if isinstance(x, (set, frozenset)):
        return sorted((_canon(v) for v in x), key=lambda v: json.dumps(v, sort_keys=True))
    if isinstance(x, (list, tuple)):
        return [_canon(v) for v in x]
    return x


VIEW_VERSION = 1
SHARD = [0, 1]       # (integ5, D155c) [K, N]: this run is shard K of N of one proof (`--shard K/N`; [0, 1]: a whole run)
PROOF_DRAW_LIMIT = 10000    # (integ1, D62) inputs a proof-sized run may draw to compare --inputs of them
PROOF_DRAW_CAP = 40000      # (integ2, D69, D81: was 30,000) past it, for inputs that time out, at most this many


def _checker_digest():
    with open(os.path.abspath(__file__), "rb") as f:
        h = hashlib.sha1(f.read())
    h.update(b"\0xbsyms " + xbsyms_digest().encode())      # (integ2, D101) the XDK list it binds with
    pf_ = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pre_field.py")
    if os.path.exists(pf_):
        # (integ7, item 8) the object-word contracts' probe and census decide level 2 too: a change there is a new checker
        with open(pf_, "rb") as f:
            h.update(b"\0pre_field " + hashlib.sha1(f.read()).hexdigest().encode())
    return h.hexdigest()[:12]


def checker_view(native, fsym, sig, ret_kind, void_eax, convs, rep, psizes, decls, issues):
    """(integ1, D42) The checker's view of a function: what equiv.py's verdict depends on besides the code (the code is
    tools/code_hash.py's): the signature it compares (cc, ret, params, param_types, varargs: for a C name from our
    declarations' text), the return kind it settled on (the return note's outcome) and whether a void function's eax is
    compared, the register conventions, the level-2 bindings (symbol -> address and how it was bound), the pointee sizes
    of every callee's pointer parameters (the sizeof probe), our declarations of the callees, the natively narrowed
    parameter words and the level-2 issues and conflicts by kind. A change to any of them is a different check of the
    same code: `tree_tu.py check/verify` recompute it and report `view_changed` against the block's recorded `@v`.
    Returns (digest: 12 hex, the canonical dict)."""
    l2 = rep.get("level2") or {}
    v = {"version": VIEW_VERSION, "mode": "wine" if native else "msvc", "symbol": fsym[0], "sig": sig,
         "ret_kind": ret_kind, "void_eax": bool(void_eax),
         "conventions": {"0x%08x" % a: list(c) for a, c in (convs or {}).items()},
         "bindings": {n: [m_.get("addr"), m_.get("how")] for n, m_ in (l2.get("mapping") or {}).items()},
         "pointee_sizes": {"0x%08x" % a: d for a, d in (psizes or {}).items()},
         "decls": {"0x%08x" % a: d for a, d in (decls or {}).items()},
         "narrow": {"0x%08x" % a: d for a, d in NATIVE_NARROW.items()} if native else {},
         "issues": sorted({(i.get("kind"), str(i.get("symbol") or i.get("target") or "")) for i in issues}),
         "conflicts": len(l2.get("conflicts") or [])}
    if rep.get("pre"):
        v["pre"] = list(rep["pre"])       # (integ1, D54) what the proof assumed about its inputs
    if rep.get("post"):
        # (integ8, D165; rev5) a postcondition (return items and out-parameter items alike) is part of what the proof
        # checked: callers rely on it through this view (an equivalent callee's equiv line, a matches callee's post
        # line), so a post added or edited after a proof is another view (re-proved, never carried: it is in `rest`)
        v["post"] = list(rep["post"])
    if rep.get("vclass"):
        # (integ9, D177) the class evidence that pins argument splits (the lines and what they resolved to: the call,
        # its pop, the vftables read): an edit, or another resolution, is another check
        v["vclass"] = rep["vclass"]
    if rep.get("callee_posts"):
        # (integ8, D165) the callees' return postconditions this run's stubs draw inside (direct calls only), each with
        # the callee's domain and the ledger line that accepts it: a callee re-proved, its post edited or revoked is
        # another check of this code
        v["callee_posts"] = rep["callee_posts"]
    if (EQUIV_OFF - {""}) or (EQUIV_ON - {""}):
        # (integ1, rev3) a run with non-default switches is another check (no default-run view equals it)
        v["switches"] = {"off": sorted(EQUIV_OFF - {""}), "on": sorted(EQUIV_ON - {""})}
    c = _canon(v)
    return hashlib.sha1(json.dumps(c, sort_keys=True).encode()).hexdigest()[:12], c


VIEW_DECLARITY = [False]    # (integ6, D159; rev5) a view-only run also reports decl_arity (hash --carry's level-2 check)
VIEW_ENTRY_KEYS = ("decls", "pointee_sizes", "bindings")     # (integ6, D159) the view's per-callee / per-symbol maps


def _h10(x):
    return hashlib.sha1(json.dumps(x, sort_keys=True).encode()).hexdigest()[:10]


def view_parts(c):
    """(integ6, D159) The checker view C (checker_view's canonical dict) in parts a carry can compare: `rest`, one hash of
    every key but the three entry maps (any change there, or any key added later, is a change of the rest: default-deny),
    and per entry of `decls` / `pointee_sizes` (callee address -> hash of its value) and `bindings` (hash of the symbol
    -> hash of its binding). Hashes and addresses only (the ledger holds no names)."""
    rest = {k: v for k, v in c.items() if k not in VIEW_ENTRY_KEYS}
    out = {"rest": _h10(rest)}
    for k in ("decls", "pointee_sizes"):
        out[k] = {a: _h10(v) for a, v in (c.get(k) or {}).items()}
    out["bindings"] = {_h10(n): _h10(v) for n, v in (c.get("bindings") or {}).items()}
    return out


def l2_parts(rep):
    """(integ6, D159; rev5) the level-2 outcome a carry must find unchanged: whether level 2 passed, and a hash of its
    issues and of the declared-arity findings (decl_arity reads every callee's declaration, reached or not)"""
    l2 = rep.get("level2") or {}
    return {"ok": bool(l2.get("ok")),
            "issues": _h10(sorted(json.dumps(i, sort_keys=True, default=str) for i in l2.get("issues") or [])),
            "decl_arity": _h10(sorted(json.dumps(d, sort_keys=True, default=str) for d in rep.get("decl_arity") or []))}


def touched_sets(ours, resolved, how):
    """(integ6, D159) What a check's runs depended on among the view's entries: `callees`, every call / tail-jump target
    either side reached (TOUCHED_CALLS: the only place a callee's declaration and pointee sizes are read), and `symbols`
    (hashed as in view_parts), every bound symbol except those our code references only by calls (REL32) whose bound
    address no run reached: a data reference, a symbol bound to a reached callee, or one with no reference at all counts
    as touched (default-deny)."""
    refs = {}
    for _off, sym, typ, _a in ours.relocs + ours.local_relocs():
        if sym is not None:
            refs.setdefault(sym[0], set()).add(typ)
    reached = {"0x%08x" % (t & M32) for t in TOUCHED_CALLS}
    call_only = {n for n in how if refs.get(n) and refs[n] == {REL32} and n in resolved and
                 "0x%08x" % resolved[n] not in reached}
    return {"callees": sorted(reached), "symbols": sorted(_h10(n) for n in how if n not in call_only)}


def _verify(src, addr, symbol=None, flags=(), n_inputs=64, max_inputs=256, mapping=None, max_level=3,
            max_steps=50000, use_names=True, clang=False, obj_path=None, keep_runs=False, time_budget=120,
            conventions=None, level3_fn=None, seeds=None, native=False, src_lines=None, view_only=False):
    """verify() (SRC_LINES: the lines its directives are read from, default all of SRC).

    seeds: run only these random seeds (a regression case for one input out of thousands); EQUIV_SEEDS=1,2 too.
    level3_fn: run this instead of the fuzzing level 3 (tools/equiv_replay.py replays recorded game states);
    it gets the same setup as level3() as keyword arguments and its result is returned as rep["replay"]."""
    t0 = time.time()
    if not seeds and ONLY_SEEDS:
        seeds = sorted(ONLY_SEEDS)      # (round 8) EQUIV_SEEDS=5102 runs seed 5102 whatever --inputs says
    if seeds:
        n_inputs = max(n_inputs, max(seeds) + 1)
    max_inputs = max(max_inputs, n_inputs)      # (--inputs 3000 asks for at least that many)
    prog = Program.get()
    size, tname = prog.funcs[addr]
    rep = {"addr": "0x%08x" % addr, "src": src, "target": tname, "level": 0, "status": "fail",
           # (integ1, rev3) the non-default switches this run had: a proof needs none (tree_tu.proves, wine_gate.judge)
           "equiv_off": sorted(EQUIV_OFF - {""}) + work_knobs_set(), "equiv_on": sorted(EQUIV_ON - {""})}
    explicit = dict(mapping or {})
    conv_lines = list(conventions or [])
    dead_lines = []             # `// equiv-dead: +0x52 taken, +0x61 not taken: why` (hand-reviewed)
    pre_lines = []              # (integ1, D54) `// pre: notnan(*arg1+0x0..0x40)`: the function's input contract
    post_lines = []             # (integ4) `// post: lt(*arg3, *this+0xc68) when ret`: what it returns through out-params
    vclass_lines = []           # (integ9, D177) `// vclass: +0x6f .?AUIControllerInputPoint@core@@ EVIDENCE`
    if src_lines is not None or src and os.path.exists(src):
        for line in (src_lines if src_lines is not None else open(src, errors="replace")):
            m = re.match(r"\s*//\s*equiv-map:\s*(\S+)\s*=\s*(0x[0-9a-fA-F]+)", line)
            if m:
                explicit.setdefault(m.group(1), int(m.group(2), 16))
            m = re.match(r"\s*//\s*equiv-conv:\s*(\S+)\s+(.+?)\s*$", line)
            if m:
                conv_lines.append((m.group(1), m.group(2).split()))
            m = re.match(r"\s*//\s*equiv-dead:\s*(.+?)\s*$", line)
            if m and "declared" not in EQUIV_OFF:
                dead_lines.append(m.group(1))
            m = re.match(r"\s*//\s*pre:\s*(.+?)\s*$", line)
            if m and "pre" not in EQUIV_OFF:
                pre_lines.append(m.group(1))
            m = re.match(r"\s*//\s*post:\s*(.+?)\s*$", line)
            if m and "post" not in EQUIV_OFF:
                post_lines.append(m.group(1))
            m = re.match(r"\s*//\s*vclass:\s*(.+?)\s*$", line)
            if m and "vclass" not in EQUIV_OFF:
                vclass_lines.append(m.group(1))
    # ---- level 1
    tmp = None
    if obj_path is None:
        tmp = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build")) if os.path.isdir(os.path.join(ROOT, "build")) \
            else tempfile.TemporaryDirectory()
        try:
            if native:
                obj_path = compile_native(src, tmp.name, flags)
            else:
                obj_path = compile_obj(src, DEFAULT_FLAGS + list(flags), tmp.name)
        except CompileError as e:
            rep.update(status="compile_error", error=str(e), time=round(time.time() - t0, 2))
            tmp.cleanup()
            return rep
    obj = Obj(obj_path)
    if tmp:
        tmp.cleanup()
    rep["native"] = bool(native)
    # (round 7: a function wrapped in `namespace fn_<addr>` in a merged tree object has other mangled names
    # than its source's equiv-map / equiv-conv lines say)
    ren = _tree_names(obj, list(explicit) + [n for n, _ in conv_lines])
    explicit.update({ren[n]: a_ for n, a_ in list(explicit.items()) if n in ren})
    conv_lines = [(ren.get(n, n), l_) for n, l_ in conv_lines]
    rep["level1"] = {"ok": True}
    if clang:
        rep["level1"]["clang"] = clang_check(src)
    target = prog.read(addr, size)
    mobj = msym = None
    if native and "natmap" not in EQUIV_OFF:
        # (round 18, natmap) the MSVC object of the same source: it names the function under test and binds the
        # symbols (below); a function whose name carries no address (`vfunc_3`) is otherwise picked by byte
        # similarity, which for clang's code can pick a constructor it calls
        try:
            tmp_m = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build") if os.path.isdir(os.path.join(ROOT, "build")) else None)
            mobj = Obj(compile_obj(src, DEFAULT_FLAGS + list(flags), tmp_m.name))
            tmp_m.cleanup()
            msym = pick_symbol(mobj, addr, target, symbol)
        except (CompileError, Exception):    # noqa: BLE001 - the MSVC object is an aid, not a requirement
            mobj = msym = None
    ddtor_wrapped = False
    if (native and msym is not None and "ddtor" not in EQUIV_OFF and msym[0].startswith("??_G")
            and msym[0].endswith("PAXI@Z") and not any(s_[0] == msym[0] for s_ in obj.functions())):
        # (round 25, nf5, ddtor) The original is a scalar deleting destructor; clang emits none (only the complete
        # destructor), so the function it was paired with was the wrong one: its first call is the base destructor's
        # where the original's is `operator delete`. The Wine build gets a synthesized one from the same recipe
        # (wine_link.deleting_destructors, applied where MSVC's own `??_G` calls exactly the complete destructor and
        # `operator delete`): the clang side is compiled with that function appended.
        dtor_ = "??1" + msym[0][4:-len("PAXI@Z")] + "@XZ"
        called_ = _obj_callees(mobj, msym)
        if called_ == sorted({dtor_, "??3@YAXPAX@Z"}) and any(s_[0] == dtor_ for s_ in obj.functions()):
            tmp_w = tempfile.TemporaryDirectory(dir=os.path.join(ROOT, "build") if os.path.isdir(os.path.join(ROOT, "build")) else None)
            ddtor_wrapped = True
            try:
                obj = Obj(compile_native(src, tmp_w.name, flags, tail_asm=deleting_wrapper_asm(msym[0], dtor_)))
            except CompileError as e:
                rep.update(status="compile_error", error=str(e), time=round(time.time() - t0, 2))
                tmp_w.cleanup()
                return rep
            tmp_w.cleanup()
    fsym = pick_symbol(obj, addr, target, symbol)
    if msym is not None:
        same = [s_ for s_ in obj.functions() if s_[0] == msym[0]]
        if not same and "mnret" not in EQUIV_OFF:
            same_ = pick_symbol(obj, addr, b"", msym[0]) if native else None   # (the M <-> N float return only)
            same = [same_] if same_ is not None and same_[0] != msym[0] and len(same_[0]) == len(msym[0]) else []
        if same:
            fsym = same[0]
    if fsym is None:
        rep.update(status="no_function", error="no function body in the object")
        return rep
    rep["symbol"] = fsym[0]
    rep["level"] = 1
    ours = Ours(obj, fsym)
    # Functions our source names (FUN_00269b10, ...) are functions even where functions.csv has no entry
    # for them: a jmp there from the original is a tail call, not a chunk of the function.
    oview = CodeView(prog.read, addr, (addr, addr + size), prog)
    for s_ in obj.syms.values():
        if s_[2] <= 0 and use_names:
            na = name_address(prog, s_[0])
            if na and prog.text[0] <= na[0] < prog.text[1] and not (addr <= na[0] < addr + size):
                oview.extra_starts.add(na[0])
    for n_, a_ in explicit.items():
        if prog.text[0] <= a_ < prog.text[1] and not (addr <= a_ < addr + size):
            oview.extra_starts.add(a_)
    oview.build()
    oview.declared_dead = _declared_dead(oview, dead_lines)
    orefs = original_refs(prog, oview, size)
    RET_POSTS_ACTIVE.clear()
    cps_ = {}
    for t_ in sorted({t_ for _a, k_, t_ in orefs if k_ == "call"}):
        if t_ in CALLEE_POSTS:
            # (integ8, D165) a direct callee's accepted return postcondition: the stubs draw inside it, and the view
            # names it with its domain and the accepting line
            RET_POSTS_ACTIVE[t_] = CALLEE_POSTS[t_][0]
            cps_["0x%08x" % t_] = CALLEE_POSTS[t_][1]
    if cps_:
        # (rev5) the view names the evidence's identity (post and domain lines, kind, mode, code, view), never the
        # accepting run: a re-proof of an unchanged callee leaves its callers' views alone; the line keys are reported
        rep["callee_posts"] = cps_
        lk_ = {a_: k_ for (t_, m_, _o), k_ in _RET_POST_KEYS.items() for a_ in ["0x%08x" % t_]
               if a_ in cps_ and m_ == ("wine" if native else "msvc")}
        if lk_:
            rep["callee_post_lines"] = lk_
    VCLASS_PINS.clear()
    vclass_bad_ = []
    if vclass_lines:
        # (integ9, D177) class evidence for an indirect call's pop: it pins the argument split there (splitpin)
        vres_ = []
        for l_ in vclass_lines:
            r_, why_ = vclass_pop(prog, addr, l_)
            if r_ is None:
                vclass_bad_.append({"kind": "vclass_bad", "why": "`// vclass: %s`: %s" % (l_, why_)})
            else:
                VCLASS_PINS[r_[0]] = r_[1]
                vres_.append([l_, "0x%08x" % r_[0], r_[1], r_[2]])
        rep["vclass"] = vres_
    # first link with locals only, so that alignment can read our code
    ours.link({})
    resolved, how, conflicts, exact = resolve_symbols(prog, ours, oview, orefs, explicit, use_names,
                                                      local_ordered=ddtor_wrapped, native=bool(native))
    native_notes = []
    if native:
        # (round 18) clang's section symbols (`.rdata` +offset: a jump table, a literal, a switch's case table) are its
        # own local data, never an original address a pairing rule found
        for n_ in [n_ for n_ in resolved if n_.startswith(".")]:
            del resolved[n_]
            how[n_] = "local section"
        # (perf1, xmmconst) clang's SSE code loads 16-byte constant-pool entries (`__xmm@<32 hex digits>`: the sign
        # mask of a negation, the absolute-value mask, the 2^52 bias of an unsigned conversion) that MSVC 7.1's x87
        # code never has: they are our object's own read-only data, never an original address
        for n_ in [n_ for n_ in list(resolved) + [k_ for k_, v_ in how.items() if v_ == "unresolved"]
                   if n_.startswith(("__xmm@", "__ymm@")) and "xmmconst" not in EQUIV_OFF]:
            resolved.pop(n_, None)
            how[n_] = "local constant"
    if native and "natmap" not in EQUIV_OFF and mobj is not None:
        # (round 18, natmap) clang's code pairs badly with the original's (`lea ecx, [0]; mov [esp+4], ecx` for a
        # `push offset`), so the instruction-pairing rules that bind a symbol to an address (a type descriptor, a
        # literal, a stub class's RTTI) don't work on it. The MSVC object of the same source is what level 2 proved:
        # the names it bound are bound the same way here (clang's mangling matches MSVC's for the same declarations)
        try:
            mours = Ours(mobj, msym)
            mours.link({})
            r_m, how_m, _, _ = resolve_symbols(prog, mours, oview, orefs, explicit, use_names)
            ours_fn = {s_[0] for s_ in obj.syms.values() if s_[2] > 0 and s_[3] == 0x20}   # run in place
            if "lstatic" not in EQUIV_OFF:
                # (round 25, nf5, lstatic) a function-local static is `?k1@?HM@??FUN_x@...@4MA` in MSVC's mangling and
                # `?k1@?1??FUN_x@...@4MA` in clang's (the scope token differs): the same variable, so it takes the
                # binding the MSVC object's pairing found (clang's own pairing bound `k1` to a float literal)
                def _lskey(n_):
                    m_ = re.match(r"^\?(\$?[^@?]+)@\?[^?]*?\?\?(.+)$", n_)
                    return m_.groups() if m_ else None
                mkeys = defaultdict(list)
                for n_ in r_m:
                    k_ = _lskey(n_)
                    if k_:
                        mkeys[k_].append(n_)
                for s_ in obj.syms.values():
                    k_ = _lskey(s_[0])
                    if k_ and s_[0] not in r_m and len(mkeys.get(k_, ())) == 1 and s_[0] not in ours_fn:
                        r_m[s_[0]] = r_m[mkeys[k_][0]]
                        how_m[s_[0]] = how_m.get(mkeys[k_][0], "?")
                if "lstaticbr" not in EQUIV_OFF:
                    # (tri2, lstaticbr) inside a tree namespace the two manglings' back-references differ too (MSVC
                    # `...@Prop_1e2940@3@H@Z@4IA` after `?EA@`, clang `...@2@H@Z@4IA` after `?1`): a second pass with the
                    # back-reference digits taken out of the key, for the names the exact key left unbound (one
                    # candidate only). Clang's own pairing had bound 0x001e2940's guard `$S1` to a float literal
                    def _lsbr(k_):
                        return (k_[0], re.sub(r"(?<=@)\d+(?=[@A-Z])", "#", k_[1])) if k_ else None
                    cnames_ = {s_[0] for s_ in obj.syms.values()}
                    bkeys = defaultdict(list)
                    for n_ in r_m:
                        k_ = _lsbr(_lskey(n_))
                        if k_ and n_ not in cnames_:
                            bkeys[k_].append(n_)
                    for s_ in obj.syms.values():
                        k_ = _lsbr(_lskey(s_[0]))
                        if k_ and s_[0] not in r_m and s_[0] not in ours_fn and len(bkeys.get(k_, ())) == 1:
                            r_m[s_[0]] = r_m[bkeys[k_][0]]
                            how_m[s_[0]] = "lstaticbr:" + how_m.get(bkeys[k_][0], "?")
                if "lsguard" not in EQUIV_OFF:
                    # (integ3, lsguard) a function-local static's guard word is `$S<n>`, and the two compilers number
                    # it differently (clang per function from 1, MSVC 7.1 by a counter over the translation unit:
                    # 0x000418f0's only guard is clang's `$S1`, MSVC's `$S3`). The guards of one function pair by
                    # their order, only when both objects define the same number of guards for that function and
                    # MSVC's pairing bound every one of them; the guard bits each static tests and sets are still
                    # compared (a static initialised under another bit fails as before)
                    def _gkey(n_):
                        m_ = re.match(r"^\?\$S(\d+)@", n_)
                        k_ = _lskey(n_) if m_ else None
                        # (the enclosing function's mangling, back-reference digits taken out as lstaticbr does)
                        return (re.sub(r"(?<=@)\d+(?=[@A-Z])", "#", k_[1]), int(m_.group(1))) if k_ else None
                    cguard_, mguard_ = defaultdict(list), defaultdict(list)
                    for s_ in obj.syms.values():
                        g_ = _gkey(s_[0])
                        if g_ and s_[0] not in ours_fn and s_[2] > 0:
                            cguard_[g_[0]].append((g_[1], s_[0]))
                    for s_ in mobj.syms.values():
                        g_ = _gkey(s_[0])
                        if g_ and s_[2] > 0:
                            mguard_[g_[0]].append((g_[1], s_[0]))
                    for fk_, cl_ in cguard_.items():
                        ml_ = sorted(set(mguard_.get(fk_, ())))
                        cl_ = sorted(set(cl_))
                        if len(ml_) != len(cl_) or not all(m_[1] in r_m for m_ in ml_):
                            continue
                        for (_, cn_), (_, mn_) in zip(cl_, ml_):
                            if cn_ not in r_m:
                                r_m[cn_] = r_m[mn_]
                                how_m[cn_] = "lsguard:" + how_m.get(mn_, "?")
            if "treeblk" not in EQUIV_OFF and TREE_ADDR:
                # (tri2, treeblk) a block-scope `extern const float zero_d94e0;` in a function of a wrapped block names
                # the global `?zero_d94e0@@3MB` for MSVC 7.1 and `?zero_d94e0@fn_000d94e0@@3MB` for clang (the innermost
                # enclosing namespace, as the standard says): one variable, so clang's name takes the MSVC object's
                # binding (tree namespaces are not part of a name; same type code after `@@`; one candidate only)
                have_ = {s_[0] for s_ in obj.syms.values()}
                mk_ = defaultdict(list)
                for n_ in r_m:
                    if n_.startswith("?") and n_ not in have_:
                        k_ = _tree_key(n_)
                        if k_:
                            mk_[(k_, n_.rsplit("@@", 1)[-1])].append(n_)
                for s_ in obj.syms.values():
                    n_ = s_[0]
                    if s_[2] > 0 or n_ in r_m or not n_.startswith("?") or not re.search(r"@fn_[0-9a-f]{8}@", n_):
                        continue
                    k_ = _tree_key(n_)
                    hit_ = mk_.get((k_, n_.rsplit("@@", 1)[-1])) if k_ else None
                    if hit_ and len(hit_) == 1:
                        r_m[n_] = r_m[hit_[0]]
                        how_m[n_] = "treeblk:" + how_m.get(hit_[0], "?")
            for n_, a_ in r_m.items():
                if n_ in ours_fn:
                    continue
                if n_ not in resolved or resolved[n_] != a_:
                    if n_ in resolved:
                        native_notes.append("%s: clang pairing %s, MSVC object's binding 0x%08x" % (
                            n_, "0x%08x" % resolved[n_], a_))
                    resolved[n_] = a_
                    how[n_] = "msvc:" + how_m.get(n_, "?")
        except (CompileError, Exception) as e_:    # noqa: BLE001 - the MSVC object is an aid, not a requirement
            native_notes.append("no MSVC binding map: %s" % str(e_)[:120])
    ours.orig_addr = addr
    ours.link(resolved)
    rview = CodeView(ours.read, ours.func_addr, (ours.func_addr, ours.func_addr + ours.func_len), prog,
                     is_ours=True)
    rview.native = bool(native)      # (round 18) clang's object: reserved call frames, its own helpers
    rview.fn_starts = sorted(ours.sec_addr[s_[2]] + s_[1] for s_ in obj.functions() if s_[2] in ours.sec_addr)
    rview.build()
    ours_bytes = ours.bytes_at(addr, resolved)
    rep["byte_identical"] = ours_bytes == target or ours_bytes == strip_padding(target)
    # ---- level 2
    ours.orig_addr = addr
    issues = level2(prog, orefs, oview, ours, resolved, how, rview)
    if native:
        # level 2 compares references with the MSVC object's (proven separately); clang's differ in form (section
        # symbols, `lea` of a symbol, its own helper calls): what matters here is behaviour, level 3
        native_notes += ["level 2 skipped for clang's object: %s %s" % (i["kind"], i.get("symbol") or i.get("target"))
                         for i in issues][:12]
        issues = []
    if "initbytes" not in EQUIV_OFF:
        # (round 15) a global our source defines that binds to an original address: level 3 reads the original's
        # bytes there, so its initializer is never compared; the native build starts with ours
        from verify_relocs import initializer_diffs
        msizes = None
        if native and mobj is not None and "initsize" not in EQUIV_OFF:
            from verify_relocs import defined_data
            msizes = {n_: v_[2] for n_, v_ in defined_data(mobj.data).items()}
        issues += initializer_diffs(obj.data, resolved, prog.read, sizes=msizes)
    # an immediate that merely looks like an address may legitimately be computed differently: warn only
    warnings = [i for i in issues if i["kind"] in SOFT_L2]
    issues = [i for i in issues if i["kind"] not in SOFT_L2]
    rep["level2"] = {"ok": not issues, "issues": issues[:20], "warnings": warnings[:10], "native_notes": native_notes,
                     "mapping": {n: {"addr": "0x%08x" % resolved[n] if n in resolved else None, "how": how[n]}
                                 for n in how},
                     "conflicts": conflicts[:10]}
    if "declarity" not in EQUIV_OFF and not native and (not view_only or STRICT_DECL or VIEW_DECLARITY[0]):
        # (round 23, declarity) callees whose stack arity our declaration states wrongly: reported; a failure with
        # --strict-decl only (existing promotions keep their status). MSVC mode only: clang's object binds its own
        # symbols by pairing (a destructor call MSVC inlined pairs with another callee), so its names can't be judged
        try:
            convs_da, _ = resolve_conventions(prog, conv_lines, ours, resolved, addr, fsym)
            da = decl_arity(prog, obj, fsym, resolved, convs_da, src, flags, native)
        except Exception as e_:     # noqa: BLE001 - a diagnostic: never fail the check because of it
            da = []
            rep["decl_arity_error"] = str(e_)[:200]
        rep["decl_arity"] = da
        if da and STRICT_DECL:
            bad_da = [dict(d_, kind="decl_arity_" + d_["kind"]) for d_ in da]
            issues = issues + bad_da
            rep["level2"]["issues"] = rep["level2"]["issues"] + bad_da
            rep["level2"]["ok"] = False
    if not issues:
        rep["level"] = 2
    if max_level < 3 and not view_only:
        rep["status"] = "draft" if not issues else "fail"
        rep["time"] = round(time.time() - t0, 2)
        return rep
    # ---- level 3
    sig = parse_signature(fsym[0])
    ret_kind = sig.get("ret") if sig else None
    if ret_kind is None and sig is not None and "cdeclret" not in EQUIV_OFF:
        # (round 27, cdeclret) a C name carries no return type: our declaration says it, as a C++ name's mangling
        # does (before: Ghidra's guess, which only hosts with build/farm/ghidra_c have, so a C-linkage void function
        # had eax compared as "return type unknown" on the others). The callers' use of eax still overrides it below.
        va_ = []
        ret_kind, dparams = decl_c_signature(src, fsym[0], varargs=va_)
        if ret_kind is not None:
            rep["return_note"] = "return type %s from our declaration (C name)" % ret_kind
        if dparams is not None and sig.get("params") is None:
            sig = dict(sig, ret=ret_kind, params=dparams)     # (our own argument layout: decl_layout)
            if va_ and va_[0]:
                # (tri1, cvarargs) a C-linkage varargs definition (`_FUN_0021f800`: `(S, fmt, ...)`, `// equiv-conv: esi
                # stack`): its fixed parameters and `varargs`, as a C++ name's mangling gives them. Before, `...` gave no
                # parameters at all and the convention's register argument was not set up (argument 1 of its first call wrong)
                sig["varargs"] = True
    if ret_kind is None:
        ret_kind = ghidra_ret_kind(addr)
    used, nsites = prog.callers_use_return(addr)
    if ret_kind is None and nsites:
        ret_kind = {"st0": "f64", "eax": "i32"}.get(used, "void")     # C name: infer from the callers
        rep["return_note"] = "return type inferred from %d call sites of the original" % nsites
    if ret_kind == "void" and used:
        rep["return_note"] = "our function returns void, but callers of the original use %s" % used
        ret_kind = "f64" if used == "st0" else "i32"
    # Reached only through a vtable or a function pointer, nobody can tell whether the callers use eax: when
    # we say void but the original leaves a meaningful value in eax, compare it anyway.
    void_eax = ret_kind == "void" and (addr in prog.virtual_funcs or nsites == 0)
    if ret_kind in ("b8", "i8", "i16") and "retwiden" not in EQUIV_OFF and prog.callers_read_full_eax(addr):
        # (round 26, sweep1, retwiden) our declaration returns a bool/char/short, but a direct caller of the original
        # reads all of eax (`cmp eax, 1`): the original returns an int, and clang leaves eax's upper bytes undefined
        rep["return_note"] = "declared %s, but the original's caller at 0x%08x reads all of eax: compared as int" % (
            {"b8": "bool", "i8": "char", "i16": "short"}[ret_kind], prog.callers_read_full_eax(addr)[0])
        ret_kind = "i32"
    if native and ret_kind in (None, "i32") and used == "eax" and "retwidth" not in EQUIV_OFF and \
            prog.callers_use_width(addr) < 32:
        # (round 21, retwidth) every caller reads only al/ax: the function returns a bool/char/short, whatever its (extern "C")
        # declaration lacks. The upper bytes of eax are not behaviour (clang's `setbe al; ret` leaves 0xffffff00)
        ret_kind = {8: "i8", 16: "i16"}[prog.callers_use_width(addr)]
        rep["return_note"] = "every caller of the original reads only %d bits of the return value" % prog.callers_use_width(addr)
    if native and void_eax and "natvoid" not in EQUIV_OFF:
        # (round 18, natvoid) the native callers are compiled from our sources, which declare this function void: none
        # reads the eax clang leaves (a caller that did would declare a return type)
        rep.setdefault("native_notes", []).append("eax of a void function reached through a vtable not compared")
        void_eax = False
    rep["signature"] = sig
    callees = {sym[0] for off, sym, typ, _ in ours.relocs if sym is not None and typ == REL32 and sym[0] in resolved}
    psizes = {}
    for n, d in pointee_sizes(src, flags, sorted(callees)).items():
        psizes[resolved[n]] = d
    # our declarations of the functions we call (they decide our side's stack effects)
    decls = {}
    for off, sym, typ, _ in ours.relocs + ours.local_relocs():
        if sym is not None and typ == REL32 and sym[0] in resolved:
            d_ = parse_signature(sym[0])
            if d_ is not None and d_.get("params") is None and d_.get("cc") == "cdecl" and "cdeclret" not in EQUIV_OFF:
                # (round 27, cdeclret) a C-linkage callee: our declaration's types, as a C++ callee's mangling gives them
                # (decl_layout of an `// equiv-conv` callee, natnarrow)
                r_, p_ = decl_c_signature(src, sym[0])
                if p_ is not None:
                    d_ = dict(d_, ret=r_, params=p_)
            decls.setdefault(resolved[sym[0]], d_)
    NATIVE_BOOL.clear()
    NATIVE_F64.clear()
    NATIVE_CI.clear()
    NATIVE_NARROW.clear()
    NATIVE_SRET[:] = [0, 0]
    if native:
        for n_, a_ in resolved.items():
            if n_.startswith("__CI") and a_ and prog.text[0] <= a_ < prog.text[1]:
                NATIVE_CI[n_[4:]] = a_
    global NATIVE_MODE
    NATIVE_MODE = bool(native)
    NATIVE_FRAME.clear()
    if native:
        NATIVE_FRAME.update(src=src, flags=list(flags), sym=fsym[0], obj=obj)
    global NATIVE_CTOR
    NATIVE_CTOR = bool(native) and fsym[0].startswith("??0")
    global NATIVE_DTOR
    NATIVE_DTOR = bool(native) and fsym[0].startswith(("??1", "??_G", "??_E"))
    if native and "natnarrow" not in EQUIV_OFF:
        # (round 19, natnarrow) a bool/char/short parameter of a callee our source declares: the callee reads its
        # low byte or word (the ABI says the caller extends, the original's caller leaves stale upper bits, and
        # the callee ignores them), so the upper bits of the pushed word are not compared. Trust: the declaration.
        bv_sizes = {}
        ndecls_ = decls
        if addr not in decls and "selfnarrow" not in EQUIV_OFF:
            # (integ2, selfnarrow) a function that calls itself: the recursive call's callee is this very function, whose
            # declaration is ours (the same trust as any callee's): its char/bool/short parameters are read at their
            # width (0x0030a9d0 passes its own char flag on: MSVC pushes the whole incoming slot, stale upper bytes and
            # all, clang zero-extends). Only when the original makes a direct call to itself
            size_ = prog.funcs[addr][0]
            if any(addr <= s_ < addr + size_ for s_ in prog.call_sites(addr)):
                own_ = parse_signature(fsym[0])
                if own_ is not None and own_.get("params"):
                    ndecls_ = dict(decls)
                    ndecls_[addr] = own_
        if "narrowstruct" not in EQUIV_OFF:
            # (round 22, narrowstruct) a by-value struct before the narrow parameter (`f(Name n, short value)`): its words
            # are counted (sizeof from a probe of our source), where the mapping used to stop at the struct
            bv_ = sorted({pt_.split(" ", 1)[1] for sg_ in ndecls_.values() if sg_ and sg_.get("params")
                          for k_, pt_ in zip(sg_["params"], sg_.get("param_types") or []) if k_ == "struct" and
                          pt_.startswith(("struct ", "class ", "union ")) and
                          any(x in ("b8", "i8", "i16") for x in sg_["params"])})
            if bv_ and src and os.path.exists(src):
                try:
                    bv_sizes = _probe_sizes(src, flags, bv_)
                except Exception:   # noqa: BLE001
                    bv_sizes = {}
        for t_, sg_ in ndecls_.items():
            if not sg_ or not sg_.get("params"):
                continue
            wi_, nm_ = 0, {}
            for k_, pt_ in zip(sg_["params"], (sg_.get("param_types") or []) + [""] * len(sg_["params"])):
                if k_ in ("b8", "i8"):
                    nm_[wi_] = 8
                elif k_ == "i16":
                    nm_[wi_] = 16
                elif k_ in ("i64", "f64"):
                    wi_ += 1
                elif k_ == "struct" and bv_sizes.get(pt_.split(" ", 1)[-1]):
                    wi_ += (bv_sizes[pt_.split(" ", 1)[-1]] + 3) // 4
                    continue
                elif k_ not in ("i32", "ptr", "f32"):
                    break
                wi_ += 1
            if nm_:
                NATIVE_NARROW[t_] = nm_
    if native and "fretwide" not in EQUIV_OFF:
        NATIVE_F64.update(t_ for t_, sg_ in decls.items() if sg_ and sg_.get("ret") == "f64")
    if native and "boolret" not in EQUIV_OFF:
        NATIVE_BOOL.update(t_ for t_, sg_ in decls.items() if sg_ and sg_.get("ret") == "b8")
        if NATIVE_BOOL:
            rep["level2"].setdefault("native_notes", []).append(
                "bool results of 0x%s are normalised to 0/1 on both sides (clang tests bit 0 only)" %
                ", 0x".join("%08x" % t_ for t_ in sorted(NATIVE_BOOL)))
    convs, bad = resolve_conventions(prog, conv_lines, ours, resolved, addr, fsym)
    if "thisdecl" not in EQUIV_OFF:
        # (round 17, thisdecl) a callee our source declares as a free __cdecl/__stdcall function that the original
        # takes `this` in ecx (verify_relocs.thiscall_decl_issue): the code is the same where ecx happens to hold it
        from verify_relocs import thiscall_decl_issue
        seen_ = set()
        for off, sym, typ, _ in ours.relocs + ours.local_relocs():
            if sym is not None and typ == REL32 and sym[0] in resolved and sym[0] not in seen_:
                seen_.add(sym[0])
                rec_ = thiscall_decl_issue(sym[0], resolved[sym[0]], prog, convs)
                if rec_:
                    bad.append(rec_)
    if native and convs and "convdef" not in EQUIV_OFF:
        # (round 24, convdef) a callee our source declares as a free cdecl/stdcall function with a register note
        # (`// equiv-conv: FUN_x ecx`) whose own verified definition is a member (thiscall) or __fastcall: the note
        # describes the original's call, but the Wine build compiles both sides from their declarations, so our call
        # pushes the word the definition reads from ecx (0x000e07c0 -> Stream::FUN_0008ef00, 0x00334c70 ->
        # Owner_334b00::FUN_00334b00: wine_conv_check check 9). Level-2 issue: the call must be spelled as the member
        seen_ = set()
        for off, sym, typ, _ in ours.relocs + ours.local_relocs():
            if sym is None or typ != REL32 or sym[0] not in resolved or sym[0] in seen_:
                continue
            seen_.add(sym[0])
            a_ = resolved[sym[0]]
            if a_ not in convs or a_ == addr:
                continue
            sn_ = sym[0]
            free_ = re.search(r"@@Y[AG]", sn_) or re.match(r"_\w+(@\d+)?$", sn_)
            if not free_:
                continue
            leaf_ = (_qualified(sn_) or sn_.lstrip("_").split("@")[0]).split("::")[-1]
            dc_ = _definition_conv(a_, [leaf_, "FUN_%08x" % a_])
            if dc_ in ("thiscall", "fastcall"):
                bad.append({"kind": "conv_note_vs_definition", "symbol": sn_, "target": "0x%08x" % a_,
                            "why": "declared a free function with the register note `%s`, but its definition is a %s: the "
                                   "Wine build passes the argument on the stack" % (" ".join(convs[a_]), dc_)})
    if convs:
        rep["conventions"] = {"0x%08x" % a: " ".join(v) for a, v in convs.items()}
    if bad:
        rep["level2"]["issues"] = rep["level2"]["issues"] + bad
        rep["level2"]["ok"] = False
        if rep["level"] == 2:
            rep["level"] = 1
        issues = issues + bad
    pre_specs, pre_bad = _parse_pre(pre_lines)
    pre_cited = False       # (integ4, D152b) the block's range contract carries its `// pre-callers:` census
    pre_rel = [it_ for it_ in pre_specs if _pre_relational(it_[5])]
    post_specs, post_bad = _parse_post(post_lines)
    text_p_ = ("\n".join(src_lines) if src_lines is not None else
               (open(src, errors="replace").read() if src and os.path.exists(src) else "")) if (post_lines or "post" not in EQUIV_OFF) else ""
    code_p_ = _strip_comments(text_p_)
    pbad_ = [{"kind": "post_unparsed", "why": b_} for b_ in post_bad]
    # (integ4, post; rev5) the items and the HULK_POST_* macros state one claim: each item's operator needs its macro and
    # a macro needs an item (tools/equiv64.py checks the operands against the record); a post item is never on a
    # parameter that isn't a pointer
    ops_items_ = sorted({("GE" if c_[3] else "GT") if c_[1] != float("-inf") else ("LE" if c_[4] else "LT")
                         for _n, c_ in post_specs if _n != "ret"})
    ops_macros_ = sorted(set(re.findall(r"\bHULK_POST_(GT|GE|LT|LE)\s*\(", code_p_)))
    if ops_items_ != ops_macros_:
        pbad_.append({"kind": "post_macro_mismatch", "why": "post items %s but HULK_POST macros %s" % (ops_items_, ops_macros_)})
    # (integ7, D165) return items and HULK_POST_RET_GT/GE/LT/LE(value, c) macros (one per return) state one claim
    ret_items_ = sorted({(("GE" if c_[3] else "GT"), c_[1]) if c_[1] != float("-inf") else
                         (("LE" if c_[4] else "LT"), c_[2]) for _n, c_ in post_specs if _n == "ret"})
    ret_macros_ = set()
    for op_, a_ in re.findall(r"\bHULK_POST_RET_(GT|GE|LT|LE)\s*\(([^;]*)\)", code_p_):
        try:
            ret_macros_.add((op_, _pre_num(a_.rsplit(",", 1)[1].rstrip(") "))))
        except (ValueError, IndexError):
            pbad_.append({"kind": "post_unparsed", "why": "HULK_POST_RET_%s(%s): constant" % (op_, a_)})
    if sorted(ret_macros_) != ret_items_:
        pbad_.append({"kind": "post_macro_mismatch", "why": "return post items %s but HULK_POST_RET macros %s" % (
            ret_items_, sorted(ret_macros_))})
    if ret_items_ and any(not re.match(r"\s*HULK_POST_RET_", x_) for x_ in re.findall(r"\breturn\b([^;]*);", code_p_)):
        # every return statement of the block returns through the macro (else a path returns unchecked)
        pbad_.append({"kind": "post_macro_mismatch", "why": "a return statement without HULK_POST_RET_*"})
    for n_, _c in post_specs:
        if n_ == "ret":
            continue
        if _pre_arg_word(sig, n_) is None or (((sig or {}).get("params") or [None] * n_)[n_ - 1] not in (None, "ptr")):
            pbad_.append({"kind": "post_unparsed", "why": "*arg%d: not a pointer parameter" % n_})
    if pbad_:
        issues = issues + pbad_
        rep["level2"]["issues"] = rep["level2"]["issues"] + pbad_
        rep["level2"]["ok"] = False
        if rep["level"] == 2:
            rep["level"] = 1
    if vclass_bad_:
        issues = issues + vclass_bad_
        rep["level2"]["issues"] = rep["level2"]["issues"] + vclass_bad_
        rep["level2"]["ok"] = False
        if rep["level"] == 2:
            rep["level"] = 1
    if post_specs:
        rep["post"] = list(post_lines)
    sig_l2_ = sig
    if not pre_lines and "pre" not in EQUIV_OFF:
        # (integ1, rev5) the macro without the contract: the builds trap where the proof compared freely
        text0_ = "\n".join(src_lines) if src_lines is not None else \
            (open(src, errors="replace").read() if src and os.path.exists(src) else "")
        if re.search(r"\bHULK_PRE_(NOTNAN|DEFNAN|RANGE|GT|GE|LT|LE)(_N)?\s*\(", _strip_comments(text0_)):
            bad0_ = {"kind": "trap_without_pre", "why": "HULK_PRE_* without a `// pre:` annotation in the block"}
            issues = issues + [bad0_]
            rep["level2"]["issues"] = rep["level2"]["issues"] + [bad0_]
            rep["level2"]["ok"] = False
    if pre_lines:
        # (integ1, D54) a block's input contract: the inputs that break it are repaired on both sides (level3), and the
        # source must state it as code too (HULK_PRE_NOTNAN, include/compat/pre.h), so the builds trap where it breaks
        rep["pre"] = list(pre_lines)
        text_ = "\n".join(src_lines) if src_lines is not None else \
            (open(src, errors="replace").read() if src and os.path.exists(src) else "")
        bad_ = [{"kind": "pre_unparsed", "why": "`// pre: %s`: %s" % ("; ".join(pre_lines), b_)} for b_ in pre_bad]
        # (integ2, D65) each condition the annotation names needs its own macro, and a macro needs its condition: a
        # notnan macro under a defnan contract traps on the default NaN the contract allows, a defnan macro under a
        # notnan contract computes on where the proof assumed no NaN
        code_ = _strip_comments(text_)
        conds_ = {it_[5] for it_ in pre_specs if not isinstance(it_[5], tuple)}
        # (integ3, D152; rev5) each range item and its HULK_PRE_RANGE/GT/GE/LT/LE macro state one claim: the macro's
        # parameter (by name, in the definition's parameter list) and constants must equal the item's, both ways
        rng_items_ = {((("g", it_[3]) if it_[1] == "glob" else ("o", it_[3], it_[5][5], it_[4] and (it_[4][0], it_[4][1][:5],
                                                                                              it_[4][1][5]))
                         if it_[1] == "othis" else it_[2]),
                       it_[5][:5] if it_[1] in ("glob", "othis") else it_[5])
                      for it_ in pre_specs if isinstance(it_[5], tuple)}
        rng_macros_, mbad_ = _pre_range_macros(code_)
        bad_ += [{"kind": "pre_unparsed", "why": w_} for w_ in mbad_]
        fexp_ = sorted({k_[1] for k_, _c in rng_macros_ if isinstance(k_, tuple) and k_[0] == "field"} |
                       {k_[2][0] for k_, _c in rng_macros_ if isinstance(k_, tuple) and k_[0] == "field" and k_[2]})
        oitems_ = sorted({it_[3] for it_ in pre_specs if it_[1] == "othis"})
        if fexp_ or oitems_:
            # (integ7, item 8; rev5 (c)) a field subject's 32-bit offset and type (tools/pre_field.py's probe of the
            # TU's i386 parse) pair its macro with a `*this+0xOFF.f32|i32` item: the macro names that very word
            pr_ = {}
            if fexp_:
                try:
                    import pre_field
                    pr_ = pre_field.probe(src, addr, fexp_) if src and os.path.exists(src) else \
                        {x_: "error: no source file to probe" for x_ in fexp_}
                except Exception as e_:     # noqa: BLE001
                    pr_ = {x_: "error: probe failed: %r" % (e_,) for x_ in fexp_}
            mapped_ = set()
            for k_, c_ in rng_macros_:
                if not (isinstance(k_, tuple) and k_[0] == "field"):
                    mapped_.add((k_, c_))
                    continue
                r_ = pr_.get(k_[1])
                if not isinstance(r_, tuple):
                    bad_.append({"kind": "pre_field_probe", "why": "HULK_PRE_* on %s: %s" % (k_[1], r_)})
                    continue
                off_, kind_, size_ = r_
                if size_ != 4 or kind_ not in ("f", "i"):
                    bad_.append({"kind": "pre_field_probe", "why": "HULK_PRE_* on %s: a %d-byte %s field (a contract "
                                 "word is a float or a signed 32-bit integer)" % (k_[1], size_, kind_)})
                    continue
                gk_ = None
                if k_[2]:
                    rg_ = pr_.get(k_[2][0])
                    if not isinstance(rg_, tuple) or rg_[2] != 4 or rg_[1] not in ("f", "i"):
                        bad_.append({"kind": "pre_field_probe", "why": "HULK_PRE_GUARD on %s: %s" % (k_[2][0], rg_)})
                        continue
                    gk_ = (rg_[0], k_[2][1][:5], rg_[1])
                mapped_.add((("o", off_, kind_, gk_), c_[:5]))
            rng_macros_ = mapped_
            if oitems_ and "precensus" not in EQUIV_OFF:
                # (integ7, item 8; rev5 (d)) the writers of the words: typed stores over the tree and raw stores in the
                # class's methods, each cited (`// pre-writers:`) or, a raw one, dismissed with a reason; a cited writer
                # the block calls directly refuses the items (its stub would keep the word in range for it)
                try:
                    import pre_field
                    cen_ = pre_field.census(src, addr, {it_[3]: it_[5] for it_ in pre_specs if it_[1] == "othis"}, text_,
                                            {it_[3]: it_[4] for it_ in pre_specs if it_[1] == "othis" and it_[4]})
                    rep["pre_field_census"] = {"typed": len(cen_["typed"]), "raw": len(cen_["raw"]),
                                               "family": len(cen_["family"]), "errors": cen_["errors"][:5],
                                               "ctors": ["0x%08x" % x_ for x_ in cen_.get("ctors", [])],
                                               "static": cen_.get("static", 0)}
                    unin_ = [x_ for x_ in cen_["missing"] if x_.startswith("pre_uninit")]
                    if unin_:
                        # (integ7, rev5 (a)) the initialization leg: a word no constructor stores is any stale value
                        bad_.append({"kind": "pre_uninit", "why": "object-word range items: %s" % "; ".join(unin_[:6])})
                    if [x_ for x_ in cen_["missing"] if not x_.startswith("pre_uninit")] or cen_["errors"]:
                        bad_.append({"kind": "pre_census", "why": "object-word range items: writers not cited (%s)%s" % (
                            "; ".join([x_ for x_ in cen_["missing"] if not x_.startswith("pre_uninit")][:10]), (" and TUs the census could not parse: %s" %
                                                               "; ".join(cen_["errors"][:5])) if cen_["errors"] else "")})
                    wr_ = {b_ for _t, _l, b_, _w in cen_["typed"] if b_ is not None} | {f_ for f_, _i, _w in cen_["raw"]} | \
                        pre_field.cited(pre_field.block_text(text_, addr))[0]
                    cw_ = pre_field.callee_writers(addr, wr_)
                    if cw_:
                        bad_.append({"kind": "pre_writer_callee", "why": "object-word range items: the block calls their "
                                     "writer(s) %s directly" % ", ".join("0x%08x" % x_ for x_ in cw_)})
                except Exception as e_:     # noqa: BLE001
                    bad_.append({"kind": "pre_census", "why": "object-word range items: census failed: %r" % (e_,)})
        if rng_items_ and "precensus" not in EQUIV_OFF:
            # (integ3, D152; rev5) a range contract cites every reference to the function (`// pre-callers: 0x...`, the
            # call sites and data words pre_callers finds), each judged by the reviewers against play3's evidence
            try:
                seen_, miss_ = _pre_census(addr, text_)
            except Exception as e_:     # noqa: BLE001
                seen_, miss_ = False, ["(census failed: %s)" % e_]
            pre_cited = bool(seen_ and not miss_)
            if not seen_ or miss_:
                bad_.append({"kind": "pre_census", "why": "range contract without `// pre-callers:` citing every reference "
                             "(missing: %s)" % ", ".join(m_ if isinstance(m_, str) else "0x%08x" % m_ for m_ in miss_[:20])})
            for g_ in sorted({it_[3] for it_ in pre_specs if it_[1] == "glob"}):
                # (integ4, D152b) a global's range cites every reference to the global (`// pre-writers: 0x...`: the
                # instructions and data words that read or store it, pre_callers of its address), judged against play3
                try:
                    cited_ = {int(x, 16) for l_ in text_.splitlines()
                              for m2_ in [re.match(r"^\s*//\s*pre-writers:\s*(.*)$", l_)] if m2_
                              for x in re.findall(r"0x[0-9a-fA-F]+", m2_.group(1))}
                    gm_ = [a2_ for a2_ in pre_callers(g_) if a2_ not in cited_]
                except Exception as e2_:     # noqa: BLE001
                    gm_ = ["(census failed: %s)" % e2_]
                if gm_ or not cited_:
                    bad_.append({"kind": "pre_census", "why": "range on the global 0x%08x without `// pre-writers:` citing "
                                 "every reference (missing: %s)" % (g_, ", ".join(m_ if isinstance(m_, str) else
                                                                                "0x%08x" % m_ for m_ in gm_[:20]))})
        if rng_items_ != rng_macros_:
            bad_.append({"kind": "pre_macro_mismatch", "why": "range items %s but macros %s" % (
                sorted(rng_items_ - rng_macros_), sorted(rng_macros_ - rng_items_))})
        if re.search(r"\bHULK_PRE\s*\(", code_):
            bad_.append({"kind": "pre_generic", "why": "HULK_PRE(cond) in a proven block: the checker can't read an "
                         "arbitrary condition (use HULK_PRE_RANGE/GT/GE/LT/LE)"})
        for c_ in sorted(conds_ or ({"notnan"} if not rng_items_ else set())):
            if not re.search(r"\bHULK_PRE_%s(_N)?\s*\(" % c_.upper(), code_):
                bad_.append({"kind": "pre_without_trap", "why": "`// pre: %s` without HULK_PRE_%s in the block: the "
                             "builds would compute on where the proof assumed the contract" % ("; ".join(pre_lines),
                                                                                                c_.upper())})
        for c_ in ("notnan", "defnan"):
            if c_ not in conds_ and re.search(r"\bHULK_PRE_%s(_N)?\s*\(" % c_.upper(), code_):
                bad_.append({"kind": "trap_without_pre", "why": "HULK_PRE_%s in the block without a `// pre: %s(...)` item"
                             % (c_.upper(), c_)})
        if pre_rel:
            # (integ4, x64bounds; rev5) a bound read from `this` per input is the x64 harness's (tools/equiv64.py); the
            # 32-bit runs don't model it yet: a block that states one is refused here (a matches block is not run here)
            bad_.append({"kind": "pre_relational", "why": "relational range items %s: only the x64 harness reads them"
                         % sorted((it_[2], it_[5]) for it_ in pre_rel)})
        for w_, kind_, n_, off_, end_, _c in pre_specs:
            if kind_ in ("arg", "parg") and _pre_arg_word(sig_l2_, n_) is None:
                bad_.append({"kind": "pre_unparsed", "why": "arg%d: no such parameter, or past a by-value struct" % n_})
        if bad_:
            issues = issues + bad_
            rep["level2"]["issues"] = rep["level2"]["issues"] + bad_
            rep["level2"]["ok"] = False
            if rep["level"] == 2:
                rep["level"] = 1
    try:
        rep["view"], view_ = checker_view(native, fsym, sig, ret_kind, void_eax, convs, rep, psizes, decls, issues)
        rep["view_parts"] = view_parts(view_)
    except Exception as e_:     # noqa: BLE001 - no view: the report can't record one (hash --proven refuses it)
        rep["view_error"], view_ = repr(e_)[:300], None
    if view_only:
        rep["view_detail"] = view_
        rep["status"] = "view" if not issues else "fail"
        rep["time"] = round(time.time() - t0, 2)
        return rep
    if level3_fn is not None:
        rep["replay"] = level3_fn(prog=prog, oview=oview, rview=rview, ours=ours, orefs=orefs, sig=sig,
                                  ret_kind=ret_kind, psizes=psizes, convs=convs, decls=decls, void_eax=void_eax,
                                  issues=issues)
        rep["time"] = round(time.time() - t0, 2)
        return rep
    # (round 9, ourglobal) the original's image words our code also reads (bound data symbols): a directed input
    # plants a fixed-address word only there (a float constant the original keeps in .data, `fld [0x49fbc4]`,
    # is a literal in ours: planting it changed the original alone)
    prog.ours_data = {t for k_, t, _ in our_refs(ours, resolved, rview)[0] if k_ == "data" and t is not None}
    if "x87conv" not in EQUIV_OFF:
        try:
            rep["x87_decl"] = x87_decl_scan(prog, oview, rview, ret_kind in ("f32", "f64"))
        except Exception as e_:     # noqa: BLE001 - a diagnostic: never fail the check because of it
            rep["x87_decl_error"] = str(e_)[:200]
    TOUCHED_CALLS.clear()
    l3 = level3(prog, oview, rview, ours, orefs, sig, ret_kind, n_inputs, max_inputs, max_steps, keep_runs,
                time_budget, psizes=psizes, convs=convs, decls=decls, void_eax=void_eax, seeds=seeds,
                pre=[it_ for it_ in pre_specs if not _pre_relational(it_[5])], pre_cited=pre_cited,
                post=post_specs)
    l3["touched"] = touched_sets(ours, resolved, how)
    rep["l2_parts"] = l2_parts(rep)
    rep["level3"] = l3
    if pre_specs and native and l3.get("pre_trap") != "fired" and not seeds:
        # (integ1, D54) --wine: an input that violates the contract must hit HULK_PRE_NOTNAN's trap in our code
        bad_ = {"kind": "pre_trap_missing", "why": "an input violating `// pre: %s` did not trap in our code (%s)" % (
            "; ".join(pre_lines), l3.get("pre_trap") or "not tried")}
        issues = issues + [bad_]
        rep["level2"]["issues"] = rep["level2"]["issues"] + [bad_]
        rep["level2"]["ok"] = False
    return level3_verdict(rep, l3, issues, post_specs, time_budget, t0)


def level3_verdict(rep, l3, issues, post_specs, time_budget, t0):
    """The verdict of a run from its level-3 result L3 and its level-2 ISSUES: status, class and promotable. (integ5,
    D155c) One function for a whole run and for a merge of a sharded proof's shards (tools/tree_tu.py merge_shards):
    the same rules read the merged counts."""
    post_specs = post_specs or []      # (integ10, D181) a report without `post` states none
    if post_specs and any(isinstance(x, str) for x in post_specs):
        # (integ8, D165) a merge passes the report's `post` lines: parsed here (return items and out-parameter items
        # have their own evidence rules below)
        post_specs = [("ret" if _POST_RET_ITEM.search(x) else "out", None) for x in post_specs]
    if l3["ok"] and rep["level"] == 2:
        rep["level"] = 3
    unp_ = sum((l3.get("statuses") or {}).get(k_, 0) for k_ in ("msplit_unpinned", "vsplit_unpinned"))
    if l3.get("unsupported"):
        rep["status"] = "unsupported" if not issues else "fail"
    elif l3["ok"] and not issues:
        rep["status"] = "equivalent"
        cov = l3["coverage"]
        if not rep["byte_identical"] and (l3["inputs_run"] < MIN_CONCLUSIVE or (
                cov["edges_total"] >= 6 and cov["edges_covered"] < MIN_COVERAGE * cov["edges_total"])):
            # no difference, but too little ran to call it equivalent
            rep["status"] = "inconclusive"
            rep["inconclusive"] = "only %d inputs ran to completion, branch coverage %d/%d" % (
                l3["inputs_run"], cov["edges_covered"], cov["edges_total"])
    else:
        rep["status"] = "fail"
        # (round 9) which levels failed (`level` is the highest one passed)
        rep["failed_levels"] = ([2] if issues else []) + ([3] if l3.get("inputs_failed") or not issues else [])
    pr_ = (l3.get("statuses") or {}).get("post_refuted", 0)
    if pr_:
        # (integ4, post; rev5) the original itself breaks the block's postcondition: the contract is wrong
        rep["status"] = "fail"
        rep["class"] = "post_refuted"
        rep["error"] = "[post_refuted] %d inputs: %s" % (pr_, l3.get("post_refuted_first"))
    if any(n_ == "ret" for n_, _c in post_specs) and rep["status"] == "equivalent" and \
            ((l3.get("post_ret_checked") or 0) < POST_MIN or (l3.get("post_ret_values") or 0) < POST_PAIRS) and \
            "postmin" not in EQUIV_OFF:
        # (integ7, D165) a return postcondition needs evidence too: returns checked, distinct values among them
        rep["status"] = "inconclusive"
        rep["class"] = "post_unverified"
        rep["inconclusive"] = "the return postcondition was checked on %d returns, %d distinct (at least %d and %d)" % (
            l3.get("post_ret_checked") or 0, l3.get("post_ret_values") or 0, POST_MIN, POST_PAIRS)
    if any(n_ != "ret" for n_, _c in post_specs) and rep["status"] == "equivalent" and \
            ((l3.get("post_checked") or 0) < POST_MIN or (l3.get("post_pairs") or 0) < POST_PAIRS) and \
            "postmin" not in EQUIV_OFF:
        # (integ4, post; rev5) a postcondition callers rely on needs evidence: the original's nonzero returns checked
        rep["status"] = "inconclusive"
        rep["class"] = "post_unverified"
        rep["inconclusive"] = "the postcondition was checked on %d nonzero returns, %d distinct (out, bound) pairs (at " \
            "least %d and %d)" % (l3.get("post_checked") or 0, l3.get("post_pairs") or 0, POST_MIN, POST_PAIRS)
    pod_ = (l3.get("statuses") or {}).get("pre_outside_dropped", 0)
    if pod_ and rep["status"] in ("equivalent", "inconclusive") and 2 * pod_ >= sum((l3.get("statuses") or {}).values()):
        # (integ4, D152b; rev5) most inputs dropped as outside the block's own contract: too narrow to stand for it
        rep["status"] = "unsupported"
        rep["class"] = "pre_dominated"
        rep["error"] = "[pre_dominated] %d inputs dropped outside the block's own contract" % pod_
    st_ = l3.get("statuses") or {}
    fub_ = sum(st_.get(k_, 0) for k_ in FRAMEUB_STATUSES)
    if fub_ and rep["status"] in ("equivalent", "inconclusive") and \
            4 * fub_ > max(sum(st_.values()), 1) and "fubcap" not in EQUIV_OFF:
        # (wprove1; rev5's cap for the D126 frame-UB rules) more than a quarter of the drawn inputs set aside because the
        # original's own frame use is undefined (gs_failure): what was compared doesn't
        # stand for the block
        rep["status"] = "unsupported"
        rep["class"] = "frameub_dominated"
        rep["error"] = "[frameub_dominated] %d of %d drawn inputs set aside by the frame-UB rules (%s)" % (
            fub_, sum(st_.values()), ", ".join("%s %d" % (k_, st_[k_]) for k_ in FRAMEUB_STATUSES if st_.get(k_)))
    roo_ = l3.get("inputs_rooverlay") or 0
    if roo_ and rep["status"] in ("equivalent", "inconclusive") and 2 * roo_ >= max(sum((l3.get("statuses") or {}).values()), 1):
        # (integ9, rooverlay; rev5) most runs read the original's .rdata through a fuzzed pointer, where the directed
        # inputs may no longer patch: a run that can't steer most of its inputs doesn't stand for the block
        rep["status"] = "unsupported"
        rep["class"] = "rooverlay_dominated"
        rep["error"] = "[rooverlay_dominated] %d inputs read the original's .rdata through a pointer" % roo_
    pv_ = (l3.get("statuses") or {}).get("pre_violation_in_original", 0)
    if pv_ and rep["status"] in ("equivalent", "inconclusive"):
        # (integ3, D152; rev5 (c)) never promotable: the original's own calls break a callee's range contract
        rep["status"] = "unsupported"
        rep["class"] = "pre_violation_in_original"
        rep["error"] = "[pre_violation_in_original] %d inputs: %s" % (pv_, l3.get("pre_violation_first"))
    if l3.get("time_cut_wall") and (rep["status"] in ("equivalent", "inconclusive") or
                                    (rep["status"] == "unsupported" and not l3.get("inputs_run"))):
        # (integ3, workclock; rev5/lead (b)) the CPU safety cap stopped the run before its work budget: how far it got is
        # the host's speed, so the run is no evidence either way (a difference it found still stands: status fail)
        rep["status"] = "unsupported"
        rep["class"] = "time_cut_wall"
        rep["error"] = ("[time_cut_wall] the CPU safety cap (%gx the budget) cut the run before its work budget: rerun "
                        "with a bigger --time-budget" % WALL_CAP)
    if unp_ and rep["status"] in ("equivalent", "inconclusive"):
        # (integ3, rev5, D153) an argument split nothing in the original's code pins (splitpin) was taken from our own
        # code: no block whose run needed one is proven, in any mode, until class evidence pins it. In the status, so
        # every gate refuses it whatever it reads (proves(), wine_gate.judge, the x64 gate)
        rep["status"] = "unsupported"
        rep["class"] = "split_unpinned"
        rep["error"] = "[split_unpinned] %d inputs took an argument split only our own code makes" % unp_
    # `equivalent` only says no difference was seen with some coverage; promotion needs more (an added
    # field, so consumers parsing `status` keep working)
    cov = l3.get("coverage") or {}
    short = []
    if cov.get("edges_total") and cov["edges_covered"] < ACCEPT_COVERAGE * cov["edges_total"]:
        short.append("branch coverage %d/%d is under %d%%" % (cov["edges_covered"], cov["edges_total"],
                                                              100 * ACCEPT_COVERAGE))
    if l3.get("inputs_run", 0) < ACCEPT_INPUTS:
        short.append("only %d inputs completed (%d needed; try --inputs 3000%s)" % (
            l3.get("inputs_run", 0), ACCEPT_INPUTS,
            ", and a bigger --time-budget: the %gs budget ran out" % time_budget if l3.get("time_budget_hit") else ""))
    if rep["level2"].get("conflicts"):
        short.append("level-2 name conflicts")
    st = l3.get("statuses") or {}
    wild = st.get("wild", 0) + st.get("both_fault", 0)
    if wild > 0.1 * max(l3.get("inputs_run", 0), 1):
        # inputs set aside because control flow went wild: a few are fuzzing accidents, many mean the
        # model of some call is off (a stack that drifts until the final ret), which hides that code
        short.append("%d inputs went wild (control left the function) or crashed on both sides" % wild)
    pbu_ = st.get("pre_base_unmapped", 0)
    if pbu_ > 0.1 * max(l3.get("inputs_run", 0), 1):
        # (integ7, item 8) inputs set aside because `this` was outside the drawn memory hide that much code too
        short.append("%d inputs set aside as pre_base_unmapped (over 10%% of %d)" % (pbu_, l3.get("inputs_run", 0)))
    cov_ = st.get("copy_overlap", 0)
    if cov_ > 0.1 * max(l3.get("inputs_run", 0), 1):
        # (integ1, rev4) inputs set aside for an overlapping copy (intrub, memub) hide that much code too
        short.append("%d inputs set aside as copy_overlap (over 10%% of %d)" % (cov_, l3.get("inputs_run", 0)))
    if l3.get("rep_allow_max"):
        rep["rep_allow_max"] = l3["rep_allow_max"]     # (integ3, repstep; rev5) the largest extra step allowance given
    rep["promotable"] = rep["status"] == "equivalent" and not short
    if rep["status"] == "equivalent" and short:
        rep["promotable_note"] = "; ".join(short)
    rep["time"] = round(time.time() - t0, 2)
    return rep


def resolve_conventions(prog, lines, ours, resolved, addr, fsym):
    """'// equiv-conv: NAME loc...' -> ({original address: [locations]}, [level-2 issues])."""
    out, bad = {}, []
    for name, locs in lines:
        if not locs or any(l not in CONV_LOCS for l in locs):
            bad.append({"kind": "bad_convention", "symbol": name, "locations": " ".join(locs)})
            continue
        a = None
        if re.fullmatch(r"(0x)?[0-9a-fA-F]{6,8}", name):
            a = int(name, 16)
        else:
            # (round 27, convcname) a C-linkage symbol (`_name`, `_name@N`, `@name@N`) answers to its C name, and to
            # the leaf of a C++ name the line still spells (`?target@@YA_N...` once `target` took extern "C")
            leaf = name
            if name.startswith("?") and "convcname" not in EQUIV_OFF:
                q_ = _qualified(name) or ""
                leaf = q_.split("::")[-1] if all(x.startswith("fn_") for x in q_.split("::")[:-1]) else None
            for sym in ours.obj.syms.values():
                cname = None
                if "convcname" not in EQUIV_OFF and not sym[0].startswith("?"):
                    mc_ = re.match(r"^[_@]([A-Za-z_]\w*?)(?:@\d+)?$", sym[0])
                    cname = mc_.group(1) if mc_ else None
                if sym[0] == name or _qualified(sym[0]) == name or (_qualified(sym[0]) or "").split("::")[-1] == name \
                        or (cname is not None and cname == leaf):
                    if sym == fsym:
                        a = addr
                    elif sym[0] in resolved:
                        a = resolved[sym[0]]
                    if a is not None:
                        break
            if a is None:
                na = name_address(prog, name)
                a = na[0] if na else None
        if a is None:
            bad.append({"kind": "unresolved_convention", "symbol": name})
            continue
        out[a] = locs
    return out, bad


def _definition_conv(a, names):
    """(round 24, convdef) How the verified source of the function at `a` defines it: 'thiscall' (a member, `T::name(`),
    'fastcall' (a free `__fastcall`), 'free' (any other free function) or None (no source, or the definition is not found
    under any of `names`). Read from the function's block in the tree (tools/tree_index.py; before merge-once (d) from
    equivalent/0xADDR.cpp or matches/0xADDR.cpp): the Wine build compiles that definition with that convention whatever
    register note a caller carries."""
    try:
        import tree_index
        text = tree_index.block_text(a)
    except (OSError, ImportError):
        return None
    if text is None:
        return None
    text = re.sub(r"//[^\n]*", "", text)
    for nm in names:
        if not nm:
            continue
        for m in re.finditer(r"([\w:<>,\s\*&]*?)\b((?:\w+::)*)%s\s*\(([^;{}]*)\)\s*(?:const\s*)?(?:throw\(\)\s*)?\{" % re.escape(nm), text):
            head, qual = m.group(1), m.group(2)
            if re.search(r"\b(if|while|for|switch|return)\s*$", head):
                continue
            if qual:
                return "thiscall"
            return "fastcall" if "__fastcall" in head.split("\n")[-1] else "free"
    return None


def _conv_input(inp, ours_layout, conv):
    """The original's copy of an input when our function receives its arguments per `conv`."""
    vals, si = [], 0
    for loc in ours_layout:
        if loc == "stack":
            vals.append(inp["stack"][si])
            si += 1
        else:
            vals.append(inp["regs"][loc])
    regs = dict(inp["regs"])
    stack = []
    for li, loc in enumerate(conv):
        v = vals[li] if li < len(vals) else fuzz_value(mix(inp["seed"], 0xC0, li))
        if loc == "stack":
            stack.append(v)
        else:
            regs[loc] = v
    pad = inp["stack"][si:]
    return dict(inp, regs=regs, stack=stack + pad, own_args=list(stack), own_pop=None)


def x87_decl_scan(prog, oview, rview, own_float):
    """(round 28, x87conv) The static half of the x87 return check, over every call site (not only those the inputs reach):
    a direct callee whose original convention is known (Program.callee_fret: its callers' code, else its own paths) that
    our code treats the other way at every one of its call sites (pops or uses st(0) after a callee that returns nothing,
    or never takes the float one returns: a wrong return type in our declaration), and a vtable slot (`call [reg+disp]`)
    whose call sites in the original all take a float and ours none, or the reverse. A report (`x87_decl`), not a failure:
    level 3 fails the sites it reaches."""
    out = []
    ours_d, ours_v, orig_v = {}, {}, {}

    def ours_takes(a):
        # True: an x87 instruction right after the call (straight-line code) reads st(0); False: no path after it does;
        # None: a path further on does (the scan's depth may be off at a join: not evidence)
        i0 = rview.decode(a)
        b = a + i0.size
        for _ in range(12):
            i_ = rview.decode(b)
            if i_ is None or i_.kind != "other":
                break
            if i_.x87[0]:
                return True
            if i_.x87[1]:
                break
            b += i_.size
        return False if not rview.float_ret_after(a, own_float) else None

    for a, i in sorted(rview.insns.items()):
        if i.kind != "call":
            continue
        if i.target is not None:
            if i.target in prog.funcs and i.target not in HELPERS and i.target not in IGNORED_CALLS and \
                    not prog.x87_args(i.target):
                ours_d.setdefault(i.target, set()).add(ours_takes(a))
        elif i.mem is not None and i.mem[1] not in (None, "esp", "ebp") and i.mem[2] is None:
            ours_v.setdefault(i.mem[4], set()).add(ours_takes(a))
    for t, fs in sorted(ours_d.items()):
        if len(fs) != 1 or None in fs:
            continue
        cf = prog.callee_fret(t)
        if cf is not None and cf != next(iter(fs)):
            out.append({"kind": "callee", "target": "0x%08x" % t, "original_float": cf,
                        "note": "%s %s in st(0), but our code %s" % (
                            _fmt(t), "returns a float" if cf else "returns nothing",
                            "never takes it (declared void/int?)" if cf else "pops one (declared float?)")})
    for a, i in sorted(oview.insns.items()):
        if i.kind == "call" and i.target is None and i.mem is not None and i.mem[1] not in (None, "esp", "ebp") and \
                i.mem[2] is None and i.mem[4] in ours_v:
            f0, f1 = oview.float_ret_after(a, False), oview.float_ret_after(a, True)
            if f0 == f1:
                orig_v.setdefault(i.mem[4], set()).add(f0)
            elif prog.eax_read_after(oview, a):
                orig_v.setdefault(i.mem[4], set()).add(False)
    for d, fs in sorted(orig_v.items()):
        if len(fs) == 1 and len(ours_v[d]) == 1 and None not in ours_v[d] and fs != ours_v[d]:
            cf = next(iter(fs))
            out.append({"kind": "vslot", "disp": "0x%x" % d, "original_float": cf,
                        "note": "the virtual at [vtable+0x%x] %s in st(0) at every original call site, but our code %s" % (
                            d, "returns a float" if cf else "returns nothing",
                            "never takes it" if cf else "pops one")})
    return out


def caller_cleaned(prog, oview):
    """Callees with a plain ret whose call sites in the original clean up the arguments themselves."""
    caller_cleans = set()
    sites = defaultdict(list)
    for a_, i_ in oview.insns.items():
        if i_.kind == "call" and i_.target is not None:
            sites[i_.target].append(a_)
    for t_, ss in sites.items():
        if prog.callee_pop(t_) == 0 and any(oview.cleanup_after(x) for x in ss):
            caller_cleans.add(t_)
    return caller_cleans


def level3(prog, oview, rview, ours, orefs, sig, ret_kind, n_inputs, max_inputs, max_steps, keep_runs=False,
           time_budget=120, directed=96, psizes=None, convs=None, decls=None, void_eax=False, seeds=None, pre=None,
           pre_cited=False, post=None):
    only_seeds = set(seeds) if seeds else ONLY_SEEDS
    globals_ = sorted({t for _, k, t in orefs if k in ("data", "imm") and prog.section_name(t) in (".data", "BINKDATA", "DOLBY")})
    if "wglobals" not in EQUIV_OFF:
        # (round 21, wglobals) a writable float global the original loads as a constant (`fcomp [0x4c83ec]`, 70.0 at load) that other
        # code stores to (a script sets it): level 2 only warns that a source without it is "missing a float constant", and a source
        # that hard-codes the load-time value passed every input. It is fuzzed like the other globals the original reads, so
        # a source must read it
        extra_ = {t for _, k, t in orefs if k == "float" and prog.section_name(t) == ".data" and
                  any(w_ != oview.entry for w_ in prog.global_writers(t))}
        globals_ = sorted(set(globals_) | extra_)
    own_float = ret_kind in ("f32", "f64")
    own_float_o = own_float
    if "x87conv" not in EQUIV_OFF:
        # (round 28, x87conv) the original's own x87 return, for its pass-through calls (`call [edx+0x10]; ...; ret`):
        # what its own paths leave there, else what its direct callers do with st(0); our declaration only when neither
        # says. Declaring a bool function float made the original's stub push a float our clang code popped and pushed
        # back, and the void-declared caller in the Wine build never popped it
        sf_ = prog.callee_fret(oview.entry)
        if sf_ is not None:
            own_float_o = sf_
    varargs = {a for a, d in (decls or {}).items() if d and d.get("varargs")}
    helpers = dict(HELPERS)
    if "helpers64" not in EQUIV_OFF:
        helpers.update(HELPERS64)
    helpers.update({a: n for n, a in crt_table(prog).items()})     # executed for real on both sides
    consts = sorted({v for i in oview.insns.values() if i.mnemonic in ("cmp", "test", "sub", "and")
                     for v in i.imms for v in (v, (v + 1) & M32, (v - 1) & M32)} | {0, 1})[:64]
    # pointers to read-only data the original uses (strings it compares against, tables)
    rdata_ptrs = sorted({t for _, k, t in orefs if k in ("data", "imm") and prog.section_name(t) == ".rdata"
                         and t not in prog.vftables})[:32]
    consts = consts + rdata_ptrs
    res = {"ok": False, "inputs_run": 0, "inputs_inconclusive": 0, "inputs_faulted": 0, "inputs_failed": 0,
           "inputs_directed": 0, "mismatches": [], "statuses": Counter()}
    edges = set()
    target_conv = (convs or {}).get(oview.entry)
    # Our side pops per our declaration where the original shows a convention C++ can't spell: a callee
    # with a plain ret whose original callers clean up (e.g. `this` in ecx plus caller-popped stack args,
    # declared by us as a thiscall member), and callees with an equiv-conv annotation. Elsewhere both sides
    # use the callee's real `ret N`.
    caller_cleans = caller_cleaned(prog, oview)
    own_layout = decl_layout(sig)[0] or [] if target_conv else []
    esp_adjust = 0
    if target_conv:           # each side pops its own arguments: compare against each side's expectation
        esp_adjust = (decl_layout(sig)[1] or 0) - (prog.callee_pop(oview.entry) or 0)
    # pointer offsets for planted object graphs: this+4/8/12 and the small offsets the original adds to a
    # pointer (`lea edx, [eax + 0x1c]`: a list head inside the object)
    ptr_offsets = {0, 4, 8, 12} | set(sorted({i.mem[4] for i in oview.insns.values() if i.mnemonic == "lea"
                                              and i.mem and i.mem[1] not in (None, "esp", "ebp")
                                              and not i.mem[2] and 0 < i.mem[4] <= 0x200})[:12])
    # element sizes the code steps pointers by (`add esi, 0x44`, `lea edx, [edx + 0xc]`): iterator ranges
    strides = sorted({i.imms[0] for i in oview.insns.values() if i.mnemonic in ("add", "sub") and len(i.ops) == 2
                      and i.ops[0][0] == "reg" and i.ops[0][1] not in ("esp", "ebp") and i.ops[1][0] == "imm"
                      and 4 <= i.imms[0] <= 0x400 and i.imms[0] % 4 == 0})[:8] if "stride" not in EQUIV_OFF else ()
    hits = Counter()           # edge -> number of inputs that took it
    own_words = max((prog.callee_pop(oview.entry) or 0) // 4, prog.callee_stack_args(oview.entry) or 0)
    # chars byte compares test against (`cmp al, 0x2e`, `cmp byte [ecx], 0x2d`), and the next one up (inside
    # a `cmp al, 0x30; jl` .. `cmp al, 0x39; jg` range)
    alpha_words = []
    # keywords spelled by byte compares at consecutive offsets of one pointer (`cmp byte [esi], 'c'; jne;
    # cmp byte [esi + 1], 'l'; ...`)
    grp, gbase, glast = {}, None, None
    for a_ in sorted(oview.insns) + [None]:
        i = oview.insns.get(a_) if a_ is not None else None
        hit = i is not None and i.mnemonic == "cmp" and i.imms and i.ops and i.ops[0][0] == "mem" and \
            i.ops[0][1][5] == 1 and i.ops[0][1][1] and not i.ops[0][1][2] and i.ops[0][1][1] != "esp"
        if hit and gbase == i.ops[0][1][1] and a_ - glast < 32:
            grp.setdefault(i.ops[0][1][4], i.imms[0] & 0xFF)
            glast = a_
            continue
        if not hit and a_ is not None and glast is not None and a_ - glast < 32 and \
                not (i.ops and i.ops[0] == ("reg", gbase)):
            continue
        if len(grp) >= 2:
            lo = min(grp)
            w_ = bytearray()
            while lo + len(w_) in grp:
                w_.append(grp[lo + len(w_)])
            if len(w_) >= 2 and bytes(w_) not in alpha_words and "alpha" not in EQUIV_OFF:
                alpha_words.append(bytes(w_))
        grp, gbase, glast = ({i.ops[0][1][4]: i.imms[0] & 0xFF}, i.ops[0][1][1], a_) if hit else ({}, None, None)
    alphabet = sorted({c for i in oview.insns.values() if i.mnemonic == "cmp" and i.imms and i.ops and
                       ((i.ops[0][0] == "reg" and i.ops[0][1] in ("al", "bl", "cl", "dl", "ah", "bh", "ch", "dh"))
                        or (i.ops[0][0] == "mem" and i.ops[0][1][5] == 1))
                       for c in (i.imms[0] & 0xFF, (i.imms[0] + 1) & 0xFF) if 0x20 <= c < 0x7f})[:24]
    slot_arity = {}
    ub_copy = UB_COPY.get(prog.funcs[oview.entry][1]) if oview.entry in prog.funcs and "overlap" not in EQUIV_OFF \
        and not target_conv else None
    observations = {}          # jcc addr -> [(seed, cmp observation, ...)] from the original's runs
    missing_now = [set()]      # (round 9) compares with a side still missing (as of the directed pass)
    str_queue = []             # [(seed, string-compare observation, overlay, patch)] to plant (directed)
    case_queue = []            # (integ1, strcase) [(seed, epoch, address, string, overlay, patch)]: equal strings to re-case
    case_seen = Counter()
    objptr_queue = []          # (round 13) [(seed, pc, base pointer source, disp, overlay, patch)] (objptr_phase)
    objptr_seen = Counter()    # pc -> times queued
    str_seen = Counter()       # (site, literal) -> times queued
    str_popped = Counter()     # (round 9) site -> plants run
    t_start = time.process_time()      # CPU time: only the safety cap (WALL_CAP); budgets are counted in work
    w_start = WORK[0]
    input_seq = hashlib.sha1()
    wn_start = dict(WORKN)
    # (integ5, D155c; rev5) a proof sharded N ways: shard K's inputs are drawn from the seeds K + N*j (its own slice, a
    # fixed function of (K, N), disjoint from every other shard's) and it compares ceil(--inputs / N) of them; the rest
    # of the run (exploration, directed inputs, proof draw) is the whole run's, on its own inputs. [0, 1] is the
    # unsharded run, unchanged
    sh_k, sh_n = SHARD
    n_target = n_inputs if sh_n == 1 else -(-n_inputs // sh_n)

    def _dseed(s_):
        return s_ if sh_n == 1 else sh_k + sh_n * s_
    compared_keys = set()
    last_repeat = [False]      # (integ6) the last compared input was one compared before (run_input's callers ask)

    def clk():
        """(integ3, workclock) budget seconds used: work done since the loop began, at WORK_PER_SEC"""
        if "workclock" in EQUIV_OFF:
            return time.process_time()
        return (WORK[0] - w_start) / WORK_PER_SEC
    steps = [max_steps]
    timeout_calls = [0]        # most stub calls a timed-out run of the original made
    last_steps = [0]           # instructions the last original run executed
    last_sentinels = [()]      # what the last timed-out run's walk compared its links against
    sent_left = [512, 0, 0]    # sentinel retries: budget, tried, completed
    count_pcs = set()          # (round 9) loads that read a runaway loop's count
    count_diffs = {}           # (round 10) `sub end, begin` instructions among them -> the transforms after the sub
    index_fills = set()        # (round 10) (call, argument, offset) of stub fills the original indexed a frame array with
    count_walks = {}           # (round 10) compares of runaway walks -> the operand holding the sentinel ("zero": a null link)
    static_counts = [False]    # (round 14, staticcount) `sub end, begin; sar k` element counts in the code, once switched on
    static_diffs = {}          # (round 14, staticcount) ... and the sites found in it
    if "staticcount" not in EQUIV_OFF:
        # (round 14, staticcount) A pointer difference scaled to an element count (`mov eax, [e+4]; sub eax, [e]; sar
        # eax, 2`) is a loop bound read from the input: with fuzzed pointers it is millions of elements, and every
        # round of the loop calls a stub. The discovery run of the small-count rounds plants a small count there;
        # known from the code, it needn't wait for a runaway input to find the site. A fallback only (random_phase): when
        # the usual rounds get no input through (16 ran away, fewer than 16 completed). Where they work, starting
        # inputs with small counts at every such site changes which inputs reach the code (0x001b4d00's wrong
        # knockback sign went unseen in 2680 inputs)
        for a_, i_ in oview.insns.items():
            if i_.mnemonic != "sub" or len(i_.ops) != 2 or i_.ops[0][0] != "reg" or i_.ops[1][0] not in ("reg", "mem") \
                    or i_.ops[0][1] not in ("eax", "ebx", "ecx", "edx", "esi", "edi", "ebp") or i_.mem and i_.mem[5] != 4:
                continue
            r_, n_ = i_.ops[0][1], a_ + i_.size
            for _ in range(4):
                j_ = oview.insns.get(n_)
                if j_ is None or j_.kind != "other":
                    break
                if j_.mnemonic in ("sar", "shr") and len(j_.ops) == 2 and j_.ops[0] == ("reg", r_) and \
                        j_.ops[1][0] == "imm" and 1 <= j_.imms[0] <= 5:
                    static_diffs[a_] = ((j_.mnemonic, j_.imms[0]),)
                    break
                if j_.ops and j_.ops[0] == ("reg", r_) and j_.mnemonic not in ("cmp", "test"):
                    break
                n_ += j_.size
    walk_heads = {}            # (round 11) top tests of those walks -> the walk's compare
    unit_targets = set()       # (round 11, ftolunit) callees whose float result bounded a runaway loop through __ftol2
    small_left = [512, 0, 0, 0, 0.0]   # (round 9) small-count rounds: budget, tried, completed, (round 10) completed tiny, CPU seconds
    probed = [None]            # the step-budget probe: None (not run), or the budget it settled on (0: no help)
    early_rets = [0]           # (round 11, earlyret) random inputs whose original returned within EARLY_STEPS
    first_to = [None]          # (round 11) the first random input whose original ran out of steps
    const_to = [0, 0]          # (round 11, constloop) random inputs that ran out of steps: all, in a constant-bound loop
    walk_to = [0]              # (round 11, walknolong) random inputs that ran out of steps in a walk over fuzzed links
    walk_to_seen = {}
    wreads = {}                # (round 11, opwords) completed input -> (load pc, address, transforms, value) its compares read
    budget_seed = [None]       # (round 11) the input at which the step budget was decided
    long_seed = [None]         # (round 11) the input at which the long budget was given
    stuck = []                 # inputs whose original ran too long: (seed, overlay, patch, hot comparisons)
    last_status = [None]
    loop_limits = {}           # runaway loops seen so far: later runs stop there early
    repair_on = [False]        # (not before the step budget is settled: long-running code isn't a runaway)
    repair_left = [64]
    tried_repair = set()

    # loop structure: back edges (jcc or jmp to an address at or before itself) and the forward jccs that
    # leave such a loop (target past its back edge)
    back_edges = [(a, i.target) for a, i in oview.insns.items() if i.kind in ("jcc", "jmp") and
                  i.target is not None and i.target <= a and oview.internal_target(i.target)]
    loop_exits = set()
    post_held = [None]      # (integ4, post) the last run's checked nonzero return: (seed, overlay, patch, pair, ecx)
    post_true = []          # ... of compared inputs: the post phase mutates them
    post_pairs = set()      # distinct pairs ((n, out, bounds), ...) among the checked nonzero returns
    # (integ4, stubexit) loop conditions that are a stub's result (static half of the rule; the dynamic half is the
    # timed-out run's hot loop, in _run_input)
    sx_sites = _stubexit_sites(oview, prog) if "stubexit" not in EQUIV_OFF else {}
    sx_hit = [None]

    def reenters(t, lo, b):
        """Does the code at t go straight back into the loop [lo, b] (a body block placed after the loop,
        `jb L ... L: mov eax, [eax]; jmp next`)?"""
        a = t
        for _ in range(16):
            i = oview.insns.get(a)
            if i is None or i.kind in ("ret", "stop", "jcc"):
                return False
            if i.kind == "jmp":
                return i.target is not None and lo <= i.target <= b
            a += i.size
        return False
    for j in oview.jcc:
        t = oview.insns[j].target
        if t is None:
            continue
        if t <= j:
            loop_exits.add(j)
        elif any(lo <= j < b < t and not reenters(t, lo, b) for b, lo in back_edges):
            loop_exits.add(j)

    def repair(entry):
        """Re-run an input whose original ran away in a loop with that loop's bound patched (it then ends
        after a round or two); a run that hangs in the next loop is repaired again, up to 4 loops deep."""
        queue = [entry + (0,)]
        while queue and repair_left[0] > 0 and res["inputs_failed"] < MAX_FAIL and not out_of_time():
            seed0, ov0, sp0, hot, depth = queue.pop(0)
            for j, ob in hot:
                done = False
                nst = len(make_input(seed0, sig, globals_, min_words=own_words)["stack"])
                cands = _patches(ob, ov0, sp0, nst)[:4]
                if ob.get("next") is not None:
                    # a walk (`while (cur != nil) cur = cur->left`): also end it one step further down
                    cands += _patches(ob["next"], ov0, sp0, nst)[:2]
                for overlay, patch in cands:
                    key = (seed0, tuple(sorted(map(repr, overlay.items()))), tuple(sorted(map(repr, patch.items()))))
                    if key in tried_repair:
                        continue
                    tried_repair.add(key)
                    repair_left[0] -= 1
                    res["inputs_repaired"] = res.get("inputs_repaired", 0) + 1
                    n0 = len(stuck)
                    run_input(seed0, overlay, patch, label="%d+loop" % seed0)
                    if last_status[0] == "ret":
                        return True
                    if len(stuck) > n0 and depth < 4 and stuck[-1][3][0][0] != j:
                        queue.append(stuck[-1] + (depth + 1,))     # stuck in another loop now: go on from there
                        done = True
                        break
                    if repair_left[0] <= 0:
                        return False
                if done:
                    break
        return False

    def build(seed, overlay=None, stack_patch=None):
        seed = _dseed(seed)     # (D155c) the input's own seed: every random choice below draws from it
        inp = make_input(seed, sig, globals_, rdata_ptrs, consts if seed % 3 == 2 else (), strides, own_words)
        inp["arity_by_call"] = {}
        inp["ret_override"] = {}
        if NATIVE_MODE and sig and sig.get("ret") == "struct" and "nrvo" not in EQUIV_OFF and len(inp["stack"]) > 16:
            # (round 19, nrvo) a struct returned through the hidden pointer: clang builds a named local in the return
            # slot (NRVO), the original in a local of its frame and copies it out. The slot is the caller's argument
            # area (one frame region on both sides: its fill and snapshots work as for a local); writes to it before
            # the last segment are not compared (compare_runs)
            inp["stack"][0] = ENTRY_ESP + 4 + 4 * (len(inp["stack"]) - 16)
            inp["sret_words"] = 16
            NATIVE_SRET[:] = [inp["stack"][0], inp["stack"][0] + 64]
        if stack_patch:
            for k, v in stack_patch.items():
                if isinstance(k, tuple) and k[0] == "ret":     # a stub's return value
                    inp["ret_override"][k[1]] = v
                    continue
                if isinstance(k, tuple) and k[0] == "fret":    # a stub's float result
                    inp.setdefault("fret_override", {})[k[1]] = v
                    continue
                if isinstance(k, tuple) and k[0] == "stubfloats":    # every stub float result and fill word
                    inp["stub_floats"] = v
                    continue
                if isinstance(k, tuple) and k[0] == "sentinel":      # walk sentinels planted in memory
                    continue
                if isinstance(k, tuple) and k[0] in ("stubmode", "arity", "unpinned"):   # (round 11) every stub's result; (round 22); (D153)
                    continue
                if isinstance(k, tuple) and k[0] == "stubexit":      # (integ4) loop-condition stubs that end their loops
                    caps_ = dict(v)
                    inp["stubexit"] = {"sites": {a_: s_ for a_, s_ in sx_sites.items() if s_["group"] in caps_},
                                       "state": {}, "cap": caps_, "ns": []}
                    continue
                if isinstance(k, tuple) and k[0] == "sbyte":         # bytes of a stack argument word
                    _, wi, bo, bn = k
                    if target_conv or wi >= len(inp["stack"]):
                        continue
                    msk = ((1 << (8 * bn)) - 1) << (8 * bo)
                    inp["stack"][wi] = (inp["stack"][wi] & ~msk & M32) | ((v << (8 * bo)) & msk)
                    if wi < len(inp["own_args"]):
                        inp["own_args"][wi] = inp["stack"][wi]
                    continue
                if isinstance(k, tuple) and k[0] == "pfill":   # (round 9) a byte out-parameter the function had set
                    inp.setdefault("pfill_override", {})[k[1:]] = v
                    continue
                if isinstance(k, tuple) and k[0] == "fill":    # a word a stub filled through a pointer
                    inp.setdefault("fill_override", {})[k[1:]] = v
                    continue
                if isinstance(k, tuple) and k[0] == "entry":   # a register argument of our function
                    reg = k[1]
                    if target_conv and reg in target_conv:
                        li = target_conv.index(reg)
                        if li < len(own_layout):
                            l = own_layout[li]
                            if l == "stack":
                                si = own_layout[:li].count("stack")
                                inp["stack"][si] = v
                                if si < len(inp["own_args"]):
                                    inp["own_args"][si] = v
                            else:
                                inp["regs"][l] = v
                    else:
                        inp["regs"][reg] = v
                    continue
                loc = ("stack", k)
                if target_conv:                 # k indexes the original's stack: find our location
                    stack_pos = [i for i, l in enumerate(target_conv) if l == "stack"]
                    if k < len(stack_pos):
                        li = stack_pos[k]
                        if li < len(own_layout):
                            l = own_layout[li]
                            loc = ("stack", own_layout[:li].count("stack")) if l == "stack" else ("reg", l)
                    else:
                        loc = ("stack", k - len(stack_pos) + own_layout.count("stack"))
                if loc[0] == "reg":
                    inp["regs"][loc[1]] = v
                    continue
                inp["stack"][loc[1]] = v
                if loc[1] < len(inp["own_args"]):
                    inp["own_args"][loc[1]] = v
        dictionary = ()
        pointers = ()
        if seed % 3 == 2:
            dictionary = [inp["regs"]["ecx"], inp["regs"]["edx"]] + inp["own_args"] + consts
            roots = {v for v in [inp["regs"]["ecx"], inp["regs"]["edx"]] + inp["own_args"] if HEAP <= v < HEAP + HEAP_SIZE}
            pointers = sorted({r + d for r in roots for d in ptr_offsets})
        inp["dictionary"] = dictionary
        inp["stub_mode"] = ("normal", "normal", "normal", "zero", "one", "normal")[seed % 6]
        if stack_patch and ("stubmode",) in stack_patch:
            inp["stub_mode"] = stack_patch[("stubmode",)]
        if stack_patch and ("arity",) in stack_patch:
            inp["arity_override"] = stack_patch[("arity",)]     # (round 22, vsplit)
        mach = Machine(prog, seed, globals_, pristine=(seed == 0), dictionary=dictionary, pointers=pointers,
                       granges={it_[3]: it_[5] for it_ in (pre or ()) if it_[1] == "glob"} if "grange" not in EQUIV_OFF else None,
                       oranges=_oranges(pre, inp["regs"].get("ecx", 0)) if "orange" not in EQUIV_OFF else None,

                       overlay=overlay, sentinels=(stack_patch or {}).get(("sentinel",), ()))
        # Callee write extents the original's run learns must reach our run too: create the dict
        # before _conv_input's shallow copy so both inputs share it.
        if index_fills and "idxfill" not in EQUIV_OFF:
            # (round 10, idxfill) a word a stub fills that the original used as an index into an array in its frame
            # is drawn small (0 or 1) from then on: a fuzzed -1 stores below the array, onto whatever each side's
            # frame layout keeps there (the original's spilled loop counter), which no frame layout makes
            # equivalent. An input choice, the same on both sides; a directed input's own fill wins
            fo_ = inp.setdefault("fill_override", {})
            for k_, j_, off_ in sorted(index_fills):
                if not any(x[:3] == (k_, j_, off_) for x in fo_):
                    fo_[(k_, j_, off_, 0, 4)] = mix(seed, k_, j_, off_, 0x1D8) % 2
        if unit_targets and seed % 4 != 3:
            # (round 11, ftolunit) the float results of those callees are drawn in [0, 1] (pow of a fraction), for
            # every call: each outer round's bound is then a fraction of its scale (`(int)(pow(...) * n)`), not
            # 1000 * n. An input choice, the same on both sides; a directed input's own result for a call wins
            inp["fret_unit"] = frozenset(unit_targets)
        inp.setdefault("wext_by_call", {})
        inp.setdefault("extra_by_call", {})
        inp.setdefault("fill_ptr", {})      # (wine1, fillrel) (call, argument) -> the original's out-parameter pointer
        inp.setdefault("tail_arity", {})
        inp.setdefault("fret_by_call", {})      # (round 28, x87conv) the original's float result per call, for ours
        if "convshare" not in EQUIV_OFF:
            inp.setdefault("nargs_by_call", {})     # (round 19) shared with the original's converted copy of the input
        inp_o = _conv_input(inp, own_layout, target_conv) if target_conv else inp
        return inp, inp_o, mach

    edge_frames = []
    edges_any = set()

    pre_off = [False]
    post_ret_vals = set()       # (integ7, D165) distinct return values the return postcondition was checked on
    proof_draw = [False]        # (integ1, D62) drawing past --inputs until that many inputs are compared
    sret_w = 1 if sig and sig.get("ret") == "struct" else 0

    def _pre_words(inp, item=None):
        """[(where, width, cond)]: where is ("stack", word index) or ("mem", address) for each word the contract names
        (only contract item ITEM's, given an index); cond: the item's condition (notnan / defnan)."""
        out = []
        for i_, (w, kind, n, off, end, cond) in enumerate(pre or ()):
            if item is not None and i_ != item:
                continue
            if kind == "glob":
                # (integ4, D152b) a global's word, in every memory epoch (a global re-read after a call is the same word)
                out.append((("gmem", off), w, cond))
                continue
            if kind == "arg":
                wi = _pre_arg_word(sig, n)
                if wi is not None and wi < len(inp["stack"]):
                    if isinstance(cond, tuple):
                        # (integ3, D152) the parameter's own kind: f32 (4, float), f64 (8, float), an integer (4)
                        k_ = ((sig or {}).get("params") or [None] * n)[n - 1]
                        w_ = 8 if k_ in ("f64", "i64") else 4
                        cond = cond + ("f" if k_ in ("f32", "f64") else "i",)
                        out.append((("stack", wi), w_, cond))
                    else:
                        out.append((("stack", wi), w, cond))
                continue
            if kind == "othis":
                # (integ7, item 8) a word of the object in ecx; outside the fuzzed memory the Machine draws (the null
                # page, the stack, our object, reserved ranges) it can't be kept in range: the input is set aside
                # (pre_base_unmapped, _pre_unmapped)
                a_ = (inp["regs"].get("ecx", 0) + off) & M32
                if _obj_word_ok(a_) and (not end or _obj_word_ok((inp["regs"].get("ecx", 0) + end[0]) & M32)):
                    out.append((("mem", a_), 4, cond))
                continue
            if kind == "pthis":
                base = inp["regs"].get("ecx")
            else:
                wi = _pre_arg_word(sig, n)
                base = inp["stack"][wi] if wi is not None and wi < len(inp["stack"]) else None
            if base is None:
                continue
            for o_ in range(off, end if end is not None else off + w, w):
                a_ = (base + o_) & M32
                if a_ >= NULL_HI and not STACK_LO <= a_ < STACK_HI and not OURS <= a_ < OURS + OURS_SIZE and \
                        not _reserved(a_) and not _reserved(a_ + w - 1):
                    out.append((("mem", a_), w, cond))
        return out

    def _is_nan_bits(b, w):
        v = int.from_bytes(b, "little")
        return (v & 0x7F800000) == 0x7F800000 and (v & 0x7FFFFF) != 0 if w == 4 else \
            (v & 0x7FF0000000000000) == 0x7FF0000000000000 and (v & 0xFFFFFFFFFFFFF) != 0

    def _pre_conds(inp):
        """{(where, x): (width, cond)} of the contract's words; a word two items name keeps the stricter notnan."""
        out = {}
        for wx, w, cond in _pre_words(inp):
            if wx not in out or cond == "notnan":
                out[wx] = (w, cond)
        return out

    def _pre_outside(inp, mach):
        """(integ4, D152b) Does INP (with MACH's memory) break one of the block's own range items?"""
        for (where, x), (w, cond) in _pre_conds(inp).items():
            if not isinstance(cond, tuple):
                continue
            if where == "stack":
                b = b"".join(struct.pack("<I", inp["stack"][x + i] & M32) for i in range(w // 4) if x + i < len(inp["stack"]))
            else:
                b = bytes(mach.byte(x + i, 0) for i in range(w))
            if len(b) == w and not _pre_in(_pre_val(b, w, cond[5]), cond):
                return True
        return False

    def _pre_fix(seed, inp, mach, plant=True, only_range=False):
        """The overlay and stack patch that give every word of the contract a value the contract allows (and whether an
        allowed NaN was planted): notnan: a NaN word gets a finite value; (integ2, D65/D85) defnan: a NaN outside the
        contract gets a finite value or an allowed NaN (0xffc00000 / 0x7fc00000, by the seed), and with PLANT one input
        in four gets allowed NaNs planted (by the seed) in one defnan word, all the words of one item, every defnan
        word, or a random subset of them, so the inputs the contract allows include its NaNs, alone and together."""
        seed = _dseed(seed)     # (D155c)
        ov, sp = {}, {}
        planted = False
        conds = _pre_conds(inp)
        dwords = sorted(wx for wx, (w, c) in conds.items() if c == "defnan" and w == 4)
        picks = set()
        if plant and dwords and mix(seed, 0xD65, 1) % 4 == 0:
            how_ = mix(seed, 0xD65, 3) % 4
            if how_ == 0:
                picks = {dwords[mix(seed, 0xD65, 2) % len(dwords)]}
            elif how_ == 1:
                items_ = [i_ for i_, it_ in enumerate(pre or ()) if it_[5] == "defnan"]
                it_ = items_[mix(seed, 0xD65, 4) % len(items_)]
                picks = {wx for wx, w, c in _pre_words(inp, it_) if w == 4} & set(dwords)
            elif how_ == 2:
                picks = set(dwords)
            else:
                picks = {wx for wx in dwords if mix(seed, 0xD65, wx[1]) % 3 == 0}
        gof_ = {}
        for it_ in pre or ():
            if it_[1] == "othis" and it_[4]:
                ecx_ = inp["regs"].get("ecx", 0)
                gof_[(ecx_ + it_[3]) & M32] = ((ecx_ + it_[4][0]) & M32, it_[4][1])
        for (where, x), (w, cond) in sorted(conds.items()):
            if only_range and not isinstance(cond, tuple):
                continue
            if where == "gmem":
                continue        # (integ4, D152b; rev5) a ranged global is drawn inside its range per epoch (Machine)
            if where == "mem" and x in gof_:
                # (integ7, rev5 (b)) a guarded word is repaired only where its guard holds (as the input draws it)
                ga_, gc_ = gof_[x]
                gb_ = bytes(mach.byte(ga_ + i, 0) for i in range(4))
                if not _pre_in(_pre_val(gb_, 4, gc_[5]), gc_):
                    continue
            if where == "stack":
                b = b"".join(struct.pack("<I", inp["stack"][x + i] & M32) for i in range(w // 4) if x + i < len(inp["stack"]))
            else:
                b = bytes(mach.byte(x + i, 0) for i in range(w))
            if len(b) != w:
                continue
            u_ = int.from_bytes(b, "little")
            if isinstance(cond, tuple):
                nb = _pre_range_fix(seed, x, b, w, cond, plant)
                if nb is None:
                    continue
                if where == "stack":
                    for i in range(w // 4):
                        sp[("sbyte", x + i, 0, 4)] = struct.unpack_from("<I", nb, 4 * i)[0]
                else:
                    ov[("*" if where == "gmem" else 0, x)] = nb
                continue
            allowed_ = struct.pack("<I", DEFNAN_ALLOWED[mix(seed, x, 0xD7) % 2])
            if (where, x) in picks and not (w == 4 and _is_nan_bits(b, w) and _defnan_ok(u_)):
                nb, planted = allowed_, True
            elif not _is_nan_bits(b, w) or (cond == "defnan" and w == 4 and _defnan_ok(u_)):
                continue
            elif cond == "defnan" and w == 4 and mix(seed, x, 0xD6) % 2:
                nb = allowed_
            else:
                fv = FLOATS[mix(seed, x, 0x9E) % len(FLOATS)]
                nb = struct.pack("<f", fv) if w == 4 else struct.pack("<d", fv)
            if where == "stack":
                for i in range(w // 4):
                    sp[("sbyte", x + i, 0, 4)] = struct.unpack_from("<I", nb, 4 * i)[0]
            else:
                ov[("*" if where == "gmem" else 0, x)] = nb
        return ov, sp, planted

    PRE_CHECK_MAX = 256

    def pre_trap_check():
        """(integ1, D54, --wine; rev5) Every word the contract names must trap: per contract item, the first input (of
        seeds 0-31) on which the item's words are in reach; per word of it, that input with the other contract words
        repaired and this word a quiet NaN, run without the repair: our code must stop at the trap instruction (`ours
        fault:Invalid_instruction`), not compute on or fault elsewhere. A word that doesn't, an item no input reaches,
        or a contract over PRE_CHECK_MAX words fails the block (a macro that checks fewer floats than the contract, a LOC
        that names other words than the code checks, a contract over an integer). Counted nowhere (the run's tallies
        are put back)."""
        import copy
        plan = []
        for i_, it_ in enumerate(pre or ()):
            for seed0 in range(32):
                inp0, _, mach0 = build(seed0, None, None)
                ws_ = _pre_words(inp0, i_)
                if ws_:
                    plan.append((i_, seed0, inp0, mach0, ws_))
                    break
            else:
                plan.append((i_, None, None, None, []))
        total = sum(len(p_[4]) for p_ in plan)
        if total > PRE_CHECK_MAX:
            res["pre_trap"] = "missing: the contract names %d words, over the %d checked" % (total, PRE_CHECK_MAX)
            return
        missing, checked = [], 0
        for i_, seed0, inp0, mach0, ws_ in plan:
            if seed0 is None:
                missing.append("item %d (%s): no input of seeds 0-31 reaches it" % (i_ + 1, pre[i_][1]))
                continue
            ov0, sp0, _ = _pre_fix(seed0, inp0, mach0, plant=False)

            def one(words, label):
                """Run seed0 with the other contract words repaired and WORDS ({(where, x): bytes}) planted, uncounted."""
                ov, sp = dict(ov0), dict(sp0)
                for (where, x), nan in words.items():
                    if where == "stack":
                        for i in range(len(nan) // 4):
                            sp[("sbyte", x + i, 0, 4)] = struct.unpack_from("<I", nan, 4 * i)[0]
                    else:
                        ov[("*" if where == "gmem" else 0, x)] = nan
                saved = (copy.deepcopy(res), set(edges), Counter(hits), set(edges_any),
                         set(compared_keys), set(post_pairs), list(post_true), set(post_ret_vals))     # (integ6) uncounted, as res
                pre_off[0] = True
                try:
                    run_input(seed0, ov, sp, label=label)
                    mm_ = [m_ for m_ in res["mismatches"] if m_.get("input") == label]
                    stat_ = dict(res["statuses"])
                finally:
                    pre_off[0] = False
                    res.clear()
                    res.update(saved[0])
                    edges.clear(); edges.update(saved[1])
                    hits.clear(); hits.update(saved[2])
                    edges_any.clear(); edges_any.update(saved[3])
                    compared_keys.clear(); compared_keys.update(saved[4])
                    post_pairs.clear(); post_pairs.update(saved[5])
                    post_true[:] = saved[6]
                    post_ret_vals.clear(); post_ret_vals.update(saved[7])     # (integ8, D165)
                return (mm_[0]["diffs"] if mm_ else []), stat_

            for (where, x), w, cond in ws_:
                if out_of_time():
                    missing.append("item %d: the time budget ran out before every word was checked" % (i_ + 1))
                    break
                if isinstance(cond, tuple):
                    # (integ3, D152; rev5) the bounds pin the sense: each finite bound's value just outside must trap,
                    # the extreme value just inside must not (and must compute as the original); a NaN must trap
                    typ_ = cond[5]
                    outs_, ins_ = [], []
                    import math
                    for side_ in ("lo", "hi"):
                        in_ = _pre_inner(cond, w, side_)
                        if in_ is None:
                            continue
                        ins_.append(in_)
                        if typ_ == "i":
                            outs_.append(in_ - 1 if side_ == "lo" else in_ + 1)
                        elif w == 4:
                            outs_.append(np_next32(in_, side_ != "lo"))
                        else:
                            outs_.append(math.nextafter(in_, -math.inf if side_ == "lo" else math.inf))
                    if typ_ == "f":
                        outs_.append(float("nan"))
                    gd_ = {}
                    gfalse_ = None
                    git_ = pre[i_]
                    if git_[1] == "othis" and git_[4]:
                        # (integ7, rev5 (b)) a guarded word: the plants hold the guard true (an extreme inside its
                        # range); then the guard false with the word outside must not trap and must compute as the
                        # original
                        ga_ = (inp0["regs"].get("ecx", 0) + git_[4][0]) & M32
                        gc_ = git_[4][1]
                        gin_ = [_pre_inner(gc_, 4, sd_) for sd_ in ("lo", "hi")]
                        gin_ = [v for v in gin_ if v is not None]
                        gd_ = {("mem", ga_): _pre_pack(gin_[0], 4, gc_[5])} if gin_ else {}
                        for sd_ in ("lo", "hi"):
                            iv_ = _pre_inner(gc_, 4, sd_)
                            if iv_ is None:
                                continue
                            if gc_[5] == "i":
                                ov_ = iv_ - 1 if sd_ == "lo" else iv_ + 1
                            else:
                                ov_ = np_next32(iv_, sd_ != "lo")
                            gfalse_ = {("mem", ga_): _pre_pack(ov_, 4, gc_[5])}
                            break
                    for v_ in outs_:
                        d_, stat_ = one({**gd_, (where, x): _pre_pack(v_, w, typ_)}, "pre-trap")
                        checked += 1
                        if not any("ours fault:Invalid_instruction" in x_ for x_ in d_):
                            missing.append("item %d %s 0x%x holding %r (outside): %s" % (
                                i_ + 1, where, x, v_, ("; ".join(d_)[:120] if d_ else "no trap")))
                            break
                    if gfalse_ is not None and outs_:
                        d_, stat_ = one({**gfalse_, (where, x): _pre_pack(outs_[0], w, typ_)}, "pre-guard-off")
                        res["pre_guard_off"] = res.get("pre_guard_off", 0) + 1
                        if d_:
                            missing.append("item %d %s 0x%x holding %r with its guard false: %s" % (
                                i_ + 1, where, x, outs_[0], "; ".join(d_)[:120]))
                    elif git_[1] == "othis" and git_[4]:
                        missing.append("item %d: its guard has no finite bound to plant false" % (i_ + 1))
                    for v_ in ins_:
                        d_, stat_ = one({**gd_, (where, x): _pre_pack(v_, w, typ_)}, "pre-inside")
                        res["pre_range_bounds"] = res.get("pre_range_bounds", 0) + 1
                        if d_:
                            missing.append("item %d %s 0x%x holding %r (inside): %s" % (
                                i_ + 1, where, x, v_, "; ".join(d_)[:120]))
                            break
                    continue
                # (integ2, D86) several NaNs outside the contract, each of which must trap: a fuzzed -1, payload and
                # signalling NaNs of both signs (a macro blind to the sign, or to signalling NaNs, fails here); for
                # notnan the two quiet NaNs defnan allows too
                if w == 4:
                    # (rev5 re-review) plus one bad NaN per word drawn from the seed: any sign, any nonzero payload
                    # other than the allowed zero payload with the quiet bit
                    r_ = mix(seed0, x, 0xBAD)
                    pay_ = r_ & 0x7FFFFF
                    if pay_ in (0, 0x400000):
                        pay_ ^= 1
                    drawn_ = (r_ >> 23 & 1) << 31 | 0x7F800000 | pay_
                    bad_ = list(PRE_BAD_NANS) + [drawn_] + (list(DEFNAN_ALLOWED) if cond == "notnan" else [])
                    bad_ = [struct.pack("<I", v_) for v_ in bad_]
                else:
                    bad_ = [struct.pack("<Q", v_) for v_ in PRE_BAD_NANS64]
                for nan in bad_:
                    d_, stat_ = one({(where, x): nan}, "pre-trap")
                    checked += 1
                    if not any("ours fault:Invalid_instruction" in x_ for x_ in d_):
                        missing.append("item %d %s 0x%x holding 0x%s: %s" % (
                            i_ + 1, where, x, nan[::-1].hex(), ("; ".join(d_)[:120] if d_ else "no difference (%s)" %
                                                                ", ".join("%s %d" % kv for kv in stat_.items())[:80])))
                        break
                if cond == "defnan" and w == 4:
                    # (integ2, D65/D85) the allowed NaNs are inside the contract: our code must not trap on either and
                    # must compute what the original does
                    for v_ in DEFNAN_ALLOWED:
                        d_, stat_ = one({(where, x): struct.pack("<I", v_)}, "pre-defnan")
                        res["pre_defnan_words"] = res.get("pre_defnan_words", 0) + 1
                        if d_:
                            missing.append("item %d %s 0x%x holding 0x%08x: %s" % (i_ + 1, where, x, v_,
                                                                                 "; ".join(d_)[:120]))
                            break
        # (integ2, D86) every defnan word of every item at once holding an allowed NaN (signs by word), on the first
        # input that reaches all the items: must not trap and must compute as the original (a difference that needs
        # several NaN operands at once, rev5's pairnan / rotnan)
        dall_ = None
        for seed1 in range(32):
            inp1, _, mach1 = build(seed1, None, None)
            ws1_ = [(wx, w) for wx, w, c in _pre_words(inp1) if c == "defnan" and w == 4]
            if ws1_ and all(_pre_words(inp1, i_) for i_, it_ in enumerate(pre or ()) if it_[5] == "defnan"):
                dall_ = (seed1, inp1, mach1, ws1_)
                break
        if any(it_[5] == "defnan" for it_ in (pre or ())):
            if out_of_time():
                # (rev5 re-review, F2) a skipped check is a missing check, as in the per-word loop
                missing.append("the time budget ran out before the all-words runs")
            elif dall_ is None:
                missing.append("no input of seeds 0-31 reaches every defnan item at once")
            else:
                seed0, inp0, mach0, ws1_ = dall_
                ov0, sp0, _ = _pre_fix(seed0, inp0, mach0, plant=False)
                # alternating signs, then (rev5 re-review) every word 0xffc00000 and every word 0x7fc00000
                fills_ = [("alternating", lambda k_: DEFNAN_ALLOWED[k_ % 2]),
                          ("0xffc00000", lambda k_: DEFNAN_ALLOWED[0]), ("0x7fc00000", lambda k_: DEFNAN_ALLOWED[1])]
                for name_, fill_ in fills_:
                    if out_of_time():
                        missing.append("the time budget ran out before the all-words run (%s)" % name_)
                        break
                    words_ = {wx: struct.pack("<I", fill_(k_)) for k_, (wx, w) in enumerate(ws1_)}
                    saved_ = (copy.deepcopy(res), set(edges), Counter(hits), set(edges_any),
                             set(compared_keys), set(post_pairs), list(post_true), set(post_ret_vals))     # (integ6) uncounted, as res
                    pre_off[0] = True
                    try:
                        ov, sp = dict(ov0), dict(sp0)
                        for (where, x), nan in words_.items():
                            if where == "stack":
                                sp[("sbyte", x, 0, 4)] = struct.unpack_from("<I", nan)[0]
                            else:
                                ov[(0, x)] = nan
                        run_input(seed0, ov, sp, label="pre-defnan-all")
                        mm_ = [m_ for m_ in res["mismatches"] if m_.get("input") == "pre-defnan-all"]
                    finally:
                        pre_off[0] = False
                        res.clear()
                        res.update(saved_[0])
                        edges.clear(); edges.update(saved_[1])
                        hits.clear(); hits.update(saved_[2])
                        edges_any.clear(); edges_any.update(saved_[3])
                        compared_keys.clear(); compared_keys.update(saved_[4])
                        post_pairs.clear(); post_pairs.update(saved_[5])
                        post_true[:] = saved_[6]
                        post_ret_vals.clear(); post_ret_vals.update(saved_[7])     # (integ8, D165)
                    res["pre_defnan_all"] = res.get("pre_defnan_all", 0) + 1
                    if mm_:
                        missing.append("every defnan word holding an allowed NaN (%s, %d words, seed %d): %s" % (
                            name_, len(words_), seed0, "; ".join(mm_[0]["diffs"])[:120]))
        res["pre_trap_words"] = checked
        res["pre_trap"] = "fired" if not missing else \
            "missing: %d problem(s) over %d contract words (%s)" % (len(missing), total, "; ".join(missing[:3]))

    def run_input(seed, overlay=None, stack_patch=None, label=None, _vk=False, _ar=False, _bf=None):
        """Run one input on both sides; returns the set of new original edges (None if inconclusive)."""
        fr_ = []
        edge_frames.append(fr_)
        post_held[0] = None
        sx_hit[0] = None
        last_repeat[0] = False
        try:
            out_ = _run_input(seed, overlay, stack_patch, label, _vk, _ar, _bf)
        finally:
            edge_frames.pop()
        ph_, post_held[0] = post_held[0], None
        if ph_ is not None and out_ is not None and not last_repeat[0]:
            # (integ4, post; rev5) a nonzero return checked against the postcondition, on an input compared in full
            res["post_checked"] = res.get("post_checked", 0) + 1
            post_pairs.add(ph_[3])
            if len(post_true) < 256:
                post_true.append(ph_)
        sxh_, sx_hit[0] = sx_hit[0], None
        if out_ is None and sxh_ is not None and not out_of_time():
            # (integ4, stubexit) the original ran out of steps in a loop whose condition is a stub's result: the same
            # input again with those stubs ending their loops (a second loop of the kind found then is added too)
            old_ = dict((stack_patch or {}).get(("stubexit",)) or ())
            new_ = dict(old_)
            for g_, c_ in sxh_.items():
                new_[g_] = min(c_, new_.get(g_, c_))
            if new_ != old_:
                pt_ = dict(stack_patch or {})
                pt_[("stubexit",)] = tuple(sorted(new_.items()))
                res["stubexit_runs"] = res.get("stubexit_runs", 0) + 1
                out_ = run_input(seed, overlay, pt_, label=("%s+sx" % (label if label is not None else seed)),
                                 _vk=_vk, _ar=_ar, _bf=_bf)
                if out_ is not None and not old_:
                    res["inputs_stubexit"] = res.get("inputs_stubexit", 0) + 1
                if out_ is not None and not old_ and any(c_ == 0 for c_ in new_.values()):
                    # (rev5) inputs compared through a sealed loop's guard (forced to its returning side), apart
                    res["stubexit_sealed"] = res.get("stubexit_sealed", 0) + 1
                return out_
        # (integ3, hostcheck; rev5 (c)) the inputs drawn, in order, with what each gave: two hosts that reach the same
        # counts by different inputs differ here
        input_seq.update(("%s|%s|%s\n" % (seed, label, "x" if out_ is None else (len(out_) if hasattr(out_, "__len__") else 1))).encode())
        if out_ is None and fr_ and "maskedges" not in EQUIV_OFF:
            # (chk1, maskedges) an input set aside as inconclusive (a difference masked as undefined behaviour, ours not
            # compared, ...) proves nothing about the edges its original run took: they don't count for coverage
            nw_, all_ = fr_[0]
            edges.difference_update(nw_)
            for e_ in all_:
                hits[e_] -= 1
            res["edges_withdrawn"] = res.get("edges_withdrawn", 0) + len(nw_)
        return out_

    def _unexplained(kind):
        res.setdefault("unexplained", Counter())[kind] += 1

    def _after(diffs, ncalls):
        """(chk1) Every difference could come after an event the run met once it had made `ncalls` calls: none names
        an earlier call (those calls were made before the event and can't be its consequence)."""
        if ncalls is None:
            return False
        for d_ in diffs:
            for m_ in re.finditer(r"call #(\d+)", d_):
                if int(m_.group(1)) - 1 < ncalls:
                    return False
        return True

    def _run_input(seed, overlay, stack_patch, label, _vk, _ar, _bf):
        plant_ = _plant_words()
        if plant_ and not pre_off[0]:
            # (integ7, rev5) a regress case's planted words (EQUIV_ON=plant:...: a switch, so the run proves nothing):
            # every input gets them, before the contract's repair (a contracted word is repaired out of them)
            inp0_, _i, _m = build(seed, overlay, stack_patch)
            overlay = dict(overlay or {})
            stack_patch = dict(stack_patch or {})
            for kind_, k_, v_ in plant_:
                if kind_ == "s":
                    stack_patch[("sbyte", k_, 0, 4)] = v_
                else:
                    overlay[("*", (inp0_["regs"].get("ecx", 0) + k_) & M32)] = struct.pack("<I", v_)
        inp, inp_o, mach = build(seed, overlay, stack_patch)
        if pre and not pre_off[0] and "orange" not in EQUIV_OFF and \
                any(it_[1] == "othis" and (not _obj_word_ok((inp["regs"].get("ecx", 0) + it_[3]) & M32) or
                                           (it_[4] and not _obj_word_ok((inp["regs"].get("ecx", 0) + it_[4][0]) & M32)))
                    for it_ in pre):
            # (integ7, item 8; rev5) an object-word range item whose word is outside the memory the Machine draws (ecx
            # null, on the stack, ...): the word can't be kept in range, so the input is no input of the contract
            res["statuses"]["pre_base_unmapped"] += 1
            return None
        if pre and not pre_off[0] and (NATIVE_MODE or "premsvc" not in EQUIV_OFF):
            # (integ4, D152b; rev5) range items are repaired in MSVC mode too (an input outside the contracted domain
            # is no input of the function, trap or not); notnan/defnan stay --wine only (below, only_range)
            # (integ1, D54; rev5: only where our object traps, --wine: in MSVC mode the macro is nothing, so the input
            # is compared as it is) an input that breaks the block's `// pre:` contract is outside the function's domain: the
            # words that break it are given finite values on both sides (the same input otherwise), so the input
            # still counts, as the contract's input (excluding it would set most inputs of a float-heavy block aside)
            ov_, sp_, planted_ = _pre_fix(seed, inp, mach, only_range=not NATIVE_MODE)
            if ov_ or sp_:
                overlay = dict(overlay or {})
                overlay.update(ov_)
                stack_patch = dict(stack_patch or {})
                for k_, v_ in sp_.items():
                    # (integ3, D152) the repair is applied last: a directed patch of the same word (an int key, a byte
                    # range) inserted after an earlier repair would otherwise win in build()'s order
                    stack_patch.pop(k_, None)
                    stack_patch[k_] = v_
                inp, inp_o, mach = build(seed, overlay, stack_patch)
                res["inputs_pre_repaired"] = res.get("inputs_pre_repaired", 0) + 1
                if planted_:
                    res["inputs_defnan_planted"] = res.get("inputs_defnan_planted", 0) + 1
        # (round 8, overlap) strncat(d, d + 12, n): overlapping copies are undefined behaviour, and the
        # original's word-at-a-time reads and a byte loop see each other's writes differently
        ub = "overlap_ub" if ub_copy is not None and len(inp_o["stack"]) >= 3 and \
            _copy_overlap(ub_copy[1], ub_copy[0], inp_o["stack"][:3], lambda a_: mach.byte(a_, 0)) else None
        # our image is mapped in both runs, so a wild pointer reads the same bytes either way
        orun = Run(prog, oview, mach, inp_o, ours_image=(OURS, ours.image), sig=sig, max_steps=steps[0],
                   own_float_ret=own_float_o, coverage=True, helpers=helpers)
        orun.pointee_sizes = psizes or {}
        orun.convs = convs or {}
        orun.orig_entry = oview.entry
        orun.slot_arity = slot_arity
        orun.loop_limits = loop_limits
        orun.varargs = varargs
        orun.wild_check = True
        o = orun.run(oview.entry)
        if inp_o.get("stubexit") is not None and inp_o["stubexit"]["ns"]:
            for n_ in inp_o["stubexit"]["ns"]:
                res.setdefault("stubexit_n", Counter())[n_] += 1
        if sx_sites and o["status"] == "timeout" and not o.get("huge_rep"):
            # (integ4, stubexit) the dynamic half: a site's call repeats in the loop the run ran out of steps in (its
            # jcc among the hottest compares)
            top_ = max(orun.jcc_count.values(), default=0)
            cnt_ = Counter(c_.get("at") for c_ in o["calls"] if c_.get("at") in sx_sites)
            grp_ = {}
            tail_ = [c_.get("at") for c_ in o["calls"][-16:]]
            for a_, c_ in cnt_.items():
                s_ = sx_sites[a_]
                if c_ >= 2 and orun.jcc_count.get(s_["jcc"], 0) >= max(8, top_ // 64):
                    # (at most a quarter of the step budget in the loop: rounds cost what they cost in this run)
                    per_ = max(1, o.get("steps", steps[0]) // c_)
                    grp_[s_["group"]] = min(grp_.get(s_["group"], 64), 64, max(1, steps[0] // (4 * per_)))
                elif s_["guard"] and s_["sealed"] and len(tail_) >= 8 and \
                        all(x_ is not None and s_["loop"][0] <= x_ <= s_["loop"][1] for x_ in tail_):
                    # a guard in front of a loop nothing leaves (`if (f() != 0x800) for (;;) g();`), where the run is
                    # stuck: its only way past is the guard's other side (0 rounds)
                    grp_[s_["group"]] = 0
            if grp_:
                sx_hit[0] = grp_
        if orun.vp_havoc and not _vk and not mach.stable:
            # (round 21, vptrkeep) the original used a pointer word it loaded before a stub, after the stub's memory havoc
            # replaced it: the real callee leaves it alone, so both sides keep it (from the epoch it was loaded in on)
            ov_ = dict(overlay or {})
            for a_, (v_, ep_) in orun.vp_havoc.items():
                ov_[(("after", ep_) if a_ not in orun.vp_until else ("after", ep_, orun.vp_until[a_]), a_)] = \
                    v_.to_bytes(4, "little")
            return run_input(seed, ov_, stack_patch, label, _vk=True, _ar=_ar, _bf=_bf)
        # only a run that returned proves anything about the edges it took (a fault both sides share, e.g.
        # a stub that can't model the call, leaves the code after it unverified)
        conclusive = o["status"] == "ret"
        new = (orun.edges - edges) if conclusive else set()
        if conclusive:                 # a run that never finished proves nothing about the edges it took
            edges.update(orun.edges)
            for e in orun.edges:
                hits[e] += 1
            if edge_frames and not edge_frames[-1]:
                edge_frames[-1].append((set(new), set(orun.edges)))
            edges_any.update(orun.edges)
        if o["status"] == "ret":
            for pc_, src_, disp_ in orun.deref_obs:
                # (round 13, objptr) twice per access, from different inputs (chains of plants included)
                if objptr_seen[pc_] < 2 and len(objptr_queue) < 256:
                    objptr_seen[pc_] += 1
                    objptr_queue.append((seed, pc_, src_, disp_, overlay, stack_patch))
        for sob in orun.str_obs:
            sk = (sob["site"], sob["lit"])
            if str_seen[sk] < 2 and len(str_queue) < 512:
                str_seen[sk] += 1
                str_queue.append((seed, sob, overlay, stack_patch))
        for c_ in orun.byte_seq:
            if 0x20 <= c_ < 0x7f and c_ not in alphabet and len(alphabet) < 32:
                alphabet.append(c_)
        if len(orun.byte_seq) >= 3 and len(alpha_words) < 8:
            # runs of letters compared one after the other (`p[0] == 'c' && p[1] == 'l' ...`): a keyword
            for w_ in re.findall(rb"[A-Za-z0-9_]{3,}", bytes(c_ for c_ in orun.byte_seq if c_ < 0x80)):
                if w_ not in alpha_words and len(alpha_words) < 8:
                    alpha_words.append(w_)
        if o["status"] == "ret" and alphabet and "alpha" not in EQUIV_OFF:
            # (round 7) a byte loop that compares each char with constants (an atof-style parser: '-', '.',
            # '0'..'9'): plant short strings made of those chars where it read its first byte
            bufs = {}
            bsite = {}
            for site, (ea, ep) in orun.byte_bufs.items():      # one buffer per distinct region: its lowest byte
                if not any(abs(ea - b) < 64 for b in bufs) or any(ea < b and b - ea < 64 for b in bufs):
                    for b in [b for b in bufs if 0 < b - ea < 64]:
                        bufs.pop(b)
                    bufs[ea] = ep
                    bsite[ea] = site
            for ea, ep in sorted(bufs.items())[:2]:
                # (twice, and again whenever the alphabet or the keywords grew: a planted "cla" shows the 's')
                # (round 9, alphasite: per compare site that read the buffer, so a second char loop gets its
                # turn too, a binding's signature loop after its result loop)
                ak = ("alpha", len(alphabet), len(alpha_words)) + ((bsite[ea],) if "alphasite" not in EQUIV_OFF else ())
                if str_seen[ak] >= 2 or str_seen[("alpha",)] >= 16 or len(str_queue) >= 512 or _reserved(ea) or \
                        prog.is_code(ea) or ea < NULL_HI or (IMAGE_LO <= ea < IMAGE_HI and prog.section_name(ea) == ".rdata"):
                    continue
                str_seen[ak] += 1
                str_seen[("alpha",)] += 1
                import random
                rnd = random.Random(mix(_dseed(seed), ea, 0xA1FA))
                for k_ in range(24):
                    # (runs of one char half the time: "1.2345" needs several digits in a row)
                    txt = []
                    for _ in range(rnd.randint(1, 12)):
                        if alpha_words and rnd.random() < 0.25:
                            txt.extend(rnd.choice(alpha_words))
                            continue
                        txt.append(txt[-1] if txt and rnd.random() < 0.4 and txt[-1] not in b".-+" else rnd.choice(alphabet))
                    txt = txt[:24]
                    # (round 9, alphaep: in that memory epoch and every later one: a loop that calls something
                    # per char, `lua_type(L, i)` before reading sig[i], reads each char in a new epoch)
                    str_queue.append((seed, {"site": ("alpha", ea, k_), "lit": bytes(txt) + b"\0", "buf": ea,
                                             "epoch": ep if "alphaep" in EQUIV_OFF or not isinstance(ep, int)
                                             else ("after", ep - 1), "fills": {}}, overlay, stack_patch))
        if len(index_fills) < 16:
            index_fills.update(sorted(orun.idx_fills)[:16 - len(index_fills)])
        obs_run = {j: (dict(ob, next=orun.cmp_obs2[j]) if j in orun.cmp_obs2 else ob)
                   for j, ob in orun.cmp_obs.items()}
        if o["status"] == "ret" and len(wreads) < 8192 and "opwords" not in EQUIV_OFF:
            wr_ = set()
            for ob_ in obs_run.values():
                for o_ in ob_.get("ops") or ():
                    sr_ = o_.get("src")
                    if sr_ and isinstance(sr_[0], int) and sr_[1] == 4 and o_.get("pc") and isinstance(o_.get("val"), int) \
                            and len(wr_) < 64:
                        wr_.add((o_["pc"], sr_[0], tuple(o_.get("xf") or ()), o_["val"]))
            # (and the stack arguments the loops' exit compares test: `for (pc = 0; pc < lastpc; pc++)`)
            wb_ = set()
            for j_, ob_ in obs_run.items():
                if j_ in loop_exits:
                    for o_ in ob_.get("ops") or ():
                        sr_ = o_.get("src")
                        if sr_ and isinstance(sr_[0], int) and sr_[1] == 4 and not o_.get("xf") and \
                                ENTRY_ESP + 4 <= sr_[0] < ENTRY_ESP + 0x84 and isinstance(o_.get("val"), int):
                            wb_.add((sr_, o_["val"]))
            wreads[(seed, repr(overlay), repr(stack_patch))] = (tuple(wr_), tuple(wb_), overlay, stack_patch)
        if o["status"] == "ret" and NATIVE_MODE and "rooverlay" not in EQUIV_OFF and any(
                o_.get("src") and isinstance(o_["src"][0], int) and not o_.get("abs", True) and
                IMAGE_LO <= o_["src"][0] < IMAGE_HI and any(lo_ <= o_["src"][0] < hi_ for lo_, hi_ in prog.rdata_ranges())
                for ob_ in obs_run.values() for o_ in (ob_.get("ops") or ())):
            # (integ9, rooverlay; rev5) an input whose compares read the original's .rdata through a pointer: its
            # directed patches there are refused (_patchable). Counted; the verdict refuses a run they dominate
            res["inputs_rooverlay"] = res.get("inputs_rooverlay", 0) + 1
        if o["status"] == "ret":
            directed_ = bool(overlay) or bool(stack_patch)
            for j, ob in obs_run.items():
                lst = observations.setdefault(j, [])
                if len(lst) < 6 and all(x[0] != seed for x in lst):
                    lst.append((seed, ob, overlay, stack_patch))
                elif directed_ and len(lst) < 12 and "chain" not in EQUIV_OFF and j in missing_now[0] and \
                        all(x[0] != seed or x[2] != overlay or x[3] != stack_patch for x in lst) and \
                        all(_obs_shape(x[1]) != _obs_shape(ob) for x in lst):
                    # (round 9, chain) a directed input that reached a compare with a side still missing in a new
                    # way (another source, or another compare deciding it): its patches carry on from there (a
                    # second condition behind the first one it satisfied, `eax == [g]` then `edx == [g+4]`), so
                    # it is kept even when the first six came earlier
                    lst.append((seed, ob, overlay, stack_patch))
        elif o["status"] in ("timeout", "fault:too_many_pages") and orun.rep_obs is not None:
            if len(stuck) < 256:
                stuck.append((seed, overlay, stack_patch, [(orun.rep_obs["addr"], orun.rep_obs)]))
        elif o["status"] in ("timeout", "fault:too_many_pages") and not o["huge_rep"]:
            # a loop that ran too long: remember its hottest comparisons, to end it early (repair below)
            # (a loop's back edge first: `cmp esi, [count]; jb top` bounds the loop, while the hottest compares
            # are often clamps inside its body, whose patching never ends it)
            cand = [j for j, _ in orun.jcc_count.most_common(12) if j in obs_run]
            if "exits" in EQUIV_OFF:
                back = [j for j in cand if oview.insns[j].target is not None and oview.insns[j].target <= j]
            else:
                # the compares that can end a loop: its back edge (`cmp esi, [count]; jb top`) or a jump out
                # of it (a top-tested loop's `cmp; jae out` before the body and the `jmp top`), as opposed to
                # clamps inside the body, whose patching never ends it. Every such compare that ran often
                # counts, hottest first, but only if a patch can move it (an inner loop over a constant
                # bound, `cmp edx, 8; jb`, is the hottest back edge and can't): the outer loop's bound can
                # be far down the list when the body has many branches
                nst = len(make_input(seed, sig, globals_, min_words=own_words)["stack"])
                top = max(orun.jcc_count.values(), default=0)      # (round 8: none when it timed out in a helper)
                back = [j for j, c in orun.jcc_count.most_common() if c >= max(16, top // 64) and j in obs_run
                        and j in loop_exits and _patches(obs_run[j], overlay, stack_patch, nst)]
                cand = [j for j in cand if j not in back]
            hot = [(j, obs_run[j]) for j in (back[:2] + [j for j in cand if j not in back[:2]])][:3]
            if hot and len(stuck) < 256:
                stuck.append((seed, overlay, stack_patch, hot))
            if "smallcount" not in EQUIV_OFF and len(count_pcs) < 64:
                # (round 9, smallcount) the loads of a runaway loop's bound (`mov ecx, [eax+0xc]` ... `cmp esi,
                # ecx; jb top`): later timed-out inputs get small counts there in one go (56 loops in a row
                # need 56 repairs one at a time)
                for j, ob in hot:
                    wk_ = _walk_side(ob) if j in loop_exits and "walkend" not in EQUIV_OFF else None
                    if wk_ is not None and ob.get("addr") is not None:
                        # (round 10, walkend) a list or tree walk: its links end at the sentinel, not at a count
                        if label is None and overlay is None and stack_patch is None and \
                                not walk_to_seen.get(seed):
                            walk_to_seen[seed] = True
                            walk_to[0] += 1
                        count_pcs.add(ob["addr"])
                        count_walks[ob["addr"]] = wk_
                        if "walkheads" not in EQUIV_OFF:
                            # (round 11, walkheads) its top test: the same compare a little before it, whose jump
                            # leaves forward past the loop (`cmp eax, edx; je out` ... `cmp eax, edx; jne top`)
                            ci_ = oview.insns.get(ob["addr"])
                            for a_, i_ in oview.insns.items():
                                if ci_ is None or not ob["addr"] - 0x60 <= a_ < ob["addr"] or \
                                        (i_.mnemonic, i_.op_str) != (ci_.mnemonic, ci_.op_str) or a_ in count_walks:
                                    continue
                                jx_ = oview.insns.get(a_ + i_.size)
                                if jx_ is not None and jx_.kind == "jcc" and jx_.target is not None and jx_.target > j:
                                    count_walks[a_] = wk_
                                    walk_heads[a_] = ob["addr"]
                        continue
                    if j in loop_exits:
                        for o_ in ob.get("ops") or ():
                            sr_ = o_.get("src")
                            if sr_ and isinstance(sr_[0], tuple) and sr_[0][0] == "ftol" and isinstance(sr_[0][1], tuple) \
                                    and isinstance(sr_[0][1][0], tuple) and sr_[0][1][0][0] == "fret" and \
                                    sr_[0][1][0][1] < len(orun.calls) and "ftolunit" not in EQUIV_OFF and \
                                    len(unit_targets) < 8:
                                # (round 11, ftolunit) `end = (int)(pow(x, e) * n)` bounds the loop: a stub's float
                                # result through __ftol2, a new call in every outer round (256 rows of a table)
                                unit_targets.add(orun.calls[sr_[0][1][0][1]]["target"])
                                continue
                            if sr_ and o_.get("dpc") and "diffcount" not in EQUIV_OFF:
                                # (round 10, diffcount) the bound is `(end - begin) >> 2`: planted at the sub
                                count_pcs.add(o_["dpc"][0])
                                count_diffs[o_["dpc"][0]] = o_["dpc"][1]
                            elif sr_ and isinstance(sr_[0], int) and not STACK_LO <= sr_[0] < STACK_HI and o_.get("pc") and \
                                    not ("addrcount" not in EQUIV_OFF and any(x[0] == "addp" for x in o_.get("xf") or ()) and
                                         all(x_.get("imm") is None for x_ in ob.get("ops") or () if x_ is not o_)):
                                # (round 14, addrcount: not an address computed from a pointer and compared with another
                                # register, `cmp eax, edx` with edx = `&tree.nil` = owner + 0x3c: planting a small "count"
                                # there turns the owner into 2, a node in the zero page. `lea eax, [ecx + 1]` compared with
                                # an immediate is a count: 0x000e36c0)
                                count_pcs.add(o_["pc"])
            for j, c in orun.jcc_count.most_common(1):
                if c > 1000 and o["status"] == "timeout" and not orun.loop_abort and repair_on[0]:
                    loop_limits[j] = 256
            if o["status"] == "timeout" and label is None and overlay is None and stack_patch is None:
                # (round 11, constloop) the loop the run spent most rounds in counts down from a constant (`mov ebx,
                # 0x800; ... dec ebx; jne`: 2048 slots with two constructor calls each): nothing in the input sizes it
                const_to[0] += 1
                top_ = max(orun.jcc_count.values(), default=0)
                hot_ = [j_ for j_, c_ in orun.jcc_count.items() if j_ in loop_exits and 2 * c_ >= top_]
                # (every loop exit that ran at least half as often as the hottest compare)
                if hot_ and all(j_ in obs_run and (obs_run[j_].get("ops") or ()) and
                                all(o_.get("src") is None for o_ in obs_run[j_].get("ops") or ()) for j_ in hot_):
                    const_to[1] += 1
        last_status[0] = o["status"]
        last_steps[0] = o.get("steps", 0)
        if label is None and overlay is None and stack_patch is None:
            if o["status"] == "ret" and last_steps[0] < EARLY_STEPS:
                early_rets[0] += 1
            elif o["status"] == "timeout" and first_to[0] is None:
                first_to[0] = seed
        last_sentinels[0] = _walk_sentinels(obs_run, orun.jcc_count) \
            if o["status"] == "timeout" and "sentinel" not in EQUIV_OFF else ()
        res["statuses"][o["status"]] += 1
        if o["huge_rep"]:
            res["huge_rep"] = True
        if o["status"] == "timeout":
            timeout_calls[0] = max(timeout_calls[0], len(o["calls"]))
        if o["status"] in ("timeout", "fault:too_many_pages") or o["status"].startswith("fault:hook_error"):
            res["inputs_inconclusive"] += 1
            return None
        if orun.smashed is not None:
            ub = "stack_smash"   # (round 8, smash) the original overran a buffer into its return address or saved registers
            if o["status"] in ("fault:wild_jump", "fault:wild_call"):
                # (it went wild because of the overrun: not a sign of a call modelled wrong, the 10% wild bar)
                # (chk1, smashexpl: an overrun into the argument words, smasharg, can't send the original's own control
                # flow anywhere: one that goes wild counts under the wild bar)
                res["inputs_inconclusive"] += 1
                res["statuses"]["wild" if orun.smash_kind == "arg" and "smashexpl" not in EQUIV_OFF else ub] += 1
                return None
        if orun.xlocal is not None and o["status"] == "ret":
            # (round 20, xlocal) the original read back a frame word of another local through an array index (or the reverse)
            res["inputs_inconclusive"] += 1
            res["statuses"]["frame_overrun"] += 1
            return None
        if o["status"] in ("fault:wild_jump", "fault:wild_call"):
            # the original's control flow went wild (a fuzzed pointer overwrote its return address or a
            # saved register, or a fuzzed code pointer lands inside the function): no real input does that
            res["inputs_inconclusive"] += 1
            res["statuses"]["wild"] += 1
            return None
        mult_ = NATIVE_STEP_MULT if NATIVE_MODE and "natsteps" not in EQUIV_OFF else 2
        rep_allow_ = 0
        if o.get("rep_bytes") and "repstep" not in EQUIV_OFF:
            # (integ3, repstep) the original's rep string iterations, charged as the loop our code runs instead
            rep_allow_ = min(REP_STEP_CAP, o["rep_bytes"] * REP_STEP_PER_BYTE * (mult_ // 2))
            res["rep_allow_max"] = max(res.get("rep_allow_max", 0), rep_allow_)
        rrun = Run(prog, rview, mach, inp, ours_image=(OURS, ours.image), sig=sig, max_steps=steps[0] * mult_ + rep_allow_,
                   own_float_ret=own_float, helpers=helpers)
        rrun.pointee_sizes = psizes or {}
        rrun.intrinsics = {a: n for a, n in ours.poison.items() if n in INTRINSIC_NAMES}
        rrun.local_code = (OURS, ours.end)
        rrun.self_alias = oview.entry
        rrun.convs = convs or {}
        rrun.orig_entry = oview.entry
        rrun.decls = decls or {}
        rrun.varargs = varargs
        rrun.caller_cleans = caller_cleans
        rrun.slot_arity = slot_arity
        rrun.wild_check = True
        rrun.bool_fix = _bf[0] if _bf is not None else 0
        r = rrun.run(rview.entry)
        for ep_, a_, s_ in rrun.str_eq:
            # (integ1, rev4, strcase) the fuzzer never makes two names that differ only in case: queue one that does
            k_ = (a_, s_)
            if case_seen[k_] < 1 and len(case_queue) < 64:
                case_seen[k_] += 1
                case_queue.append((seed, ep_, a_, s_, overlay, stack_patch))
        if orun.code_write is not None or rrun.code_write is not None:
            # a store through a fuzzed pointer that lands on code (ours at OURS, or the original's .text)
            # rewrites one side's instructions only: the game never does that, so the input proves nothing
            res["inputs_inconclusive"] += 1
            res["statuses"]["code_write"] += 1
            return None
        readback = any(orun.fill_pre.get(f) != rrun.fill_pre.get(f) for f in orun.fill_readback | rrun.fill_readback)
        if NATIVE_MODE and r["status"] == "timeout" and o["status"] == "ret" and o["big_rep"]:
            # (round 18) the original filled or copied thousands of elements with one `rep stos/movs`; clang's -O0
            # loop for the same statement needs thousands of steps: the same work, past the step budget
            res["inputs_inconclusive"] += 1
            res["statuses"]["ours_slow_rep"] += 1
            return None
        if r["status"] == "fault:too_many_pages" and o["status"] == "ret" and o["huge_rep"]:
            # a fill or copy of a fuzzed, absurd size (over 4 MB): Unicorn's rep string op got through it
            # in the original, our inlined/semantic copy hit the page limit. An emulator artefact.
            res["inputs_inconclusive"] += 1
            res["statuses"]["ours_too_many_pages"] += 1
            return None
        if r["status"] == "fault:wild_call":
            res["inputs_inconclusive"] += 1         # a fuzzed code pointer into our own function (see above)
            res["statuses"]["wild"] += 1
            return None
        diffs = compare_runs(o, r, ret_kind, mach, Namer(inp, sig, prog), prog, esp_adjust=esp_adjust,
                             skip_saved=set(target_conv or ()), void_eax=void_eax)
        ro_first_ = NATIVE_MODE and orun.ro_write is not None and "rowrite" not in EQUIV_OFF and \
            "vsplitub" not in EQUIV_OFF and bool(diffs) and _after(diffs, orun.ub_at.get("ro_write"))
        if diffs and (NATIVE_MODE or "msplit" not in EQUIV_OFF) and orun.ambig_calls and not _ar and "vsplit" not in EQUIV_OFF \
                and not ro_first_:
            # (integ9, vsplitub) not when the original stored into its .rdata before the difference: the input is
            # rowrite's (inconclusive, below), whatever split a re-run takes: 0x000b0a50's seed 278 writes a flag through
            # outB into the literal pool, and the re-run's split, never the original's, made it split_unpinned)
            # (round 22, vsplit) an indirect call whose stack words the original's code leaves open (see _stub): clang's
            # `sub esp, N` after our call says how many our declaration gives it. Re-run with the original's callee popping
            # that many (fewer than were pushed: the rest stay pending for the next call); its own stack balance and every
            # later call are still compared, so a split the original's code can't have fails as before
            ov_ = {}
            moved_ = []
            for k_, n_ in orun.ambig_calls.items():
                cp_ = None
                # (integ10, D177; rev5) ours' call paired with the original's k-th by slot, never by raw index (job
                # 110319: clang's out-of-line strcmp in 0x000b0a50 shifted every later index by one); unpaired: no split
                raw_ = k_ if k_ < len(r["calls"]) and k_ < len(o["calls"]) else None
                j_ = _pair_icall(o["calls"], r["calls"], k_) if "vpair" not in EQUIV_OFF else raw_
                if j_ != raw_:
                    # (report only) an input on which the raw index named another call than the slot pairing: the D177
                    # audit of proofs made before the pairing reads it (0 on every input: the old split was the same)
                    if not moved_:
                        res["vpair_moved"] = res.get("vpair_moved", 0) + 1
                        res.setdefault("vpair_moved_first", "%s call %d: raw %s paired %s" % (label or seed, k_, raw_, j_))
                    moved_.append(k_)
                if j_ is not None and NATIVE_MODE:
                    cp_ = r["calls"][j_].get("cpop")
                elif j_ is not None and r["calls"][j_].get("own_words") is not None and \
                        not r["calls"][j_].get("known"):
                    # (integ3, msplit) MSVC mode: our object's own pending pushes at its k-th call (an indirect one) are
                    # the split our declaration makes, as clang's `sub esp` is natively (0x00264050: `push 1; call
                    # [ebx+0x40]` in the original, where the 1 is Read's; our MSVC code pushes nothing before the call)
                    cp_ = 4 * r["calls"][j_]["own_words"]
                if cp_ is not None:
                    if cp_ % 4 == 0 and cp_ // 4 < n_:
                        ov_[k_] = (cp_, cp_ // 4)
            if ov_:
                sp_ = dict(stack_patch or {})
                sp_[("arity",)] = ov_
                # the split must be one the original's code can have: with it, the original's run still returns, with the
                # stack pointer where it was (the later calls and pops balance); otherwise the first comparison stands
                inp_t, inp_ot, mach_t = build(seed, overlay, sp_)
                trun = Run(prog, oview, mach_t, inp_ot, ours_image=(OURS, ours.image), sig=sig, max_steps=steps[0],
                           own_float_ret=own_float_o, coverage=True, helpers=helpers)
                trun.pointee_sizes = psizes or {}
                trun.convs = convs or {}
                trun.orig_entry = oview.entry
                trun.slot_arity = slot_arity
                trun.loop_limits = loop_limits
                trun.varargs = varargs
                trun.wild_check = True
                to_ = trun.run(oview.entry)
                if to_["status"] == "ret" and to_["esp"] == o["esp"] and "splitpin" not in EQUIV_OFF and \
                        any(not _split_pinned(prog, to_["calls"], k_, ov_[k_][0], orun.ambig_calls[k_]) for k_ in ov_):
                    # (integ3 chk3, splitpin; rev5) the split is taken from our own code: only a later call whose arity
                    # the code fixes can say it is the original's too. The first later call that takes stack words must be
                    # a direct call of a known function (0x00264050's Read takes the 1 our code pushes for it, and a
                    # word given to slot 16 instead leaves Read short). Where the words left pending go on to another
                    # indirect call, both sides would agree by construction: the input proves nothing
                    # (rev5, D153: fail closed) the re-run under our split still compares: a difference there is a
                    # failure (the most favourable split for us still differs); an agreeing input is never counted as
                    # compared, and any such input leaves the block unsupported (split_unpinned), whatever the gates read.
                    # A re-run that doesn't balance keeps the first comparison's differences: the input fails
                    if all(to_["saved"][reg_] == o["saved"][reg_] for reg_ in CALLEE_SAVED):
                        res["vsplit_reruns"] = res.get("vsplit_reruns", 0) + 1
                        sp_[("unpinned",)] = True
                        return run_input(seed, overlay, sp_, label, _vk=_vk, _ar=True, _bf=_bf)
                    res["inputs_inconclusive"] += 1
                    res["statuses"]["msplit_unpinned" if not NATIVE_MODE else "vsplit_unpinned"] += 1
                    res.setdefault("split_unpinned_first", "%s" % (label or seed))
                    return None
                if to_["status"] == "ret" and to_["esp"] == o["esp"] and \
                        all(to_["saved"][reg_] == o["saved"][reg_] for reg_ in CALLEE_SAVED):
                    res["vsplit_reruns"] = res.get("vsplit_reruns", 0) + 1
                    return run_input(seed, overlay, sp_, label, _vk=_vk, _ar=True, _bf=_bf)
        if _bf is not None:
            # (chk1, boolexpl) the counterfactual run of ours asked for below: hand its differences back, count nothing
            _bf[1]["diffs"] = diffs
            return None
        if diffs and os.environ.get("EQUIV_DUMP"):
            # debugging: the calls of both runs (target, args) and the return values of the failing input
            print("DUMP input %s diffs %s" % (label or seed, diffs[:2]), file=sys.stderr)
            for nm_, rn_ in (("orig", o), ("ours", r)):
                print("  %s ret eax=%x st0=%r status=%s" % (nm_, rn_.get("eax", 0), rn_.get("st0"), rn_["status"]), file=sys.stderr)
                for c_ in rn_["calls"]:
                    print("   call %x args=%s regs ecx=%x ret_to=%x" % (c_["target"], [hex(a_[0]) for a_ in c_["args"]],
                                                                    c_["regs"]["ecx"], c_["ret_to"]), file=sys.stderr)
        if not diffs and r.get("nan_sign"):
            res["inputs_inconclusive"] += 1         # (round 19) the only differences are NaN signs, see _nan_sign_only
            res["statuses"]["nan_sign"] += 1
            return None
        # (chk1, ubafter) the masks below set aside an input whose difference undefined behaviour met during the run can
        # explain: never a difference in a call the run made before it met it (those calls can't be its consequence)
        after_ = "ubafter" in EQUIV_OFF
        diffs_note = []
        if diffs and NATIVE_MODE and rrun.copy_ub is not None and "intrub" not in EQUIV_OFF:
            if after_ or _after(diffs, rrun.ub_at.get("copy_overlap")):
                res["inputs_inconclusive"] += 1         # (wine1, intrub) overlapping strcpy/strcat strings, see _intrinsic
                res["statuses"]["copy_overlap"] += 1
                return None
            _unexplained("copy_overlap")
        if diffs and NATIVE_MODE and orun.ro_write is not None and "rowrite" not in EQUIV_OFF:
            if after_ or _after(diffs, orun.ub_at.get("ro_write")):
                res["inputs_inconclusive"] += 1         # (wine1, rowrite) the original stored into a literal, see _on_write
                res["statuses"]["ro_write"] += 1
                return None
            _unexplained("ro_write")
        if diffs and NATIVE_MODE and orun.frame_escape is not None and "fescape" not in EQUIV_OFF:
            if after_ or _after(diffs, orun.ub_at.get("frame_escape")):
                res["inputs_inconclusive"] += 1         # (wine1, fescape) a frame index beyond the stack, see _on_code
                res["statuses"]["frame_escape"] += 1
                return None
            _unexplained("frame_escape")
        if diffs and r.get("bool_ub") and "boolub" not in EQUIV_OFF:
            # (round 18) native bool read of a non-bool byte: undefined, see _on_code. (chk1, boolexpl) Only when the
            # byte explains the difference: ours runs again with every such byte read as a bool, true (a value passed on
            # normalised to 1, or as the byte itself: the original's two ways) or false, and one of those runs agrees
            # with the original
            expl_ = "boolexpl" in EQUIV_OFF
            cf_ = None
            for m_ in ((1, 2, 3) if not expl_ else ()):
                box_ = {}
                run_input(seed, overlay, stack_patch, label, _vk=_vk, _ar=_ar, _bf=(m_, box_))
                if box_.get("diffs") == []:
                    expl_ = True
                    break
                if box_.get("diffs") and (cf_ is None or len(box_["diffs"]) < len(cf_)):
                    cf_ = box_["diffs"]
            if expl_:
                res["inputs_inconclusive"] += 1
                res["statuses"]["bool_ub"] += 1
                return None
            _unexplained("bool_ub")
            if cf_:
                # (the report adds what still differs with the bytes read as bools: the difference they don't explain)
                diffs_note = ["with each non-bool byte read as a bool: " + d_ for d_ in cf_[:3]]
        if diffs and orun.x87_range and "x87range" not in EQUIV_OFF:
            # (round 21, x87range) the original's trig instruction got an operand it does not handle (C2 set, no result
            # pushed): its x87 stack is shifted from there on, which no real input does. Inconclusive, never equal
            if after_ or _after(diffs, orun.ub_at.get("x87_range")):
                res["inputs_inconclusive"] += 1
                res["statuses"]["x87_range"] += 1
                return None
            _unexplained("x87_range")
        if diffs and orun.uninit_read is not None and "uninitmask" not in EQUIV_OFF and \
                all(_uninit_diff(d_, orun.uninit_vals) for d_ in diffs):
            # (round 20, uninitmask) the original read a word of its frame nothing had written (a reserved slot holding the
            # caller's ecx, stale stack) and ours holds the fill pattern where the original holds that data: every
            # difference is the uninitialised word itself. Undefined behaviour, not a behaviour ours must reproduce.
            res["inputs_inconclusive"] += 1
            res["statuses"]["uninit_read"] += 1
            return None
        if ub == "stack_smash" and diffs and "smashexpl" not in EQUIV_OFF:
            # (chk1, smashexpl) the overrun explains a difference only through what it overwrote: a callee-saved register
            # restored from a slot it hit (the original's saved slot, or ours, whose overrun hit its own frame), or ours
            # going wild through its own overwritten return address; and never a difference before the overrun. An
            # overrun into the argument words (smasharg) can't touch the original's own registers: there the
            # differences must come from ours overrunning its frame too (clang's saved ebp at the original's argument)
            # (ours overran its frame too and read back a local of its own the overrun replaced, round 20's xlocal on our
            # side: a difference after that read is that local's value, the frame layout's)
            ok_ = _after(diffs, orun.ub_at.get("smash"))
            for d_ in diffs:
                if d_.endswith(")") and " not preserved the same way (" in d_:
                    ok_ = ok_ and (rrun.smashed is not None or orun.smash_kind == "save")
                elif d_ in ("original ret but ours fault:wild_jump", "original ret but ours fault:wild_call"):
                    ok_ = ok_ and rrun.smashed is not None
                else:
                    rd_ = [rrun.ub_at[k_] for k_ in ("xlocal", "smash_read") if k_ in rrun.ub_at]
                    rd_ += [orun.ub_at["smash_read"]] if "smash_read" in orun.ub_at else []
                    ok_ = ok_ and _after([d_], min(rd_) if rd_ else None)
            if not ok_:
                _unexplained(ub)
                ub = None
        if ub == "overlap_ub" and diffs and "overlapexpl" not in EQUIV_OFF and \
                not all(d_.startswith(("write to ", "missing write to ", "unexpected write to ")) for d_ in diffs):
            # (chk1) overlapping strings change what a copy routine writes, not its calls or what it returns
            _unexplained(ub)
            ub = None
        if diffs and ub is None and o.get("cookie_bad") and "gsfail" not in EQUIV_OFF:
            # (wprove1, gsfail; D126 frame-UB F3) the original's own /GS check got a cookie other than the one its prologue
            # stored: an overrun of its frame replaced it, and the real __security_check_cookie (0x0034502E) then calls
            # __report_gsfailure, which ends the process. A difference after the store that overran the cookie's word
            # (its first array-style store there; the check itself when none was seen) is the overrun's, on an input the
            # game never returns from; one in a call before it still fails. Decided by the original's run alone
            if _after(diffs, orun.ub_at.get("gs_overrun", len(o["calls"]))):
                res["inputs_inconclusive"] += 1
                res["statuses"]["gs_failure"] += 1
                return None
            _unexplained("gs_failure")
        if ub and diffs:
            # (round 8) an input that is undefined behaviour in the original (above) and shows a difference
            # is inconclusive: no real input does that. One that agrees counts as before.
            res["inputs_inconclusive"] += 1
            res["statuses"][ub] += 1
            return None
        if readback and not diffs:
            # a callee-extent fill replaced a word the function had written, the two sides held different
            # values there, and one of them read it back: if the real callee doesn't write that word (the
            # static extent is a range, not a set of stores), the fill may have hidden a difference. (A
            # difference seen anyway still fails: the same fill on both sides can't create one.)
            res["inputs_inconclusive"] += 1
            res["statuses"]["fill_readback"] += 1
            return None
        if diffs and o["status"].startswith("fault:") and r["status"].startswith("fault:") and \
                all(d == "original %s but ours %s" % (o["status"], r["status"]) for d in diffs):
            # both sides crash, with the same calls and writes up to there, only differently (an overflowed
            # stack buffer hits the cookie check in one, a smashed saved register in the other)
            res["inputs_inconclusive"] += 1
            res["statuses"]["both_fault"] += 1
            return None
        if o["status"] == "ret" and "previo" not in EQUIV_OFF:
            # (integ3, D152; rev5 (c)) the original passed a callee outside that callee's range contract: either this
            # block's own domain is narrower (it needs its own contract) or the callee's contract is wrong; natively the
            # callee would trap here. The run can't be proven (pre_violation_in_original)
            v_ = pre_arg_violation(o["calls"], _contract_index())
            if v_ and pre_cited and not pre_off[0] and "preoutside" not in EQUIV_OFF and _pre_outside(inp_o, mach):
                # (integ4, D152c: not in the trap check's own runs, pre_off: an input planted outside the contract there
                # must reach our trap, not be dropped as outside the domain)
                # (integ4, D152b; lead) the input is outside the block's OWN range contract (its census cited): not
                # the function's domain, so what its original passes a contracted callee there says nothing; the
                # input is dropped (counted), in both modes (MSVC mode compares inputs as drawn otherwise)
                res["inputs_inconclusive"] += 1
                res["statuses"]["pre_outside_dropped"] += 1
                return None
            if v_:
                res["statuses"]["pre_violation_in_original"] += 1
                res.setdefault("pre_violation_first", v_)
        if o["status"] == "ret" and post and any(n_ == "ret" for n_, _c in post) and not pre_off[0]:
            # (integ7, D165; rev5) a return postcondition, on the original's every return: one outside refutes it
            rv_ = _post_ret_check(post, sig, o)
            if rv_ == "unread":
                res["post_unread"] = res.get("post_unread", 0) + 1
            elif isinstance(rv_, tuple):
                res["post_ret_checked"] = res.get("post_ret_checked", 0) + 1
                post_ret_vals.add(rv_[1])
                res["post_ret_values"] = len(post_ret_vals)
            elif rv_ is not None:
                res["statuses"]["post_refuted"] += 1
                res.setdefault("post_refuted_first", "seed %s: %s" % (seed, rv_))
        if o["status"] == "ret" and post and any(n_ != "ret" for n_, _c in post):
            # (integ4, post; rev5) the block's own postcondition, on the original: a return that breaks it refutes it
            pv_ = _post_check(post, sig, inp_o, o, orun._read_u32)
            if pv_ == "unread":
                res["post_unread"] = res.get("post_unread", 0) + 1
            elif pv_ == "zero":
                res["post_ret0"] = res.get("post_ret0", 0) + 1      # (returned 0: nothing stated)
            elif isinstance(pv_, tuple):
                # (rev5) a bound counts toward the distinct pairs only where the original's compares read its field
                # (variation the run's path never looked at is no evidence)
                ecx_ = inp_o["regs"].get("ecx", 0)
                read_ = {o_["src"][0] for ob_ in obs_run.values() for o_ in (ob_.get("ops") or ())
                         if o_.get("src") and isinstance(o_["src"][0], int)}
                offs_ = [x[1] for _n, c in post for x in c[1:3] if isinstance(x, tuple)]
                seen_ = any(((ecx_ + f_) & M32) in read_ for f_ in offs_)
                pair_ = tuple((n_, v_, b_ if seen_ or not offs_ else None) for n_, v_, b_ in pv_[1])
                post_held[0] = (seed, overlay, stack_patch, pair_, ecx_)
            else:
                res["statuses"]["post_refuted"] += 1
                res.setdefault("post_refuted_first", "seed %s: %s" % (seed, pv_))
        if not diffs and stack_patch and stack_patch.get(("unpinned",)):
            # (rev5, D153) an unpinned split that agreed: not evidence (the verdict becomes unsupported/split_unpinned)
            res["inputs_inconclusive"] += 1
            res["statuses"]["msplit_unpinned" if not NATIVE_MODE else "vsplit_unpinned"] += 1
            res.setdefault("split_unpinned_first", "%s" % (label or seed))     # (integ9: a regress case's seed)
            return None
        if o["status"] == "ret":
            # (integ5, D155c; rev5) the compared input's identity: what build() makes it from (its own seed, the overlay
            # and the stack patch). (integ6; rev5) Every run counts distinct inputs: one compared again (a post-phase
            # bound or a tie plant that redraws an overlay already compared, ...) is compared in full, and a difference
            # there fails as anywhere, but it is no new evidence: it counts as inputs_repeated, never toward --inputs
            # (nor the subcounts below). A shard merge counts the distinct inputs of all shards the same way
            key_ = hashlib.sha1(repr((_dseed(seed), sorted(map(repr, (overlay or {}).items())),
                                      sorted(map(repr, (stack_patch or {}).items())))).encode()).hexdigest()[:16]
            if key_ in compared_keys:
                res["inputs_repeated"] = res.get("inputs_repeated", 0) + 1
                last_repeat[0] = True
            else:
                compared_keys.add(key_)
                res["inputs_run"] += 1
        if o["status"] == "ret" and not last_repeat[0]:
            if label and str(label).endswith("+small"):
                # (rev5 re-review of D82) compared inputs whose loop counts small_retry planted, apart from the inputs
                # compared as drawn (inputs_small counts small-count attempts, not comparisons)
                res["inputs_compared_small"] = res.get("inputs_compared_small", 0) + 1
            if not diffs and r.get("nan_eq") and not r.get("nan_sign"):
                # (integ1, measure only) a passing input on which _feq took two different NaNs as equal (rev3's question:
                # how many proofs rest on NaN == NaN). Reported, never a verdict
                res["inputs_nan_eq"] = res.get("inputs_nan_eq", 0) + 1
            if orun.modelled:
                # (integ10, D181) calls of the original run by their documented behaviour (SNPRINTF_MODELS)
                res["modelled_calls"] = res.get("modelled_calls", 0) + orun.modelled
            if rrun.memfwd:
                # (integ1, rev4) an input compared only because ours's overlapping memcpy ran as the original's forward
                # copy: the host's memcpy is undefined there (a port hazard), so a proof shows how many it rests on
                res["inputs_memfwd"] = res.get("inputs_memfwd", 0) + 1
        else:
            res["inputs_faulted"] += 1    # compared up to the fault, but not counted as a passing input
        if diffs:
            res["inputs_failed"] += 1
            if len(res["mismatches"]) < max(5, MAX_FAIL if MAX_FAIL > 3 else 0):
                res["mismatches"].append({"input": label or seed, "diffs": diffs + diffs_note, "original_status": o["status"],
                                          "calls": len(o["calls"])})
        return new

    def out_of_time():
        el = clk() if "workclock" not in EQUIV_OFF else time.process_time() - t_start
        lm = 3
        if steps[0] >= LONG_STEPS and "longmore" not in EQUIV_OFF and res["inputs_run"] < 50 and \
                res["statuses"].get("ret", 0) >= 8 and res["statuses"].get("ret", 0) >= 4 * nrun_away():
            # (round 11, longmore) long but finite code (the original returns on four in five inputs at the long
            # budget: 2048 slots with two constructor calls each, 10,000 stub calls an input) gets up to 8x the time
            # budget while fewer than the 50 inputs promotion asks for have completed
            lm = 8
        if (el > time_budget * lm and steps[0] >= LONG_STEPS) or \
                (el > time_budget * (lm if steps[0] >= LONG_STEPS else 1) and res["inputs_run"] >= 8):
            res["time_budget_hit"] = True
            return True
        if "workclock" not in EQUIV_OFF and time.process_time() - t_start > WALL_CAP * time_budget * lm:
            # (the safety cap: a host far slower than the work clock assumes, or work the clock doesn't count)
            res["time_budget_hit"] = True
            res["time_cut_wall"] = True
            return True
        return False

    def _clk0():
        return clk() if "workclock" not in EQUIV_OFF else time.process_time()

    def time_frac():
        el = clk() if "workclock" not in EQUIV_OFF else time.process_time() - t_start
        return el / (time_budget * (3 if steps[0] >= LONG_STEPS else 1))

    def post_phase():
        """(integ4, post; rev5 (a)) Too few distinct checked nonzero returns: the inputs whose original returned nonzero
        again, each with the postcondition's field bounds (`*this+0xOFF`) redrawn (a planted word, the same on both
        sides; the rest of the input as it was, so the deciding compares read what they read), compared in full. The
        bound varies, so the checks are not copies of one; a value the original's path no longer allows ends it
        elsewhere (a zero return, nothing stated)."""
        offs = sorted({x[1] for _n, c in post for x in c[1:3] if isinstance(x, tuple)})
        if not offs:
            return
        base = list(post_true)
        k = 0
        while base and not out_of_time() and res["inputs_failed"] < MAX_FAIL and k < POST_PHASE_RUNS and \
                (res.get("post_checked", 0) < POST_MIN or len(post_pairs) < POST_PAIRS):
            seed0, ov0, sp0, _pair, ecx0 = base[k % len(base)]
            ov = dict(ov0 or {})
            for off in offs:
                h = mix(seed0, 0x9057, k, off)
                ov[("*", (ecx0 + off) & M32)] = struct.pack("<i", (h >> 8) % 64 if h & 3 else (h >> 8) % 1024)
            k += 1
            res["post_phase"] = res.get("post_phase", 0) + 1
            run_input(seed0, ov, sp0, label="%d+post" % seed0)

    # 1. random inputs; then more while coverage keeps growing
    rs = {"seed": 0, "stale": 0, "rinc": 0, "done": False}

    def sentinel_retry(seed, overlay, patch, n0):
        """(round 7) An input whose original ran away walking links (a list or tree over fuzzed pointers that
        never reach `&tree.nil`): run it again with the values the walk compared against planted in half
        of every data page. New edges, or None. Stops being tried when it doesn't help."""
        if sent_left[0] <= 0 or (sent_left[1] >= 4 and not sent_left[2]) or \
                (sent_left[1] >= 24 and sent_left[2] * 8 < sent_left[1]):
            return None
        sv = ()
        saved = stuck[n0:]
        new = None
        for _ in range(3):
            # (a run that then hangs in a walk toward another sentinel, a second tree, goes again with both)
            more = tuple(x for x in last_sentinels[0] if x not in sv)
            if not more or last_status[0] != "timeout" or sent_left[0] <= 0:
                break
            sv = (sv + more)[:6]
            sent_left[0] -= 1
            sent_left[1] += 1          # (each run counts: the 7 KB vertex emitters time out at full cost)
            pt = dict(patch or {})
            pt[("sentinel",)] = sv
            del stuck[n0:]             # (the plain run's stuck entry: repaired below if this doesn't help)
            t_ = _clk0()
            new = run_input(seed, overlay, pt, label="%d+nil" % seed)
            res["sentinel_runs"] = res.get("sentinel_runs", 0) + 1
            res["sentinel_time"] = round(res.get("sentinel_time", 0) + _clk0() - t_, 1)
            if new is not None:
                break
        if new is None:
            del stuck[n0:]
            stuck.extend(saved)     # (loop repair works from the plain run)
        if new is not None and not last_repeat[0]:
            sent_left[2] += 1
            res["inputs_sentinel"] = res.get("inputs_sentinel", 0) + 1     # (compared inputs with planted sentinels)
        return new

    def runaway():
        """The last input's original ran away: out of steps, or (round 10, smallpages) out of pages (a loop over a
        fuzzed count that writes as it goes, `do { top->tt = 0; top++; } while (--n)`)."""
        return last_status[0] == "timeout" or (last_status[0] == "fault:too_many_pages" and "smallpages" not in EQUIV_OFF)

    def nrun_away():
        return res["statuses"].get("timeout", 0) + \
            (res["statuses"].get("fault:too_many_pages", 0) if "smallpages" not in EQUIV_OFF else 0)

    def small_retry(seed, overlay0=None, patch0=None):
        """(round 9, smallcount) An input whose original ran away in loops whose counts known loads read: a
        discovery run of the original with small counts planted where those loads read, then the input again
        with those counts in its memory (both sides alike). New edges, or None."""
        # (stops when it costs a quarter of the time budget without getting an input through, a tenth of it
        # while fewer than 1 in 4 rounds do, or 35% of it in all: the directed inputs need their share)
        budget_ = time_budget * (3 if steps[0] >= LONG_STEPS else 1)
        if proof_draw[0] and small_left[2] and "proofsmall" not in EQUIV_OFF:
            # (integ2, D82) drawing past --inputs for a proof: the directed inputs have had their share, so small counts
            # stop only on their own rounds and when fewer than 1 in 20 rounds get an input through (the time shares
            # below would starve them: past 10,000 draws nothing of 0x002a2200 compared). Inputs only, compared as ever
            if not count_pcs or small_left[0] <= 0 or (small_left[1] >= 64 and small_left[2] * 20 < small_left[1]):
                return None
        elif not count_pcs or small_left[0] <= 0 or (not small_left[2] and small_left[4] > 0.25 * budget_) or \
                (small_left[1] >= 16 and small_left[2] * 4 < small_left[1] and small_left[4] > 0.1 * budget_) or \
                small_left[4] > 0.35 * budget_:
            return None
        plants = {}
        new = None
        t0_ = _clk0()
        try:
            return _small_rounds(seed, overlay0, patch0, plants)
        finally:
            small_left[4] += _clk0() - t0_

    def _small_rounds(seed, overlay0, patch0, plants):
        new = None
        # (round 10, tinycount: once counts of 0 or 1 got inputs through where 1-4 didn't, start with them)
        tiny = [small_left[3] >= 2 and "tinycount" not in EQUIV_OFF]
        diverged = [0]
        # (each round plants the counts of the loops the last one ran away in; 8 rounds until it got 2 inputs
        # through, then up to 64: 56 copy loops in a row)
        for _ in range(64 if small_left[2] >= 2 else 8):
            if small_left[0] <= 0 or out_of_time():
                break
            small_left[0] -= 1
            small_left[1] += 1
            inp_, inp_o_, mach_ = build(seed, _merge_ov(overlay0, _ov_plants(plants)), _pt_plants(patch0, plants))
            drun = Run(prog, oview, mach_, inp_o_, ours_image=(OURS, ours.image), sig=sig, max_steps=steps[0],
                       own_float_ret=own_float_o, coverage=True, helpers=helpers)
            drun.pointee_sizes = psizes or {}
            drun.convs = convs or {}
            drun.orig_entry = oview.entry
            drun.slot_arity = slot_arity
            drun.varargs = varargs
            drun.wild_check = True
            drun.count_pcs = set(count_pcs)
            drun.count_diffs = dict(count_diffs)
            drun.count_walks = dict(count_walks)
            drun.walk_heads = dict(walk_heads)
            drun.count_tiny = tiny[0]
            drun.loop_limits = loop_limits
            dst_ = drun.run(oview.entry)["status"]
            more_ = {k_: v_ for k_, v_ in drun.count_plants.items() if plants.get(k_) != v_}
            if not more_:
                break
            plants.update(more_)
            n0 = len(stuck)
            npc = len(count_pcs)
            new = run_input(seed, _merge_ov(overlay0, _ov_plants(plants)), _pt_plants(patch0, plants),
                            label="%d+small" % seed)
            res["inputs_small"] = res.get("inputs_small", 0) + 1
            if new is not None:
                small_left[2] += 1
                if tiny[0]:
                    small_left[3] += 1
                return new
            if not runaway():
                break
            if dst_ == "ret" and diverged[0] < 2 and "walkend" not in EQUIV_OFF:
                # (round 10) the discovery run returned, the input with its plants didn't: a planted word was read
                # before the plant too (fuzzed nodes alias: one node's link is another's key). Another discovery run
                # starts from the plants
                diverged[0] += 1
                del stuck[n0:]
                continue
            if len(count_pcs) == npc:
                # (another round only when this one learned the count of another loop; or, round 10, tinycount:
                # once, with counts of 0 or 1 everywhere, when the loop it still runs away in has a bound no load
                # feeds: `for i < n: for j = i; j < n` over the n points the counted loops collected)
                if tiny[0] or "tinycount" in EQUIV_OFF:
                    break
                tiny[0] = True
            del stuck[n0:]
        return None

    def probe_steps(seed0=0):
        """Re-run input 0 (round 11: the first that ran out of steps) with PROBE_STEPS. If its original returns,
        the code is long but finite: every later input gets twice the steps it took (at least LONG_STEPS) and
        3x the time budget."""
        old = steps[0]
        steps[0] = PROBE_STEPS
        run_input(seed0, label="%d+steps" % seed0)
        if last_status[0] == "ret":
            steps[0] = min(PROBE_STEPS, max(LONG_STEPS, 2 * last_steps[0]))
            res["long_steps"] = probed[0] = steps[0]
        else:
            steps[0] = old
            probed[0] = 0

    def activate_static(seed):
        """(round 14, staticcount) Start using the `sub; sar` element counts found in the code (see static_diffs)."""
        static_counts[0] = True
        count_diffs.update(static_diffs)
        count_pcs.update(static_diffs)
        res["static_counts"] = len(static_diffs)
        small_left[1] = small_left[2] = 0      # (a fresh account: the rounds so far knew none of these sites)
        small_left[4] = 0.0

    def random_phase(soft, until_run=None, nocap=False, stop_frac=None):
        """soft: hand over to the directed phase once half the time budget is gone and 50 inputs completed
        (with --inputs 3000 the random inputs alone would use all of it); the rest of the random inputs
        run after the directed ones."""
        while rs["seed"] < max_inputs and res["inputs_failed"] < MAX_FAIL and not out_of_time():
            seed = rs["seed"]
            if until_run is not None and res["inputs_run"] >= until_run:
                return
            if soft and res["inputs_run"] >= 50 and seed >= 256 and time_frac() > 0.5 and \
                    "soft" not in EQUIV_OFF:
                return
            if stop_frac is not None and seed >= 3000 and time_frac() > stop_frac:
                return      # (round 9, morein) past what --inputs 3000 runs: leave time for the directed inputs
            # (round 11, earlyret) inputs whose original returned at once (`if (start == 0) return`, 6 steps)
            # say nothing about how long the code runs: the step budget is decided at the 4th other input
            # (only while every input that ran out of steps did so in a loop over a constant count: an early return
            # next to runaway loops over fuzzed counts is a fuzzed input like any other)
            early = early_rets[0] if "earlyret" not in EQUIV_OFF and const_to[1] == const_to[0] else 0
            at_budget = budget_seed[0] is None and seed >= 4 and (seed - early >= 4 or seed >= 16)
            if at_budget:
                budget_seed[0] = seed
            all_out = at_budget and seed - early == 4 and res["statuses"].get("timeout") == 4
            if all_out and walk_to[0] >= 4 and "walknolong" not in EQUIV_OFF:
                # (round 11, walknolong) every one ran out of steps walking fuzzed links that never reach the walk's
                # sentinel: runaway walks (the walk sentinels end them), not long code. A million steps each would only
                # spend the time budget going round the same cycle
                all_out = False
                res["long_skipped"] = "walks"
            if all_out and steps[0] < LONG_STEPS and not res.get("huge_rep") \
                    and timeout_calls[0] < 500:
                # every input so far ran out of steps: long-running code (string building, big loops), not
                # fuzzed sizes (no rep string instruction with an absurd count) or a loop that runs until a
                # stubbed callee says stop (thousands of calls). Give the remaining inputs a much bigger budget (and 3x the time).
                steps[0] = LONG_STEPS
                res["long_steps"] = LONG_STEPS
                long_seed[0] = seed
                if early:
                    res["early_returns"] = early
            elif (all_out or (at_budget and "constloop" not in EQUIV_OFF and const_to[0] >= 3 and
                              const_to[1] == const_to[0])) and \
                    steps[0] < LONG_STEPS and probed[0] is None and "probe" not in EQUIV_OFF and not only_seeds:
                # (round 11, constloop: also when three of the first four ran out of steps, every one of them in a
                # loop over a constant count, and the fourth returned through a stub result that skips the loops)
                # (round 7) thousands of stub calls or a big rep: a fixed loop with many calls per round (100
                # objects x 66 calls) runs long but ends; a loop a stubbed callee keeps going never does.
                # One input (the pristine one) with a huge budget tells them apart
                s0_ = first_to[0] or 0
                skipped_ = bool(count_pcs and "smallcount" not in EQUIV_OFF and small_retry(s0_) is not None)
                if not skipped_ and static_diffs and not static_counts[0] and "smallcount" not in EQUIV_OFF:
                    # (round 14, staticcount) the sites the runaway loops pointed to got no input through (or there were
                    # none): the code's own element counts are the next thing to try, before the 8M-step probe
                    activate_static(seed)
                    skipped_ = small_retry(s0_) is not None
                if skipped_:
                    # (round 9) ... unless small counts at the loads that fed the runaway loops already got an input
                    # through: fuzzed counts, not long code (the 8M-step probe took 100 s of the 120 s budget)
                    probed[0] = 0
                    res["probe_skipped"] = True
                else:
                    probe_steps(s0_)
            if long_seed[0] is not None and seed == long_seed[0] + 4 and steps[0] >= LONG_STEPS and \
                    res["statuses"].get("timeout", 0) >= 6 and not probed[0]:
                steps[0] = max_steps          # the bigger budget didn't help: fuzzed loop bounds after all
                res.pop("long_steps", None)
            if not repair_on[0] and steps[0] < LONG_STEPS and budget_seed[0] is not None and \
                    (seed == budget_seed[0] or seed == budget_seed[0] + 4):
                # the step budget is settled (it isn't long-running code): repair the runaway inputs so far
                repair_on[0] = True
                for st_ in list(stuck):
                    if not out_of_time():
                        repair(st_)
            if seed >= n_target and not proof_draw[0]:
                if coverage_of(oview, edges)["complete"] or rs["stale"] >= 16:
                    break
            n0 = len(stuck)
            if only_seeds and seed not in only_seeds:      # (EQUIV_SEEDS=7913,9556: debugging one input)
                rs["seed"] += 1
                continue
            new = None
            tried_small = False
            nst_ = sum(res["statuses"].values())
            # (round 14, staticcount) the code's own element counts are known: inputs start with them small as soon as
            # two have run away, without waiting for the loop-repair bookkeeping
            if static_diffs and not static_counts[0] and nrun_away() >= 16 and res["inputs_run"] < 16:
                activate_static(seed)
            static_go = static_counts[0] and nrun_away() >= 2 and 2 * nrun_away() >= nst_ and seed % 4 != 3 and \
                "smallcount" not in EQUIV_OFF and (small_left[1] < 8 or small_left[2] * 4 >= small_left[1])
            if static_go or (count_pcs and repair_on[0] and small_left[2] >= 2 and small_left[2] * 2 >= small_left[1] and
                             "smallcount" not in EQUIV_OFF and
                             2 * nrun_away() >= nst_ and (seed % 4 or (seed % 8 and 10 * nrun_away() >= 9 * nst_))):
                # (round 9, smallcount) most inputs run away and small counts got some through: three in four
                # inputs start with their loop counts small (the fourth stays as drawn)
                n1 = len(stuck)
                new = small_retry(seed)
                tried_small = True
                if new is None:
                    del stuck[n1:]
            if new is None and not (tried_small and runaway()):
                new = run_input(seed)
            rs["seed"] += 1
            if new is None and runaway() and count_pcs and repair_on[0] and not tried_small and \
                    "smallcount" not in EQUIV_OFF:
                n1 = len(stuck)
                new = small_retry(seed)
                tried_small = True
                if new is None:
                    del stuck[n1:]          # (the plain run's stuck entry stays for the repair below)
                else:
                    # (the input as drawn ran away: it still counts toward the 32-inconclusive cap of the random
                    # phase, which hands the time to the directed inputs as before; else a function where half
                    # the inputs run away spent the whole budget on random ones)
                    rs["rinc"] += 1
            if new is None and last_sentinels[0] and last_status[0] == "timeout":
                new = sentinel_retry(seed, None, None, n0)
            if new is None:
                rs["rinc"] += 1          # (repair runs that time out don't count here)
                if repair_on[0] and len(stuck) > n0 and not (small_left[2] >= 2 and tried_small):
                    # (round 9: not after small counts got some inputs through and failed on this one)
                    repair(stuck[n0])
                if rs["rinc"] >= 32 and res["inputs_run"] >= 8 and until_run is None and not nocap:
                    res["inconclusive_cap_hit"] = True
                    break
                continue
            if res["statuses"].get("ret", 0) < 8 and res["inputs_faulted"] < 192 and not new:
                continue        # the original mostly faults (e.g. a divisor from memory): keep looking for inputs it completes
            rs["stale"] = 0 if new else rs["stale"] + 1
        rs["done"] = True

    # 3. directed inputs: for a branch side never taken, re-run the input that reached its comparison
    #    with the compared memory (or argument) patched to the value on the other side
    tried = set()
    dstate = {"budget": directed}
    refund = [0]
    word_left = [8192]         # (round 11, opwords) planted instruction-word runs left
    word_time = [0.0]          # (round 11) CPU seconds they took (at most 30% of the time budget)

    def directed_run(seed0, overlay, patch, label):
        """A directed input; one whose original runs away in a loop (a switch case's loop over a fuzzed
        count) is repaired like a random one (with its own budget)."""
        n0 = len(stuck)
        e0 = len(edges)
        new = run_input(seed0, overlay, patch, label=label)
        if new is None and runaway() and count_pcs and repair_on[0] and \
                "smallcount" not in EQUIV_OFF:
            # (round 9) a directed input that runs away behind the side it opened: small counts first
            n1 = len(stuck)
            new_ = small_retry(seed0, overlay, patch)
            if new_ is not None:
                return new_ or len(edges) > e0
            del stuck[n1:]
        if new is None and len(stuck) > n0 and repair_on[0] and "drepair" not in EQUIV_OFF and \
                directed_repair[0] > 0:
            left = repair_left[0]
            repair_left[0] = min(directed_repair[0], 8)
            repair(stuck[n0])
            directed_repair[0] -= min(directed_repair[0], 8) - repair_left[0]
            repair_left[0] = left
            if len(edges) > e0:
                return True
        return new

    jcur = {}           # compare -> its next observation to patch (breadth first)
    via_tries = Counter()   # (round 9) compare -> directed inputs steered through the compare that decided a constant
    via_found = set()       # (round 9) ... that found new edges that way

    via_mode = [False]

    def via_ok(j, ob):
        # (a few tries per compare and deciding compare, unless one of them helped: a constant a branch decided is
        # often a flag several conditions feed, and the budget is shared; a try that moves the decision to the
        # next condition, `edx == [g+4]` after `eax == [g]`, starts afresh)
        return via_mode[0] and (via_tries[_via_key(j, ob)] < 3 or j in via_found)
    active = set()      # compares being driven
    more = [False]      # some compare still has untried observations

    def directed_phase():
        progress = True
        via_mode[0] = False
        while dstate["budget"] > 0 and res["inputs_failed"] < MAX_FAIL and not out_of_time():
            if not (progress or more[0]):
                if via_mode[0] or "via" in EQUIV_OFF:
                    break
                # (round 9, via) the direct patches are used up: now through the compares that decided the
                # constants other compares test (a flag set on one side of a branch)
                via_mode[0] = True
            progress = False
            more[0] = False
            dead = infeasible_edges(oview)
            missing = {j for j in oview.jcc for t in (oview.insns[j].target, j + oview.insns[j].size)
                       if (j, t) not in edges and (j, t) not in dead} | \
                {j for j in oview.setcc for v in ("set0", "set1") if (j, v) not in edges and (j, v) not in dead}
            missing_now[0] = set(missing)
            table_cases = {}
            for j, tg in oview.tables.items():
                if "caseidx" not in EQUIV_OFF:
                    miss = [i for i in range(table_cases_n(oview, j)) if (j, ("idx", i)) not in edges and
                            (j, tg[i]) not in dead]
                else:
                    miss = [i for i, t in enumerate(tg) if (j, t) not in edges and (j, t) not in dead]
                if miss:
                    table_cases[j] = miss
                    missing.add(j)
            # string compares against literals: plant the literal in the buffer compared (fuzzed bytes never
            # spell "Millimeters"); planted runs queue the compares they reach next (chains of keywords)
            # (at most half the budget left per pass: the compares' own patches need their turn too, a chain
            # of keyword tests through a stubbed compare wrapper behind an inline name compare)
            str_cap = dstate["budget"] - max(8, dstate["budget"] // 2) if "strcap" not in EQUIV_OFF else -1 << 30
            while missing and str_queue and dstate["budget"] > max(0, str_cap) and res["inputs_failed"] < MAX_FAIL \
                    and not out_of_time():
                qi = 0
                if "strrr" not in EQUIV_OFF:
                    # (round 9, strrr) round robin over the buffers and literal sites queued: a second char loop's
                    # strings no longer wait behind 24 of the first one's
                    def skey(e_):
                        st_ = e_[1]["site"]
                        return ("alpha", st_[1]) if isinstance(st_, tuple) and st_ and st_[0] == "alpha" else st_
                    qi = min(range(min(len(str_queue), 256)), key=lambda i_: (str_popped[skey(str_queue[i_])], i_))
                    str_popped[skey(str_queue[qi])] += 1
                seed0, sob, ov0, sp0 = str_queue.pop(qi)
                if sob.get("psrc") is not None or sob.get("term") is not None:
                    sob = dict(sob, nstack=len(make_input(seed0, sig, globals_, min_words=own_words)["stack"]))
                for overlay, patch in _plants(sob, ov0, sp0):
                    key = (sob["site"], seed0, tuple(sorted(map(repr, overlay.items()))),
                           tuple(sorted(map(repr, patch.items()))))
                    if key in tried:
                        continue
                    tried.add(key)
                    dstate["budget"] -= 1
                    res["inputs_directed"] += 1
                    res["inputs_planted"] = res.get("inputs_planted", 0) + 1
                    if directed_run(seed0, overlay, patch, "%d+str" % seed0):
                        progress = True
                        if refund[0] < 3 * directed:
                            dstate["budget"] += 4
                            refund[0] += 4
            if missing and word_left[0] > 0 and "opwords" not in EQUIV_OFF:
                # (round 11, opwords) an interpreter loop over instruction words from fuzzed memory: random words
                # rarely get past the per-field checks (`op < 0x24`, `a < maxstacksize`, `b < sizek`) to the case
                # of each opcode. Plant runs of words made of field values the compares name
                models = _word_models(observations, wreads, oview.insns)
                if models:
                    import random
                    rnd = random.Random(mix(len(edges), word_left[0], 0x0B5))
                    miss_run = 0
                    for _ in range(min(word_left[0], 1024)):
                        if out_of_time() or res["inputs_failed"] >= MAX_FAIL or miss_run >= 256 or \
                                word_time[0] > 0.3 * time_budget:
                            break
                        t_w = _clk0()
                        model, bases_ = models[rnd.choice(sorted(models))]
                        seed0, ov0, sp0, ea1, ea2, keep_, bnd_ = rnd.choice(bases_)
                        stride = ea2 - ea1 if ea2 is not None and 0 < ea2 - ea1 <= 16 else 4
                        nw_ = rnd.randint(1, 8)
                        ov_ = _merge_ov(ov0, _word_plant(model, ea1, stride, nw_, rnd, keep_))
                        sp_ = dict(sp0 or {})
                        if rnd.random() < 0.5:
                            # (stub results that let the per-word checks pass: a checker callee returning 0 ends the
                            # loop at the first word in a zero-stub input)
                            sp_[("stubmode",)] = rnd.choice(("normal", "one"))
                        nst_ = len(make_input(seed0, sig, globals_, min_words=own_words)["stack"])
                        for src_, val_ in bnd_:
                            # (a loop bound in a stack argument below the words planted: raised to their number)
                            if _sx(val_) < nw_:
                                _int_plant_into(src_, nw_ + rnd.randint(0, 2), ov_, sp_, nst_)
                        sp0 = sp_
                        word_left[0] -= 1
                        res["inputs_directed"] += 1
                        res["inputs_words"] = res.get("inputs_words", 0) + 1
                        if directed_run(seed0, ov_, sp0, "%d+words" % seed0):
                            progress = True
                            miss_run = 0
                            word_left[0] += 4
                        else:
                            miss_run += 1
                        word_time[0] += _clk0() - t_w
            if not missing:
                # everything reached: spend what is left on sides that few inputs took (path diversity)
                rare = [j for j in oview.jcc for t in (oview.insns[j].target, j + oview.insns[j].size)
                        if hits[(j, t)] < RARE_HITS] + \
                       [j for j in oview.setcc for v in ("set0", "set1") if hits[(j, v)] < RARE_HITS]
                missing = set(rare)
            if "breadth" not in EQUIV_OFF and "active" not in EQUIV_OFF:
                # (a compare stays active until both its sides were taken RARE_HITS times, as when all its
                # observations were tried in one go: driving it on reaches the compares behind it)
                active.update(missing)
                missing = missing | active
            for j in sorted(missing):
                if j not in observations or dstate["budget"] <= 0 or out_of_time():
                    continue
                done = False
                obs_j = observations[j]
                if "breadth" not in EQUIV_OFF:
                    # one observation per compare per pass (breadth first, round robin over those with patches
                    # not tried yet): a compare that no patch flips (a value computed from several loads) no
                    # longer spends the whole budget on its six observations before the compares after it get
                    # a turn (a chain of 33 keyword tests)
                    n_ = len(obs_j)
                    c = jcur.get(j, 0)
                    pick = None
                    for step_ in range(n_):
                        idx = (c + step_) % n_
                        seed0, ob, ov0, sp0 = obs_j[idx]
                        if ob["mnemonic"] == "table":
                            ob = dict(ob, want_cases=table_cases.get(j, [])[:3])
                        if any((j, seed0, tuple(sorted(map(repr, ov_.items()))), tuple(sorted(map(repr, pt_.items()))))
                               not in tried for ov_, pt_ in
                               _patches(ob, ov0, sp0, len(make_input(seed0, sig, globals_, min_words=own_words)["stack"]),
                                        via=via_ok(j, ob))[:3]):
                            pick = idx
                            break
                    if pick is None:
                        continue
                    jcur[j] = pick + 1
                    obs_j = obs_j[pick:] + obs_j[:pick]     # (on to the next ones while they find edges)
                    more[0] = True
                breadth = "breadth" not in EQUIV_OFF
                for oi, (seed0, ob, ov0, sp0) in enumerate(obs_j):
                    found = False
                    if ob["mnemonic"] == "table":
                        ob = dict(ob, want_cases=table_cases.get(j, [])[:3])
                    # (round 9: through the compare that decided a constant too; loop repair doesn't, an inner loop
                    # over a constant bound must stay unpatchable there)
                    via_only = not _obs_steerable(ob, via=False)
                    for overlay, patch in _patches(ob, ov0, sp0, len(make_input(seed0, sig, globals_, min_words=own_words)["stack"]),
                                                   via=via_ok(j, ob))[:3]:
                        key = (j, seed0, tuple(sorted(map(repr, overlay.items()))), tuple(sorted(map(repr, patch.items()))))
                        if key in tried:
                            continue
                        tried.add(key)
                        dstate["budget"] -= 1
                        res["inputs_directed"] += 1
                        new = directed_run(seed0, overlay, patch, "%d+patch" % seed0)
                        if via_only:
                            via_tries[_via_key(j, ob)] += 1
                            if new:
                                via_found.add(j)
                        if new:
                            progress = True
                            found = True
                            if refund[0] < 3 * directed:
                                dstate["budget"] += 4         # still finding new edges: keep going (up to 4x the budget)
                                refund[0] += 4
                        if j in oview.tables:
                            sides = [(j, t) for t in set(oview.tables[j])]
                        elif oview.insns[j].kind == "jcc":
                            sides = [(j, oview.insns[j].target), (j, j + oview.insns[j].size)]
                        else:
                            sides = [(j, "set0"), (j, "set1")]
                        if j in oview.tables and "caseidx" not in EQUIV_OFF and \
                                any(hits[(j, ("idx", k_))] == 0 for k_ in table_cases.get(j, ())):
                            pass          # (round 15) a case index not reached yet
                        elif all(hits[e] >= RARE_HITS for e in sides):
                            done = True
                            active.discard(j)
                        if done or dstate["budget"] <= 0 or res["inputs_failed"] >= MAX_FAIL:
                            break
                    if done or dstate["budget"] <= 0 or res["inputs_failed"] >= MAX_FAIL:
                        break
                    if breadth:
                        jcur[j] = (pick + oi + 1) % max(1, len(observations[j]))
                        if not found:
                            break

    def tie_phase():
        # (round 12, ties) a compare of two inputs (`fabs(m[0][0]) > eps`, `cmp eax, [ebx+0xc]`) whose sides were
        # both taken: random values never tie, and `>` against `>=` differs only there. One input per compare
        # makes the two equal (where a transform maps the planted value onto the other exactly)
        n_t = 0
        for j in sorted(observations):
            if n_t >= TIE_INPUTS or out_of_time() or res["inputs_failed"] >= MAX_FAIL:
                break
            for seed0, ob, ov0, sp0 in observations[j]:
                pl = _tie_plants(ob, ov0, sp0, len(make_input(seed0, sig, globals_, min_words=own_words)["stack"]))
                if not pl:
                    continue
                overlay, patch = pl[0]
                key = (j, seed0, tuple(sorted(map(repr, overlay.items()))), tuple(sorted(map(repr, patch.items()))))
                if key in tried:
                    break
                tried.add(key)
                n_t += 1
                res["inputs_directed"] += 1
                res["inputs_tie"] = res.get("inputs_tie", 0) + 1
                directed_run(seed0, overlay, patch, "%d+tie" % seed0)
                break

    def objptr_phase():
        # (round 13, objptr) a pointer the code loads and reads a field through, where the words beside that field
        # read the same (a null-page pointer from a constructor stub's fill): one input per access points it at an
        # object whose words all differ, so reading the wrong field reads another value. An input choice, the same
        # on both sides; the plants of the input it came from stay (a chain of objects, OBJ_DEPTH deep)
        n_o = 0
        while objptr_queue and n_o < OBJ_INPUTS and not out_of_time() and res["inputs_failed"] < MAX_FAIL:
            seed0, pc, src, disp, ov0, sp0 = objptr_queue.pop(0)
            ov, pt = dict(ov0 or {}), dict(sp0 or {})
            depth = sum(1 for k_ in ov if k_[0] == "*" and isinstance(k_[1], int) and
                        OBJ_BASE <= k_[1] < OBJ_BASE + OBJ_SIZE * OBJ_DEPTH)
            if depth >= OBJ_DEPTH:
                continue
            obj = OBJ_BASE + OBJ_SIZE * depth
            if not _int_plant_into(src, obj, ov, pt, len(make_input(seed0, sig, globals_, min_words=own_words)["stack"])):
                continue
            ov[("*", obj)] = _obj_words(depth)
            key = ("obj", pc, seed0, tuple(sorted(map(repr, ov.items()))), tuple(sorted(map(repr, pt.items()))))
            if key in tried:
                continue
            tried.add(key)
            n_o += 1
            res["inputs_directed"] += 1
            res["inputs_objptr"] = res.get("inputs_objptr", 0) + 1
            directed_run(seed0, ov, pt, "%d+obj" % seed0)

    directed_repair = [64]
    random_phase(soft=True)
    directed_phase()
    if "ties" not in EQUIV_OFF and not out_of_time() and res["inputs_failed"] < MAX_FAIL:
        tie_phase()
    if "objptr" not in EQUIV_OFF and not out_of_time() and res["inputs_failed"] < MAX_FAIL:
        objptr_phase()
    if not rs["done"] and not out_of_time() and res["inputs_failed"] < MAX_FAIL:
        # (round 9, morein) with --inputs over 3000, the random inputs past 3000 stop at 80% of the time, so the
        # directed inputs after them still run (they ran out of time before: 12000 inputs covered less than 3000)
        random_phase(soft=False, stop_frac=0.8 if n_inputs > 3000 and "morein" not in EQUIV_OFF else None)
        directed_phase()        # (new observations from the later random inputs)
        if not rs["done"] and not out_of_time() and res["inputs_failed"] < MAX_FAIL and n_inputs > 3000:
            random_phase(soft=False)
            directed_phase()
    def strcase_phase():
        case_runs = 0
        while case_queue and case_runs < 16 and res["inputs_failed"] < MAX_FAIL and not out_of_time() and \
                "strcase" not in EQUIV_OFF:
            # (integ1, rev4, strcase) the second string of one of our strcmp-family calls, in the other ASCII case, written over
            # the first (in the memory epoch it was read in): the two differ only in case, so a case-blind compare in place of
            # the original's case-sensitive one (or the reverse) now differs. Not gated on missing coverage: every edge can be
            # covered and such a mutant still pass (rev4: _stricmp for strcmp in 0x000e1dd0)
            seed0, ep0, a0, s0, ov0, sp0 = case_queue.pop(0)
            ov = dict(ov0 or {})
            a_, rest = a0, s0.swapcase() + b"\0"
            while rest:
                take = min(len(rest), PAGE - (a_ & (PAGE - 1)))
                ov[(ep0, a_)] = rest[:take]
                a_, rest = a_ + take, rest[take:]
            key = (("strcase", a0), seed0, tuple(sorted(map(repr, ov.items()))), tuple(sorted(map(repr, (sp0 or {}).items()))))
            if key in tried:
                continue
            tried.add(key)
            case_runs += 1
            res["inputs_directed"] += 1
            res["inputs_strcase"] = res.get("inputs_strcase", 0) + 1
            directed_run(seed0, ov, sp0, "%d+case" % seed0)

    strcase_phase()
    if pre and NATIVE_MODE and not only_seeds and not out_of_time():
        pre_trap_check()
    if res.get("inconclusive_cap_hit") and 5 * rs["rinc"] <= res["inputs_run"] and rs["seed"] < max_inputs and \
            not out_of_time() and res["inputs_failed"] < MAX_FAIL and "rate" not in EQUIV_OFF:
        # the random phase stopped at 32 inconclusive inputs though most complete (a few fuzzed counts run
        # away): with the directed inputs done, the time left goes to more random ones, then directed again
        random_phase(soft=False, nocap=True)
        directed_phase()
    if res.get("inconclusive_cap_hit") and res["inputs_run"] < 50 and rs["seed"] < max_inputs and \
            not out_of_time() and res["inputs_failed"] < MAX_FAIL and "capfix" not in EQUIV_OFF:
        # the random phase stopped at 32 inconclusive inputs (fuzzed counts that run away) short of the 50
        # completed inputs `promotable` asks for: with the directed inputs done, spend the time left on more
        # random ones (each runaway is repaired, as before)
        random_phase(soft=False, until_run=50)
    if res.get("inconclusive_cap_hit") and rs["seed"] < max_inputs and not out_of_time() and \
            res["inputs_failed"] < MAX_FAIL and "covcap" not in EQUIV_OFF:
        cov_ = coverage_of(oview, edges)
        if cov_["edges_total"] and cov_["edges_covered"] < 0.75 * cov_["edges_total"]:
            # (round 8) the cap stopped the random inputs while branch coverage is under the promotion bar
            # (a polygon clipper whose re-entry arms need rare vertex patterns, 21% of its inputs running
            # away): the time left goes to more random inputs, then directed ones again
            res["covcap"] = True
            random_phase(soft=False, nocap=True)
            directed_phase()
    if n_inputs >= 3000 and res["inputs_run"] < n_target and not out_of_time() and res["inputs_failed"] < MAX_FAIL and \
            not only_seeds and "proofcap" not in EQUIV_OFF:
        # (integ1, D38/D62) a proof-sized run (--inputs 3000: promotions, `hash --proven`) goes on drawing until it has
        # COMPARED as many inputs as it asked for (inconclusive ones don't count), up to PROOF_DRAW_LIMIT drawn or the
        # time budget. The 32-inconclusive stop above is a speed heuristic, not a verdict: a proof that stopped there had
        # compared 56 of 3,000 (0x002ee9a0). More inputs only; nothing is compared more loosely
        res["proofcap"] = rs["seed"]
        max_inputs = max(max_inputs, PROOF_DRAW_LIMIT)
        proof_draw[0] = True
        if small_left[2] and "proofsmall" not in EQUIV_OFF:
            small_left[0] += 8 * PROOF_DRAW_CAP      # (integ2, D82) rounds for the small-count inputs of the draws
        if sent_left[2] and "proofwalk" not in EQUIV_OFF:
            # (integ2, D100) and for the walk-sentinel inputs (sentinel_retry: the values a runaway list or tree walk
            # compared against, `&tree.nil`, planted in the input's data pages so the walk ends): their 512 runs were
            # spent before the proof drew on (0x0024a280: 325 of 512 got through, then every draw ran away). They keep
            # going while they work (the success-ratio stops stay); inputs only, each compared in full
            sent_left[0] += 4 * PROOF_DRAW_CAP
        try:
            random_phase(soft=False, nocap=True, until_run=n_target)
            drawn_ = rs["seed"]
            run_ = res["inputs_run"]
            other_ = (res.get("inputs_inconclusive") or 0) - res["statuses"].get("timeout", 0)
            if run_ < n_target and drawn_ >= max_inputs and run_ > 0 and not out_of_time() and \
                    res["inputs_failed"] < MAX_FAIL and 4 * max(other_, 0) <= drawn_ - run_ and \
                    "proofdraw" not in EQUIV_OFF:
                # (integ2, D69) the inputs that did not compare are (three in four at least) ones that ran out of steps
                # (loops over fuzzed counts, runaway walks), not ones a rule set aside: drawing on at the rate observed
                # reaches the inputs a proof needs, up to PROOF_DRAW_CAP; every input is compared as before, and a proof
                # still needs --inputs COMPARED (tree_tu.run_shortfall). Each stage's limit is its shortfall over the
                # compare rate, a tenth over
                # (later draws compare at a lower rate than the first 10,000, whose directed and small-count inputs
                # compare more often: each stage re-estimates from the previous stage's own rate, until the cap or a
                # stage that compared nothing)
                res["proofdraw"] = {"at": drawn_, "compared": run_, "stages": []}
                rate_ = run_ / float(drawn_)
                while res["inputs_run"] < n_target and rs["seed"] < PROOF_DRAW_CAP and not out_of_time() and \
                        res["inputs_failed"] < MAX_FAIL and rate_ > 0:
                    d0_, r0_ = rs["seed"], res["inputs_run"]
                    lim_ = min(PROOF_DRAW_CAP, d0_ + max(500, int((n_target - r0_) * 1.1 / rate_) + 1))
                    max_inputs = lim_
                    random_phase(soft=False, nocap=True, until_run=n_target)
                    res["proofdraw"]["stages"].append([lim_, res["inputs_run"]])
                    if rs["seed"] <= d0_:
                        break
                    rate_ = (res["inputs_run"] - r0_) / float(rs["seed"] - d0_)
                res["proofdraw"]["limit"] = max_inputs
        finally:
            proof_draw[0] = False
        res["inputs_drawn"] = rs["seed"]
    if post and "postphase" not in EQUIV_OFF:
        post_phase()
    if post:
        res["post_pairs"] = len(post_pairs)
        if sh_n > 1:
            res["post_pair_list"] = sorted(repr(x) for x in post_pairs)   # (D155c) the merge counts distinct pairs
    if post_ret_vals:
        res["post_ret_values"] = len(post_ret_vals)
        if sh_n > 1:
            res["post_ret_value_list"] = sorted(repr(x) for x in post_ret_vals)     # (integ8, D165) distinct over shards
    res["coverage"] = coverage_of(oview, edges)
    if sh_n > 1:
        # (integ5, D155c) what a shard merge needs: which shard, and every edge it left uncovered (the merge's coverage is
        # that of the union of the shards' covered edges: an edge counts when any shard took it, never from the counts)
        res["shard"] = [sh_k, sh_n]
        res["coverage"] = coverage_of(oview, edges, full=True)
    res["compared_keys"] = sorted(compared_keys)        # (integ6; rev5) every run lists its distinct compared inputs
    res["work"] = WORK[0] - w_start                     # (workclock) units the loop spent
    res["input_digest"] = input_seq.hexdigest()[:12]
    res["workn"] = {k: WORKN[k] - wn_start[k] for k in WORKN}
    res["cpu"] = round(time.process_time() - t_start, 2)
    res["statuses"] = dict(res["statuses"])
    if res.get("unexplained"):
        res["unexplained"] = dict(res["unexplained"])     # (chk1) masks refused: the input was compared (and failed)
    if edges_any - edges:
        # (chk1, maskedges) the coverage inconclusive inputs alone would have added (diagnostic only)
        res["coverage_with_inconclusive"] = coverage_of(oview, edges | edges_any)["edges_covered"]
    if res["inputs_run"] == 0:
        res["unsupported"] = "no input ran to completion in the original (%s)" % res["statuses"]
    else:
        res["ok"] = res["inputs_failed"] == 0
    return res


# (round 8) CRT copy routines for which overlapping source and destination is undefined behaviour (C99 7.21.2-3,
# 7.24.4.2): name -> (character size, kind). memcpy is left out: in this XBE it is memmove's code.
UB_COPY = {"_strncat": (1, "ncat"), "_strcat": (1, "cat"), "_strncpy": (1, "ncpy"), "_strcpy": (1, "cpy"),
           "_wcsncpy": (2, "ncpy"), "_wcscpy": (2, "cpy"), "_wcsncat": (2, "ncat"), "_wcscat": (2, "cat")}


def _copy_overlap(kind, cs, args, byte, cap=1 << 16):
    """True when the input provably makes a CRT copy routine read source characters it also writes or reads as
    the destination string (undefined behaviour, so no real caller does it). `byte(a)` reads the input's
    memory. Only bytes the routine certainly touches count: a string whose terminator isn't found within
    `cap` characters is taken to be `cap` long, a subset of what the routine reads."""
    d, s_ = args[0], args[1]
    n = args[2] if kind in ("ncat", "ncpy") else None
    if n == 0:
        return False
    for p in (d, s_):
        if p < NULL_HI or STACK_LO <= p < STACK_HI or p + cap * cs + 8 > M32:
            return False         # (the stack isn't part of the input's memory model: no proof)

    def slen(p):
        for k in range(cap):
            if all(byte(p + k * cs + i) == 0 for i in range(cs)):
                return k, True
        return cap, False
    ls, s_found = slen(s_)
    if kind in ("ncat", "cat"):
        ld, d_found = slen(d)
        if not d_found:
            return False         # the scan for the end of the destination may never finish: nothing certain
    else:
        ld = 0
    k = ls if n is None else min(n, ls)
    rd = k + (1 if s_found and (n is None or n > ls) else 0)        # source characters read
    wr = k + 1 if kind in ("ncat", "cat", "cpy") else n             # characters written at d + ld
    if kind == "cpy" and not s_found:
        wr = k
    lo_s, hi_s = s_, s_ + rd * cs
    lo_d, hi_d = d, d + (ld + min(wr, cap)) * cs        # the destination string read, then the part written
    return rd > 0 and lo_s < hi_d and lo_d < hi_s


def _stub_float(mode, k):
    """The float every stub returns or fills in under a directed input's `stubfloats` patch (call k)."""
    if isinstance(mode, tuple):           # ("alt", v): +v and -v by turns
        return mode[1] if k % 2 == 0 else -mode[1]
    return mode


def _apply_xf(op, v):
    k = op[0]
    if k in ("add", "addp"):
        return (v + op[1]) & M32
    if k == "shr":
        return (v & M32) >> op[1]
    if k == "sar":
        return ((v - (1 << 32) if v & 0x80000000 else v) >> op[1]) & M32
    if k == "shl":
        return (v << op[1]) & M32
    if k == "and":
        return v & op[1]
    if k == "neg":
        return (-v) & M32
    if k == "not":
        return ~v & M32
    if k == "btab":
        return Program.get().read(op[1] + (v & M32), 1)[0] if (v & M32) < 0x10000 else 0
    if k == "mulhi":
        return ((_sx(v) * _sx(op[1])) >> 32) & M32
    if k == "sdiv":
        q = abs(_sx(v)) // abs(op[1]) if op[1] else 0
        return (q if (_sx(v) < 0) == (op[1] < 0) else -q) & M32
    if k == "udiv":
        return (v // op[1]) & M32 if op[1] else 0
    return v


def _sx(v):
    v &= M32
    return v - (1 << 32) if v & 0x80000000 else v


def _invert_fxf(fxf, want):
    """The loaded float that `fadd/fsub/fsubr/fmul [k]` and `fchs` (in order) turn into `want`."""
    w = want
    for m, c in reversed(fxf):
        if m == "fadd":
            w = w - c
        elif m == "fsub":
            w = w + c
        elif m == "fsubr":
            w = c - w
        elif m == "fmul":
            w = w / c
        elif m == "fchs":
            w = -w
        elif m == "fdiv" and c:
            w = w * c
        elif m == "fdivr" and w:
            w = c / w
        elif m == "fabs":
            if w < 0:
                return None
        else:
            return None
    return w if not (math.isnan(w) or math.isinf(w)) else None


TIE_INPUTS = 48             # (round 12, ties) at most this many tie inputs per function
# (round 13, objptr) objects with distinct words that directed inputs point loaded pointers at: OBJ_DEPTH of them,
# OBJ_SIZE bytes each, at the top of the heap (a chain of plants takes the next one)
OBJ_SIZE = 0x400
OBJ_DEPTH = 4
OBJ_BASE = HEAP + HEAP_SIZE - OBJ_SIZE * OBJ_DEPTH
OBJ_INPUTS = 24             # at most this many such inputs per function


def _obj_words(n):
    """(round 13, objptr) The content of the n-th planted object: every word different, and every byte of a
    word's low half (a field read at +1 or as a byte differs too). Small values (counts stay small): word i is
    0x101 * (i + 1) + 0x10000 * n, so `[p+0x18]` is 0x707, `[p+0x1c]` 0x808, the byte at +0x19 is 7."""
    return b"".join(struct.pack("<I", (0x101 * (i + 1) + 0x10000 * n) & M32) for i in range(OBJ_SIZE // 4))
VEXT_SHARED = 3             # (round 12, vext) implementations of a vtable slot that must share an extent


def _tie_plants(ob, overlay0, patch0, nstack):
    """(round 12, ties) Plants that make a compare's two input operands equal (none if a side isn't an input, or
    no planted value comes back as exactly the other side's)."""
    ops = ob.get("ops") or []
    out = []
    if len(ops) != 2 or not all(isinstance(o, dict) for o in ops):
        return out
    if ob["mnemonic"] == "fcmp":
        for x, y in ((ops[0], ops[1]), (ops[1], ops[0])):
            src, yv = x.get("src"), y.get("val")
            if not src or not isinstance(yv, float) or math.isnan(yv) or math.isinf(yv):
                continue
            fxf = tuple(x.get("fxf") or ())
            if not _fxf_exact_tie(fxf, yv, src):
                continue        # (the other side computed in 80 bits: no loaded value equals it exactly)
            pl = _float_plant(x, _invert_fxf(fxf, yv) if fxf else yv, overlay0, patch0, nstack)
            if pl is not None:
                out.append(pl)
    elif ob["mnemonic"] == "cmp":
        for x, y in ((ops[0], ops[1]), (ops[1], ops[0])):
            if not x.get("src") or not isinstance(y.get("val"), int) or x.get("xf") or x.get("val") == y.get("val"):
                continue
            if STACK_LO <= y["val"] < STACK_HI or OURS <= y["val"] < OURS + OURS_SIZE:
                continue        # (an address in one side's own frame or code: the other side's differs)
            ov, pt = dict(overlay0 or {}), dict(patch0 or {})
            if _int_plant_into(x["src"], y["val"], ov, pt, nstack):
                out.append((ov, pt))
    return out


def _fxf_exact_tie(fxf, want, src):
    """(round 12, ftie) Does the value _invert_fxf plants come back as exactly `want` through fxf (in the loaded
    word's precision, then as the x87 computes, in doubles here)?"""
    v = _invert_fxf(fxf, want) if fxf else want
    if v is None:
        return False
    if src[1] == 4:
        v = struct.unpack("<f", struct.pack("<f", v))[0] if abs(v) <= 3.4028234663852886e38 else None
        if v is None:
            return False
    w = v
    for m, c in fxf:
        if m == "fadd":
            w = w + c
        elif m == "fsub":
            w = w - c
        elif m == "fsubr":
            w = c - w
        elif m == "fmul":
            w = w * c
        elif m == "fchs":
            w = -w
        elif m == "fdiv" and c:
            w = w / c
        elif m == "fdivr" and w:
            w = c / w
        elif m == "fabs":
            w = abs(w)
        else:
            return False
    return w == want


def _invert_xf(xf, raw, want):
    """A loaded value that the transforms xf turn into `want` (bits xf drops are kept from raw)."""
    pres = [raw or 0]
    for op in xf:
        pres.append(_apply_xf(op, pres[-1]))
    w = want & M32
    for op, pre in zip(reversed(xf), reversed(pres[:-1])):
        k = op[0]
        if k == "add":
            w = (w - op[1]) & M32
        elif k == "addp":
            # an address computed from a pointer (`lea ecx, [ebx + 0xb4]`): a pointer that wraps around to
            # reach the wanted address (`this + 0xb4 == 0`) isn't a real input
            d = op[1] - (1 << 32) if op[1] & 0x80000000 else op[1]
            w0 = w - d
            if not 0 <= w0 <= M32:
                return None
            w = w0
        elif k in ("shr", "sar"):
            w = ((w << op[1]) | (pre & ((1 << op[1]) - 1))) & M32
        elif k == "shl":
            w = (w >> op[1]) | (pre & ~(M32 >> op[1]) & M32)
        elif k == "and":
            w = ((pre & ~op[1]) | (w & op[1])) & M32
        elif k == "neg":
            w = (-w) & M32
        elif k == "not":
            w = ~w & M32
        elif k == "mulhi" and op[1]:
            m_ = _sx(op[1])
            w = (-((-(_sx(w) << 32)) // m_)) & M32          # ceil(w * 2^32 / M)
        elif k in ("sdiv", "udiv"):
            w = (_sx(w) * op[1]) & M32
        elif k == "btab":
            tab = Program.get().read(op[1], 256)
            w = tab.index(w & 0xFF) if (w & 0xFF) in tab and w < 256 else pre
    return w


def _plants(sob, overlay0, patch0):
    """Inputs that write a compared literal over the other operand's buffer: the literal with its
    terminator (an exact match), and without it (a longer string that starts with it: prefix compares).
    A heap or global buffer is planted in the memory epoch it was read in (split per page); a stack buffer
    that a stub filled gets the literal as that stub's fill."""
    lit, buf, fills = sob["lit"], sob["buf"], sob["fills"]
    variants = [lit] + ([lit[:-1]] if lit.endswith(b"\0") and len(lit) > 2 else [])
    if "strcase" not in EQUIV_OFF and lit.swapcase() != lit:
        # (integ1, rev4, strcase) the literal in the other case: an input that matches only a case-blind compare
        # (a _stricmp source for the original's strcmp passed every input before)
        variants.append(lit.swapcase())
    out = []
    for v in variants:
        ov, pt = dict(overlay0 or {}), dict(patch0 or {})
        if sob.get("psrc") is not None and buf < NULL_HI:
            # (strnull) the buffer pointer is a null-page value the code loaded (an argv entry nobody
            # filled): point its source at an object-sized heap slot that holds the literal
            depth = sum(1 for k_ in ov if k_[0] == "*" and isinstance(k_[1], int) and
                        OBJ_BASE <= k_[1] < OBJ_BASE + OBJ_SIZE * OBJ_DEPTH)
            if depth >= OBJ_DEPTH:
                continue
            obj = OBJ_BASE + OBJ_SIZE * depth
            if not _int_plant_into(sob["psrc"], obj, ov, pt, sob.get("nstack", 16)):
                continue
            ov[("*", obj)] = v if v.endswith(b"\0") else v + b"~"
            out.append((ov, pt))
            continue
        if fills:
            ok = True
            for w in range(buf & ~3, buf + len(v), 4):
                lo, hi = max(buf, w), min(w + 4, buf + len(v))
                if w not in fills:
                    ok = False
                    break
                pt[("fill",) + tuple(fills[w]) + (lo - w, hi - lo)] = int.from_bytes(v[lo - buf:hi - buf], "little")
            if not ok:
                continue
            tm_ = sob.get("term")
            if tm_ is not None and v.endswith(b"\0"):
                # (x64t10, strterm) the index of the `buf[n] = 0` store that replaced a planted word: n put at the
                # literal's own terminator (store address + scale * (new n - n) = buf + len - 1)
                st_, src_, n_, sc_ = tm_
                d_ = buf + len(v) - 1 - st_
                if d_ % sc_ or not 0 <= n_ + d_ // sc_ < (1 << (8 * min(src_[1], 4))) or \
                        not _int_plant_into(src_, n_ + d_ // sc_, ov, pt, sob.get("nstack", 16)):
                    continue
        else:
            a, rest = buf, v
            while rest:
                take = min(len(rest), PAGE - (a & (PAGE - 1)))
                ov[(sob["epoch"], a)] = rest[:take]
                a, rest = a + take, rest[take:]
        out.append((ov, pt))
    return out


def _walk_side(ob):
    """(round 10, walkend) The operand of a runaway loop's compare that holds the sentinel a walk waits for: one side a
    pointer that stayed fixed over two rounds, the other a link loaded from memory that moved (`cmp eax, ecx` with
    ecx = &tree.nil); "zero" for `test r, r` on a loaded link that moved (a list ending at null). None otherwise."""
    nx = ob.get("next")
    o1 = ob.get("ops") or ()
    if nx is None or len(o1) != 2 or len(nx.get("ops") or ()) != 2:
        return None
    o2 = nx["ops"]
    if ob.get("mnemonic") == "test" and o1[1].get("same"):
        s1, s2 = o1[0].get("src"), o2[0].get("src")
        v1, v2 = o1[0].get("val"), o2[0].get("val")
        if s1 and s2 and isinstance(s1[0], int) and isinstance(s2[0], int) and not o1[0].get("xf") and \
                isinstance(v1, int) and (v1 != v2 or (s1[0] == s2[0] and "walkheads" not in EQUIV_OFF)) and \
                HEAP <= v1 < HEAP + HEAP_SIZE:
            return "zero"
        return None
    if ob.get("mnemonic") != "cmp":
        return None
    for k in (0, 1):
        v = o1[k].get("val")
        if v is None or o1[k].get("imm") is not None or not isinstance(v, int) or not (
                HEAP <= v < HEAP + HEAP_SIZE or STACK_LO <= v < STACK_HI or IMAGE_LO <= v < IMAGE_HI or
                # (round 11) a list head in an object a fuzzed null-ish pointer put in the zero page (`&heap->bins[i]`
                # with heap = 0): its links read 0 until planted
                (0 < v < NULL_HI and o1[k].get("src") is not None and "walkheads" not in EQUIV_OFF) or
                # (round 14, walkaddr) `&tree.nil` computed by `lea edx, [esi + 0x3c]` from a fuzzed owner pointer: an
                # address wherever the fuzzed pointer points (0x8236..., past the heap), still what the walk waits for
                (v > NULL_HI and o1[k].get("src") is not None and any(x[0] == "addp" for x in o1[k].get("xf") or ()) and
                 "walkaddr" not in EQUIV_OFF)):
            continue
        ln1, ln2 = o1[1 - k], o2[1 - k]
        if v == o2[k].get("val") and ln1.get("src") and isinstance(ln1["src"][0], int) and not ln1.get("xf") and \
                (ln1.get("val") != ln2.get("val") or (
                    # (round 11) a node linked to itself (`c->next == c`: in the null page every link is 0) moves no more
                    "walkheads" not in EQUIV_OFF and ln2.get("src") and ln1["src"][0] == ln2["src"][0] and
                    ln1.get("val") != v)):
            return k
    return None


def _walk_sentinels(obs_run, jcc_count):
    """Values a runaway loop's hottest compares held fixed while the other side moved (`cmp eax, edx` with
    edx = &tree.nil and eax the next link): what a list or tree walk is waiting for."""
    out = []
    for j, _ in jcc_count.most_common(16):
        ob = obs_run.get(j)
        if ob is None or ob.get("mnemonic") != "cmp" or ob.get("next") is None:
            continue
        o1, o2 = ob["ops"], ob["next"]["ops"]
        if len(o1) != 2 or len(o2) != 2:
            continue
        for k in (0, 1):
            v = o1[k].get("val")
            if v is None or o1[k].get("imm") is not None or not isinstance(v, int) or not (
                    HEAP <= v < HEAP + HEAP_SIZE or STACK_LO <= v < STACK_HI or IMAGE_LO <= v < IMAGE_HI):
                continue        # (a pointer: what a walk waits for is a node address, not a count)
            # (the other side moved, or is stuck on a node that links to itself: `[0] == 0` on the null page,
            # or a planted sentinel of another tree)
            if v == o2[k].get("val") and o1[1 - k].get("src") is not None and v not in out and \
                    o2[1 - k].get("val") != v:
                out.append(v)
    return tuple(out[:4])


def _int_plant_into(src, v, ov, pt, nstack):
    """(round 9) Make the integer input src = (where, size, epoch) hold v, in place in a directed input's overlay
    and patch. False if it can't be planted."""
    ea, size, epoch = src
    if isinstance(ea, tuple):
        if ea[0] in ("ret", "fill", "pfill"):
            pt[ea] = v & M32
            return True
        return False
    if ENTRY_ESP + 4 <= ea < ENTRY_ESP + 4 + 4 * nstack and size == 4 and (ea - ENTRY_ESP - 4) % 4 == 0:
        pt[(ea - ENTRY_ESP - 4) // 4] = v & M32
        return True
    if not (STACK_LO <= ea < STACK_HI) and not _reserved(ea) and _patchable(ea, False):
        ov[(epoch, ea)] = (v & ((1 << (8 * size)) - 1)).to_bytes(size, "little")
        return True
    return False


def _via_key(j, ob):
    """(round 9) A compare and the compares that decided the constants it tests."""
    return (j,) + tuple(o["via"].get("addr") for o in ob.get("ops") or () if o and isinstance(o.get("via"), dict))


def _obs_shape(ob):
    """(round 9) What a compare observation steers through, without the addresses: per operand the kind of
    source, its transforms and the compare a constant came from."""
    out = []
    for o in ob.get("ops") or ():
        if not o:
            out.append(None)
            continue
        src = o.get("src")
        kind = None if src is None else (src[0][0] if isinstance(src[0], tuple) else
                                         "stack" if STACK_LO <= src[0] < STACK_HI else "mem")
        via = o.get("via")
        out.append((kind, tuple(x[0] for x in (o.get("xf") or ())), tuple(x[0] for x in (o.get("fxf") or ())),
                    via.get("addr") if isinstance(via, dict) else None, o.get("eq") is not None))
    return tuple(out)


def _ov_plants(plants):
    """(round 10) The memory words of small-count plants (their stack-argument plants go in the patch)."""
    return {k: v for k, v in plants.items() if k[0] != "stack"}


def _pt_plants(patch0, plants):
    """(round 10) A patch with the stack-argument words of small-count plants."""
    st = {k[1]: v for k, v in plants.items() if k[0] == "stack"}
    if not st:
        return patch0
    out = dict(patch0 or {})
    out.update(st)
    return out


_FIELD_OPS = ("and", "shr", "sar", "add", "btab")


def _word_models(observations, wreads=None, insns=None):
    """(round 11, opwords) Words a loop decodes into fields (an interpreter's instruction words: `op = i & 0x3f;
    a = i >> 24; b = (i >> 15) & 0x1ff`, each field checked against limits before a switch on op): for each load
    whose word at least three compares test through different field extractions, {extraction: values worth
    planting} (the values each compare's other side gives: up to a small bound, around a constant, below a value
    read from memory; every case of a switch) and the inputs that reached those compares, with the address each
    word was read at (and the next round's, for the stride). {load pc: (fields, [(seed, overlay, patch, address,
    next address)])}."""
    by_pc = defaultdict(lambda: defaultdict(set))
    bases = defaultdict(list)
    reads = defaultdict(set)        # input -> (load pc, address, transforms, value) of the words its compares read
    for j, lst in observations.items():
        for seed0, ob, ov0, sp0 in lst:
            ops = ob.get("ops") or ()
            for k, o_ in enumerate(ops):
                src = o_.get("src")
                xf = tuple(o_.get("xf") or ())
                if src and isinstance(src[0], int) and src[1] == 4 and o_.get("pc") and isinstance(o_.get("val"), int):
                    reads[(seed0, repr(ov0), repr(sp0))].add((o_["pc"], src[0], xf, o_["val"]))
                if not src or not isinstance(src[0], int) or src[1] != 4 or not o_.get("pc") or not xf or \
                        not all(x[0] in _FIELD_OPS for x in xf) or not any(x[0] in ("and", "shr", "sar") for x in xf):
                    continue
                cands = by_pc[o_["pc"]][xf]
                other = ops[1 - k] if len(ops) == 2 else None
                if ob.get("mnemonic") == "table":
                    cands.update(range(len(ob.get("cases") or ())))
                elif other is not None and other.get("same"):
                    pass
                elif other is not None and other.get("imm") is not None:
                    c = other["imm"] & M32
                    if _sx(c) <= 64:
                        cands.update(range(0, max(0, _sx(c)) + 2))
                    else:
                        cands.update({(c - 1) & M32, c, (c + 1) & M32})
                elif other is not None and isinstance(other.get("val"), int):
                    v = other["val"] & M32
                    cands.update({0, 1, (v - 1) & M32 if v else 0, v})
                cands.update((0, 1, 2, 3))
                nx = (ob.get("next") or {}).get("ops") or ()
                ea2 = nx[k]["src"][0] if k < len(nx) and nx[k].get("src") and isinstance(nx[k]["src"][0], int) and \
                    nx[k].get("pc") == o_["pc"] else None
                if len(bases[o_["pc"]]) < 256:
                    bases[o_["pc"]].append((seed0, ov0, sp0, src[0], ea2))
    out = {}
    for pc, f in by_pc.items():
        # (a decoded instruction stream: a switch on one field or four fields, of a word read from an array by index,
        # `mov eax, [edx + eax*4]`. Not a flags word tested with three masks)
        tabled = any(x[-1][0] == "btab" for x in f) or len(f) >= 4
        li = (insns or {}).get(pc)
        stepped = li is not None and li.mem is not None and li.mem[2] is not None and li.mem[3] == 4
        if len(f) < 3 or not bases[pc] or not tabled or not stepped:
            continue
        bl = []
        # every completed input whose compares read words at this load is a base (diverse stub results, sizes and
        # limits), not just the few kept per compare; the first word it read there starts the run
        for (seed0, _, _), (wr_, wb_, ov0, sp0) in sorted((wreads or {}).items(), key=lambda kv: kv[0][0]):
            at = sorted(a for p_, a, _, _ in wr_ if p_ == pc)
            if at and len(bl) < 512:
                # (a word of the run that another load's compare read in the same input, `code[sizecode - 1] & 0x3f
                # == RETURN` before the loop, keeps the field value that compare saw: the input got past it)
                keep = sorted((a, x, v) for p_, a, x, v in wr_ if p_ != pc)
                bl.append((seed0, ov0, sp0, at[0], at[1] if len(at) > 1 else None, keep, wb_))
        if not bl:
            bl = [b + ((), ()) for b in bases[pc]]
        out[pc] = (dict(f), bl)
    return out


def _word_plant(fields, base, stride, n, rnd, keep=()):
    """(round 11, opwords) n words from `base` on, each made of a random choice of field values (every memory
    epoch alike: the loop re-reads its words after each call). keep: (address, transforms, value) that other
    compares need to keep seeing."""
    ov = {}
    items = sorted(fields.items(), key=lambda f: repr(f[0]))
    for k in range(n):
        raw = rnd.getrandbits(32) if rnd.random() < 0.5 else 0
        order = items[:]
        rnd.shuffle(order)
        if rnd.random() < 0.5:
            order.sort(key=lambda f: len(f[1]))      # (the field with most values, the opcode, last: it stays)
        for xf, cands in order:
            if rnd.random() < 0.25:
                continue
            want = rnd.choice(sorted(cands))
            r2 = _invert_xf(xf, raw, want)
            if r2 is None:
                continue
            v = r2
            for op in xf:
                v = _apply_xf(op, v)
            if v == want & M32:
                raw = r2 & M32
        a = (base + stride * k) & M32
        for a_, xf, val in keep:
            if a_ == a:
                r2 = _invert_xf(xf, raw, val)
                raw = r2 & M32 if r2 is not None else raw
        ov[("*", a)] = struct.pack("<I", raw)
    return ov


def _merge_ov(a, b):
    """Two directed overlays, the second one's words winning."""
    out = dict(a or {})
    out.update(b or {})
    return out


def _char_adjust(xf):
    """(round 9) The constant a loaded char's transforms add (only adds and byte masks), or None."""
    adj = 0
    for op in xf or ():
        if op[0] == "add":
            adj += op[1]
        elif op[0] == "and" and op[1] in (0xFF, 0xFFFF):
            continue
        else:
            return None
    return adj & M32


def _obs_steerable(ob, via=True):
    """(round 9) Does a compare observation have an operand with an input source (not code, not a constant)?"""
    for o in ob.get("ops") or ():
        src = o.get("src") if o else None
        if src is None:
            if via and o and o.get("via") is not None:
                return True
            continue
        if not isinstance(src[0], int) or (_patchable(src[0], o.get("abs", True)) and not _reserved(src[0])):
            return True
    return False


def _patchable(ea, absolute=True):
    """May a directed input change this memory? Never code (a switch's byte table: ours has its own), nor
    a float constant read at a fixed address in read-only data (ours may load the same value from its own
    constant, or as fld1/fldz). Data reached through a pointer is fine, except (integ9, rooverlay; Wine mode, as
    rowrite) the original's .rdata reached through a fuzzed pointer: an input that rewrites it rewrites the original's
    string literals (0x000b0a50: `walk->count` patched through b into "YAxis"/"XAxis", which the original's strcmp then
    reads where ours reads its own copies); no real input writes a literal."""
    prog = Program.get()
    if absolute and IMAGE_LO <= ea < IMAGE_HI and getattr(prog, "ours_data", None) is not None and \
            "ourglobal" not in EQUIV_OFF and not any(g <= ea < g + 0x100 for g in prog.ours_data):
        return False
    if NATIVE_MODE and "rooverlay" not in EQUIV_OFF and IMAGE_LO <= ea < IMAGE_HI and \
            any(lo_ <= ea < hi_ for lo_, hi_ in prog.rdata_ranges()):
        return False
    return not prog.is_code(ea) and not (absolute and prog.section_name(ea) == ".rdata")


def _float_plant(x, fv, overlay0, patch0, nstack):
    """(round 9) The input that makes the float source of x hold fv: a stub's float result, a word a stub
    filled, or a float in memory or a stack argument (through a masked integer copy, ixf). None if there
    is no such input."""
    src = x["src"]
    if isinstance(src[0], tuple) and src[0][0] == "fret":
        patch = dict(patch0 or {})
        patch[src[0]] = fv
        return dict(overlay0 or {}), patch
    if not abs(fv) <= 3.4028234663852886e38 and src[1] != 8:
        return None             # (no 4-byte form)
    if isinstance(src[0], tuple) and src[0][0] == "fill":
        patch = dict(patch0 or {})
        patch[src[0]] = f32bits(fv)
        return dict(overlay0 or {}), patch
    ea_ = src[0]
    if not isinstance(ea_, int) or src[1] not in (4, 8) or not _patchable(ea_, x.get("abs", True)):
        return None
    bits = f32bits(fv) if src[1] == 4 else None
    if x.get("ixf") and bits is not None:
        bits = _invert_xf(x["ixf"], x.get("raw"), bits)     # (`and eax, 0x7fffffff`: fabs)
        if bits is None:
            return None
    ov = dict(overlay0 or {})
    if STACK_LO <= ea_ < STACK_HI:
        if not (ENTRY_ESP + 4 <= ea_ < ENTRY_ESP + 4 + 4 * nstack and src[1] == 4):
            return None
        patch = dict(patch0 or {})
        patch[(ea_ - ENTRY_ESP - 4) // 4] = bits
        return ov, patch
    ov[(src[2], ea_)] = struct.pack("<I", bits) if bits is not None else struct.pack("<d", fv)
    return ov, dict(patch0 or {})


_SX_NOPS = ("nop", "lea", "mov")
_SX_R8 = {"eax": "al", "ebx": "bl", "ecx": "cl", "edx": "dl"}


def _stubexit_sites(view, prog):
    """(integ4, stubexit; rev5-approved design) The original's loop conditions that are a stubbed callee's result:
    `call f; [add esp, n;] [mov r, eax;] test al, al | test eax, eax | cmp eax|al, imm; je|jne` where the jcc ends a
    loop (a back edge, a jump past a loop's end from inside it) or guards one (a jump past the loop that falls into
    its head). Nothing between the call and the jcc writes memory or calls. {call address: site}; a site says which
    callee (its group), the jcc, the compare (kind, width, imm) and whether the loop ends when ZF is set."""
    back = [(a, i.target) for a, i in view.insns.items() if i.kind in ("jcc", "jmp") and
            i.target is not None and i.target <= a and view.internal_target(i.target)]
    out = {}
    for ca, ci in view.insns.items():
        if ci.kind != "call" or ci.target is None or not view.in_body(ca):
            continue
        t = ci.target
        try:
            if prog.returns_this(t) or prog.noreturn(t):
                continue
        except Exception:   # noqa: BLE001 - an unreadable callee: not a site
            continue
        held = {"eax": 32, "al": 8}         # registers holding the result -> the bits they hold
        a = ca + ci.size
        cmp_ = None
        ok = True
        for _ in range(6):
            i = view.insns.get(a)
            if i is None:
                ok = False
                break
            mn, ops = i.mnemonic, i.ops
            if i.kind == "jcc":
                break
            if i.kind != "other" or cmp_ is not None:
                ok = False
                break
            if mn == "add" and ops and ops[0] == ("reg", "esp") and len(ops) == 2 and ops[1][0] == "imm":
                a += i.size
                continue
            if mn in ("mov", "movzx") and len(ops) == 2 and ops[0][0] == "reg" and ops[1][0] == "reg" and \
                    ops[1][1] in held:
                w_ = held[ops[1][1]]
                held[ops[0][1]] = w_
                if w_ == 32 and ops[0][1] in _SX_R8:
                    held[_SX_R8[ops[0][1]]] = 8
                a += i.size
                continue
            if mn == "test" and len(ops) == 2 and ops[0] == ops[1] and ops[0][0] == "reg" and ops[0][1] in held:
                cmp_ = ("test", 8 if ops[0][1] in ("al", "bl", "cl", "dl") or held[ops[0][1]] == 8 else 32, 0)
                a += i.size
                continue
            if mn == "cmp" and len(ops) == 2 and ops[0][0] == "reg" and ops[0][1] in held and ops[1][0] == "imm":
                w_ = 8 if ops[0][1] in ("al", "bl", "cl", "dl") or held[ops[0][1]] == 8 else 32
                cmp_ = ("cmp", w_, ops[1][1] & (0xFF if w_ == 8 else M32))
                a += i.size
                continue
            ok = False
            break
        if not ok or cmp_ is None:
            continue
        j = a
        ji = view.insns.get(j)
        if ji is None or ji.kind != "jcc" or ji.target is None or ji.mnemonic not in ("je", "jne", "jz", "jnz"):
            continue
        taken_zf = ji.mnemonic in ("je", "jz")
        nxt = j + ji.size
        exit_taken = None
        loop = None
        if ji.target <= j and view.internal_target(ji.target):
            exit_taken = False          # a back edge: taken continues the loop
            loop = (ji.target, j)
        else:
            for b, lo in back:
                if lo <= j < b < ji.target:
                    exit_taken = True    # a jump past the loop's end from inside it
                    loop = (lo, b)
                    break
            if exit_taken is None:
                for b, lo in back:
                    if j < lo < b < ji.target:
                        # a guard: falls into the loop's head (through padding only) and jumps past its end
                        x, pad = nxt, True
                        while x < lo:
                            px = view.insns.get(x)
                            if px is None or px.kind != "other" or px.mnemonic not in _SX_NOPS or \
                                    (px.mnemonic != "nop" and not (len(px.ops) == 2 and (
                                        px.ops[0] == px.ops[1] or (px.ops[1][0] == "mem" and px.ops[1][1][1] ==
                                                                   px.ops[0][1] and px.ops[1][1][2] is None and
                                                                   not px.ops[1][1][4])))):
                                pad = False
                                break
                            x += px.size
                        if pad and x == lo:
                            exit_taken = True
                            loop = (lo, b)
                            break
        if exit_taken is None:
            continue
        lo_, b_ = loop
        # (a loop nothing else leaves: no jcc out of it, no ret in it, `do { ... } while (1)` behind a guard)
        sealed = not any(x_.kind == "ret" or (x_.kind == "jcc" and (x_.target is None or a_ == b_ or
                                                                   not lo_ <= x_.target <= b_)) or
                         (x_.kind == "jmp" and (x_.target is None or not lo_ <= x_.target <= b_)) or
                         # (rev5) a call that may leave without returning (longjmp, a throw, an exit-like callee) is a
                         # way out too: an indirect call (unknown) or a noreturn callee
                         (x_.kind == "call" and (x_.target is None or _sx_noreturn(prog, x_.target)))
                         for a_, x_ in view.insns.items() if lo_ <= a_ <= b_)
        out[ca] = {"group": t, "jcc": j, "kind": cmp_[0], "width": cmp_[1], "imm": cmp_[2],
                   "zf_exit": taken_zf == exit_taken, "loop": loop, "guard": j < lo_, "sealed": sealed}
    return out


def _sx_noreturn(prog, t):
    try:
        return bool(prog.noreturn(t))
    except Exception:   # noqa: BLE001 - unreadable: assume it may not return
        return True


def _stubexit_n(seed, group, episode, cap):
    """(integ4, stubexit) the rounds a loop's condition stub keeps it going before it ends it: 0..3 three times in four,
    else log-uniform up to the cap (64, lower when that many rounds would not fit the step budget). Drawn from the
    input's seed: one value, both sides."""
    h = mix(seed, 0x5E17, group, episode)
    if h % 4 != 3:
        n = (h >> 2) % 4
    else:
        n = 3 + (1 << ((h >> 4) % 7))
    return min(n, cap)


def _stubexit_value(site, cont, seed, k):
    """(integ4, stubexit) the result the k-th call returns at a loop-condition site: one that continues the loop
    (cont) or ends it. `test al` ends with a zero low byte (eax 0, or other bits set) and continues with a nonzero
    low byte; `test eax` continues with
    any nonzero eax, 0x100 among them (a side that tests only al would end there); `cmp r, imm` ends with imm
    (zero-extended) and continues with another value."""
    h = mix(seed, 0x5E18, k)
    w, imm = site["width"], site["imm"]
    if site["kind"] == "test":
        nz = (1, 0xFF, (h >> 8) & 0xFF | 1)[h % 3] if w == 8 else (1, 0x100, 0x80000000, (h >> 8) & M32 or 1)[h % 4]
        # (`test al` ends on a zero low byte whatever the rest holds: a bool callee's `mov al, 0` leaves eax's upper
        # bytes as they were, so a side that tests the whole eax goes on)
        zero = (0, 0xFFFFFF00, (h >> 8) & 0xFFFFFF00)[(h >> 2) % 3] if w == 8 else 0
        return (zero if not cont else nz) if site["zf_exit"] else (nz if not cont else zero)
    other = (imm ^ 1) & (0xFF if w == 8 else M32)
    hit = imm
    return (hit if not cont else other) if site["zf_exit"] else (other if not cont else hit)


def _patches_fcmp_r8(ob, overlay0, patch0, nstack):
    """Round 8's float-compare patches (EQUIV_OFF=fprov)."""
    ops = ob["ops"]
    out = []
    # a float comparison: move one side to just above, equal to, or just below the other
    for x, y in ((ops[0], ops[1]), (ops[1], ops[0])):
        if x.get("src") and y.get("val") is not None and isinstance(x["src"][0], tuple) \
                and x["src"][0][0] == "fill":
            # a float word a stub filled (round 7)
            yv = y["val"]
            if math.isnan(yv) or math.isinf(yv):
                continue
            d = max(1.0, abs(yv) * 0.5)
            for fv in ((yv + d, yv, yv - d) if y.get("src") else (yv + d, yv - d)):
                if not abs(fv) <= 3.4028234663852886e38:
                    continue
                patch = dict(patch0 or {})
                patch[x["src"][0]] = f32bits(fv)
                out.append((dict(overlay0 or {}), patch))
            continue
        if x.get("src") and y.get("val") is not None and isinstance(x["src"][0], tuple) \
                and x["src"][0][0] == "fret":
            yv = y["val"]
            if math.isnan(yv) or math.isinf(yv):
                continue
            d = max(1.0, abs(yv) * 0.5)
            # (exactly equal only to a plain loaded value: against a computed one, a tie depends on
            # the x87 precision each side computes it in)
            for fv in ((yv + d, yv, yv - d) if y.get("src") else (yv + d, yv - d)):
                patch = dict(patch0 or {})
                patch[x["src"][0]] = fv
                out.append((dict(overlay0 or {}), patch))
            continue
        if x.get("src") and y.get("val") is not None and isinstance(ea_ := x["src"][0], int) \
                and x["src"][1] in (4, 8) and _patchable(ea_, x.get("abs", True)):
            yv = y["val"]
            if math.isnan(yv) or math.isinf(yv):
                continue
            d = max(1.0, abs(yv) * 0.5)
            # (exactly equal only to a plain loaded value: against a computed one, a tie depends on
            # the x87 precision each side computes it in)
            for fv in ((yv + d, yv, yv - d) if y.get("src") and not x.get("fxf") else (yv + d, yv - d)):
                if x.get("fxf"):
                    fv = _invert_fxf(x["fxf"], fv)
                    if fv is None:
                        continue
                if x["src"][1] == 4 and not abs(fv) <= 3.4028234663852886e38:
                    continue    # (round 7: a value past float range has no 4-byte form: skip, don't crash)
                bits = f32bits(fv) if x["src"][1] == 4 else None
                if x.get("ixf") and bits is not None:
                    bits = _invert_xf(x["ixf"], x.get("raw"), bits)     # (`and eax, 0x7fffffff`: fabs)
                    if bits is None:
                        continue
                ov = dict(overlay0 or {})
                if STACK_LO <= ea_ < STACK_HI:
                    if not (ENTRY_ESP + 4 <= ea_ < ENTRY_ESP + 4 + 4 * nstack and x["src"][1] == 4):
                        continue
                    patch = dict(patch0 or {})
                    patch[(ea_ - ENTRY_ESP - 4) // 4] = bits
                    out.append((ov, patch))
                    continue
                ov[(x["src"][2], ea_)] = struct.pack("<I", bits) if bits is not None else struct.pack("<d", fv)
                out.append((ov, dict(patch0 or {})))
    if not out and any(o.get("src") is None for o in ops):
        # a value computed from stub results (sqrt of a difference of two stub-filled vectors, a scaled
        # and clamped result): no single word to invert. Make every stub float alike instead: all 0
        # (equal vectors: distance 0), +1/-1 by call (opposite vectors: a negative dot product), all large
        for fv in (0.0, ("alt", 1.0), 1000.0, 1.0):
            patch = dict(patch0 or {})
            patch[("stubfloats",)] = fv
            out.append((dict(overlay0 or {}), patch))
    return out[:6]


def _patches(ob, overlay0, patch0, nstack, depth=0, via=False):
    """Memory/argument patches that would send a comparison the other way (input-to-state).

    With a second observation of the same comparison (a loop's next iteration), the operand that moved
    gives the loop's step, and the other one is patched to end the loop after one or two iterations."""
    ops = ob["ops"]
    out = []
    nxt = ob.get("next")

    def wants(other_val, size):
        m = (1 << (8 * size)) - 1
        return [other_val & m, (other_val + 1) & m, (other_val - 1) & m]

    targets = []
    if ob["mnemonic"] == "fcmp":
        if "fprov" in EQUIV_OFF:
            return _patches_fcmp_r8(ob, overlay0, patch0, nstack)
        # a float comparison: move one side to just above, equal to, or just below the other
        for x, y in ((ops[0], ops[1]), (ops[1], ops[0])):
            src = x.get("src")
            yv = y.get("val")
            if not src or yv is None or math.isnan(yv) or math.isinf(yv):
                continue
            fxf = tuple(x.get("fxf") or ())
            d = max(1.0, abs(yv) * 0.5)
            # (exactly equal only to a plain loaded value: against a computed one, a tie depends on the x87
            # precision each side computes it in)
            tie = bool(y.get("src")) and not fxf
            if not tie and fxf and y.get("src") and "ftie" not in EQUIV_OFF and _fxf_exact_tie(fxf, yv, src):
                # (round 12, ftie) a transformed load against another input (`fabs(m[0][0]) > eps`): a tie when the
                # transform maps the planted value onto the other one exactly (fabs, fchs, or checked forward)
                tie = True
            fvs = [yv + d, yv, yv - d] if tie else [yv + d, yv - d]
            if yv:
                # (round 9) |x - c| < eps against a small eps: +-1 lands on the far side both times; halfway and
                # one and a half times the other value don't (first when a fabs makes negatives unreachable)
                sc = [yv * 0.5, yv * 1.5]
                fvs = (sc + fvs) if any(t[0] == "fabs" for t in fxf) else (fvs + sc)
            for fv in fvs:
                bv = _invert_fxf(fxf, fv) if fxf else fv
                if bv is None:
                    continue
                pl = _float_plant(x, bv, overlay0, patch0, nstack)
                if pl is not None:
                    out.append(pl)
        if not out and any(o.get("src") is None for o in ops):
            # a value computed from stub results (sqrt of a difference of two stub-filled vectors, a scaled
            # and clamped result): no single word to invert. Make every stub float alike instead: all 0
            # (equal vectors: distance 0), +1/-1 by call (opposite vectors: a negative dot product), all large
            for fv in (0.0, ("alt", 1.0), 1000.0, 1.0):
                patch = dict(patch0 or {})
                patch[("stubfloats",)] = fv
                out.append((dict(overlay0 or {}), patch))
            fl = ob.get("floads")
            if fl:
                # (round 9, memfloats) ... or computed from floats in memory (`|sqrt(x*x + y*y + z*z) - 1| < eps`
                # on a matrix's rows): plant them all alike, as an identity matrix (1 every fifth word from the
                # lowest of a cluster: unit, orthogonal rows), all 1 and all 0
                mem = []
                for mode in ("ident", 1.0, 0.0):
                    ov = dict(overlay0 or {})
                    base = None
                    for ep, ea, sz in sorted(fl, key=lambda x: x[1]):
                        if base is None or ea - base >= 0x40:
                            base = ea
                        v = (1.0 if (ea - base) // 4 % 5 == 0 else 0.0) if mode == "ident" else mode
                        ov[(ep, ea)] = struct.pack("<f" if sz == 4 else "<d", v)
                    mem.append((ov, dict(patch0 or {})))
                out = out + mem if ob.get("stubs") else mem
        return out[:6]
    if ob["mnemonic"] == "table":
        a = ob["ops"][0]
        if a["src"]:
            want = ob.get("want_cases") or range(len(ob["cases"]))
            targets.append((a, list(want)))
    elif ob["mnemonic"] == "test":
        a = ops[0]
        b = ops[1] if len(ops) > 1 else ops[0]
        if a["src"] and (b["src"] == a["src"] or b.get("same")):
            # (-1 too: `test eax, eax; jge` / `js` branch on the sign, which 0 and 1 never flip)
            targets.append((a, [0, M32, a["val"] ^ 1, 1]))
        elif a["src"] and b.get("imm") is not None:
            targets.append((a, [0, b["val"]]))
    else:
        if len(ops) == 2:
            a, b = ops
            for x, y, i in ((a, b, 1), (b, a, 0)):
                if not x["src"]:
                    continue
                vals = wants(y["val"], x["src"][1])
                if nxt is not None and len(nxt["ops"]) == 2 and nxt["ops"][1 - i].get("src") == x["src"]:
                    step = (nxt["ops"][i]["val"] - y["val"]) & M32
                    if step and step != M32 and (step < 0x10000 or step > M32 - 0x10000):
                        # y is the loop's induction variable: end the loop after one or two more rounds
                        vals = [(y["val"] + step) & M32, y["val"], (y["val"] + 2 * step) & M32] + vals
                targets.append((x, vals))
    per_target = []
    for x, vals in targets:
        out = []
        per_target.append(out)
        ea, size, epoch = x["src"]
        xf = x.get("xf") or ()
        # the bound is re-read after a call (a new memory epoch every round): patch it in every epoch
        anyep = nxt is not None and any(o.get("src") and o["src"][0] == ea and o["src"][2] != epoch
                                        for o in nxt["ops"])
        for v in vals:
            if xf:
                v = _invert_xf(xf, x.get("raw"), v)
                if v is None:
                    continue
            n_before = len(out)
            if x.get("eq") is not None and "eqlink" not in EQUIV_OFF:
                # (round 9, eqlink) this input was found equal to another one earlier in the run: move both
                eqp = (x["eq"], v)
            else:
                eqp = None
            if isinstance(ea, tuple) and ea[0] == "ftol":
                # (round 9) an integer converted from a steerable float by __ftol2 (truncation): plant a float
                # half a unit past the wanted integer, through the float's own source and transforms
                _, fsrc, fxf, ixf, fraw, fabs_ = ea
                w_ = _sx(v)
                fv = w_ + 0.5 if w_ >= 0 else w_ - 0.5
                if fxf:
                    fv = _invert_fxf(fxf, fv)
                if fv is not None:
                    pl = _float_plant({"src": fsrc, "ixf": ixf, "raw": fraw, "abs": fabs_}, fv, overlay0, patch0, nstack)
                    if pl is not None:
                        out.append(pl)
            elif isinstance(ea, tuple):            # the value a stubbed callee returned: return another
                patch = dict(patch0 or {})
                patch[ea] = v & M32
                out.append((dict(overlay0 or {}), patch))
            elif ENTRY_ESP + 4 <= ea < ENTRY_ESP + 4 + 4 * nstack and size == 4 and (ea - ENTRY_ESP - 4) % 4 == 0:
                patch = dict(patch0 or {})
                patch[(ea - ENTRY_ESP - 4) // 4] = v & M32
                out.append((dict(overlay0 or {}), patch))
            elif ENTRY_ESP + 4 <= ea < ENTRY_ESP + 4 + 4 * nstack and size in (1, 2) and \
                    ((ea - ENTRY_ESP - 4) % 4) + size <= 4 and "sbyte" not in EQUIV_OFF:
                # (round 7) a byte or word of a stack argument (a type char at +0x2b0 of a struct passed by value)
                patch = dict(patch0 or {})
                patch[("sbyte", (ea - ENTRY_ESP - 4) // 4, (ea - ENTRY_ESP - 4) % 4, size)] = \
                    v & ((1 << (8 * size)) - 1)
                out.append((dict(overlay0 or {}), patch))
            elif not (STACK_LO <= ea < STACK_HI) and not _reserved(ea) and _patchable(ea, False):
                # (never code: a jump table inside .text is the original's alone; ours has its own)
                ov = dict(overlay0 or {})
                ov[("*" if anyep else epoch, ea)] = (v & ((1 << (8 * size)) - 1)).to_bytes(size, "little")
                out.append((ov, dict(patch0 or {})))
                if anyep and "after" not in EQUIV_OFF:
                    # (and only from the next epoch on: the loop runs once, a teardown `while (t->first !=
                    # head) erase(t->first)` whose stubbed erase never unlinks)
                    ov = dict(overlay0 or {})
                    ov[(("after", epoch), ea)] = (v & ((1 << (8 * size)) - 1)).to_bytes(size, "little")
                    out.insert(len(out) - 1, (ov, dict(patch0 or {})))
            if eqp is not None:
                for k_ in range(n_before, len(out)):
                    ov_, pt_ = dict(out[k_][0]), dict(out[k_][1])
                    if _int_plant_into(eqp[0], eqp[1], ov_, pt_, nstack):
                        out.append((ov_, pt_))      # (both moved; the single one stays too)
    if via and not any(per_target) and depth < 4 and "via" not in EQUIV_OFF:
        # (round 9, via) an operand with no source of its own that holds a constant a compare decided (`mov bl,
        # 1` after `cmp eax, [g]; jne`, a setcc's result): the patches of that compare, from the same run
        for o in ops:
            if not o.get("src") and o.get("via") is not None and o.get("imm") is None:
                per_target.append(_patches(o["via"], overlay0, patch0, nstack, depth + 1, via=True))
                break
    # distinct patches only, alternating between the operands (one of them may be memory the function
    # wrote itself, where a patch does nothing)
    out = [x for grp in itertools.zip_longest(*per_target) for x in grp if x is not None]
    seen, uniq = set(), []
    for ov, pt in out:
        key = (tuple(sorted(map(repr, ov.items()))), tuple(sorted(map(repr, pt.items()))))
        if key not in seen:
            seen.add(key)
            uniq.append((ov, pt))
    return uniq[:8]


# ---------------------------------------------------------------------------------------------
def render(rep):
    lvl = "level %d" % rep["level"]
    if rep["status"] == "fail" and rep.get("failed_levels"):
        # (round 9) `level` is the highest level passed: say which level failed (a level-3 mismatch read as
        # "FAIL ... level 2" looked like a level-2 problem)
        lvl = "fails level %s (passes level %d)" % (" and ".join(map(str, rep["failed_levels"])), rep["level"])
    lines = ["%s  %s vs %s (%s)  %s" % (rep["status"].upper(), rep.get("symbol", "?"), rep["target"],
                                        rep["addr"], lvl)]
    if rep.get("error"):
        lines.append(rep["error"])
    l2 = rep.get("level2")
    if l2:
        for i in l2["issues"][:10]:
            lines.append("  L2 %s" % " ".join("%s=%s" % kv for kv in i.items()))
        for c in l2.get("conflicts", [])[:5]:
            lines.append("  L2 note: %s" % c)
    if rep.get("decl_arity"):
        lines += render_decl_arity(rep["decl_arity"][:10])
    l3 = rep.get("level3")
    if l3:
        cov = l3["coverage"]
        lines.append("  L3 inputs: %d compared, %d faulted in the original, %d inconclusive, %d failed; "
                     "branch coverage %d/%d" % (l3["inputs_run"], l3["inputs_faulted"], l3["inputs_inconclusive"],
                                                l3["inputs_failed"], cov["edges_covered"], cov["edges_total"]))
        if l3.get("unsupported"):
            lines.append("  L3 unsupported: " + l3["unsupported"])
        if rep.get("inconclusive"):
            lines.append("  L3 inconclusive: " + rep["inconclusive"])
        if rep.get("promotable_note"):
            lines.append("  not promotable (thin evidence): " + rep["promotable_note"])
        for m in l3["mismatches"][:3]:
            for d in m["diffs"]:
                lines.append("  L3 input %s: %s" % (m["input"], d))
        if cov["uncovered"]:
            lines.append("  never reached: " + ", ".join(cov["uncovered"][:8]))
        if cov.get("declared_dead"):
            lines.append("  declared dead (equiv-dead, not counted): " + ", ".join(cov["declared_dead"][:8]))
    lines.append("  %.1fs" % rep.get("time", 0))
    return "\n".join(lines)


SELFTEST = os.path.join(ROOT, "config", "equiv-selftest.json")


def _selftest_summary(rep):
    """(integ3, hostcheck) what a host's run of a selftest case must agree on: everything the verdict reads"""
    l = rep.get("level3") or {}
    c = l.get("coverage") or {}
    return {"status": rep.get("status"), "class": rep.get("class"), "promotable": rep.get("promotable"),
            "inputs_run": l.get("inputs_run"), "inputs_drawn": l.get("inputs_drawn"),
            "inputs_failed": l.get("inputs_failed"), "inputs_inconclusive": l.get("inputs_inconclusive"),
            "edges": [c.get("edges_covered"), c.get("edges_total"), c.get("uncovered_hash")] if isinstance(c, dict) else c, "work": l.get("work", rep.get("work")),
            "statuses": dict(sorted((k, v) for k, v in (l.get("statuses") or {}).items() if v)),
            "time_cut_wall": bool(l.get("time_cut_wall")), "input_digest": l.get("input_digest", rep.get("input_digest")),
            "first_diff": ((l.get("mismatches") or [{}])[0].get("diffs") or [None])[0] if l.get("mismatches") else
            rep.get("diff")}


def selftest(update=False, names=None):
    """(integ3, hostcheck) `equiv.py --selftest`: run config/equiv-selftest.json's cases (fixed inputs, a work-counted
    budget) and compare each run's summary with the recorded one. A host whose verdicts, inputs or coverage differ
    from the record computes something else than the hosts that recorded it, and must not take proof jobs (the
    queue's per-host check). --update records the current summaries (a checker change that moves them on purpose)."""
    if work_knobs_set() or (EQUIV_OFF - {""}) or (EQUIV_ON - {""}) or os.environ.get("EQ64_OFF"):
        raise SystemExit("--selftest runs with no switches or budget knobs set (have: %s)" % ", ".join(
            work_knobs_set() + sorted(EQUIV_OFF - {""}) + sorted(EQUIV_ON - {""}) + [os.environ.get("EQ64_OFF", "")]))
    cfg = json.load(open(SELFTEST))
    bad, out = [], {}
    for case in cfg["cases"]:
        if names and case["name"] not in names:
            continue
        off_ = set(EQUIV_OFF)
        EQUIV_OFF.clear()
        EQUIV_OFF.update(case.get("equiv_off", "").split(","))
        WORK[0] = 0
        try:
            src = os.path.join(ROOT, case["src"])
            if case.get("mode") == "x64":
                import equiv64
                rep = equiv64.verify64(src, int(case["addr"], 16), n_inputs=case["inputs"],
                                       time_budget=case.get("time_budget", 120))
            else:
                rep = verify(src, int(case["addr"], 16), n_inputs=case["inputs"], max_inputs=case.get("max_inputs", 256),
                             time_budget=case.get("time_budget", 120), native=case.get("mode") == "wine",
                             seeds=case.get("seeds"))
        finally:
            EQUIV_OFF.clear()
            EQUIV_OFF.update(off_)
        got = _selftest_summary(rep)
        out[case["name"]] = got
        want = (cfg.get("expect") or {}).get(case["name"])
        if not update and got != want:
            bad.append({"case": case["name"], "want": want, "got": got})
    if update:
        cfg.setdefault("expect", {}).update(out)
        with open(SELFTEST, "w") as f:
            json.dump(cfg, f, indent=1, sort_keys=True)
            f.write("\n")
    return {"ok": not bad, "cases": len(out), "diffs": bad, "checker": _checker_digest(), "summaries": out}


def main(argv):
    if argv and argv[0] == "--selftest":
        upd = "--update" in argv
        r = selftest(update=upd, names=[x for x in argv[1:] if not x.startswith("--")] or None)
        print(json.dumps(r, indent=1, default=str))
        return 0 if r["ok"] else 1
    extra = []
    if "--" in argv:
        k = argv.index("--")
        argv, extra = argv[:k], argv[k + 1:]
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("src")
    p.add_argument("addr")
    p.add_argument("--symbol")
    p.add_argument("--inputs", type=int, default=64)
    p.add_argument("--max-inputs", type=int, default=256)
    p.add_argument("--steps", type=int, default=50000)
    p.add_argument("--time-budget", type=float, default=120,
                   help="level-3 CPU seconds (x3 under long step budgets); slow functions need more to reach 50 inputs")
    p.add_argument("--level", type=int, default=3)
    p.add_argument("--map", help="JSON {symbol: '0xaddr'} binding our symbols to original addresses")
    p.add_argument("--no-names", action="store_true", help="ignore addresses encoded in symbol names")
    p.add_argument("--clang", action="store_true", help="also run a host-clang syntax check (warning only)")
    p.add_argument("--wine", "--native", dest="native", action="store_true",
                   help="(round 18) check the object the Wine build runs: compile SRC with clang (the Wine build's "
                        "flags, hulk_freg = double) and run it against the original (--native is the old name)")
    p.add_argument("--x64", action="store_true",
                   help="(eq64) the 64-bit check: SRC's x86-64 object (the native builds' front end) against its 32-bit clang "
                        "object, from typed inputs laid out for each target (tools/equiv64.py, docs/equivalence.md "
                        "\"64-bit check\"); --inputs, --time-budget, --symbol and --json apply")
    p.add_argument("--strict-decl", action="store_true",
                   help="(round 23) a callee whose stack arity our declaration states wrongly (decl_arity) fails level 2")
    p.add_argument("--json", action="store_true")
    p.add_argument("--shard", metavar="K/N", help="(integ5, D155c) shard K (0..N-1) of an N-way proof: draws seeds "
                   "K + N*j and compares ceil(--inputs / N) of them; tree_tu.py hash --proven-shards merges all N reports")
    p.add_argument("--float", choices=("sse", "x87"),
                   help="(perf1) with --wine: the Wine build's float code to check (default sse, or HULK_WINE_FLOAT)")
    p.add_argument("--x87-keep", metavar="FILE",
                   help="(perf1) with --wine under sse: the x87-keep list (default build/clang-probe/x87_keep.txt, the "
                        "last probe's; HULK_WINE_X87_KEEP)")
    a = p.parse_args(argv)
    if a.x64:
        import equiv64
        rep = equiv64.verify64(a.src, int(a.addr, 16), symbol=a.symbol, n_inputs=a.inputs if a.inputs != 64 else 200,
                               time_budget=a.time_budget)
        print(json.dumps(rep, default=str) if a.json else equiv64.render(rep))
        return 0 if rep["status"] == "equivalent" else 1
    if a.shard:
        k_, n_ = (int(x) for x in a.shard.split("/"))
        if not (n_ >= 2 and 0 <= k_ < n_) or a.inputs < 3000:
            raise SystemExit("--shard K/N: 0 <= K < N, N >= 2, for a proof-sized run (--inputs 3000 or more)")
        SHARD[:] = [k_, n_]
    if a.float:
        os.environ["HULK_WINE_FLOAT"] = a.float
    if a.x87_keep:
        os.environ["HULK_WINE_X87_KEEP"] = os.path.abspath(a.x87_keep)
    if a.strict_decl:
        global STRICT_DECL
        STRICT_DECL = True
    mapping = None
    if a.map:
        mapping = {k: int(v, 16) if isinstance(v, str) else v for k, v in json.load(open(a.map)).items()}
    rep = verify(a.src, int(a.addr, 16), symbol=a.symbol, flags=extra, n_inputs=a.inputs, max_inputs=a.max_inputs,
                 mapping=mapping, max_level=a.level, max_steps=a.steps, use_names=not a.no_names, clang=a.clang,
                 time_budget=a.time_budget, native=a.native)
    print(json.dumps(rep, default=str) if a.json else render(rep))
    return 0 if rep["status"] == "equivalent" else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

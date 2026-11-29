# Equivalence verifier (`tools/equiv.py`)

Proves that a function we wrote behaves like the original, without byte-identical codegen. It is the level
1–3 verifier of [task 09](tasks/09-equivalent-decomp.md). How to write a function that passes it (and a byte match):
[msvc71-pitfalls.md](msvc71-pitfalls.md).

```sh
build/venv/bin/python tools/equiv.py SRC 0xADDR                 # human-readable report
build/venv/bin/python tools/equiv.py SRC 0xADDR --json          # one-line JSON (for the farm)
build/venv/bin/python tools/equiv.py SRC 0xADDR --map map.json  # bind our symbols to original addresses
build/venv/bin/python tools/equiv.py SRC 0xADDR -- /Oy-         # extra cl flags
build/venv/bin/python tools/equiv.py SRC 0xADDR --wine          # the clang object the Wine build runs (--native is the old name)
build/venv/bin/python tools/equiv.py SRC 0xADDR --x64           # the x86-64 object against the 32-bit clang object (64-bit check below)
build/venv/bin/python tools/x64_gate.py check --changed-since REF   # the 64-bit regression gate over changed blocks ("64-bit gate")
```

Library: `equiv.verify(src, addr, symbol=None, flags=(), n_inputs=64, mapping=None, use_names=True, ...)`
returns the report dict. `seeds=[...]` (or `EQUIV_SEEDS=1,2` in the environment, whatever `--inputs` says) runs only those random
inputs: a regression case for the one input in thousands that showed a bug. The exit status is 0 only for `equivalent`. A typical function takes 1–5 s
(compile included; a `--wine` run also compiles with clang and takes longer); loops that run long on fuzzed inputs can take up to the 120 s level-3 budget. The
budget is counted in work, not time (integ3, workclock): every emulator run adds 680 units, 16 per emulated instruction
and 130 per stubbed call (microseconds on mac2/studio, a fit over 128 tree blocks; equiv64: 2,640 per run and 1.18 per
hook call), and a budget second is 10^6 units. The inputs drawn, the directed phases' shares and where a run stops
therefore depend only on the inputs, never on the host: a slow host (mac1 is ~3.5x slower) takes longer and reaches the
same inputs, coverage and verdict (it reached a fraction of them under the old CPU-time budget, and a regress case
passed only because the budget ran out before input 839 of 0x000ffef0 showed its 1-ulp store). CPU time is only a
safety cap, `EQUIV_WALL_CAP` (8) times the budget, and equiv64's per-run Unicorn timeout (`EQ64_RUN_SECONDS`) likewise:
a run either stops is `unsupported`, class `time_cut_wall` (a difference found before it still fails), and a hang is
decided by steps only. The knobs (`EQUIV_WORK_PER_SEC`, `EQUIV_WALL_CAP`, `EQ64_WORK_PER_SEC`, `EQ64_RUN_SECONDS`) join
the report's `equiv_off` / `eq64_off` when set: such a run proves nothing. A re-fit of the constants is a checker change
(`--selftest --update`, the reason in the commit). `--time-budget S` changes the budget (slow functions need more to
reach the 50 completed inputs `promotable` asks for; a proof run keeps drawing until 3,000 are compared). `--inputs N`
raises the input cap to at least N.

`equiv.py --selftest` (integ3, hostcheck) runs config/equiv-selftest.json's cases (three coverage cases, two `--wine`
float cases, one `--x64` case) and compares each run's summary exactly with the recorded one: status, class,
promotable, inputs run / failed / inconclusive, the covered edges (counts and a hash of the uncovered set), statuses,
work, a digest of the inputs drawn in order with what each gave, and the first difference. It refuses to run with any
switch or budget knob set. `--selftest --update` re-records (a checker change that moves them on purpose, from a
reference host). `tools/host_selftest.py submit` runs it as one pinned job per queue host; `apply` takes the `equiv`
cap from a host whose run differs (build/jobs/hosts.json, which the daemon reloads without a restart; each change
logged in build/jobs/daemon.log) and gives it back after a passing run. The lane that lands a checker commit runs both.

## Levels

| Level | Check | Fails on |
|---|---|---|
| 1 | compiles with MSVC 7.1 (`compare.py` flags; `--clang` adds a host-clang syntax check, warning only) | compile errors |
| 2 | same references: callees, globals, vftables, strings, float constants (in memory and in immediates), the initializers of globals the source defines | a missing or extra callee or global, an unresolvable symbol, a float constant a few ulps off the original's, a defined global whose initial bytes aren't the original's |
| 3 | differential execution in Unicorn on fuzzed inputs | any difference in calls, memory writes, return value, callee-saved registers or stack balance |
| Wine mode (`--wine`) | levels 1-3 with SRC compiled by clang the way the Wine build compiles it (i686, -O0, x87, `hulk_freg` = double), run against the original | the same, plus the Wine-specific rules (rounds 18-22) |
| 64-bit mode (`--x64`) | SRC's x86-64 object against its own 32-bit clang object (the `--wine` object), from typed inputs laid out for each target ("64-bit check" below) | layout, pointer truncation, 64-bit-only faults, float and integer differences |

`status` is `equivalent` (levels 1–3 pass), `fail`, `inconclusive` (no difference, but fewer than 8 inputs
ran to completion or branch coverage is under 25%; byte-identical code is exempt), `unsupported` (level 3
could not run any input to completion), `compile_error` or `no_function`. `level` is the highest level
passed.

`equivalent` says no difference was seen with *some* coverage. Promotion to an `equivalent` block (before the
merge-once flip, a file in `equivalent/`; that directory was removed at merge-once step (d), 2026-11-13) needs more, and
`promotable` says whether this run meets that bar: `equivalent`, no level-2 conflicts, at least 75% branch
coverage, at least 50 completed inputs (run with `--inputs 3000`), and at most 10% of the completed count set
aside as wild (below). When an `equivalent` run falls short, `promotable_note` says why and the text report
prints it (`not promotable (thin evidence): branch coverage 21/46 is under 75%`). `status` keeps its meaning,
so tools that parse it are unaffected.

**Promotion is gated on both modes** (round 23). A source becomes an `equivalent` block (or replaces one) only when it is
`promotable` in MSVC mode at 3,000 inputs *and* `equivalent` with `--wine` at 3,000 inputs (at least 50 completed; 600
before integ1, D38, 2026-11-15: 53 of tri2's standalone failures only showed beyond 600):
MSVC mode alone passed sources whose call declarations or float order the Wine build gets wrong. `tools/wine_gate.py`
judges; every installer applies it (`build/agent-tools/promote-remote.sh` through `tools/promote_dispatch.py`,
`tools/clone_equivalent.py` (removed 2026-11-29, last in 3d2db694d), `tools/wine_fix.py`, the farm) and rejects a failing source with the `--wine` report's
first difference as the reason. `--no-wine-gate` (`NO_WINE_GATE=1` for promote-remote.sh, `HULK_NO_WINE_GATE=1`
anywhere) skips it where the Wine toolchain (LLVM clang) is unavailable; use it only then.

Level 2 also lists **warnings**: differences that equivalent code can legitimately have. Examples are an
immediate that only looks like an address, a float constant loaded another way (`fld1`, or a double
instead of a float; the 2^32 bias of an unsigned-to-float conversion isn't even warned about), a string or global read in pieces, another element of a global the original
references too (a loop's induction base at a different field of the same object), and CRT calls the
original inlined. Level 3 still checks the behaviour behind them.

(round 13, `fconst`) A float constant of ours that the original doesn't have is a level-2 **failure**
(`float_constant_differs`), not a warning, when the original reads a constant we don't share that is within
1e-4 of it (relative) without being the same value as the loads read it (`0.0174533f` = 0x3c8efa39 where the
original has pi/180 = 0x3c8efa35; `57.2958f` for 0x42652ee0; `0.00392157f * 255.0f` folded to 1.0000003 where
the original has 1.0). Level 3's float tolerance passes such a source on every input, and a byte match masks the
constant's bits; the Wine build would carry the wrong value. A double constant of exactly the float's value is
not a difference. Write the original's value with 9 significant digits (`0.0174532924f`).

`tools/lint_floats.py` (removed 2026-11-29, last in 259ef1d11: it read the retired `matches/` and `equivalent/`) was the static companion: it took the
constants each original function loads (float/double memory operands in the data sections, immediates that are float
bit patterns) and lists every float literal in the source that is within 1e-3 of one without being bit-exact, with the
spelling that is (`build/cl2/floats.json`). `fconst` only sees a function when its checker run happens; `matches/`
sources are never re-run, and a byte match masks the constant (the compare is on code). It never rewrites a source.

## Binding our symbols to original addresses

Our object names things; the original has addresses. Each symbol our code references is bound in this
order. The report's `level2.mapping` says which rule fired.

1. **explicit**: `--map` JSON, or a `// equiv-map: ?Foo@@YAXXZ = 0x00123456` comment in the source.
2. **content**: string literals (same bytes as a string the original references), `__real@` float
   constants (same bits, in read-only data: a writable global that holds 0.0 is a variable), vftables
   (`??_7Class@@6B@` by RTTI class name) and RTTI type descriptors (`??_R0?AVClass@@@8`, the operands of
   `dynamic_cast`, by class name: with two casts in one function, pairing by position could swap them).
   A string the original stores without its terminator (`L"()"` among packed pairs `"()[]{}"`) binds by
   its characters.
3. **name**:
   - an exact `build/functions.csv` name (`Class::vfunc_3`, `thunk_FUN_…`, or a mangled name it keeps
     as is, like the CRT's `?getBasicDataType@UnDecorator@@…`);
   - an address in the name (`FUN_00123456`, `DAT_004dd6e4`, `g_00491234`, …);
   - (clean2, `sufname`) a meaningful function name that keeps the address as a suffix, `SetArc_000480a0`:
     the leaf name only (not its class: `Obj_480a0::SetArc_000480a0`), `_` and eight lowercase hex digits
     starting `00`, at least two characters before them, not a placeholder or data prefix (`DAT_`, `tbl_`, …),
     and an address in `.text` (`tools/addr_names.py`, docs/consolidation-plan.md section 13);
   - an XDK symbol;
   - a fixed CRT helper (`__ftol2`, `__chkstk`);
   - a CRT routine found in the XBE by behaviour (below).
4. **paired**: instruction alignment with the original; the operand at the same spot of the matching
   instruction. When the code is byte-identical, this is exact and overrides wrong name claims, which are
   reported in `level2.conflicts`. In other code the alignment can pair different statements of the same
   shape, so it only binds symbols that have no name, and never contradicts one. Float constants and
   strings bind by content only, never by position.
5. **ordered**: leftover symbols matched to leftover original targets of the same kind, in first-use order.

Rules 4 and 5 trust the original. With invented names, level 2 checks shape and consistency, and level 3
checks the resulting behaviour. Names that carry addresses make level 2 a real check.

A function from a merged source-tree object (`tools/build_tree.py`, `verify(..., obj_path=...)`) is wrapped in
`namespace fn_<addr>`, so its mangled names differ from its standalone source's. The `equiv-map`/`equiv-conv`
names of the source, the `sizeof` probes of callee parameter types and the vftable and RTTI lookups by class
name all see through that namespace.

Two kinds of symbol are never paired:

- **Functions defined in our own object.** These are code the original inlined, for example an inline
  constructor that this compile didn't inline. They run in place, as if inlined, and their references count
  at level 2. That includes a tail jump into one (`~Derived` ending in `jmp ~Base`, where the original
  inlined `~Base`); the function under test is picked by comparing each candidate with the original, with
  the bytes of the functions it tail-jumps to appended. MSVC's own helpers `vector constructor iterator` and its kin (`??_H`, `??_I`, `??_L`,
  `??_M`) are the exception: the original calls the XBE's copy (FUN_00011520), so ours pairs with it.
- **CRT routines** (`memcpy`, `strcmp`, `sin`, …). The XBE's own copies are found once by behaviour. Every
  function in the CRT region is probed against memcpy/strcmp/floor/… test vectors, and the results are
  cached in `build/equiv/crt.json`. The routines found run for real on both sides. A routine the XBE
  doesn't have out of line (e.g. `memset`, inlined everywhere) runs semantically in Python. Either way,
  inlining one side and calling on the other makes no difference.

## Calling conventions MSVC can't express

Some pure3d/d3d functions use link-time-generated conventions: arguments in `eax`, `edx` or `esi`, `this`
in `ecx` with the caller popping, and so on. Write ordinary C++ with the values as normal arguments, and
declare where the original passes them:

```cpp
// equiv-conv: FUN_00326dc0 eax ecx
int FUN_00326dc0(int primType, int count);               // a plain cdecl declaration

// equiv-conv: FUN_0026b380 stack stack stack ebx edx esi edi
extern int FUN_0026b380(void* a, int mode, void* c, int toMode, int g, int f, int e);
```

- The locations are listed in our parameter order: `eax ecx edx ebx esi edi ebp`, or `stack` for the next
  stack word.
- The name can be the original's name or address, or our symbol's name.
- At each call to that function, the original's values (taken from those registers and stack words) and
  ours (taken from wherever our declaration put them) are compared as one argument list, position by
  position. Swapped or wrong arguments still fail; only the location may differ.
- At such a call in our run, the callee's caller-saved register arguments are put where the annotation
  says before the stub returns, so a register the callee preserves holds that argument afterwards, as in
  the original.
- The same annotation on the function under test (`// equiv-conv: FUN_00325fd0 ecx edx eax stack`) feeds
  the original its inputs in those registers and ours through our declaration.

Stack effects: both sides pop what the callee's real `ret N` pops, as they would linked against the real
function. A declaration that pops something else leaves our stack off from then on; when that changes
behaviour (it usually crashes), the first mismatch explains it (`our declaration has the callee pop 4 bytes
of arguments, but it really pops 0`). Two wrong declarations can cancel out (a push folded around a call),
which byte-identical code sometimes does, so the declaration alone isn't a failure. `this` in `ecx` with
caller-popped stack arguments (a plain `ret`) can't be declared in C++: annotate it with `equiv-conv`, and
then our side pops per our declaration. When a callee reads a register that our code doesn't set, the mismatch message suggests the
annotation.

`__security_check_cookie` is `__fastcall`: the cookie must arrive in `ecx`
(`extern "C" void __fastcall __security_check_cookie(unsigned int)`). Better (round 13): `// cl-flags: /GS` (the
game was built with it) and a plain `char buf[N]` local; MSVC 7.1 then emits the cookie load and check itself
(0x000c6d90 matches 33/34 that way). `compare.py` passes `/GS` and `/GS-` on; `tools/gen_tree.py` keeps its own
copy of the allowed flags.

## Level 3 design

Each input runs the original bytes and our linked object, each in a fresh 32-bit Unicorn instance.

**Memory**
- Memory is a pure function of `(seed, epoch, address)`, mapped lazily on first touch. Both runs see the
  same bytes wherever they read, and no address faults except a small poison range for unresolved symbols.
- XBE image pages hold the original sections, with `.bss` zero. Referenced `.data` globals get fuzzed
  values, except in input 0.
- Other memory (heap, wild pointers) comes from a pool of structured pages: zeros, small ints, `-1`,
  flags, floats, and pointers into a heap region. `0..0xFFFF` reads as zero, so null dereferences work.
- Our object is laid out at `0x60000000` and mapped in both runs. Bound symbols point at original
  addresses, so a call goes to the same address in both runs and a stored vftable pointer has the same value.

**Inputs**
- `this`, the arguments and the registers come from the mangled signature: pointers, ints, floats, doubles,
  and the hidden struct-return pointer. A struct passed by value gets as many words as the function's own
  `ret N` pops or its code reads (not just 4). 16 extra stack words follow, and callee-saved registers get
  unique values.
- Seeds rotate between several modes:
  - wide or near/ascending pointers;
  - iterator ranges: a later pointer argument a few elements past the first one, in a step the code
    advances pointers by (`add esi, 0x44`), so `[first, last)` isn't millions of elements;
  - "tame" small-number memory;
  - dictionary memory: planted copies of the input's pointers, `this+4/8/12` (object graphs) and the
    constants the original compares against;
  - narrow memory: every heap pointer folded into 512 bytes, so `end - begin` ranges stay short;
  - noise memory: random bytes on half the pages, so copies and byte loads see distinct values;
  - boundary constants as int arguments;
  - stubs that always return 0 or 1.
- 64 random inputs, then more (up to 256) while branch coverage of the original keeps growing.
- Seeds with `seed % 8 == 6` are "stable": callees change no memory, so a loop that calls something per
  element re-reads the same bound every round.
- **Loop repair.** An input on which the original runs out of steps in a loop (a count, a `begin`/`end`
  pair or a list walk read from fuzzed memory) is re-run with the loop's bound patched so that the loop
  ends after a round or two; the induction variable's step comes from the comparison's first two rounds.
  The compares tried first are those that can end a loop: back edges (`cmp esi, [count]; jb top`) and
  jumps out of one (a top-tested loop's `cmp; jae out`, but not a jump to a block that goes straight back
  in), that ran at least 1/64 as often as the hottest compare and have a patch, hottest first. An inner loop
  over a constant bound (`cmp edx, 8; jb`) has no patch, so the outer loop's bound is found even when it is
  far down the list. Then the hottest other compares (often clamps inside the body, whose patching never
  ends the loop). A bound re-read after each call is patched in every epoch, and also only from the next
  epoch on (the loop runs once: `while (t->first != head) erase(t->first)`).
  A run that then hangs in the next loop is repaired again (4 loops deep, 64 runs). A loop that ran away
  once is cut off after 256 rounds on later inputs (those count as timed out, and are repaired too).
  Directed inputs that run away are repaired the same way, from a budget of their own.
- **Walk sentinels.** An input whose original runs away in a list or tree walk (`while (n->left != nil)`,
  where `nil` is `&tree.nil`, a fixed pointer, and the links come from fuzzed memory) is run again with the
  pointers its hottest compares held fixed planted in half the words of every data page, in every epoch.
  Walks then end within a few links. A run that hangs in a walk toward another sentinel (a second tree)
  goes again with both. After 4 such runs without a completion the function stops getting them. A `rep` string
  instruction with a count over 0x2000 (`rep stosd` over a fuzzed `count*4` bytes) is repaired like a loop
  bound: the count's source is patched to about 8.
- With `--inputs` over 256, the random inputs hand over to the directed ones once half the time budget is
  gone (and 50 inputs completed); the rest of the random inputs run afterwards, then directed ones again.
  When the random phase stops at 32 inconclusive inputs, the directed phase runs, then more random inputs
  while fewer than 50 have completed, or while at most 20% of them were inconclusive, or while branch
  coverage is under the 75% promotion bar (then directed ones again).
- **Small loop counts.** The loads that fed a runaway loop's bound (`mov ecx, [eax-4]` ... `dec ebx; jne`, also
  through a stack copy) are remembered. A later input that runs away gets a discovery run of the original in
  which those loads read small counts (1-4, where the word was larger), then runs again with those counts in
  its memory on both sides; a run that hangs in the next loop learns that one too (56 copy loops in a row).
  Once small counts get inputs through and most inputs run away, three in four inputs (seven in eight when
  nine in ten run away) start that way; the 8M-step probe is skipped when small counts already got input 0
  through. It stops when it costs a quarter of the time budget without a completed input. Directed inputs
  that run away behind the side they opened get small counts first too. Bounds that are a difference
  (`(v->end - v->begin) >> 2`, `nfixargs - (L->top - base) / 8`) are planted at the `sub`: the end word (a
  plain load, or a stack argument) becomes the begin word plus what the transforms after the sub turn into a
  count of 1-4, in every memory epoch it is read in, relative to that epoch's begin (a vector a stub returned,
  re-read after every call in the loop); otherwise the begin word moves. Runaway list and tree walks (`cmp eax,
  ecx` with `ecx = &tree.nil`, `test ebp, ebp` on a link) get the sentinel planted into the link they just
  loaded after one to three links, in every epoch. A loop that still runs away behind counted loops whose
  bound no load feeds (a pair loop over the points 80 counted lists collected) gets one more round with counts
  of 0 or 1 at every count load, and once that has got two inputs through, small counts start that way. (Round 11.)
  One difference plant in four is 5-12 elements rather than 1-4. A stub's float result that bounds a runaway loop
  through `__ftol2` (`end = (int)(pow(x, e) * n)`, a new call in each outer round) is drawn in [0, 1] for that callee
  in three inputs in four. Many walks at one compare (127 circular bins, each with its own sentinel, over nodes the
  bins share; heads in the zero page when the object pointer is null-ish) plant no link some other walk already loaded,
  end a walk at the link before one loaded before, and empty a walk at its top test (the same compare before the loop,
  `cmp eax, edx; je out`) when its first node's link was loaded before; a node linked to itself counts as a walk. A
  run that writes as it runs away (`do { top->tt = 0; top++; } while (--n)`, out of pages rather than steps)
  counts as running away here. A discovery run that returned while the input with its plants didn't (fuzzed
  nodes alias, so a planted link was also read as a key) gets up to two more discovery runs from its plants.
- **Stack-array indices from stub fills.** A word a stub filled (an out-parameter) that the original then uses
  as the index of an indexed access to its own frame (`mov eax, [esp+0xa0]; shl eax, 4; fstp [esp+eax+0x20]`)
  is drawn as 0 or 1 in every later input (a directed input's own value for it wins). A fuzzed -1 stores below
  the array, onto whatever each frame layout keeps there, so no frame layout other than the original's could
  agree on it.
- **Alphabet strings.** A char loop that compares each byte with constants (an atof-style parser: `'-'`,
  `'.'`, `'0'`..`'9'`) gets short strings made of those chars (and keywords spelled by compares at
  consecutive offsets, `p[0] == 'c' && p[1] == 'l' && ...`) planted where it read its first byte. A stack
  copy of a heap string (`do *d++ = c = *s++; while (c)`) is planted through its source.
- Then up to 96 **directed** inputs (input-to-state; each one that finds a new edge earns 4 more, up to 4x).
  Compares are worked breadth first: one observation per compare per pass, on to its next ones while they
  find new edges, until both sides were taken 4 times. String-literal plants take at most half the
  remaining budget per pass. A stub result can be planted for that call and every later call to the same
  callee (a loop that runs through only when each element's getter says so).
  Every comparison the original executes is recorded, with where each operand came from. When a branch side
  (or `setcc` outcome, or jump-table case) was never taken, or was taken by fewer than 4 inputs, the input
  that reached it is re-run with that memory, stack argument, stub result or out-parameter word patched to
  a value on the other side (alternating between the two operands). Followed through:
  - the high byte of a loaded word (`mov ax, [buf]; cmp al, 'B'; jne; cmp ah, 'M'`), and bytes of a stack
    argument word;
  - comparisons done by `sub`/`add`/`dec`/`inc`/`and`/`or r, r` (`dec ecx; sub ecx, 4; je`: a type switch);
  - arithmetic on the loaded value: `add`/`sub` of constants or other registers (`end - begin`), shifts,
    `and`, `neg`/`not`, magic-number divisions (`imul` by a constant, `idiv`), `movzx` of a low byte, a
    byte-table switch index (`movzx ecx, byte [eax + table]`), all inverted to find the value to plant;
  - a register stored to a stack local and compared there later (`movsx eax, byte [edx]; mov [esp+4], eax`);
  - a char minus a constant (`movsx eax, sig[i]; add eax, -0x56; cmp eax, 0x20`) and a switch through a byte
    table on a loaded char (one char per case) join the alphabet of planted strings; strings are planted in
    the epoch the char was read and every later one (a loop that calls something per char), and string
    plants go round robin over the buffers and literal sites queued;
  - a register set to a constant right at the start of a branch side (`cmp eax, [g]; jne L; mov bl, 1; ...;
    L: xor bl, bl`) or by a setcc, tested later with no source of its own (`test bl, bl; je`): steered
    through the compare that decided it, after the direct patches are used up (a few tries per deciding
    compare unless one helps). A directed input that reaches a compare with a missing side in a new way
    (another source, another deciding compare) keeps its observation even past the first six, so a flag two
    conditions feed (`eax == [g]` then `edx == [g+4]`) is steered one condition after the other;
  - two inputs a run found equal (`cmp eax, [ebx+0xc]; jne` on a stub result) are moved together when a later
    compare of one of them is patched (`add eax, -8; cmp eax, 4; ja`: a switch on the same value);
  - a byte out-parameter the function set itself (`char hit = 0; vt->query(&hit)`), which random inputs
    leave alone, and a word nobody wrote behind a local passed by pointer past the 16 bytes filled by default
    (`read(&hdr, 0x1f, 4, 1)`; the fourCC at +0x48): a directed input has the stub write it, on both sides;
  - the first round of a compare that compared constants (a default, `mov al, 0x76` past a string's end) is
    replaced by a later round that compared input data;
  - x87 compares (`fcom`/`fcomp` + `fnstsw`/`test ah`, `fcomi`), against memory or a stubbed callee's
    float result, a float a stub filled in through a pointer, a loaded value plus, minus or times a
    constant (`fld [g]; fadd [k]; fcomp [0.95]`: inverted), or a masked argument word (`and eax,
    0x7fffffff`: fabs, ties planted). When the compared value is computed (`sqrt` of the difference of two stub-filled vectors,
    a scaled and clamped result) there is no single word to invert: the input is re-run with every stub
    float (float results and out-parameter fills) set alike, to 0, 1000 and 1 (equal vectors give distance
    0); when it is computed from floats in memory only (`|sqrt(x*x + y*y + z*z) - 1| < eps` on a matrix's
    rows), with those floats planted as an identity matrix, all 1 and all 0. A computed operand's value is
    read from the x87 registers, so the other side can still be steered past it (a stub's float against
    `fld [k]; fmul [4.0]`);
  - a float's source survives `fst`/`fstp` to memory and the reload, register-form arithmetic with a value
    known at that point (`fld [pi/2]; fsubr st(1)`; decided by opcode bytes), `fabs`, a fabs mask applied in
    memory (`and dword [esp+4], 0x7fffffff`, also with the mask in a register), a computed value plus or
    times a float in memory (`fmul st(1); fadd [ecx+0x218]`: steered through the memory word) and `fld st(i)`.
    The transforms are inverted, with halfway and one-and-a-half-times targets for `|x - c| < eps`. A float
    converted by `__ftol2` gives the integer compares after it (`cmp eax, 8; jge`) that float's source, and a
    stub whose result goes straight into `__ftol2` returns a float (it converted an empty x87 stack);
  - a fixed-address word in the image is planted only when our code reads it too (a float constant the
    original keeps in `.data` is a literal in ours: planting it changed the original alone);
  - a loop's bound (patched for one or two more rounds, in every memory epoch when it is re-read after a
    call).

  - (round 11) instruction words: a word loaded from an array by index (`mov eax, [edx + eax*4]`) that at least three
    compares test through different field extractions (`and 0x3f`, `shr 24`, `shr 6; and 0x3ffff`), one of them a
    switch or four in all, is an interpreter's instruction stream. Directed inputs plant runs of 1-8 words from the
    first word a completed input read there, in every memory epoch, each made of field values the compares name
    (every case of the switch, up to a small bound, around a constant, below a value from memory). A word another
    compare of that input read before the loop keeps the field value it had (`code[sizecode - 1] & 0x3f == RETURN`), a
    loop bound in a stack argument below the number of words is raised to it, and half of them have every stub return
    a normal value or 1 (a checker callee that returns 0 ends the loop at the first word). At most 30% of the time
    budget;
  - string compares against a literal in `.rdata`: `repe cmpsb/w/d` (one operand in `.rdata`, `ecx`
    elements), calls to the CRT `strcmp`/`_stricmp`/`strncmp` (executed for real), and inline byte-pair
    loops (`mov dl, [ecx]; cmp dl, [esi]`). Fuzzed bytes never spell `"Millimeters"`, so the original's
    run records (buffer, literal, memory epoch) and a directed input re-runs it with the literal written
    over the buffer: once with its terminator (an exact match) and once without (a longer string starting
    with it). A heap or global buffer is planted in the epoch it was read in; a stack buffer only when a
    stub filled it (the literal becomes that stub's fill). (x64t10, `strterm`) When the code then stored
    the terminator through an index loaded from an input (`read(&len, 1); read(name, len); name[len] = 0`)
    over a word of the literal's extent, that word is still planted through its fill and the same directed
    input sets the index's source so the terminator lands right after the literal (two fills in one input).
    Each (site, literal) is queued from two inputs;
    the next bytes of the same pair of strings aren't queued again. Planted runs queue the compares they
    reach in turn (a chain of keywords, a tag then a name prefix). These run first in each round, while
    some edge is missing, and count in `inputs_directed` (and `inputs_planted`). Only inputs change; both
    sides see the same memory.

  Directed inputs never patch code (a switch's byte table: ours has its own), nor a float constant read
  at a fixed address in `.rdata` (ours may load it from its own constant, or as `fld1`), nor plant an
  address that wraps around (`lea ecx, [ebx + 0xb4]; test ecx, ecx` and `add eax, 0x58; je` are the null
  checks of a base-class conversion, not value tests). Exact float ties are planted only where the planted
  value comes back as exactly the other side's: against a plain loaded value, or through `fabs`/`fchs` and
  constant arithmetic checked forward in the loaded precision (round 12); against a value computed in 80 bits
  that no loaded float equals, never.
- (round 12, ties) Ties. Random values never tie, and directed inputs only go after sides not yet taken, so
  `fabs(m[0][0]) > eps` against `>=` (or `cmp eax, [ebx+0xc]; jl` against `jle`) differed only on inputs that never
  ran. After the first directed phase, one input per compare (at most 48 a function) makes an input operand
  equal to the other one (`inputs_tie`).
- (round 13, objptr) Objects behind loaded pointers. A field read `[reg + d]` through a pointer the code loaded as
  is from an input (memory, a stub's result or fill, a stack argument), where the word read equals a neighbouring
  word (the null page, a run of zeros), can't show a wrong field offset: fx15's 0x002e22c0 read `D->f18` at +0x1c,
  D a constructor stub's field in the null page on every input that got there. Up to two directed inputs per such
  pointer (keyed by where it was loaded; at most 24 a function, after the tie inputs) plants the address of an object whose
  words all differ (word i = 0x101 * (i + 1) + 0x10000 * depth: small, so counts stay small, and the bytes of a
  word's low half differ too) into the pointer's source; a pointer loaded from that object in turn gets the next
  of four such objects (`inputs_objptr`, labels `N+obj`). Only inputs change; both sides read the same object.
- (round 14) Four small changes found on the full re-check's three leftovers, each switchable with `EQUIV_OFF=name`.
  `rmwundo`: Unicorn can deliver the code hook of a read-modify-write instruction a second time after its store went
  through (0x0025b970's `inc dword [3 + 0x24]`, an unaligned dword, in our code only), applying it twice; the old
  bytes of such a store are put back when the same address is delivered again. `staticcount`: a `sub r, x; sar/shr r,
  k` (a pointer difference scaled to an element count) is a loop bound read from the input; the sites are known from
  the code, so once two inputs have run away the small-count rounds start every input (three in four) with a small
  count there, without waiting for a runaway loop to point at it (0x002a4e40: 8 -> 163 inputs, 1 -> 22 of 24 edges).
  `walkaddr`: a walk waiting for `&tree.nil` computed by `lea` from a fuzzed pointer is a walk although the address is
  not in the heap range. `addrcount`: an address computed by `lea` from a pointer is never a "count" to plant small
  (planting 2 into the owner pointer made every walk start in the zero page; 0x00242da0: 17 -> 50 inputs, 2 -> 30 of
  30 edges).
- (round 15, cl3) Five gaps native10 and fx20 found, each switchable with `EQUIV_OFF=name`:
  - `caseidx`: a jump table's cases are its indices, not its targets. Coverage counts every index the bounds check
    before the `jmp [r*4 + tab]` lets through (`cmp esi, 0x14; ja`: 21), each index an edge `(jmp, ("idx", k))`, and
    directed inputs plant the missing indices (through the switch value's source and transforms, as before). Two
    indices that share a target in the original are two cases: native10's stop 20 was 0x0028aea0 mapping 0x12110e to
    the default and 0x121111 to another group, `equivalent` at 19,784 inputs with "12/12" coverage (now 21 index
    edges, and the old source fails).
  - `argcall`: chained calls. `X(a)->M()` and `X()->M(a)` compile to the same bytes when X pops nothing and M pops a
    word (`v44(t)->setFont()` for `v44()->setFont(t)`); every word was compared, but not which call it belongs to. At a
    direct call to a callee that pops its words (`ret N`, N > 0), our declaration must pop N too; otherwise every
    input fails (`call #3 to 0x0027af90: our declaration passes it 8 bytes of stack arguments, but it takes 4 (ret 4):
    the other 4 bytes belong to another call`). Natively the other call gets them. A callee with a plain `ret` (caller
    pops) keeps the old rule (a declaration mismatch only explains a difference): `this` in ecx with caller-popped
    words can't be declared in C++. Not covered: two chained virtual calls (no declaration is visible at either).
  - `initbytes` (level 2): a global our source *defines* (`const float rads = 0.0174533f;`, `float g = -1.0f;`) that
    binds to an original address is read at the original's address in level 3, and a byte match masks the
    relocation, so its initializer was never compared. Its bytes (relocations inside it masked, `.bss` as zeros)
    must be the original's there: `initializer_differs` (`ours`/`original` hex, and floats for a 4-byte item).
    `tools/verify_relocs.py` reports the same for matches (`initializer_mismatch`, a hard issue), and
    `verify_relocs.py --initializers OUT` sweeps all of `matches/` and `equivalent/` (`build/cl3/initializers.json`).
  - `immfloat` (level 2): float bit patterns in `mov`/`push` immediates (`mov dword [esi+0x38], 0x3e32b8c3`) compare
    like float constants in memory: one of ours the original doesn't have, within 1e-4 (relative) and with the same
    exponent as one of its unshared ones, is `float_immediate_differs` (fx20's 0x00180f00: `0.17453292f` and
    `1.7453292f`, 1 ulp off each, passed 3000 inputs). An immediate counts as a float when it is above 0xffff, has a
    normal exponent and isn't an image address; an integer that only looks like a float is flagged only next to a
    near-equal original constant.
  - `treespecial`: equiv-map and equiv-conv lines naming a constructor, destructor, operator or template function
    (`??0DrawableBase@pure3d@@QAE@XZ`) are translated into a merged tree object's `fn_<addr>` namespace too (they
    fell back to instruction pairing, which bound the allocator: native10's stop 17).
- (round 16, cl4) Three gaps native13 found, each switchable (`EQUIV_OFF=name`; `RELOC_OFF=literal` for verify_relocs):
  - `literal` (verify_relocs) / `literalfull` (equiv level 2 string binding): a string literal is compared over its
    whole extent (its COMDAT section from the symbol to the end: a wide literal's terminator, embedded NULs), not up
    to its first NUL byte, which cut every wide string after its first character. native13's stop 34:
    `matches/0x003388d0` passed with `L"()"` where the original's item at 0x434634 is `L"()[]{}=;"`; now
    `string_mismatch`. `verify_relocs.py --literals OUT` sweeps every `matches/` and `equivalent/` source that has a
    wide literal or an escape `\0`/`\x0` (the only literals a NUL cut can hide a difference in; matches/ through the
    relocation map, equivalents/ by finding the full bytes in the image): `build/cl4/literals.json`.
  - `rwfix`: `reg_writes` (which of eax/ecx/edx a callee may change, so a register it never writes keeps its value
    across the stub) assumed a self-recursive callee clobbers all three. It is now a least fixpoint over the call
    graph reached from the callee (to depth 3; indirect or unreadable callees still write all three), so a
    self- or mutually recursive function gets the registers it really writes. 0x0030ecb0 calls itself and never
    writes edx; the original of 0x0030ed60 keeps the node in edx across that call, and the rewrite with an ordinary
    local (native13's pending source) could not be proven: now EQUIVALENT at 3000 inputs.
  - `vcall`: at an indirect (virtual) call our stack words are decided by our own code around the call, and the
    original's by its code. If the original's k-th call takes words (a pop count above 0, learned from its code) and
    our k-th call on the same input takes more, the extra words belong to another call: a virtual declared with extra
    arguments that the next call passes again compiles to the same bytes (0x002f2fc0: slot 4 declared with 3 words,
    the real callee pops 1 and the transform call takes the other two). Natively the callee pops its own word only.
    Message: `call #N (indirect): our code passes it 12 bytes of stack arguments, but the original's call takes 4:
    the other 8 bytes belong to another call`. This extends `argcall` (direct callee-popped calls) to indirect calls,
    whose arity is learned from the original's run. Not covered: an original call that takes none (pop 0 is also what
    the code looks like when its words are "the next call's"; 0x0024da50 / 0x0024db50 pass `effect` to a slot that
    takes none and again to the next call, and 0x0013d7b0's original keeps the next call's words in preset frame
    slots: the two look the same from the original alone, and a rule that flags the first flags the second, the
    only committed equivalent it flags). The real callee's pop count is what decides: a rewrite that declares an
    indirect call with arguments should be checked against the callee's own source.
  - `vstatic` (crash2, 2026-11-02; native mode): the gap above was a real bug. 0x0013d7b0 declared
    AnimationPhaseMatchedTrack::vfunc_7 (a plain `ret`) with three arguments; clang's caller re-reserved 12 bytes the
    callee never popped, its esp-relative -O0 frame was read 12 bytes off, and the Wine build appended a driver entry to
    the wrong object (the play3 crash in CCharacterGolem::vfunc_3, journal crash2). The two shapes are told apart by the
    whole original function, not the call site: `tools/vcall_scan.py`'s stack-depth model gives every indirect call a pop
    variable (0..the words pushed in its straight line), every `ret` must be at depth 0 and paths must agree where they
    join; the assignments that satisfy that are the call's feasible pops (0x0013d7b0's slot 7: {0}, because 0x225e00
    pops 16 after it; 0x0024da50's slot 3: {0}, because 0x25fb00 pops the `effect` word). In native mode, the bytes
    clang's code says our k-th call pops (`clang_pop_after`) must be one of the original k-th call's feasible pops, else
    the `vcall` message. Unresolved functions (an `and esp` frame, a switch, more than 50,000 assignments) and
    unconstrained calls are not checked. `tools/vcall_scan.py` runs the same comparison statically over a Wine build's
    objects (all of HEAD on 2026-11-02: 5,411 paired indirect calls, no finding but 0x0013d7b0; two false positives, a
    helper not inlined by clang (0x001050d0) and an `equiv-conv` register argument (0x001e5720)).
  - `hoist` (integ3 chk3, 2026-11-19): MSVC hoists a word that both sides of a branch pass to their own call above the
    branch (0x00081b20: `push 2; je L; call [edx+0x40]; ...; L: call [eax+0x40]`). The model's pop variable only counted
    the words pushed in the call's own straight line, so both calls got {0} and clang's `vf16(2)` failed as "4 bytes that
    belong to another call". Now the words pushed after the last call before a conditional jump also count for the
    straight line that falls through it and for the one that starts at its target (feasible pops of the two calls: {0, 4};
    a declaration with 8 bytes still fails, case `0x00081b20_native_hoist_wrong`). The wider domains passed the 50,000
    cap of the brute-force solver (622,080 combinations for 0x00081b20), which is replaced by an exact one: the equalities
    are reduced to row echelon form and only the free variables are enumerated (the pivots follow and must lie in their
    domains). With `hoist` off it gives the old model's feasible sets for every function the old one resolved (30,559 of
    30,836 XBE functions, identical) and resolves 89 more. Cases `0x00081b20_native_hoist[_off,_wrong]`.
  - `clangadj` (integ3 chk3): `clang_pop_after` reads clang's re-reserving `sub esp, N` after a callee-popped call, which
    exists only where the prologue reserves the outgoing-argument area. A function that can't reserve it (a base-pointer
    frame, `and esp, -8; sub esp, N; mov esi, esp`: 0x00081b20) opens an area before each call (`sub esp, 4; mov [esp],
    x`) and, for a caller-popped one, releases it right after; the forward scan then took the NEXT call's `sub esp` for
    this call's pop (0x00081b20's `call [eax+0x2c]` (no argument) as 4 bytes) and, for a call with arguments, missed its
    own (with `hoist` alone, slot 16 declared with 8 bytes read as 4 and passed). Told apart by the function's own code
    (some `sub esp` after the prologue's that does not follow a call): there, a call's pop is its own area (the `sub esp`
    and pushes back to the previous call), 0 when an `add esp` follows it. The tree has 21 such functions (a by-value
    struct argument copied onto the stack, `mov eax, esp; ...; mov esp, ecx`, is the usual reason); every caller-popped
    call in them is a direct one, which `clang_pop_after` doesn't read, and the last call before an epilogue (`lea esp,
    [ebp-N]`, `mov esp, ebp`) is read like any other (0x00081b20's `call [eax+0x18]`, 8 bytes, which the old scan left
    unread at the `lea esp`). `tools/vcall_scan.py`'s solver is checked against the brute force it replaced, kept as
    `_solve_brute`, by tests/test_vcall_scan.py (random systems, and the systems of 4,000 XBE functions).
  - `thiscallpend` (integ3 chk3): a word pushed before a virtual call that a later `add esp` releases was taken for the
    virtual's caller-cleaned argument (`pending_use` "caller"). A virtual called with `this` in ecx is `__thiscall`, whose
    callee pops its own stack arguments (an MSVC member that leaves them to its caller is `__cdecl` and gets `this`
    pushed): so when the release comes after a direct call, the words were that call's, pushed early (fix126's source
    for 0x002b2040: `push [esi+0x3c]; call [edx+0x4c]` (IsFrozen, no argument); ...; `call FUN_002899e0; add esp, 0x20`
    releases its 8 words, the early one included). The original's call then takes none, and an MSVC object whose k-th
    call passes words (a declaration with an argument) fails with the `vcall` message too, which `vcall` itself leaves
    out for an original call that takes none (above). Not applied when the last word pushed is the object the vtable was
    read from (`mov eax, [esi]; push esi; call [eax+N]`: a `__cdecl` member, ecx holding the same object by chance).
    Cases `0x002b2040_[wine_]thiscallpend[_off,_wrong]`; must-pass `0x002de520_thiscall_own` (its --wine run fails at HEAD on a call target, a source matter) and
    `0x002de3f0_[wine_]thiscall_own` (a virtual that pops its own word before `push ...; call f; add esp, 4*k`: pending_use
    gives None at 0x002de558 (the pops after the clean-up end its walk) and ("callee", 3) at 0x002de4c4; the rule needs
    "caller" and leaves both alone).
  - `msplit` (integ3 chk3): vsplit (round 22) for MSVC mode. An indirect call with words pending that nothing in the
    original's code assigns (0x00264050 with fix126's D146 source: `push 1; call [ebx+0x40]` (slot 16); `call
    FUN_0026fd50` (cdecl, balanced); `call [ebx+0xc]` (Read, three words): slot 16's implementations pop 0, 4, 8 or 12
    across the vtables, so the code alone can't tell whose the 1 is). The original is re-run with the split our MSVC object
    makes: its own pending pushes at that indirect call. Cases `0x00264050_[wine_]msplit[_off,_slotint,_noword]`.
  - `splitpin` (integ3 chk3; rev5, the lead's D153): a vsplit or msplit split counts as the original's only when it is
    pinned: the first later call whose stack arguments include a word the split left to it is a direct call of a function
    of the image (its arity fixed by its own code), not another indirect call or a fuzzed pointer. An unpinned split is
    taken from our own code, so (fail closed): the original is still re-run under it and a difference there fails (the
    split most favourable to us still differs); an input that agrees is never compared (`msplit_unpinned` /
    `vsplit_unpinned`), and a run with any such input is `unsupported`, class `split_unpinned`, in the status, so
    proves(), wine_gate.judge and the x64 gate all refuse it whatever promotable rule applies. A re-run that does not
    balance keeps the first comparison's differences: the input fails. Without the pin a wrong declaration that keeps the
    push pattern passed (`0x00264050_msplit_noword` came out promotable under a per-input set-aside: rejected). Committed
    proofs whose runs used an unpinned split are unproven again (D153) until class evidence (`// vclass:`) pins them.
    `EQUIV_OFF=splitpin` is a development switch only: a run made with it proves nothing (equiv_off is recorded and both
    gates refuse it). Cases `0x00296160_native_vsplit` (unsupported/split_unpinned), `_wrong`, `_off`.
  - `vclass` (integ9, D177): class evidence pins a split. `// vclass: +0xOFF .?AVClass@ns@@ EVIDENCE` states that the
    object of the original's `call [reg+disp]` at entry+OFF is a Class or derives from it, EVIDENCE saying why (the
    writers of the word the object comes from: reviewed, as `// pre-callers:`; rev5's floor: it cites at least one
    address, `0xADDR` or `FUN_ADDR`, and each is a function start or a vftable of the XBE). The checker resolves it against the XBE:
    every class whose RTTI lists Class as a non-virtual base (and Class) has one vftable at Class's subobject offset, and
    the function in slot disp/4 pops the same N bytes on every `ret` (a `_purecall` slot, an abstract class's, is skipped;
    a tail jump through the object's own vftable, `mov eax, [ecx]; jmp [eax+D]` with ecx untouched, takes slot D/4's
    pop; any other tail jump is unknown); N must be one of the pops the original's own stack model allows there. A line
    that doesn't resolve fails level 2 (`vclass_bad`). A split at that call is the original's exactly when it takes N
    bytes (else it stays unpinned). The lines and what they resolved to are in the checker view. Pinned so: 0x000b0a50
    (+0x6f, +0x76: core::IControllerInputPoint), 0x00272df0 (core::DriveRequest, core::Drive, core::IDriveErrorCallback),
    0x00296160 (pure3d::d3dContext, scenegraph::Node). Cases `0x00296160_native_vclass[_off,_mispin,_noslot,_wrong]`;
    tests/test_vclass.py.
- (round 17, cl5) Three gaps native14 found, each switchable (`EQUIV_OFF=name`; `RELOC_OFF=thisdecl` / `COMPARE_OFF=thisdecl`
  for compare.py and verify_relocs). Old behaviour = `EQUIV_OFF=ftolexact,ptrext,thisdecl`.
  - `ptrext`: the bytes a callee reads through a pointer into the caller's frame. The extent of a scalar or unknown
    pointee grew over the words the function itself wrote, starting at the pointer: a local whose first words a callee
    fills (`ev.id.FUN_0027af00()`, a constructor stub) and whose later words the function stores (`ev.type = -1;
    ev.value = 0`) stopped at word 0 and only that word was compared. Now a leading run of callee-written words (up to
    ARRAY_WINDOW) is stepped over when the function's own stores follow it. native14's stop 38: `equivalent/0x0027dca0`
    passed its listeners `{id}` instead of `{id, type -1, 0}` and the listener switched on garbage (pre-fix source =
    `tests/equiv/cases/0x0027dca0_event_words_wrong.cpp`: EQUIVALENT at 3000 inputs before, `the local passed as
    argument 1 differs at +0x8 (0x0, expected 0xffffffff)` now).
  - `ftolexact`: float comparison is exact by default. The original runs the x87 at 53-bit precision (control word
    0x027F; docs/wine-float.md) and both emulated runs write that word, so equal arithmetic gives equal bits and a
    1-ULP difference is a real one: the Wine build reproduces the original's rounding bit for bit or it drifts
    (native14's camera y). `_feq` is `==` (+0 and -0 are different); a returned `st(0)` is compared over its full
    64-bit mantissa (`st0raw`), the control word at return must match, and the "same float but for the last bit" rule
    for stack words is off. An explicit tolerance in a directed-input search is unchanged. Unicorn honours the
    precision bits (`build/cl5/pctest.py`). This changes verdicts; the flips are listed in `build/cl5/flips.txt`.
    `tools/equiv_replay.py` compares through `equiv.compare_runs`, so recorded-state replays are exact too.
  - `thisdecl`: a callee our source declares as a free `__cdecl`/`__stdcall` function (not a member, not
    `__fastcall`) that the original's callee takes `this` in ecx (its body reads ecx before writing it, found by
    `Program.reg_inputs`, or it is in a vtable). Byte-identical code can't show it (the caller's ecx happened to hold the
    right value), the Wine build passes the first argument there. `compare.py` reports status `thiscall_decl` for such
    an exact match (so farm promotion, which wants `match`, drops it), `verify_relocs.check` the issue
    `free_decl_of_thiscall`, equiv.py a level-2 issue of that kind. A callee with an `// equiv-conv` line and CRT
    helpers (`__aullshr`) are left out. native14's stop 37: `matches/0x00042930` (`void __stdcall helper(int, float)` for
    the member 0x00042890); the pre-fix sources of 0x00042930, 0x00042960, 0x00336f10 and 0x00337330 all report it.
    `build/cl5/thiscall.json` has the sweep over `equivalent/` and `matches/`.

- (round 18, cl6) **Native mode**: `equiv.py SRC 0xADDR --native` (`verify(native=True)`, `tools/equiv_wine_sample.py` for
  lists) compiles the source the way the Wine build does (`tools/clang_probe.py`'s `msvc` configuration: clang i686
  `-O0` x87, `compat/native.h`, `hulk_freg` = `double`) and runs that COFF object against the original in the same
  harness, calls included. Before, only leaf functions could be run (calls hit wild jumps and argument-count errors).
  What the harness had to learn about clang's object:
  - the MSVC object of the same source names the function under test (`pick_symbol` by byte similarity could pick a
    constructor the function calls) and its symbol bindings are reused (`natmap`: clang's code pairs badly with the
    original's, so type descriptors, vftables, literals bind as the proven MSVC object has them; section symbols such as
    `.rdata` stay local data; functions the object defines run in place). Level 2 is not applied to clang's object.
  - clang reserves the outgoing-argument area in the prologue and stores arguments with `mov [esp+k], x`; a callee that
    pops its arguments is followed by `sub esp, N` (or, before the epilogue, a smaller `add esp`). `CodeView.clang_pop_after`
    reads that for indirect calls, direct calls take the words of our declaration (or the original's count for C names and
    `...` calls), `sub esp, N` is not a frame allocation to track, and an `add esp` far on is the epilogue, not cleanup
    (`clangpop`). A declaration that pops differently from the real callee is still reported (`abi_mismatch`, `vcall`).
  - bool results: clang tests bit 0 only, the original the byte; a callee declared `bool`, or a call followed by `test al, 1`,
    returns 0/1 (same branch; `boolret`), and a function returning `bool` compares by truthiness (`natbool`). `eax` of a void
    function reached through a vtable is not compared (`natvoid`): native callers are compiled from sources that declare it void.
  - destructors: clang omits the last vptr store of a trivial `~Base() {}`; a final `[this]` difference between two vftable
    addresses in a destructor is not reported (`dtorvptr`). Words only a stub's speculative window fill wrote and scalar
    pointee windows behind the declared size are compared where both runs wrote them (`natwin`: clang orders locals
    differently). An original that fills thousands of elements with one `rep stos` where clang's loop outruns the step
    budget is inconclusive (`ours_slow_rep`).
  - a float return mismatch where ours is the original's `st(0)` rounded to 24 bits is labelled "unrounded-return class"
    (the by-design native15 difference); the verdict stays `fail`.
  - triage aids: `EQUIV_TRACE=1` (instruction trace and stub lines of our run), `EQUIV_DUMP=1` (calls of both runs on a
    failing input), `EQUIV_MAXFAIL=N` (do not stop at three failing inputs), `X87DBG=1`.
  - more of clang's object: `frame_of` (the prologue of the function holding the call, `push eax` frames included) so
    `add esp, X` before the epilogue is read against the right frame; a callee whose pop is unknown follows our declaration;
    the original's word count is reused for C-named callees, `...` calls and indirect cdecl calls; a library routine the
    original calls as `__CI<name>` with st(0) arguments (`__CIasin`) is the same call as clang's `asin(double)`
    (`natci`, the stack doubles become the x87 arguments); `testb $1` over a byte that is neither 0 nor 1 makes an input
    that differs inconclusive (`boolub`: a bool field of fuzzed memory is undefined natively; since chk1 only when the byte
    explains the difference, `boolexpl`).
  - **`_strcmp` was bound to the XBE's `_wcscmp`** (0x346e5a): the CRT probes (`abc`/`abd` shaped strings) cannot tell a
    wide compare. A fourth probe (equal one-byte strings with different bytes behind the NUL) fixes it
    (`crtprobe`); the table is cached in `build/equiv/crt2.json` (`_strcmp` 0x3473c6, `_strcpy` 0x346f3e now found).
    MSVC mode never reached it (MSVC inlines strcmp).
  - **x87 math** (`x87math`): `exp`, `sin`, `cos`, `tan`, `atan`, `atan2`, `sqrt` called by our code run the instruction
    sequences MSVC 7.1 inlines (and native15's `crt_glue.cpp` uses) in a scratch Unicorn machine at control word 0x027F;
    the result comes back as the full 80-bit st(0). Unicorn 2.1.4 (QEMU 5) implements fsin/fcos/fptan/fpatan/f2xm1 with the
    host's double libm and rounds their results to 53 bits whatever the control word (real x87: 64-bit results), so
    for sin/cos/tan/atan/atan2/sqrt this is the same value Python's `math` gave; `exp` is a sequence of 53-bit steps and
    differs from `math.exp` in the last bit for roughly one input in three (`matches/0x0009f760` native: EQUIVALENT with
    the sequence, `returned 1.0136074813942127e+23, expected ...107e+23` with Python). Residual: the missing 11 mantissa
    bits of the transcendental results (a real CPU's st(0) feeds the next 53-bit operation with them; a double rounding at
    one operation in ~2000) and `fsin` of |x| >= 2^63; not measurable here (no x86 hardware; Rosetta computes fpatan with
    the host's atan2). `pow`, `log` & co. are library routines (a callee in the original, stubbed) and stay Python.
  - **Sum order**: MSVC 7.1 reassociates float sums, so an MSVC-mode pass cannot show the order clang computes is right;
    native mode can. native15's parked `0x0022ff50` (hulk_freg) is EQUIVALENT natively at 3000 inputs (its MSVC-mode run
    differs: `hulk_freg` is `float` there); summing the endpoint distance in the other order fails natively. The parked
    `0x0009fb20` fails in MSVC mode on the order of its final sum (MSVC inlines exp itself, so the Python model was not
    the cause), and natively on two things only: the by-design 24-bit rounding of the float return and the x87 register's
    larger exponent range (a `double` local holds inf where the original's st(0) holds 1e434; 35 of 3003 inputs, all
    `exp` of a huge argument; with a `double` return the other 2968 agree).
  Findings that are real native differences (not harness gaps) fall in a few classes: explicit `(float)` casts of register
  values that MSVC 7.1 drops (0x0033ed90, 0x00150a10), float locals the original keeps unrounded (needs `hulk_freg`),
  unrounded float returns, an operand read before a call where the original reads it after (evaluation order: 0x001247d0,
  0x00207580), and a tail `jmp` whose callee reads the caller's stack words (0x0024b0c0). `build/cl6/native-sample.json`
  has the sample, `build/cl6/native-recheck.txt` the sources to re-check.

- (round 19, cl8) **Native-mode gaps nf1 found** (`build/nf1/notes.md`), each switchable with `EQUIV_OFF=name`, each with
  a passing case, an `_off` case (the gap is real without the change) and a deliberately wrong source in
  `tests/equiv/cases/*_native_*`. MSVC-mode verdicts are unchanged: all rules except `tailfret` and `sretret` are
  gated on `--native`, and those two only change what the original's own code shape decides (re-run of the MSVC-mode
  regress suite: same verdicts).
  - `tailfret`: `call Get(); ...; jmp Calc` - a tail `jmp` to a function leaves *its* result as the return value; the
    earlier call's st(0) is only consumed if the target takes x87 arguments (`float_ret_after` treated it as a float
    result, depth 1 vs 2; matches/0x000354c0, and the "x87 depth at return 7, expected 0" of 0x2a960, 0x39c60,
    0x2fa6b0).
  - `sretret`: a call whose code reads `[eax]` right after it, with a local pointer as first stack argument, returns that
    pointer in eax (MSVC's hidden-pointer convention; clang reads the sret slot instead). 0x001e0230.
  - `natfill`: clang places `char buf[257]` at any address; the stub's one-byte out-parameter fill (meant for a lone
    `char found`) widens to the bytes up to the next address-taken local, a stored byte, a save slot (and a directed
    input's word overrides apply). 0x0026f7b0 (the "W:" directed string).
  - `boolub` (extended): `movzx esi, bl; and esi, 1`, clang's bool normalisation on a pass-on, makes a differing input
    inconclusive when the byte is not 0/1 (fuzzed memory is no bool). Not a change in what is compared, 0x0002e910. (chk1:
    the counterfactual run that keeps the byte as it is agrees there, so it stays inconclusive.)
  - `natnarrow`: (a) the original's dword load of a stack slot it wrote only partly (`mov [esp+16], dl; mov edx,
    [esp+16]; push edx`) is a byte/word argument (upper bytes stale, the callee reads the low byte); (b) a callee our
    source declares with `bool`/`char`/`short` parameters is compared on those bits (trust: the declaration). 0x001e14b0.
    Decision: the callee reads only the low part, so the upper bytes are not behaviour. A bool byte that is not 0/1
    on either side stays inconclusive (above).
  - `cdecl0`: words pushed to a cdecl callee that reads no stack word (the stripped debug `printf`, 0x0028fcc0) are
    not compared; the original's count is a guess when the cleanup is shared (0x001c9160, 0x002bc790, 0x002deca0).
  - `tailarity`: the original's `jmp g` (g cdecl) passes the words g reads from the wrapper's frame; a source that
    declares fewer parameters now fails with `argument 2 is ..., expected ...` instead of `2 argument words, expected 0`
    (0x0024a370, 0x0024b0c0's case message); declaring the full list passes (0x001e8800).
  - `ctorvptr`: a constructor whose base is built by `Base((init(), *this))`: clang stores the base's vptr before the
    init call; a vftable store to this+0 before a call is not compared, the final vptr is (0x001a5e50).
  - `nrvo`: a struct-returning function's hidden pointer is placed in the caller's argument area on both sides
    (`sret_words`), so NRVO in clang (the named local is the return slot) and the original's local-then-copy see the
    same buffers; writes into the slot before the last segment are not compared, the bytes the original wrote there
    are compared at return ("the returned struct differs at +0x4"). 0x000a92c0.
  - `convshare`: **the equiv-conv gap.** Native mode can compare sources with `// equiv-conv`; nothing needs a thunk. The
    original of a function under test with a conv note runs on a converted *copy* of the input (`_conv_input`), and
    `nargs_by_call`, the original's word count per call that clang's direct/`...` calls reuse, was created inside the
    run, so ours never saw it (`2 argument words, expected 5`). It is created with the input now. 50 sources: 27 pass at
    60 inputs (was 0); the rest are other classes (floats, timeouts, indirect cdecl arity guesses).
  - `nansign`: `x *= -1.0f` is `fchs` for MSVC 7.1 (flips a NaN's sign) and a multiply for clang (x87 keeps the NaN
    operand's sign). In IEEE terms they differ, but only for NaN inputs; the game's own data are not NaN (the fuzz
    pool is). Decision: an input whose only differences are NaN-sign words (segment writes, pointee words, argument
    words, the returned struct) is counted inconclusive (`statuses.nan_sign`), never equal; any other difference still
    fails. 0x00301410 (35 sources have the pattern). Float returns were already NaN-agnostic (`_feq`).
  Not done: the indirect cdecl arity guess (an original call through `[esi+4]` whose deferred cleanup makes it count the
  next call's words, 0x0021acc0) and stale-stack reads (an uninitialised local stored by one side as `0x5a5a5a5a`, the other
  as stale data: 0x003272f0) - both done in round 20 below - and the 49 `vptr-loaded-before-call` cases (no C++ spelling).

- (round 20, cl9) **The gaps fx25 and cl8 left open**, each switchable with `EQUIV_OFF=name`, each with a passing case, an `_off`
  case (the gap is real without the change) and a deliberately wrong source in `tests/equiv/cases/` (`regress.py`, "round 20").
  - `xlocal`: **an array overrun into another local is undefined behaviour.** 0x00359a80 (seeds 4693, 5061 at 20000 inputs): with
    `n = 13` the original writes `dist[12]` past its 12-entry frame array into the slot MSVC also uses for a spilled pointer
    difference, and reads it back through the array index. The decision: an out-of-bounds frame write by the *original* cannot be a
    behaviour our source must reproduce (its result is the frame layout's, and no sane source reproduces MSVC's spill slots), so the
    input is never counted equal; it is `statuses.frame_overrun`, inconclusive. The checker has no array extents (no symbols for
    locals), so the rule is phrased on what it observes: each store to a frame word is classed *indexed* (through an index
    register, a pointer or a string instruction: an array element) or *plain* (`[esp+k]`: a named local), and a word that both
    kinds wrote and that is then read with the kind of access that did not write it last (`fld [esp+ecx*4+0x3c]` over a word the
    spill `mov [esp+0x6c], eax` wrote) marks the input. An indexed access whose index register is 0 counts as plain: element 0 is
    inside the array's extent, so its word is the array's own (without this, 0x0008e880's `arr[0]` set by name and read by
    `[esp+edi*4+0x20]` marked 21 of 72 inputs). A store or load through a pointer register at the exact address of a local whose
    address the function took with `lea` is plain too (`lea ebx, [esp+0x10]; mov [ebx], esi`, 0x002165c0: first version marked all
    98 inputs and made the source `unsupported`; found by the MSVC-mode sweep below). It is deliberately conservative: a legitimate `arr[3] = sentinel` between
    a loop that fills `arr` and a loop that reads it is also marked (inconclusive, never equal, and only when the original does
    that). Not marked: reads by string instructions, words written only by one kind. The original only (ours is not consulted).
  - why 77% of 0x00359a80's inputs are inconclusive: the fuzzed `*pcount` is huge on about a third of the inputs, so the original's
    loop runs out of steps (`timeout` 931 of 2558 at 3000 inputs; the `smash`/`wild` ones are 123 each), and the discovery runs of
    the small-count machinery count as inconclusive attempts as well as the retries that complete. The count planter
    (`smallcount`, plants 1-4) does not engage at all for this function: the count is kept in a frame slot
    (`mov ebp,[eax]; mov eax,ebp; mov [esp+0x34],eax`) and the register copy loses the load's pc, so the "load that fed the loop
    bound" resolves to the stack reload, which is excluded. Propagating the pc through the copy makes the planter work (48/48 rescued)
    but the random phase then stops at 199 inputs (its 20% inconclusive-rate rule counts the rescued ones) with less coverage (56/72
    against 65/72), so it was **not** adopted. Planting 5-12 elements for one count in four (like `diffwide`) changed nothing. A
    follow-up would be to stop counting rescued runaways toward the cap. Not changed in this round.
  - `tailx87` and `cintrin`: **a tail `jmp` into a CRT helper that takes x87 arguments.** 0x00261bb0: the original `call`s
    `__CIfmod` (`mov edx, <descriptor>; jmp __cintrindisp2`, 0x0034777a) and returns; MSVC compiles the same source to a tail `jmp`.
    Two gaps: (a) `x87_args` scanned the helper's first instructions, which are `mov edx; jmp __cintrindisp2`, whose dispatcher
    saves st0/st1 behind its first branch, so the helper "took no x87 argument" and the stub left both operands on the x87 stack
    (depth 2, the result lost); `cintrin` reads the `__cintrindisp1/2` name: one or two x87 arguments. Note this changes every
    caller of a `mov edx; jmp __cintrindispN` thunk, in MSVC mode too (their x87 arguments are now compared, the stack is
    right); (b) a tail stub took the wrapper's own stack words as the callee's arguments ("5 argument words, expected 0") and no
    x87 arguments; `tailx87` gives a tail `jmp` to a callee that takes x87 arguments and reads no stack word zero words and the
    x87 arguments, like the call. `tailfret` (round 19) is the neighbouring rule (a jmp to a function whose result is the return
    value).
  - `cleanframe`: **the indirect cdecl arity over-count.** 0x0021acc0: `add esp, 0x40; pop ebx; add esp, 8; ret` - `cleanup_after`
    took the `add` before a `pop` of a callee-saved register for the epilogue and subtracted the frame (8 bytes), so the first call
    of four sharing the cleanup counted 2 words and the next 6. The frame is released on its own after the pops here, so the first
    `add` is argument cleanup only and nothing is subtracted. (When the epilogue merges the frame into that `add`, as before, the
    frame is still subtracted.) Applies in MSVC mode as well.
  - `uninitmask`: **stale data from an uninitialised slot.** 0x003272f0: the original saves a count in `push ecx`'s reserved slot
    on a path where it only ever holds the caller's `ecx`, and writes it back after a stub changed the flag; ours holds
    `0x5a5a5a5a` there. The original reads a frame word nothing wrote (not a stored word, not a stub fill, not a saved register,
    not an argument): undefined behaviour. When the original did that, differences that are exactly the uninitialised word (ours
    holding the fill pattern, "was 0x5a5a5a5a, expected X" / "unexpected write (0x5a5a5a5a)", or the original's value being what
    it read from that slot) make the input inconclusive (`statuses.uninit_read`), never equal; any other difference still fails, and
    so does the same wrong value when the original read nothing uninitialised. Not covered: a local the original had *zeroed*
    and ours leaves unset (a real difference), stale data from earlier pushes the original did not read directly.
  - **Verification.** `regress.py` through the queue: 272/273 (the 258 earlier cases, 13 new for the five rules and 2 for the
    `xlocal` false positives found by the sweeps); the one FAIL, 0x000ffef0_compare_chain, is a 1-ulp float difference on mac2 only
    and fails the same way with the round-19 checker there (it passes on mac1 and the laptop). `test_equiv.py` 14 ok, `replay_regress.py`
    16/16. The two coverage-threshold dips under load (0x002cb2b0, 0x003037f0) pass when re-run alone.
  - **MSVC-mode verdicts** (sample of 900 `equivalent/` sources, 60 inputs, round-19 against round-20 checker): 899 equivalent, 1 fail
    (0x000a4450, which the round-19 checker fails too). `xlocal` marked 0x001c3030 (55 of 81 inputs: a struct local filled by
    pointer and `rep movs`, then fields set by name and read through the pointer: conservative, the 26 others pass) and 0x00280d90
    (11 of 70); no source changed verdict. `uninitmask` marked none; `cleanframe` only changes sources whose original has
    `add esp, N; pop <saved reg>; add esp, frame; ret`; `cintrin` changes the callers of the two `mov edx; jmp __cintrindisp1/2`
    thunks (0x0034777a `__CIfmod`, 0x0035b0a0): `equivalent/` has 3 (0x00261bb0, 0x002899e0, 0x002a5290; the latter two keep
    `equivalent`). Native mode: of the 262 sources cl8 left failing, 5 now pass at 60 inputs (0x0021acc0 `cleanframe`, 0x003272f0
    `uninitmask`, 0x002618a0 and 0x0033b800 `cintrin`, 0x00092390 with one `frame_overrun` input hiding the old "ebp not preserved
    the same way" - re-run these at 3000 inputs before use); the other 253 are unchanged.
  - **Re-checks at 20000 inputs, 1200 s** (queue): 0x00261bb0 (fx25's work source) **passes**, 20003 inputs, 2/2 edges;
    0x00359a80 (native16's source, `build/fx25/start`) **passes**, 11399 inputs, 0 failed, 67/72 edges, with seeds 4693 and 5061
    now `frame_overrun`. Its 77% inconclusive rate is unchanged (8791 of 11402; 7766 `timeout`, 1022 `stack_smash` + `wild`). Both
    sources are in `build/cl9/pending/` with the STATUS line (not in `equivalent/`).

- (round 21, cl10) **Native-mode gaps nf2 left open** (the Wine-build sources failing `--native` at 60 inputs,
  `build/cl10/nf2open.txt`), each switchable with `EQUIV_OFF=name`, each with a passing case, an `_off` case and a
  deliberately wrong source in `tests/equiv/cases/` (`regress.py`, "round 21"). `natsteps` and `retwidth` are
  `--native` only; the others apply in MSVC mode as well (sample below).
  - `natsteps`: clang -O0 runs about 4-8x the instructions MSVC's code needs for the same source; in `--native` ours gets
    8x the original's step budget (`NATIVE_STEP_MULT`, was 2x; the original's budget is unchanged). 12 of 23 nf2 timeouts
    passed with a bigger budget. 0x000f7790.
  - `repstep` (integ3 chk3, 2026-11-19): Unicorn charges one step per iteration of a rep string instruction (`rep movsd`
    over 100 words: 101 code-hook calls, and the count stops mid-instruction), while the element loop our source writes
    for the same copy takes about 4-6 instructions per word, or per byte. Ours' budget was a multiple of the original's
    budget only, so copy-heavy inputs ran out of steps on our side alone ("original ret but ours timeout"). The original's
    run now counts the bytes its rep instructions moved, stored or compared (`rep_bytes`, element size from the mnemonic),
    and ours gets `min(4,000,000, rep_bytes * 8 * mult/2)` more steps (`REP_STEP_PER_BYTE`; mult 2 for MSVC, 8 natively).
    A budget, not a comparison: ours is compared in full, and code that runs away still runs out (case `_slow`, a busy
    loop per word). `level3.rep_allow_max` reports the largest allowance. MSVC at 3,000 (were all "ours timeout"):
    0x000bc900, 0x00201cd0, 0x00219390, 0x0027b270, 0x002c8730, 0x002de790 equivalent; 0x00231690 still fails on another
    cause (a fuzzed allocation overlapping the source array). Cases `0x002c84a0_repstep[_off,_slow]`.
  - `vptrkeep`: **a vptr loaded before a stub and used after it.** `mov esi, [item]; call F; call [esi+0x24]`: every stub
    replaces all non-stack memory (`_perturb`), so a source that loads the vptr after the call (clang, or MSVC where the order
    of evaluation is open) reads a fuzzed word where the original used the real one - stub havoc, not behaviour (the 49
    `vptr-loaded-before-call` sources rounds 19-20 left). The original's run tracks registers loaded from memory before a
    stub and used as `call [R+k]` (or `call Q`, Q loaded from `[R+k]`) after it; when no call in between can write that
    word, the input is re-run with the word kept at its value from the epoch it was loaded in, on both sides (an overlay).
    "Can write" is decided per call: a known callee that writes no memory outside its frame (`callee_pure`, straight scan
    to depth 3, no indirect calls) or whose pointer arguments' written extents (`callee_writes`) miss the word; a virtual
    call writes no vptr; a constructor storing its vptr through `ecx` keeps the old model. Unit test `test_vptr_use`.
    Of 59 such sources, 31 pass at 60 inputs (was 8). 0x000cb6f0.
  - `helpers64`: the 64-bit integer helpers (`__allmul`, `__alldiv`, `__aulldiv`, `__aulldvrm`, `__aullshr`, `__aullrem`,
    `__allshr`) are executed for real on both sides like the other pure CRT helpers, so a source whose compiler inlines the
    operation (clang's mul/shift sequences) is compared by what it computes ("missing call" before). 0x00096d80.
  - `gstail`: `pop esi; mov ecx, [esp]; add esp, 4; jmp __security_check_cookie` - the `/GS` check reached by a tail `jmp`
    is skipped like the `call` form (the cookie in `ecx` is still checked). 0x001f6650.
  - `x87range`: `fptan`/`fsin`/`fcos` with an operand beyond +-2^63 set C2 and push nothing, so MSVC's code that pops the
    result runs on a shifted x87 stack for the rest of the run. No real angle is that big (the fuzz pool's are): an input on
    which the original did that and the sides differ is inconclusive (`statuses.x87_range`), never equal. 0x000a0fe0.
  - `retwidth`: in `--native`, a function whose return type is unknown or `int` (an `extern "C"` declaration) and whose
    every direct caller reads only `al` (or `ax`) of the result (`test al, al`, `movzx ecx, al`, `cmp al, imm`; at least one
    does; not reached through a vtable) is compared on 8 (16) bits: clang's `setbe al; ret` leaves 0xffffff00 above a bool,
    which no caller sees. The report says so (`return_note`). 0x000375a0.
  - `varcleanup`: an original call of a callee our source declares with `...`, whose `add esp, N` releases fewer words than
    were pushed (`push n; push fmt; push 0x20; push buf; call f; add esp, 4`: three slots are reused by the next call):
    every pushed word is the callee's (the variadic payload is compared), where the cleanup count used to cut the list.
    0x0007e740.
  - `wglobals`: a writable `.data` float the original loads like a constant (`fcomp [0x4c7df8]`) that other code stores to
    (`config/data.json` xrefs: a script setter such as `tvm_SetSpawnDistanceOnCamera`) is fuzzed like the other globals,
    so a source that hard-codes its load-time value now fails (it passed every input; level 2 only warned "missing a float
    constant"). 0x001f56b0, 0x0007a420.
  - Replay (`tools/equiv_replay.py`): a function with its own `// equiv-conv` places a callee's out-parameter in our dead
    argument slots without the original's liveness test (its slots hold different words); `REPLAY_OFF=ownconvdead` turns it
    off. 3 cases in `replay_regress.py` (0x0021ee70).
  - Capture/replay (cap2, the 27 functions the recorder could not capture; `tools/trace_capture.py`, `tools/equiv_replay.py`):
    all 27 were recorder or replay-model failures, none a source difference. 25 are captured and **agree** (67 calls), the other 2 are `agreed_partial` (below).
    Switches: recorder `HULK_CAP_OFF=stepbp,stackptr,ptrdiff,ptrdiffmem,bigargs`; replay `REPLAY_OFF=negentryreg,bigpop,vpop,ptrdiffmem`.
    `stepbp`: a guest stopped on a temporary breakpoint (a loop calling from one site) re-hit it at once. `stackptr`/`ptrdiff`/
    `ptrdiffmem`: a stack address, or a difference of a stack address and another address (`sub eax, ecx` with ecx = &local),
    held in a register or stored in the frame differs by the two stacks' offset and is not a callee write (0x92390, 0xa89c0).
    `bigargs`/`bigpop`: a by-value struct (`ret 0x2bc`): the fuzzing stub keeps the return address in the last argument slot,
    which the game's frame copy overwrote (0xb86b0, 0xba040, 0x1f6cd0). `negentryreg`: a bool-returning callee's eax held a
    stale stack address below the entry; its low byte is tested (0x000396a0). `vpop`: an indirect call to a real `ret N`
    function takes N from the callee, not from the call-site guess (a guess of 0 left esp 4 low and an esp-relative local read
    its neighbour: 0x000d3170). `unreturned` / `agreed_partial`: a callee the game does not come back from within the
    capture's budget (`HULK_CAP_SYNC`, 60 s: a thread entry's `fn(arg)`, a worker's job loop) ends the recorded call. The
    call is flagged `unreturned` and replay compares everything up to it through the `noreturn` path (the calls and their
    arguments, the writes before it); what happens after the call is never observed. Such a function reports **`agreed_partial`**,
    never `agreed` (per-session `partial` counts the calls), and a function with any partial call stays `agreed_partial`.
    Off: recorder `HULK_CAP_OFF=unreturned` (the old capture failure), replay `REPLAY_OFF=partial` (the call is then
    inconclusive). 0x00265390 (a worker queue loop, 3,756 calls recorded before it blocks) and 0x0026dc20 (calls
    `fn(arg)` and does not return) are `agreed_partial`. A capture of such a function holds the gate for minutes
    and everything called meanwhile is skipped, so give it its own session. 9 cases in `replay_regress.py`.
  - Tried here and not adopted then: `smashargs` (an indexed frame store past the return address counted as an overrun):
    no clean case at the time. x64t10 adopted it as `smasharg` (ec01c3faa, 0x002f4eb0's input 907); rev2 found that it set
    aside any difference on such an input, and chk1 restricted it (and round 8's smash, and `bool_ub`) to the differences
    the undefined behaviour explains (see "Inputs that are undefined behaviour" under Level 3 design). Decided **no change** (real
    differences): a reused stack slot / an uninitialised local read by ours (0x001f7320, 0x002f4eb0's `unitsName`).
  - **Verification.** `regress.py` through the queue with the round-21 checker: 297/299, then 299 after one case fix; the
    31 round-21 cases plus the fixed case pass again with the promoted `tools/equiv.py` (32/32). The case fix:
    `0x00081b20_ctor_returns_this`'s source (an older 0x00081b20) hard-coded `l2 < 225.0f`, where the original reads the writable
    global `DAT_0049b8a4`. `wglobals` now fuzzes that global and the case failed on every host (it passes with the
    round-20 checker). It is the same bug fx26 fixed in `equivalent/0x00081b20.cpp`. The case now reads the global and
    passes with both checkers (its purpose, `new (buf) Cue(...)` handing on the stub's eax, is unchanged). The other
    FAIL, 0x000ffef0_compare_chain, is the known 1-ulp mac2-only flake (round 20). It fails the same way with the round-20 checker there
    and passes on mac1. `test_equiv.py` 15 ok (new `test_vptr_use`), `replay_regress.py` 19/19.
  - **MSVC-mode verdicts** (the same 900 `equivalent/` sources as round 20, 60 inputs, round-20 against round-21 checker, through
    the queue): 894 equivalent, then 893. The only change is **0x002ece90**, a real difference that `wglobals` found. `ScaledVec::Set`
    scales by `flt_004d287c` (1.0 at load; other code stores to it). With 1.0 every product is exact. With any other value our
    build keeps `sz` unrounded (`fst [ecx+0x24]`) and sums in a different order, where the original reloads the three
    stored floats. The result is 1 ulp off ("this+0x28 was 0x460ade97, expected 0x460ade96"). The source needs a fix (it stays
    in `equivalent/` until someone fixes or demotes it). The other 6 non-equivalent sources (0x000d3170, 0x000f8970, 0x0018f6d0,
    0x00244430 fail; 0x00088020 unsupported; 0x000c9bd0 inconclusive) get the same verdict from both checkers.
  - **Native mode** (nf2's 328 open failures, `--native`, 60 inputs, both checkers, through the queue): 17 equivalent before,
    71 after (54 flips, none the other way); 253 still fail, plus 2 unsupported, 1 inconclusive and 1 compile error. These are
    60-input results: re-run a source at 3000 inputs before promoting it. Earlier, for vptrkeep alone, the 59 `vptr-loaded-before-call`
    sources went from 8 to 31 equivalent (`build/cl10/out/vptr59*.jsonl`).

- (round 22, cl11) **Wine-mode gaps nf3 left open** (the 195 Wine-build sources still failing `--wine` at 60 inputs after
  nf3's fixes, `build/cl11/nf3open.txt`): stack bytes and words the function does not own, compared as if it did. Each rule is
  switchable with `EQUIV_OFF=name` and has a passing case, an `_off` case and a deliberately wrong source in
  `tests/equiv/cases/` (`regress.py`, "round 22"). `fillsame`, `vsplit`, `purecall` and the stored-word half of `stackval` are
  `--wine` only; the others apply in MSVC mode as well (sample below).
  - `calleext`: **a local passed by pointer is compared only as far as the callee can reach.** `Program.callee_reads(target)`
    is a new over-approximating scan of a function (and its callees, depth 5): for each pointer argument (stack word or
    ecx/edx/eax) the bytes it reads or writes through it, with every escape tracked: a pointer stored to memory, used as an
    index, advanced in a loop (a register holding it on one path only is poisoned: any later use escapes it), used in other
    arithmetic, passed to an unknown or indirect callee, a negative offset, a frame address passed on (`f(&p)` with p holding
    the argument: the slots around a taken frame address escape). An escaped argument, an SEH frame (`[ebp+8]` with no `mov
    ebp, esp`) or an unknown callee leave the old comparison. Where the extent is known, bytes past it are not compared: they
    are the original's neighbouring locals (`FUN_00356bf0(r, az, pol, &d.x, &d.y, &d.z)` reads 4 bytes through each; clang's
    frame has other locals next to `d.z`). Direct calls only: a vtable slot's implementations are mostly unknown to the scan
    (slot 0x20 popping 8: 184 of 201). Unit test `test_callee_reads`. 0x002d21c0.
  - `nofill`: the same scan's write extent caps the stub's speculative out-parameter fill (0: none). A callee that only reads
    a vector (`FUN_002f0080(&p, &q, &box)`, a clip test) had its first word and up to 16 bytes "filled" on each side, by
    different rules for the original's argument area and clang's local copy. 0x002f0780 (and 0x002f05f0, 0x002f0d80, 0x002f1010).
  - `fillsame` (`--wine`): the fill of a pointer at an odd address was one byte, at an aligned one a word and more: `char
    buf[32]` sits anywhere in clang's frame, so `snprintf(buf, ...)` twice left different bytes in it. Ours now writes the bytes
    the original's fill wrote, at the same offsets from its pointer, within the room ours has (not over its own data, a save
    slot or the next local whose address it takes). 0x001ca430.
  - `stackval`: **the address of a local stored in memory** (`lea ecx, [esp+8]; mov [fs+0x14], ecx`, a Lua block linked into
    its function state for the callee to find). The callee can read the local through the stored pointer, so the local is now
    compared at the next call like a local passed by pointer (`the local whose address is stored at X differs`, both modes:
    MSVC mode did not compare it at all). Only words stored since the last call count (a global still holding the address
    of a local whose scope ended, from a stub result stored long before, is not a live object: 0x000c3900 in the MSVC
    sample), and natively, past the local's first word, only bytes written since the last call (its type is unknown and
    clang's neighbours differ). In `--wine` the stored word itself, a stack address on both sides, is not compared (frames
    differ). 0x0021e080, 0x0021e300 and the other Lua parser block functions.
  - `crtarity`: `__RTDynamicCast` (5 words) and `__RTtypeid` (1), CRT routines `tools/platform_map.py` identifies by hand
    whose SEH frames stop `callee_stack_args`. `dynamic_cast<T*>(src->GetEntity())` compiles to `push 0; push T; push S; push
    0; call [vt+0x10]; push eax; call __RTDynamicCast; add esp, 0x14`: the four early words are the cast's, where the original's
    run gave them to the virtual call (ours passes it none: "argument 1 is 0x5a5a5a5a"). 0x000f1ab0.
  - `vsplit` (`--wine`): **who takes the words pushed before an indirect call is sometimes open in the original's code**
    (`push b; push a; push 0; call [dev+0x48]; push eax; call [vt+0x20]`: a and b are the second virtual's, pushed early; the
    code is the same if the first takes all three). Before, the original's run guessed that the first callee pops them all.
    When that guess had no evidence (no cleanup, no later call that pops them, no `ret N`) and the sides differ, the input is
    re-run with the original's callee popping what clang's `sub esp, N` after our call says our declaration gives it (fewer
    words than were pushed; the rest stay pending for the next call). The original's own stack balance and every later call
    are still compared. Before the re-run, a trial run of the original alone with that split must return with the same stack
    pointer and callee-saved registers as without it; otherwise the first comparison stands (without this check, a split
    the original's code can't have sent its run wild and turned four real failures into inconclusive inputs: 0x000f0e60
    below, case `0x000f0e60_native_vsplit_wrong`). `vsplit_reruns` in the report counts the re-runs. 0x00296160.
  - `vslotkeep`: vptrkeep (round 21) kept the vptr word; a `call [R+k]` also reads the *slot* `[R+k]` of a vtable that lives in
    fuzzed memory, which the stub's havoc replaced. The slot word is kept at its value from the epoch R was loaded in (a
    vtable never changes; clang read the member-function pointer from the table before the call). 0x00296160.
  - `purecall` (`--wine`): no memory havoc after a call that writes nothing but the stack: `callee_pure`, or `callee_reads`
    showing writes only through pointer arguments that point into our frame here (a copy constructor building a by-value
    argument, `Vec3::Transform(&v)`). The original reloads `this->slots` after such a call where clang loaded it before; in the
    game both read the same word. 0x001fe000.
  - `uninitarg`: an argument word the original never wrote (the harness's fill pattern, not in its written set): the padding of
    a by-value struct whose copy constructor writes 10 of its 16 bytes. An indeterminate value no source can reproduce; not
    compared. 0x001fe000.
  - `narrowstruct`: natnarrow (round 19) stopped counting parameter words at a by-value struct, so `f(Name n, short v)`
    compared all 32 bits of `v` (clang leaves the upper half stale). The struct's words are counted now (sizeof probe). 0x001fe000.
  - `selfnarrow` (integ2, 2026-11-16): natnarrow covered the callees among our object's relocations, not the function's
    own recursive call; a function the original calls from inside itself now takes its own declaration for that call
    (the same trust as any callee's: the callee reads only the declared low bits). 0x0030a9d0 passes its char flag on
    (MSVC pushes the incoming slot whole, upper bytes stale). Cases `0x0030a9d0_native_selfnarrow` (equivalent),
    must-fail `_wrong` (another low byte) and `_off`. Enters the --wine view of 0x0030a9d0, 0x00306190, 0x00093600,
    0x001adeb0 (re-proved).
  - `tailthis`: a tail `jmp` to a function that returns its `this` (an adjustor thunk `sub ecx, 4; jmp ~XboxSaveDrive`) leaves
    that `this` in eax, as the call form already did; ours, a real call natively, returned it and the original's stub a fuzzed
    word. 0x002786e0.
  - `noeaxret`: a function with an unknown return type (a C name nobody calls directly) whose original run neither wrote eax
    nor reads it as an argument: what is left in eax is its caller's, not a result. 0x0035d200 (`fcos` into a global).
  - `fyl2x`: **an emulator bug.** Unicorn 2.1.4 runs `fyl2x` only for st(0) > 0 (`fyl2xp1`: st(0) + 1 > 0); otherwise it sets C2
    and leaves the x87 stack alone, where the hardware pops and leaves the invalid-operand NaN (log of a negative), -inf/+inf
    (log of zero, by the sign of st(1)) or the NaN operand. MSVC inlines `log()` as `fldln2; fxch; fyl2x`, so a fuzzed negative
    argument shifted the original's x87 stack ("x87 stack depth at return 0, expected 1"). The hook puts the hardware's result
    in (st(1) = R, st(0) = 2, so the instruction computes R * 1 and pops). Both runs, both modes. 0x0033b8d0, 0x00258f90.
  - **Real differences, not changed** (the source is wrong natively; MSVC mode passes because the bytes coincide):
    0x001f32b0 (`FUN_0024ace0` reads six stack words and passes them on; the source declares four and gives the other two to
    `FUN_00240750`, which takes none), 0x001e95c0 (the same `FUN_00240750`: the float is `FUN_00243090`'s second argument),
    0x000f0e60, 0x000ef4f0, 0x000e1610, 0x000e1670 (`DAT_004de948` takes no stack word: two sites call it with nothing pending;
    the pushed 0 is the virtual `update(float, int)`'s second argument), evaluation order around a virtual call
    (0x00264050: clang loads `stream` before `stream->v16()`), 1-ulp float order (0x003160f0, 0x00144360, 0x001441a0,
    0x0022a0d0). Round 23 (`declarity`, below) catches the first kind in MSVC mode.
  - **Not done**: the pointee extent of a virtual callee (above); `this` (ecx) of a member call is still not snapshotted, so the
    input of an in-place transform (`dir.FUN_0022d260(m)`) is not compared at the call (the callee's write extent is filled).
  - **Verification.** `regress.py` through the queue (development module, before the vsplit trial and the stackval tightening):
    330/336. The 37 round-22 cases of that run passed; two older `_off` cases now pass because a round-22 rule closes the same gap
    (`0x0026f7b0_native_buf_off`: fillsame; `0x000cb6f0_native_vptr_off`: purecall), so they switch both rules off now; the
    four coverage-threshold cases `0x002c96e0_loop_back_edge`, `0x002cb2b0_loop_exit_order`, `0x003037f0_iterator_range` and
    `0x001fe380_tiny_counts` reached 60-72% on a loaded mac2 and fail the same way with the round-21 checker there (the load
    dips of round 20). With the promoted `tools/equiv.py`: the 38 round-22 cases and the two changed `_off` cases pass, 40/40;
    `test_equiv.py` 16 ok (new `test_callee_reads`), `replay_regress.py` 27/27 (`0x000d3170_vcall_pop_off` also switches
    `crtarity` off: the case list's new sixth element names EQUIV_OFF switches).
  - **MSVC-mode verdicts** (the 900 `equivalent/` sources of rounds 20-21, 60 inputs, through the queue; before = cl10's
    round-21 results for the 811 sources unchanged since, and fresh round-21 runs for the 89 changed): 893 equivalent before,
    894 after. **0x0018f6d0** now passes (241 inputs, and 719 at 600): one input of 247 failed with the round-21 checker
    on a vector a callee only reads, which the stub's speculative fill wrote differently in the two frames (`nofill`).
    0x000c3900 failed with the first version of `stackval` (a false positive, fixed above). The other six non-equivalent
    sources get the same verdict from both checkers (0x000d3170, 0x000f8970, 0x00244430, 0x002ece90 fail - 0x002ece90 has
    since been respelled by nf3 and passes; 0x00088020 unsupported; 0x000c9bd0 inconclusive).
  - **Wine mode** (nf3's 195 open failures, `build/cl11/nf3open.txt`, `--wine`, 60 inputs, through the queue): 0 equivalent
    before, 41 after (no flip the other way): 0x0007c5b0 0x0008a8f0 0x000a1930 0x000b78e0 0x000b99b0 0x000cc7e0 0x000d4b60
    0x000f1ab0 0x001247d0 0x0013ab50 0x001ca430 0x001ca890 0x001fbd00 0x001fe000 0x0021e080 0x0021e300 0x0021e5b0 0x0021e700
    0x0021ecd0 0x00227100 0x00258f90 0x00265cd0 0x00270e60 0x002786e0 0x0027bee0 0x00285460 0x00296160 0x002c4cb0 0x002d0fa0
    0x002d21c0 0x002e82a0 0x002e96a0 0x002f05f0 0x002f0780 0x002f0d80 0x002f1010 0x002f9ed0 0x00316410 0x0033a970 0x0033b8d0
    0x0033b900 (`build/cl11/out/nf3open-{old,final}.jsonl`). 60-input results: re-run a source at 3000 inputs before
    promoting it. Of nf3's classes, the "local pointee extent" class gained 16, "stack argument words"/"residual" 9, the
    "stored &local" class 6, the "checker gap" class 4 of 5 (0x0035d200 passes with nf3's `hulk_freg` source,
    `build/nf3/w/`); most of what is left fails on float order, evaluation order around virtual calls, frame-array lifts or
    the real declaration bugs listed above.

- (round 23, cl12) **Call declarations whose stack arity is not the callee's** (`declarity`, `EQUIV_OFF=declarity`). MSVC mode
  passed the six sources above because the bytes coincide: `FUN_00240750(3000, &x); FUN_0024ace0(a, b, c, d)` with one
  merged `add esp, 0x18` pushes the same six words as `FUN_0024ace0(a, b, c, FUN_00240750(), 3000, &x)`. The Wine build
  (clang, a cleanup or a reserved frame per call) breaks. Level 2 now compares, for every callee our function (and the
  local helpers it reaches) calls directly, by `call [global]` or by a tail `jmp`, the stack words our declaration passes
  with the original's callee, from the XBE only:
  - `ret N` with every ret alike: exactly N/4 words (stdcall, thiscall);
  - a plain `ret` (cdecl): at least `callee_stack_args` (the highest argument slot it and its tail callees read), and at most
    the fewest words pending at any of the original's direct call sites (`pending_at(..., count_saves=True)`: a `push esi`
    of an untouched esi counts, it passes esi on). The upper bound only when the read scan succeeded (a va_list's `lea`, an
    SEH frame or an unfollowable body: the sites' words vary with the call) or the callee forwards through an indirect
    `jmp [eax+0xb0]` (then no lower bound);
  - a function-pointer global some site calls with nothing pending (`ptr_call_pop` "noargs"): none.
  Our side: the callee's decoration (`decl_layout`), a by-value struct's size from a sizeof probe, a function-pointer
  global's mangled type (`?DAT_004de948@@3P6GMH@ZA`); for a C name or a struct return, clang's call sites (clang -O0 stores
  each argument into the reserved outgoing area right before the call: the words [esp+0..4n) written since the previous
  call, all of them, below the lowest esp-addressed local; a function that changes esp mid-body, an inalloca block or
  per-call `sub esp`, is not read; `EQUIV_OFF=declclang` skips that clang compile in MSVC mode). A callee our declaration
  says pops differently from its `ret N` with the same word count is a `pops` entry (`EQUIV_OFF=declpops`). `// equiv-conv` callees, varargs, virtual calls and unknown pointers are not judged.
  The report's `decl_arity` lists `{callee, symbol, kind: too_many | too_few | pops, ours, ours_from, real, evidence}`, the
  text report a `decl arity:` line each. **Report only**: no status changes; `--strict-decl` (`STRICT_DECL`) makes each one
  a level-2 issue (`decl_arity_too_few` ...), so the run fails. `tools/decl_lint.py` runs it alone over sources (level 2,
  ~0.3 s a source; `--all --jobq`). Cases `*_declarity*` in `regress.py` (`DECL_CASES`: the six sources above plus
  0x00277630 flagged, the corrected 0x001f32b0 clean, an `_off` and a `--strict-decl` case, and two tricky correct ones:
  0x0021b520, whose callee one site gives `push esi`, and 0x000f2f50, an 8-byte struct returned in edx:eax); unit test
  `test_decl_arity`.
  - **Lint of all 27,480 sources** (`build/cl12/lint-all.jsonl`, `build/cl12/flagged.jsonl`): 31 flagged (21 `matches/`,
    10 `equivalent/`), 37 callees: 10 too many words (a getter, `mov eax, 0x4e6208; ret`, given the word a later call
    takes, as in 0x001e95c0), 9 too few (the callee reads `[esp+8]`: FUN_00247550, FUN_00243090, FUN_0026fd50 ...), 4 the
    time pointer 0x004de948, 3 tail calls that forward the caller's words (0x00011c10, 0x001b8770, 0x002ad7e0: clang -O0
    makes them real calls) and 11 adjustor thunks (`sub ecx, 4; jmp ??_G`) whose deleting destructor's flags word the
    class declares as `vfunc_2()` (wrong, but the thunk forwards the stack). All 31 were checked by hand against the callee's
    code and call sites: no false positive. The development runs had them (21 in one run, all from clang's call frames
    with by-value classes: per-call `sub esp`, inalloca blocks, a realigned frame's esp locals) and two from the original's
    side (a varargs callee bounded by its sites; a `push esi` passing esi on counted as a save); each is a rule above.
    No `pops` mismatch was found. `--strict-decl` would fail the 10 `equivalent/` sources (0x00025e50 0x000bce10 0x000ef4f0
    0x000f0e60 0x001d5630 0x001e95c0 0x001f32b0 0x00225c90 0x00259b40 0x0025a220); the `matches/` ones are byte matches.
  - Not the same as `wine_conv_check.py`'s 1,208 "cdecl callers of thiscall definitions" (docs/wine-build.md): those are
    symbol bindings whose convention differs (`this` in ecx or not), mostly with no stack words at all; round 17's
    `thisdecl` covers the ones whose callee reads ecx.

- (round 24, native19) **Wine-mode gaps div1 found**, each switchable with `EQUIV_OFF=name`, both `--wine` only (MSVC-mode
  verdicts unchanged):
  - `fretwide`: a stub's float result was always exact as a float (`fld dword`), so a caller that rounds an x87 result
    the original keeps gave the same bits: HEAD^ of `equivalent/0x000189c0` (`return (float)asin(x)`; the original is
    `call __CIasin; ret`) passed `--wine` while it put the Wine build's chase camera 1-31 ULP off from frame 2705. Now
    the result of a call whose code consumes st0 carries extra bits (`fv * (1 + odd * 2^-40)`, loaded with `fld qword`)
    on every other call (seeded per call, the same on both sides) when the callee is a CRT `__CI*` routine (`NATIVE_CI`)
    or one our clang object declares to return double (`hulk_freg`, `NATIVE_F64`, from clang's mangled names) and
    `Program.fret_wide` says the original's result can be wide: false only when every `ret` follows, on a fall-through
    path with no join, a `fld dword [m]`, `fldz` or `fld1` (a getter). Directed-input overrides, `stubfloats`,
    `ftolunit` callees and 0.0 keep the exact value. Not covered: callees our source declares `float` (clang's callee
    rounds its own return, so the caller's rounding changes nothing in the Wine build; the declaration is the bug) and
    virtual calls (no declaration per slot). Cases `0x000189c0_native_fretwide_wrong` (fails), `_off` (passes with the
    switch off), `0x00018a20_native_fretwide[_wrong]` (acos, patch E's bug); `0x000189c0_native_ci` is now the fixed
    source (it returned `(float)r` and was expected to pass).
  - `retarg`: a callee that returns its first stack argument in eax on every path (`Vec3 *F(Vec3 *out, ...)`: `mov eax,
    [esp+4]; ...; ret`; `Program.returns_arg0`: paths followed with esp and an ebp frame tracked, calls with their callee's
    pop, register copies, a store into the argument's slot ends it) returns that word on both sides. `sretret` (round 19)
    sees the original's `call; fld [eax]` and gives its run `&out`, but clang's -O0 caller stores eax to a local and reads
    through it later, so ours got a fuzzed pointer: 11 chase-camera sources failed `--wine` on input 0 (div1's `_isnan`
    lead in 0x000a0940 was a NaN read through that pointer); 9 pass now, 0x000a1760 and 0x000a6400 are real x87
    differences. Cases `0x000a0940_native_retarg`, `_off`, `_wrong`.
  - `convdef`: a callee our source declares as a free cdecl/stdcall function with a register note (`// equiv-conv:
    FUN_0008ef00 ecx`) whose own verified source defines it as a member (`T::name(`) or `__fastcall`
    (`_definition_conv`, read from the callee's tree block, tools/tree_index.py; before merge-once (d) from
    equivalent/ or matches/0xADDR.cpp) is a level-2 issue `conv_note_vs_definition`:
    the note describes the original's call, but the Wine build compiles both sides from their declarations, so the call
    pushes the word the definition reads from ecx (wine_conv_check check 9). The two sources it flagged, 0x000e07c0
    (-> Stream::FUN_0008ef00) and 0x00334c70 (-> Owner_334b00::FUN_00334b00), now call the member under clang and keep
    the note for MSVC mode. Every other caller with such a note already declares the callee as a member. Cases
    `0x000e07c0_native_convdef[_wrong,_off]`, `0x00334c70_native_convdef[_wrong]`.
  - Not a rule: clang's i686 x87 code leaves `(float)(unsigned)x` unrounded in the register (the conversion's result is
    never stored as a float). Where the original stores it (`fild; fstp dword`), the source needs a `float` local
    (`matches/0x00266790`, still MATCH; cases `0x00266790_native_uitofp[_wrong]`).

- (round 25, nf5) **Wine-mode gaps in the harness model**, each switchable with `EQUIV_OFF=name`; none loosens a comparison, each makes
  the model of the clang side match the model already made for the original's code (cases `<addr>_native_<name>[_wrong,_off]`):
  - `ddtor` (218 sources, `matches/` scalar deleting destructors): clang emits no `??_G`; the symbol picked was the complete
    destructor, whose first call is the base destructor where the original's `??_G` calls it too but `operator delete` second.
    When MSVC's `??_G` (natmap object) calls exactly the complete destructor and `operator delete` (the condition
    `tools/wine_link.py deleting_destructors` uses), the clang object is compiled again with that wrapper appended as file-scope
    assembly (`deleting_wrapper_asm`); the base destructor's address is the original's unclaimed call
    (`resolve_symbols(local_ordered=True)`). 0x0002cbf0.
  - `lstatic`: a function-local static is `?k@?HM@??F..` in MSVC's mangling, `?k@?1??F..` in clang's; the MSVC object's binding is
    carried over by (name, function) when unique. 0x000418f0, 0x001e2940.
  - `initsize`: clang's COFF has no symbol sizes; `initializer_diffs(sizes=)` clamps a data symbol to the MSVC object's size for the
    name (a static array was compared over the private constants after it). 0x000da930.
  - `ptrfuzz`: a call through a fixed function pointer in `.data`/`.bss` whose fuzzed value happens to be an address inside the image
    took `callee_pop`/`callee_stack_args` of that code; the pointer type (`ptr_call_pop`) decides. 0x000ef4f0, 0x000f0e60, 0x000da930.
  - `rdcap`: the pointee of an argument is compared before the call over the bytes the callee *reads* through it
    (`Program.callee_rd`; unknown callees: unchanged), not the bytes it can reach: an out parameter's earlier contents (stale
    stack in the original) are read by nothing. 0x001f7320.
  - `sretvt`: `call [eax+..]; mov edx,[eax]; mov ecx,eax; call [edx]` is an object pointer used as `this`, not a hidden struct
    return (`sret_after`). `sretcall` (native): ours' k-th call gets the original's sret result. 0x000f8970, 0x00098500.
  - `natintr`, `intrwrite`: clang copies a struct through `memcpy` where the original has `rep movsd`: the call (not one of the
    original's) runs as the inlined CRT routine, and the bytes an inlined memcpy/memset/strcpy writes into the frame count as
    written, so a later stub does not fill them as free room (`_note_stack_write`). 0x00036480, 0x0003ba60.
  - Source classes this round found (not checker rules): MSVC evaluates the arguments of `a()->f(b()->g(x))` and an argument that reads
    memory (`get()->F(rec->value)`) *before* the receiver call, clang after; hoist the argument into a local (0x001bb0b0, 0x001baab0,
    0x000becd0, 0x000c2c20; 0x001441a0 and 0x144360 were `elapsed - c->vfunc_6()`, not fsin). `-(a - b)` and `b - a` differ in the sign
    of a zero (0x00117480). The 19 `decl_lint` matches/ were tail-jump / adjustor-thunk wrappers whose callee takes a stack word and
    `push esi; call B; push eax; call Finish` shapes (the first push is Finish's second argument).
- (round 26, sweep1) **`retwiden`: a narrow return the original's callers read as an int** (`EQUIV_OFF=retwiden`). A source
  declared to return `bool`/`char`/`short` was compared at that width (`al`), so an original that returns 0/1 in all of eax to
  a caller that tests all of it passed: MSVC from the narrow source writes `mov al, 1`, clang leaves the upper bytes
  undefined, and the caller's `cmp eax, 1` fails in the Wine build (crash1's XboxSaveDrive::vfunc_11, 0x00279af0). When a
  direct call site of the original reads all of eax first (`cmp`/`test`/`mov [m], eax`/arithmetic on eax, not `push eax`,
  a copy to another register or a return to its own caller: `Program.callers_read_full_eax`), the return is compared as
  int, in both modes. Over the tree it fires on one source, 0x001b05a0 (char; its caller 0x001b2560 does `cmp eax, 1`).
  Cases `0x001b05a0_retwiden[_wrong,_off]`. Virtual functions have no direct call sites; `tools/narrow_scan.py retjoin`
  (removed 2026-11-29, last in 259ef1d11) covered them by comparing the original's return idiom with MSVC's from our source.
- (round 27, x64-8) **C-linkage functions take their types from our declaration** (`EQUIV_OFF=cdeclret`, `convcname`). An
  `extern "C"` symbol (`_name`, `_name@N`, `@name@N`) carries no types, so the function under test's return kind came from
  Ghidra's decompile (`build/farm/ghidra_c`, which mac2 lacks: there a C-linkage void function's eax was compared, "(return
  type unknown)", and the Wine build's leftover eax failed) and its parameters were unknown (an `// equiv-conv` on it laid our
  arguments out wrong). `decl_c_signature` reads the return and parameter kinds from the source's own top-level declaration,
  as a C++ name's come from its mangling; the callers' use of eax still overrides a void return. C-linkage callees get the
  same (`decls`: an equiv-conv callee's layout, natnarrow), and `pointee_sizes` sizes a local passed to a C-linkage callee
  by our declaration's pointee when it is a struct or a pointer (compared over sizeof(*arg), not into the next local;
  case `0x0018f6d0_c_callee_local[_wrong,_off]`); a pointer to a builtin type (`char *`, often an array) keeps the whole
  local compared. `convcname`: `resolve_conventions` matches a C symbol by its C
  name (and a mangled line name by its leaf). `EQUIV_OFF=noghidra` stands for a host without the Ghidra files in regression
  cases. Cases `0x002d1b00_native_c_void_ret[_off]`, `0x00096600_native_c_ret_wrong`, `0x001687a0_c_conv_self[_wrong,_off]`;
  `0x000375a0_native_retwidth_off` and `0x0035d200_native_noeaxret_off` now also switch cdeclret off (their declarations say
  what those rules infer). Name unification batch 3 (tools/name_unify.py) relies on it for definitions and callees that keep
  an equiv-conv line when they take C linkage.
- (round 28, adr1) **Addresses written as integers** (`EQUIV_OFF=addrlit`; `RELOC_OFF=addrlit` for verify_relocs). A source
  that passes a game address as a number (`__RTDynamicCast(p, 0, 0x491ca8, 0x492108, 0)`, `XGetDeviceChanges(0x3ea820, ...)`)
  compiles to the original's bytes, but the operand has no relocation, so the 64-bit image passes a 32-bit number. Level 2
  used to accept such an immediate in place of the original's reference ("a literal address in our source is fine too").
  `tools/addr_literal.py` decides from the original's instruction whether an operand is an address (the XBE has no
  relocation table): an absolute memory operand always; `[reg + disp]` when disp is in .rdata/.data; an immediate of a
  non-arithmetic instruction (not `cmp`/`and`/`add`/..., which is how FourCC codes, hashes and masks are used) when the
  value is a spot code points at: the start of a data item of `config/data.json` (a vtable's `??_7` point, not its COL slot;
  never the RTTI descriptors only data references), a referenced interior point of an item other than a type descriptor
  (whose interior is its name string), or an aligned word in an XDK section (XPP's device types). A function start
  as an immediate is not taken: the sweep's only such hits were sizes (0x11000, 0x13000, 0x120100) passed to the loader
  registry. Level 2's
  new issue `address_as_integer`: such a value the original function references that our object has only as an
  unrelocated immediate. `verify_relocs.check` reports the same for a byte match, at the same offset (`address_as_integer`,
  value@+offset), and `verify_relocs.py --addrlits OUT [--shard K/N]` sweeps matches/ and equivalent/. Cases
  `0x00278060_addrlit[_wrong,_wrong_off]`, `0x002acd70_fourcc` (equiv) and `0x00050680_addrlit[_wrong]`, `0x00285650_fourcc`
  (verify_relocs).
- (round 28, eqx87) **A callee's x87 return is the original's, on both sides** (`EQUIV_OFF=x87conv`). Whether a stub leaves a
  float in st(0) was decided per side from that side's own code after the call (`float_ret_after`), and for a pass-through
  call (`call g; ...; ret`, a tail jump) from our declaration of the function's own return. A wrong declaration therefore
  agreed with itself: normalize 0x0022d110 (returns its length in st0) declared `void`, so ours never popped and its stub
  pushed nothing; 0x0022d180 (returns nothing) declared `float`, so ours popped and its stub pushed one; CPathAgent::vfunc_4
  declared `float` where it returns its behaviour's bool, so the original's stub pushed a float for its pass-through virtual.
  All five sources passed 3,000 inputs, and in the Wine build each call leaked an x87 register or popped an empty one, which
  moved play3 off the recording (afa736c58, docs/native-float64.md "The x87 leaks themselves"). Now:
  - the original's run records, per call, whether its stub pushed a float (`fret_by_call`); ours's stub for the same call
    (same index, same target) does the same, whatever our code after it does. The callee's convention is one fact, and the
    original's code is the evidence for it;
  - at a pass-through call of the original the answer comes from the callee, not from our declaration: a direct target's
    `Program.callee_fret` (its own code: `static_fret` follows every path from its entry with the x87 depth tracked through
    its calls, depth 1 at every `ret` is True, 0 is False; else its direct callers' use of st(0)), a virtual's
    `Program.vslot_fret` (the functions in that vtable slot that pop the same bytes, when they agree: CAvoidBehaviour::vfunc_4
    returns `al`), or an integer test of eax right after the call (`call [edx+0x24]; cmp eax, 4`). The function's own return
    (`own_float_ret` of the original's runs) is `callee_fret` of itself when that answers, our declaration otherwise. The
    callers' evidence comes second because its scan starts from an empty x87 stack: a value a caller keeps across the call
    (`fld [esi+0x6c]; push ...; call Reset; fstp [esi+0x6c]` in 0x001050d0) reads as a float result;
  - what our code then does with the x87 stack is compared: a register left at return (the existing "x87 stack depth at
    return" check: the leak), and new, an x87 instruction that reads below the stack's top in ours where the original never
    does ("ours reads an empty x87 register at +0x..."; the hardware's stack fault, which Unicorn doesn't raise: it only moves
    TOP; a full stack, which TOP shows as an empty one too, is told by the previous x87 instruction's depth
    and push: 0x0024ce50 uses all eight registers, case `0x0024ce50_x87_full_stack`). Both name the call whose float result our code treats otherwise than the original's ("call #6 to 0x0022d110 returns
    a float in st(0) (the original's code takes it), our code never pops it: declare it to return float").
  - a static half, over every call site rather than those the inputs reach: `x87_decl` in the report (and in
    equiv_batch.py's records) lists direct callees whose `callee_fret` our code contradicts at all of its call sites, and
    vtable slots whose original call sites all take a float while ours take none (or the reverse). A report, not a failure.
  Cases `0x000c72e0_x87conv[_wrong,_wrong_off][_native]`, `0x0030c440_x87conv[_wrong][_native]`,
  `0x001b05a0_x87conv[_wrong,_wrong_off]`, `0x001d8350_x87conv[_wrong][_native][_off]` (the pre-fix sources fail, the fixed
  ones pass, the old rule passed both), `0x001050d0_x87_vslot[_wrong]` (Wine mode; the early exits return a value, see below).
  `0x000354c0_native_tail_fret_off` also switches x87conv off: with the original's answer shared, switching tailfret off no
  longer splits the two sides. The Wine build can't fall back on "both sides agree" either: it links our callers with our
  callees, so a convention our declaration gets wrong shows up there even when the two declarations agree with each other.
- (round 29, wine1) **Wine-mode gaps in the Lua VM's sources** (the nine Lua sources failing `--wine` after the records
  batch; 259ef1d11:docs/native-build.md "The nine `--wine` exceptions"). Each is switchable with `EQUIV_OFF=name` and has a passing
  case and an `_off` case (the old failure); all are `--wine` only, where clang's frame and literals are laid out
  differently (in MSVC mode the same out-of-bounds store lands on the same address on both sides and a wrong value there
  is still caught: `0x000dcae0_fill_index_wrong`). Three are inputs no real caller makes, made inconclusive only when the
  runs differ (as `boolub`); two bound a comparison by what the C object is:
  - `rowrite`: the original's run stored into its `.rdata` (the input pointed an argument at a string literal the
    function references: `out` of luaO_chunkid 0x00216340, `buffer[length] = 0` landing in the initializer of a
    ScriptHandler local, 0x001d36f0). A store into a literal is undefined, and clang's code may keep the literal elsewhere.
    (integ9, `rooverlay`) The input side of the same rule: in Wine mode a directed input never patches the original's
    `.rdata`, not even through a fuzzed pointer (`_patchable`; before, only absolute `.rdata` reads were refused).
    0x000b0a50's seed 1550 pointed b into `.rdata` (rdata_ptrs) and steered `walk->count` there, overwriting the literals
    "YAxis"/"XAxis" the original's strcmp reads while ours reads its own copies (D154's revocation). The runs whose
    compares read the original's `.rdata` through a pointer are counted (`inputs_rooverlay`, summed over shards); a run
    they dominate (2n >= all run outcomes) is `unsupported`, class `rooverlay_dominated` (rev5: a block can't pass on
    the inputs left when most needed such patches). Case `0x000b0a50_native_rooverlay[_off]`. 0x000b0a50's --wine run
    at 3,000 (job 109769) no longer differs (507 such inputs of 3,000); it is `split_unpinned` (3 inputs), so it stays
    unproven until `// vclass:` evidence pins its splits (D177: pinned, see `vclass`).
    (integ9, `vsplitub`) A vsplit/msplit re-run is not tried when the original stored into its `.rdata` before the
    difference: the input is rowrite's (inconclusive) whatever split a re-run takes (0x000b0a50's seed 278: a flag
    stored through outB into the literal pool; the re-run's split, never the original's, left it split_unpinned).
    Cases `0x000b0a50_native_vsplitub[_off]` (`_off` since the slot pairing below: seed 278 then reaches the split).
  - `vpair` (integ10, D177; rev5): a vsplit/msplit re-run reads the split our declaration makes from OUR call that stands
    for the original's k-th: the n-th indirect call through the same slot (`call [reg+disp]`, the same displacement) on
    each side, never our k-th call (clang's out-of-line strcmp in 0x000b0a50 shifted every later index by one). An
    original call without a partner in ours takes no split. Reported: `vpair_moved` (inputs on which the raw index
    named another call; the D177 audit of earlier proofs reads it). tests/test_vclass.py `Pair`.
  - `snmodel` (integ10, D181; rev5): a stub call of a callee in SNPRINTF_MODELS, keyed by address and guarded by the
    SHA-1 of the XBE's bytes there, runs as its documented behaviour instead of the generic out-parameter fill:
    FUN_000964a0 (`_vsnprintf` plus the game's terminator on -1) formats a format string from its side's read-only image
    data with the call's stack words (%d %i %u %x %X %c %s %%, flags, width, precision, h / l) and writes what MSVC's
    rules give: len < n the text and its NUL (returns len), len == n n bytes and no NUL (n), len > n n - 1 bytes and a
    NUL (-1); n <= 0 nothing. Identical on both sides; anything else (another conversion, a format outside the image's
    constants, a fault reading an argument, a buffer outside the frame) keeps the generic stub. Reported:
    `modelled_calls`. A random fill left the buffer unterminated and strlen read past it into frame neighbours that
    differ (0x00094fb0 --wine). tests/test_snprintf_model.py.
  - `fescape`: the original's run accessed memory through a frame address plus an index register at an address
    outside the whole stack region (`mov ecx, [esp+eax*4+0x2c]` with eax from a stubbed luaO_log2, numuse 0x00219a60).
    No frame object reaches that far: the index is out of bounds, and where it lands depends on the frame layout.
    `0x0008e880_native_xlocal_elem0`'s difference at seed 11 is one of these (`f_text[f_n] = 0`, f_n fuzzed): that case now
    runs with fescape off, to keep testing xlocal.
  - `intrub`: ours's strcpy / strcat (an intrinsic the checker performs) got overlapping strings, from the
    memory at the call (C99 7.21.3; luaO_chunkid with `out == source`). The original inlines them as `repne scasb; rep
    movs` over the length it measured first, a byte loop reads what it writes. Judged on ours's run: the call is our
    source's own and the original has no call to look at.
  - `memub` (tri3, 2026-11-15): the same for ours's `memcpy` with overlapping ranges (C99 7.21.2.1: undefined), which is
    what clang makes of a struct copy (`*a = *b`, `temp = *second`) above a few words; MSVC 7.1 inlines it as a forward
    `rep movsd`, which reads what it has just written. Fuzzed pointers overlap where the game's objects never do
    (0x002233e0's median of three 40-byte items, 0x00280be0's clipped vertices, 0x002699f0's character copy). The input
    is set aside as `copy_overlap` only when a difference follows the call (`ubafter`). `memmove` is defined on overlap
    and stays compared. Cases `0x002233e0_native_memub{,_off,_wrong}`. `EQUIV_OFF=intrub` turns memub off as well.
  - `memfwd` (integ1, rev4's review, 2026-11-15): ahead of memub, ours's overlapping `memcpy` (up to 1 MB) is performed as the
    original's inline copy runs: forward, dword by dword, then the remaining bytes, each read after the stores before it
    (MSVC 7.1's `rep movsd; rep movsb`; its unrolled struct copies are load/store pairs in the same order). The input is
    then compared like any other. rev4 showed the set-aside hid unrelated later differences: a mutant that flips a field
    only when the items overlap (`0x002233e0_native_memub_hidden`) was promotable under memub with its seed list, and fails
    under memfwd (at 1,000 inputs it fails without memfwd too, on inputs with no overlapping copy: input 461). The 7
    blocks memub had rescued (0x002233e0, 0x0021a3e0, 0x00280be0, 0x002699f0, 0x00269e00, 0x0026ab60, 0x0026af70) are
    `--wine` equivalent and promotable at 3,000 with memfwd, with no input set aside for an overlap (jobs 84172-84178).
    memub's set-aside remains for copies over 1 MB and with `EQUIV_OFF=memfwd`. `level3.inputs_memfwd` counts the
    passing inputs on which ours's overlapping memcpy ran as the forward copy, and the proof ledger records it
    (`memfwd`): the host's memcpy is undefined on overlap, so such a proof marks a port hazard (rev4). Cases
    `0x002233e0_native_memub_fwdoff` (memub's set-aside alone), `0x002233e0_native_memub_hidden` (fails at 1,000
    inputs), rev4's `0x002233e0_native_memfwd_inswap{,_fwdoff}` (a difference that needs the forward copy: it fails with
    memfwd and passes with memub's set-aside alone); `_memub_off` turns both off.
  - Promotion cap (integ1, rev4): a run with `copy_overlap` inputs (intrub, memub) over 10% of the inputs run is not
    promotable (as `wild`).
  - `strlazy` (tri3, 2026-11-15; a model change, not a set-aside: every input stays compared): the strcmp family
    (strcmp, stricmp, strncmp, strnicmp) and memcmp are performed byte by
    byte up to the first difference or terminator (or n), as the C library defines them and as MSVC's inline loops /
    `repe cmpsb` read them. Before, both strings were read whole first (up to 64 KB for a string): a fuzzed string without
    a terminator faulted ours (`intrinsic_access`) where the original stopped at byte 0 (0x000e1dd0, 0x000e7620,
    0x000f0b90, 0x00044cb0; memcmp 0x0033caa0). Cases `0x000e1dd0_native_strlazy*`, `0x0033caa0_native_memlazy*`.
    (integ1) memcmp reads in chunks within the pages already reached on both sides (no new fault; a huge fuzzed n no
    longer costs a step per byte); the never-reached names `_stricmp` / `strcmpi` / `_strnicmp` were dropped from the
    intrinsic's lists (INTRINSIC_NAMES strips one `_`).
  - `strcase` (integ1, rev4's review): the fuzzer never makes two strings that differ only in ASCII case, so a case-blind
    compare in place of the original's strcmp (rev4's `_stricmp` mutant of 0x000e1dd0) passed every input. Two plants:
    a literal the original compares a buffer with (`str_obs`) is also planted in the other case (used while edges are
    missing, as the literal plants); and after the random and directed phases, up to 16 directed inputs from ours's
    strcmp-family calls (the intrinsic or the XBE's own strcmp / _stricmp / strncmp, run for real): the second string,
    in the other case, written over the first in the memory epoch it was read in (only memory both sides share: not the
    null page, the stack, the image or our object). Reported as `level3.inputs_strcase`. Cases
    `0x000e1dd0_native_strlazy_icmp` (fails at input `7+case`) and `_icmp_off` (`EQUIV_OFF=strcase`: passes).
  - `natobj`: a pointer to a local passed to a callee whose reach is unknown (`_callee_ext` None: a
    function pointer, DumpConstants' `D->writer(L, &x, 4, ud)` 0x0021aa00) is compared up to the end of the C object
    ours passed, from clang's debug information: the function is compiled once more with `-gdwarf-4` on first need
    (used only when its code is byte for byte the checked object's), and `llvm-dwarfdump` gives each parameter and
    local's frame offset and size (typedefs, qualifiers and arrays followed). The bytes behind it are other locals in
    each frame. A wrong value inside the object still fails (`0x0021aa00_wine_natobj_wrong`).
  - `fillrel`: a stub's fill word that points into the object the original passed (a directed input that
    flips `p >= b.buffer + sizeof b.buffer` plants the original's frame address in a luaL_Buffer's `p`, str_format
    0x0033d400) is written to ours at the same offset into ours's object, in the fill itself and in the `fillsame` replay;
    the absolute address meant another byte of clang's frame.
  Cases `0x00219a60_wine_fescape[_off]`, `0x00216340_wine_rowrite[_off]`, `0x0021aa00_wine_natobj[_off,_wrong]`,
  `0x0033d400_wine_fillrel[_off]`, and `0x0021b230_wine_order[_wrong]` (a source fix: clang orders `b->buffer[b->n++] = c`
  and `*z->p++` store-first, which a buffer overlapping its header tells apart; the sources now spell the original's order).
- (round 30, tri2) **`--wine` on a tree TU**: merge-once's identity sample (200 blocks at 64 inputs) left tree-mode gaps that
  only clang's object meets; the 226 `--wine` blocks chk1's audit found failing with the old checker too had never been run
  `--wine` as tree TUs (their `@w` hashes came from `hash --init`). None loosens a comparison; each binds a symbol of clang's
  object the way the MSVC object (or the standalone source) already bound it:
  - `TREE_EXTERNAL` in clang's one `.text`: `resolve_symbols` and `local_relocs` took a same-section symbol that starts with
    neither `?` nor `_` for a local label, so a call to a `__fastcall` block of the same TU (`@FUN_00212bb0@8`) ran our copy in
    place (bad_access, "missing call", "call #1 went to"). MSVC's `/Gy` gives every function its own section. The other
    blocks of the TU are excepted from the skip. Ten lapi.cpp blocks; case `0x00212f70_native_tree_fastcall[_wrong]`.
  - `ptrfacts`: `call [g]` through a fixed pointer in `.data`/`.bss` (fuzzed, as all writable globals): the code its value
    happens to address (0x00200000, a `thiscall` function) is not the callee, so its register inputs (ecx compared as
    `this`), reach, purity (`vptrkeep`) and arity (`cdecl0`) are not used; ptrfuzz did this for the pop alone. DAT_004de948
    (the frame-time getter); cases `0x000f8280_native_ptrfacts[_off]`.
  - `treeblk`: a block-scope `extern const float zero_d94e0;` in a function of a wrapped block names the global for MSVC 7.1
    (`?zero_d94e0@@3MB`) and the enclosing namespace's variable for clang (`?zero_d94e0@fn_000d94e0@@3MB`); the clang name
    takes the MSVC object's binding (one candidate, same type code). Case `0x000d94e0_native_tree_blockextern[_wrong]`.
  - `lstaticbr`: inside a tree namespace the two manglings of a function-local static also differ in their back-references
    (`...@3@H@Z@4IA` after MSVC's `?EA@`, `...@2@H@Z@4IA` after clang's `?1`); a second `lstatic` pass with the
    back-reference digits taken out of the key (unique match only). 0x001e2940's guard `$S1` had been paired with a float
    literal. Cases `0x001e2940_native_tree_lstatic[_off]`.
  - `lsguard` (integ3 chk3): a function-local static's guard word is `$S<n>`, numbered per function from 1 by clang and on
    from other guards of the translation unit by MSVC 7.1 (0x000418f0: clang `?$S1@?1??FUN_000418f0..`, MSVC `?$S3@?HM@??
    FUN_000418f0..`), so neither lstatic pass keys them together: clang's guard stayed unbound, our code set its bits in its
    own bss and the original's `or [0x4dc2fc], 1` was "missing". A third pass pairs the guards of one function (lstaticbr's
    key, the `$S` number left out) by their order, only when both objects define as many guards for that function and the
    MSVC object's pairing bound each. The bits each static tests and sets are still compared. 0x000418f0 at 3,000: MSVC
    and --wine equivalent (--wine failed). Cases `0x000418f0_native_lsguard[_off,_bit]` (_bit: k1 not static, so k2 takes
    bit 1 where the original's k2 tests bit 2).
  - `nanquiet64`: nanquiet (perf1) for the high word of a double: `fld dword [x]; fstp qword [esp]; call __isnan` keeps a
    fuzzed signalling float NaN signalling in the emulated x87 (a real x87 load quiets it), and cvtss2sd quiets it (bit
    0x00080000). The input is inconclusive, as for nanquiet. 0x00221f90, 0x001d3f60, 0x00261e60; cases
    `0x00221f90_native_nanquiet64[_off]`.
  - Source classes the 226 hold (not checker rules; build/tri2 and 259ef1d11:docs/native-build.md "tri2"): x87 values the original
    keeps in st0 (`fst [v]; fmul [v]` multiplies the unrounded difference by the stored one; a float return added before it
    is stored; a product kept for two statements and another spilled), `hulk_freg` locals the original stores as `float`
    (a denormal halved, a `fst`-stored fraction read back), `_ftol`'s 64-bit result (`(unsigned)(__int64)x`), and a vptr
    loaded before an argument's call where clang loads it after.

**Callees**
- Callees are never executed, except `_ftol`/`_chkstk` and the CRT routines above. The `/GS` check
  `__security_check_cookie` is skipped on both sides, because its caller's `add esp` releases the frame
  and isn't argument cleanup; `ecx` must hold a value read from the cookie global. A call to the function
  under test itself (recursion) is stubbed on both sides, and `&self` (a stored function pointer) is the
  original's address in our run too. At every `call`, and at
  a `jmp` that leaves the function (a tail call), a stub:
  - records the target, the argument words, the registers, and every stack local passed by pointer;
  - returns a deterministic `eax`/`edx`, plus a float on the x87 stack if the original's code after the call consumes
    `st0` (the same value on both sides; directed inputs can steer it; ours follows the original's call, round 28). Values the caller already keeps on
    the x87 stack across the call count (`fld [k]; call f; fadd [m]` adds to a running sum, it doesn't
    consume a result), and the `/GS` cookie check after the call is looked through;
  - returns `this` (its `ecx`) from a constructor: a callee that writes through `ecx` and returns its
    incoming `ecx` on every path (`Cue *c = new (buf) Cue(...); f(c)` uses the result where the original
    recomputes `lea ecx, [buf]`);
  - fills each local passed by pointer (an out-parameter), with the same values on both sides. A class
    parameter is filled over its whole `sizeof`. Any other parameter gets at least 16 bytes, skipping
    words the function has already written itself;
  - models how far the real callee writes through each pointer argument (x87 stores count: capstone marks
    `fstp [eax]`'s operand as read-only) (`ecx` or a stack argument). A
    static scan of the callee (`Program.callee_writes`) follows stores through the incoming pointer, copies
    and constant offsets of it, and callees it is passed on to (a base or member constructor). In the
    original's run that extent, capped at the room the original's frame has there, is filled; ours fills
    the same offsets, including words the function wrote itself before the call (a dead spill slot inside
    the object in one frame layout). Where a side had written such a word, its old value is kept aside: an
    input on which the two sides' old values differ, one of them reads the word back before rewriting it,
    and no difference shows, is inconclusive (`fill_readback`). The extent is a range, so it can cover a
    word the real callee leaves alone. Through a register that includes offset 0, and a partly written last word is filled
    whole: a by-value argument built in place by a copy constructor (`sub esp, 8; mov ecx, esp; push src;
    call ctor`) otherwise kept each side's own dead return address in it. A return address or saved
    register below `esp` is dead, so it no longer bounds the room either. If ours has less room before a saved register, the return address or the caller's
    frame, the call fails (`writes 0x40 bytes through ecx ... but ours has only 0x20 bytes there`): our
    local is smaller than the callee's object;
  - (round 12, vext) for a virtual call (`call [eax+0x14]`, eax = ecx's vptr, target fuzzed) takes that extent from
    the functions in that vtable slot (all RTTI vtables) that pop the same bytes: per frame local passed, the
    biggest extent three implementations share that fits the original's free room there (up to
    the next word it wrote, another address-taken local, a saved register or the return address). Ours must
    have that room before a saved register, its return address or a local it set before the call (pure3d's
    loaders' `create` write a 64-bit id: a 4-byte local fails), and the stub fills that far on both sides. A
    real target (trace replay) uses its own extent;
  - leaves `ecx`/`edx`/`eax` alone when the callee never writes them (callers may rely on that);
  - pops the callee's argument bytes. Pops over 252 bytes (a struct passed by value) are done directly. A call through
  a fixed function pointer (`call [0x4de948]`, a global whose value is fuzzed) takes its stack use from the pointer's
  call sites across the image: when some site passes it no words (nothing pending on any path from its function's
  entry) it takes none and pops none, so `push 0; call [g]; push ecx; call [esi+0x18]` passes both words to the
  virtual call; when some site releases the words right after it (`add esp, N`), it is caller-cleaned;
- a callee that takes x87 register arguments (`fld x; fld e; call __CIpow`: its first instructions read st0 and st1
  below the stack it found) has them replaced by its float result, as the real one does: they are not values the
  caller keeps across the call;
- A `push` of an untouched callee-saved register counts as a save (not an argument) only if the function
  pops that register somewhere; otherwise it passes on a register argument (LTCG `esi`). A register the
  function wrote itself is never a save, even when it holds its entry value again (`xor edi, edi; push edi`
  with `edi` 0 on entry, as recorded game states often have it). Alignment padding (`mov edi, edi`,
  `lea esi, [esi]`) doesn't count as a write.
- The pop count comes from the callee's own `ret N` (following tail jumps) when the call site names a real
  function. For cdecl, it comes from the caller's `add esp, N` or `pop ecx` cleanup, including one
  deferred over several calls (looked for up to 48 instructions on: four writer-callback calls share one
  `add esp, 0x40` 31 instructions later). An `add esp, N` in an epilogue (followed by `ret` or a callee-saved `pop`)
  counts only beyond the frame the prologue reserved with `sub esp`. (round 13, `popret`) `pop ecx` (once or
  twice) right before a `ret` is the call's cleanup when, with the call's words left on the stack, the pops end
  exactly at the run's return-address slot (`push [eax+4]; call [eax]; pop ecx; ret 4`, fx14's 0x0026dc20); with a
  `push ecx` frame (`push ecx; ...; push x; call [edx+0x1c]; pop ecx; ret`, 15 such functions) they end one word
  short, so the call popped its word and the `pop ecx` releases the frame, as before. A caller-cleaned callee takes only the words it reads; pushes above them
  are pending for a later call.
- A call of unknown arity (virtual, a `jmp [vtable]` thunk) is decided first by a branch taken before its
  pushes that joins the code after it: both paths reach the join with the same stack depth (`je L; push x5;
  call [vt+0x48]; push eax; call __RTDynamicCast; add esp, 0x14; L:` pops one word). An epilogue `add
  esp, N` that releases exactly the prologue's frame doesn't release pending words: the callee popped them.
  Otherwise it is decided by what the caller does with the
  pushed words afterwards: released by a later `add esp` (the callee leaves its arguments:
  caller-cleaned), popped by a later call with a known `ret N` (pushed early for that call: `push 1; call
  thunk; push eax; push esi; call f(ret 4); push eax; call g(ret 12)`), or read by a later caller-cleaned
  call (`push &t; call [vt+0x40]; push eax; ...; call f; add esp, 0x10`). When a later `ret N` call pops some
  of them and a later `add esp` releases exactly the rest, the callee popped none (`push eax; push K; call
  thunk; mov ecx, eax; call f(ret 4); push ...; call g; add esp, 0x10`: f takes K, g's cleanup the `eax`;
  taking it for a `ret 4` thunk left the stack a word off, and callee-saved registers came back shifted). A deferred `add esp` after later
  calls that releases fewer than the pending words, with nothing after it taking the rest before the
  epilogue, means the callee popped the rest (`push 0; push 0x103; call [vt+0x164]` (ret 4)`; push eax;
  call __RTDynamicCast; push 8; call new; add esp, 0x18`). Otherwise the tracked pushes
  count, and the callee pops them. Each side's stack follows its own code (a virtual we declare as a
  thiscall member pops its arguments where the original's caller cleaned them up; the target is unknown
  either way); the number of words compared is the original's.
- The number of argument words compared is what the callee actually reads (a stack-depth scan of the
  callee, which follows indirect calls, `ebp` used as a general register and late register saves).
  Unused or dead arguments don't count. A callee our source declares with `...` is compared over the
  words each call site passes, also past an `equiv-conv`'s listed slots.
- At a call to an `equiv-conv` callee, the stack words our declaration passes are that call's, even when
  the real callee reads none of them (a register argument we pass on the stack, cleaned up later): they
  aren't counted as arguments of the next call.
- Functions of our own object run in place: the words pushed for them are their arguments, and their
  prologue's register saves aren't arguments of the calls they make.
- **Callees that never return** (`longjmp`, Lua's `luaD_throw`, error helpers: no `ret` reachable, every
  path ends in `int3`, a call followed by `int3`, another such callee, or an indirect jump after reloading
  `esp`) end the run on both sides; it is compared up to and including that call, without return value or
  registers.
- A jump through a pointer read from memory is a tail call (unless it lands in the function's own body),
  in both runs. A tail jump to a CRT helper (`jmp _ftol`) runs the helper for real, so its operand shows in
  the return value. A tail call out of an `equiv-conv` function compares as many words as the original
  passes on (each side passes on its own incoming stack words).
- Callee side effects: after each stub the memory epoch advances, and every non-code page is remapped with
  fresh deterministic contents. That models "the callee may change anything", and it catches code that
  caches a value across a call when the original re-reads it.

**Compared per input**
- The call trace: targets in order; the argument words; and the callee's register inputs, i.e.
  `ecx`/`edx`/`eax` when the callee reads them before writing (so `this`, and `ecx` for every virtual
  call). `ecx` isn't compared at a call through a pointer that the original proves cdecl: its caller
  releases every word pushed for the call right after it (`push esi; call [ecx+0xc]; add esp, 4`), which
  only a cdecl callee allows (thiscall, stdcall and fastcall pop their own words), or a later call through the
  same field (the same operand at the same non-stack address, `call [esi+4]`) whose cleanup is shared with
  the next call's.
- Locals passed by pointer, on the stack or in a register: exactly `sizeof(*param)` bytes for a class
  type, taken from our callee declaration (a `sizeof` probe compile). A scalar or unknown pointer may
  point at an array, so it is compared over the words the function filled in, up to the next local whose
  address the function takes (4 KB at most). Only bytes the original wrote count, so an uninitialised
  out-parameter is not compared, nor a copied uninitialised word. A word that points to another local on
  both sides (`desc.format = &fmt`) isn't compared as a value; the local it points to is compared in turn
  (two levels deep).
- Memory writes per call segment: the final byte values that differ from the segment's initial state.
  The stack is excluded.
- The return value by type: `al`, `ax`, `eax`, `edx:eax` or `st0`. A function we declare `void` that is
  reached only through a vtable or a pointer (no direct call sites) still has `eax` compared when the
  original leaves a meaningful value there: a callee's result nothing overwrote and that the function used
  as a value (only dereferencing it, `cmp [eax+0x221c], ebx`, isn't evidence: `use(f()->x)` and `p = f();
  use(p->x); return p` compile alike), or a write to `eax` the function never reads back (a `dec eax; jne` of a switch's dec chain is read, through the flags) (`left 0x7 in eax, expected 0xa8: ours is void, but the original returns a
  value there`).
- Bytes of `eax` that last came from `fnstsw ax` (a float branch's status word, `fnstsw ax; test ah, 0x41;
  ...; mov al, 1; ret`) aren't compared: no source produces them. What was written after them (`al`) is.
- The x87 stack depth, `ebx/esi/edi/ebp` and `esp` after return; and (round 28) a read of an empty x87 register in ours
  that the original's run never makes.
- (round 12, x87cmp) The x87 registers a callee takes as arguments (`fld x; call __CIasin`; `Program.x87_args`),
  with the float tolerance; an empty slot is `empty` (`call #2 to 0x003442bc: x87 argument st(0) is empty,
  expected 2`). A call that takes an x87 argument right after another call counts as using that call's float
  result.
- An argument pushed from a register whose last write set only its low byte(s) (`setcc al; push eax`, a
  `bool`) compares on those bytes only. A register argument of an `equiv-conv` callee compares on the bits
  the real callee reads before overwriting it (a byte flag in `cl` over leftover high bytes: `test cl, cl`).
- An argument word that holds, on each side, the return address of the same earlier call (stale padding of
  a struct passed by value) is equal: each image has its own addresses.
- Values that point into the stack compare as "a stack address". Floats stored by `fst`/`fstp` (on either
  side) and float arguments (stored by `fstp` on either side, a word copied with `push` on the other)
  compare exactly (round 17, `ftolexact`: the same bits, +0 and -0 apart; `EQUIV_OFF=ftolexact` restores the old
  relative tolerance 1e-5 and the rule that a word that is the same normal float but for its last bit, rounded once
  more on one side and copied through a register, is equal).

An input on which either side stores into code (our object at `0x60000000`, or the original's `.text`,
through a fuzzed pointer) is inconclusive: the store rewrites one side's instructions only (`statuses`
counts them as `code_write`).

Inputs that are undefined behaviour in the original are inconclusive too when they show a difference that the
undefined behaviour explains (one that agrees counts as usual; one whose difference it does not explain is compared
and fails, and `level3.unexplained` counts it by kind), when the input proves the undefined behaviour:
- the original overruns a buffer into its return address or a live saved-register slot with an array-style
  store (indexed, through a pointer, or a string instruction: `buf[len] = 0` with a fuzzed `len`), or (x64t10,
  `smasharg`) an indexed store from a local of its frame lands past the return address in the incoming argument
  words (`tag[n] = 0` with n a fuzzed byte) (`stack_smash`). Plain `mov [esp+k]` stores don't count (an argument word
  rewritten for the next call can look like a register save). An overrun of the return address or a saved slot that
  then goes wild is set aside as `stack_smash`, not `wild`; an argument-word overrun can't move the original's control
  flow, so one that goes wild counts as `wild` (the 10% bar below). (chk1, `smashexpl`) The overrun explains only:
  a callee-saved register "not preserved" (the original's own saved slot was hit, or ours overran its frame too);
  ours going wild where the original returns, when ours overran too; and, when ours overran too, a difference after
  ours read back a local of its own frame that its array overrun had replaced (round 20's `xlocal`, on our side: the
  value is the frame layout's), or any stack word an overrun store of its own wrote (an incoming argument clang reloads
  from its slot: 0x0029a630's `inventory->find` through the overwritten `inventory`). Never a difference in a call made before the overrun. Anything else fails: before
  chk1 any difference was set aside, and rev2's mutants of 0x002f4eb0 that call something else on the overrun
  inputs only (`0x002f4eb0_wine_smash_m1`, `_m2`) passed `--wine` at 3,000 inputs;
- a CRT copy routine under test (`strncat`, `strcat`, `strncpy`, `strcpy` and the wide versions; not
  `memcpy`, which is `memmove` in this XBE) gets a source that overlaps the destination over the bytes it
  certainly touches (`overlap_ub`); (chk1, `overlapexpl`) only differences in what it writes are explained, not
  its calls or its return value.

The other masks follow the same rule (chk1):
- `bool_ub` (`--wine`: clang's `testb $1` / `and r8, 1` / `movzx; and 1` over a byte that is neither 0 nor 1, a bool
  holding no bool): undefined in our source, not in the original, so a difference is set aside only when that byte
  explains it (`boolexpl`). Ours runs the input again three times with every such byte read as a bool: true with the
  value normalised to 1, true with the byte passed on as it is (the original's two ways of passing a char it tests
  whole), and false. The tested operand is set before the instruction runs (a write to EFLAGS from a hook doesn't
  reach Unicorn's lazily computed flags); a register keeps the bool it was read as (so clang's `xor al, 1`, `!b`, sees
  it: in these runs only, `xor r8, 1` is such a site too), a byte of memory is put back. If one of those runs agrees with
  the original the input is inconclusive, else it fails. `xor al, 0xff; and al, 1` (clang's `!b` on a real bool) is
  no bool read: it no longer flags an input. The counterfactual only covers the sites it detects: a byte clang reads
  as a bool some other way (`movzx` from memory then `and`, `cmp byte, 0` is fine) is not normalised, so a difference
  from such a site is not explained and fails. Before, any difference on such an input was set aside: rev2's mutant M3 of 0x002f4eb0
  (Kilometers gives 2, not 3) passed `--wine` at 3,000 because the one input that reached it also read a fuzzed byte
  as a bool (`0x002f4eb0_wine_boolub_m3`);
- `x87_range`, `ro_write`, `frame_escape` (the original's) and `copy_overlap` (ours, `intrub`): the state after the
  event is the undefined behaviour's, so a difference counts as explained unless it names a call made before the
  event (`ubafter`: each run records how many calls it had made when it first met each kind);
- `uninit_read` already required every difference to be the uninitialised word; `both_fault` requires the differences
  to be the two fault kinds only; `nan_sign` is no difference but NaN signs. `frame_overrun` (`xlocal`), `code_write`,
  and ours running out of steps or pages after the original's huge `rep` are inputs never compared (no difference is
  masked), and since chk1 none of them, nor any other inconclusive input, counts for coverage (below).

`EQUIV_OFF=smashexpl`, `overlapexpl`, `boolexpl`, `ubafter` and `maskedges` each restore the pre-chk1 rule.

(tri1) `xlocal` marks fewer inputs, so more are compared (never fewer); `EQUIV_OFF=xlbyte` / `xlfill` restore the old rule:
- `xlbyte`: the store kinds are tracked per byte, not per word. `char buf[0x400] = {0}` is `mov byte [esp+0x18], 0`
  (plain) then `rep stosd` from esp+0x19 (idx), and `mov cl, [esp+0x18]` reads the byte the plain store wrote; per word
  every input of 0x00233c50, 0x000ba040 and 0x00320540 was `frame_overrun` (`unsupported`), and a mutant reading
  `buf[1]` "passed" (`0x00233c50_xlocal_byte_wrong`). (`xlfill` below also covers this one at word granularity: its `_off` case turns both off.)
- `xlfill`: a frame byte a string instruction of the function filled (`rep stos`/`movs`) belongs to an array, so a
  store or read of it by name is an element access, as element 0's already was (`char *args[64] = {0}; args[1] = p`,
  read back as `args[count-1]`: 0x0008fca0 had 1,941 of 3,073 inputs set aside, and a mutant that skips `--count`
  exactly on those inputs was equivalent, `0x0008fca0_xlocal_fill_wrong`).
- Not done: counting an `xlocal` input whose two runs agree (as the other masks do, chk1) while setting aside the ones
  that differ. Tried on 0x0022b370 (MSVC packs `q[4]` over `next[3]`: `q[k]` stored by index, `q[2]` read by name,
  every input of the `else` path marked): a mutant with a wrong `q[k]` then passed at 300 inputs (the inputs where it
  differs are set aside, the rest give the coverage). A mask needs the difference tied to the word read back (data flow),
  as `smashexpl` does; the per-input rule stays.

(tri1, `cvarargs`) A C-linkage varargs definition (`extern "C" void f(S *s, const char *fmt, ...)`) takes its fixed
parameters and `varargs` from our declaration, as a C++ name's mangling gives them; before, `...` gave it no parameters
at all, so an `// equiv-conv: f esi stack` convention could not place its register argument (the merged tree's shared
`extern "C"` declaration made 0x0021f800 a C name: `call #1 to 0x002160c0: argument 1 is 0x00000010`).
`EQUIV_OFF=cvarargs` restores it; regress cases `0x0021f800_cvarargs{,_off,_wrong}`.

(tri1, `codewdata`) `code_write` (a store into code: the input is set aside) counts only our object's code sections and
what lies past its image, not its data: a function-local static that did not bind to the original's (`static Key k =
f(...)`, its guard `?$S1@...`) is written in our object's .bss, and every input that initialised it was set aside
(0x001e5f10 `--wine`: 1,843 of 3,106 inputs, `inconclusive`) instead of failing on the unbound guard. tri2's
`lstaticbr` binds that guard; `EQUIV_OFF=codewdata` restores the old range. Regress cases
`0x001e5f10_native_codewdata{,_off}` (run with lstatic off, so the guard stays unbound).

(tri1, `boolafter`) `bool_after` (round 18: clang's `test/and al, 1` within three instructions after a call makes the
call's result a bool, normalised to 0/1) stops at a load into al/ax/eax in between: in `f()->g(special)` clang emits
`call f; mov ecx, eax; mov al, [special]; and al, 1`, and the returned pointer, the `this` of g, was normalised to 1
(0x000a97e0 `--wine`: `call #12 to 0x001c3c20: this (ecx) is 0x00000001`). Regress cases
`0x000a97e0_native_boolafter{,_off,_wrong}`.

(integ1, D43, `vptrread`) vptrkeep's (round 21) own reads change nothing in the run. Its tracker reads the word behind
every `mov r32, [mem]` of the original when the register is loaded (and again at a later call, and a slot for
`vslotkeep`) with `_read_u32`, which maps a page it finds unmapped outside `_on_unmapped`'s 1000-page limit. In a loop
that walks memory with no call at all (0x00106290 `for (...) { Entry *e = entries[i]; if (e->first == ...) }`) the
original's pages were all mapped by the tracker first, so the original returned where ours (which has no tracker) ran
into the page limit: `original ret but ours fault:too_many_pages` on directed input 7, a "failure" with no stub to keep a
vptr across. The tracker now reads an unmapped page's bytes from what mapping it would write (the machine's page for the
epoch) and maps nothing, so the rule can only act through its overlay after a stubbed call, as designed. 0x00106290,
0x0007f690 and 0x001e3020 (tri1's misfires) are equivalent and promotable at 3,000 inputs in MSVC mode.
`EQUIV_OFF=vptrread` restores the mapping read; regress cases `0x00106290_vptrread{,_off,_wrong}`. (integ1, D52) The
other `_read_u32` callers, audited: the stack words (call arguments, return addresses, the fill and uninit checks: the
stack is always mapped), the call target a `call [mem]` reads anyway, the /GS cookie (the image) and the strcmp-family
operands (stack words) map nothing new. One more lookup did: `_is_virtual_on_ecx` read `[ecx]` at every indirect call
to tell a virtual call, mapping ecx's page though the code never touched it (both runs, so it counted towards their
page limits). It reads without mapping now (`EQUIV_OFF=vcallread` restores it).

(integ1, D53, `objkeep`) **Written, NOT adopted: on only with `EQUIV_ON=objkeep` until an independent review signs off.**
"The vptr read before an argument call, `this` re-read after it": `mov esi, [this+8]; mov ebx, [esi]; push 1; call [ebx+0x40];
... call f; mov ecx, [this+8]; ... call [ebx+0xc]` (0x00264050: MSVC reads the stream's vptr before the calls that compute
v3's argument and re-reads `this->stream` for `this` after them; clang reads both after). Every stub replaces the memory
outside the stack, so the re-read pointer word was fuzzed on one side only (`this (ecx) is 0x00000003, expected 0`).
vptrkeep keeps the vptr word across the stub; objkeep keeps, for the same virtual call only, the word the object pointer
was loaded from (its vptr load came first, in an earlier epoch), at its value from that epoch, under vptrkeep's test (no
call in between that can write it: a known callee writing nothing outside its frame or nowhere near the word). With it
--wine at 1,000: 0x00264050, 0x000e14b0 and 0x000e8790 pass (they fail without); 0x00297680 still fails (another cause: an
int literal binds the TU's `extern "C"` thunk declaration, tri1). Cases `0x00264050_native_objkeep` (equivalent with it),
`_off` (fails without), must-fail with it on: `_wrong` (v3 called on another object), `_thischange` (our code stores a
new pointer into `this->stream` between the calls).

(integ1, `proofcap`; user decision D62) **A proof is 3,000 COMPARED inputs per mode.** A proof-sized run (`--inputs
3000`: promotions and `tree_tu.py hash --proven`) goes on drawing inputs after its phases until it has compared (completed)
3,000: inconclusive inputs (timeouts, `code_write`, `bool_ub`, ...) are drawn but do not count. It draws up to
`PROOF_DRAW_LIMIT` (10,000) inputs or until the time budget ends, without the random phase's 32-inconclusive stop (a
speed heuristic, not a verdict) and without its stop at complete coverage. Only more inputs; no comparison changes.
`level3.inputs_drawn` and `level3.proofcap` (the seed the drawing resumed at) report it. `tree_tu.proves()` and
`tools/wine_gate.judge()` refuse a run that compared fewer than 3,000 (`MIN_COMPLETED`), naming compared / drawn /
inconclusive and its main causes; such a block stays unproven (never relabelled). Proofs that the old stop ended had
compared as few as 56 (0x002ee9a0). `EQUIV_OFF=proofcap` restores the stop. Case `0x0021a3e0_proofcap` (luaH newkey,
whose fuzzed tables time out on about 1 input in 6: 535 drawn and 442 compared before; it must now compare 3,000).

(integ2, `proofdraw`; user decision D69) **Past 10,000 draws for inputs that time out.** When a proof-sized run has drawn
`PROOF_DRAW_LIMIT` inputs and compared fewer than it asked for, and at least three in four of the inputs that did not
compare ran out of steps (a `timeout` status, or a runaway the loop repair set aside; inconclusive inputs of other kinds
count against it), it draws on in stages, each sized from the previous stage's own compare rate (the shortfall over
the rate, plus a tenth: later draws compare less often than the first 10,000, whose directed and small-count inputs
compare more), until it has compared enough, a stage compares nothing, or `PROOF_DRAW_CAP` (40,000 since D81; 30,000 before) inputs are
drawn. `level3.proofdraw` reports where it started, the compared count then, each stage's limit and count, and the
last limit. Only more inputs: every input
is compared as before, and a proof still needs 3,000 COMPARED. First runs (one stage of drawn * needed / compared):
0x002ee9a0 2,327 -> 2,973 at 14,182 drawn, 0x00300080 2,446 -> 2,985 at 13,492, 0x002b07d0 1,250 -> 2,275 at 26,400,
0x002a2200 631 -> 631 at 30,000 (nothing past 10,000 compares: drawing does not help it). `EQUIV_OFF=proofdraw` stops at 10,000.

(integ2, `proofsmall`; user decision D82) **Small counts while a proof draws on.** The small-count inputs (round 9,
`small_retry`: the loads that feed runaway loops planted with small counts, both sides alike) stop on time shares of
the budget (a quarter without success, a tenth while under 1 in 4 rounds succeed, 35% in all) that leave room for the
directed inputs. Past --inputs, drawing for a proof, those shares had long run out: the draws ran away and nothing
compared (0x002a2200: 631 compared at 10,000 and at 30,000). During the proof draws, once small counts have got an
input through, they get 8 x PROOF_DRAW_CAP more rounds and stop only on those or when fewer than 1 in 20 rounds get an
input through. Inputs only; each is compared in full. 0x002a2200 and 0x002155f0 now compare 3,000 (3,048 / 3,186 drawn),
0x002b07d0 too; 0x0024a280 (a tree walk, no count loads to plant) stays at 430. `EQUIV_OFF=proofsmall` restores the
shares.
Reports keep the two apart (rev5's re-review): `level3.inputs_compared_small` counts compared inputs whose counts
small_retry planted (`inputs_small` counts attempts), and the proof ledger line carries `compared_small` and
`compared_drawn` (the rest of `inputs_run`).

(integ2, `proofwalk`; user decision D100) **Walk sentinels while a proof draws on.** `sentinel_retry` (round 7) runs an
input whose original ran away walking fuzzed links again with the values the walk compared against (`&tree.nil`)
planted in its data pages, so the walk ends; it had 512 runs per check, spent before a proof drew past --inputs, after
which every draw ran away (0x0024a280's tree walk: 325 of its 512 runs got through, then 430 compared of 40,000
drawn). Once sentinels have got an input through, the proof draws give them 4 x PROOF_DRAW_CAP more runs; their
success-ratio stops are unchanged. Inputs only, each compared in full (`level3.inputs_sentinel` counts the compared
ones; the proof ledger line `compared_sentinel`, taken out of `compared_drawn`). 0x0024a280 compares 3,000 of 4,419
drawn (2,898 with planted sentinels). Cases `0x0024a280_native_proofwalk`
(3,000 compared) and must-fail `_wrong`. `EQUIV_OFF=proofwalk` restores the 512.

(integ2, `argfill`; D78) **A callee's out pointer to the function's own by-value parameter.** `FUN_000c9460(&input,
input)` (0x000c9720): the original passes the address of its own argument slot, clang the address of the frame copy
it makes of the parameter. The out-parameter fill stopped at the caller's argument slots (`never into the caller's
argument slots`), so the original's slot got word 0 and clang's copy every word. Where the signature puts a by-value
class parameter's first word at the pointer (every parameter before it a scalar) and the pointee is that class
(`exact_size`), the fill covers its sizeof on both sides, never past it. Cases `0x000c9720_native_argfill`
(`_msvc`), must-fail `_off`.

(integ2, `memwrap`; D78) **An overlap that wraps around address 0.** memfwd's overlap test compared the ranges as
plain intervals, so `memcpy(0, 0xffffffe6, 0x66)` (fuzzed pointers) did not count as overlapping, and ours copied it
as plain memcpy where the original's `rep movsd` (which wraps too) reads what it wrote. The test is now on the 32-bit
address circle: `(dst - src) mod 2^32 < n` or `(src - dst) mod 2^32 < n` (the same as before for ranges that don't
wrap). memub's set-aside of copies over 1 MB keeps the interval test. 0x00277d60 and 0x0027e920 (tri5) pass. Cases
`0x00277d60_native_memwrap` (equivalent) and must-fail `_memmove` (a backward-capable copy where the original copies
forward).

(integ2, D91) **No local-only binding input.** equiv.py bound callee names through `build/xbsymbols.txt` (`xdk`), a
file only the laptop has: there 0x00320d30's D3D callees bound `xdk`, on the queue hosts `paired` / `ordered` (the same
addresses), so its checker view (`@v`) differed by host and a laptop check reported a proven block unproven. The
checker no longer reads the file; every host binds by the code alone, as the hosts (where proofs run) always did.
**Superseded by D101 (user decision c, rev5's review):** dropping the file lost a real check (rev5's mutant
0x00320d30 calling D3D_BlockOnTime for D3D_CheckDeviceFormat passed: the name paired with the original's call). The
list is a shipped input instead: tools/jobq.py's make_job adds the laptop's `build/xbsymbols.txt` to every queue job as
`.inputs/xbsymbols.txt`, equiv.py reads that copy (else the checkout's) and refuses to run without one, and its digest
enters the checker digest, the views' cache key (tree_tu `_view_base_key`), the 64-bit gate's `checker_key` and the
Wine build's binding-map key (wine_link `_checker_key`: the map binds by the list too; a missing list aborts the map
build, equiv.py's SystemExit is not caught there). Every host binds XDK names to their own exports (`xdk`) again.
Cases (must fail, both modes) `0x00320d30_xdk_wrongcallee` and rev5's `_samepop` (D3DDevice_Clear, which pops 24 bytes
as the right callee does: only the binding catches it). The blocks whose view the list changes (88438: 0x00259be0,
0x002685a0, 0x002725e0, 0x00278500, 0x00320540, 0x00320d30) were proven again with it.

(integ1, D54) **Preconditions: `// pre:` and HULK_PRE_NOTNAN.** NOT ADOPTED until the review's changes are re-reviewed
(rev5 signed off with changes on 2ed1ec7e6; the changes below are its items).
Where the original's code and the Wine/native builds can only differ on inputs the game must never pass (a NaN operand:
x87 and SSE hand on different NaNs when two meet: 0x0022ca90, 0x0022cc10, 0x0022cdb0, 0x00308ba0, 0x00229360), the
contract is stated twice, as code and as an annotation (user decision: assert the input is not a NaN, so a violation
stops with a backtrace instead of computing on):
- **Code** (include/compat/pre.h, included by the TU): `HULK_PRE_NOTNAN(x)` for one float or double and
  `HULK_PRE_NOTNAN_N(p, n)` for n floats at p (one statement: a loop in the source changes MSVC 7.1's code even with an
  empty body, rev5's 84760 vs 84761). MSVC 7.1: both are `((void)0)` and the header declares nothing, so the MSVC object
  is unchanged: **an adopting edit must show its block's `@msvc` hash unchanged**. clang (Wine and native builds): a NaN
  calls `hulk_pre_fail(__func__, "notnan(x)")`, a static inline function (no external symbol) that writes
  `hulk: precondition failed: <function>: <condition>` to stderr with a raw `write(2, ...)` system call on the 64-bit
  Linux / Android / macOS builds (none on the 32-bit Wine build), keeps both strings in static words for a debugger, and
  executes `__builtin_trap()`.
- **Annotation** among the block's directives: `// pre: notnan(LOC) ...`, `notnan64(LOC)` for a double. LOC: `argN` (the
  N-th declared parameter; its stack word is counted from the declaration: a double or 64-bit int before it takes two
  words, a by-value struct before it is refused), `*argN[+0xOFF][..0xEND]` (the floats at pointer argument N + OFF up to
  + END, exclusive), `*this[+0xOFF][..0xEND]` (through ecx). Fastcall register arguments are not supported.
- **The checker**: in `--wine` mode (where our object traps), every contract word that holds a NaN is given a finite value
  on both sides before the input runs (the same input otherwise; `level3.inputs_pre_repaired`). Repaired, not excluded,
  and so not capped: the repair keeps the input count (3,000 compared still means 3,000 inputs), where excluding the 390
  of 1,004 inputs of 0x0022ca90 that hold a fuzzed -1 word would have stopped the run. In MSVC mode nothing is repaired:
  the macro is nothing there, so a difference on a NaN input is a difference (rev5's `_msvc_hidden`). Then **every**
contract word is trap-checked: per `// pre:` item, the first input of seeds 0-31 on which the item's words are in
reach; per word of it, that input with the other contract words repaired and this word a quiet NaN, run without the
repair and uncounted: our code must stop at the trap instruction (`ours fault:Invalid_instruction`; `level3.pre_trap:
fired`, `pre_trap_words`). Else the block fails with `pre_trap_missing` naming the words: a macro that checks fewer
floats than the contract (rev5's `_partial`, `_over64`), a LOC that names other words than the code checks, a contract
over an integer field, an item no input of seeds 0-31 reaches, or a contract over 256 words (refused rather than
checked in part). Refused at level 2: an annotation without HULK_PRE_NOTNAN in the block (`pre_without_trap`), the macro without an
  annotation (`trap_without_pre`; both searched in the block's text without comments), an unparsable annotation or an
  argN that does not exist or follows a by-value struct (`pre_unparsed`). The annotation enters the checker view (`@v`)
  and the proof ledger (`pre`, `pre_repaired`), so a proof records what it assumed. `EQUIV_OFF=pre` ignores both (a proof
  refuses any switch).
- Cases (`regress.py`): `0x0022ca90_native_pre` (equivalent; every contract word traps) and `_msvc`, must-fail `_notrap`,
  `_nopre`, `_wrong`, `_off`, and rev5's `_partial` (element 0 checked of 16: pre_trap_missing) and `_msvc_hidden`
  (`_msvc_hidden_off` shows the difference is reachable), `_over64` (b's words past the first 64).
- Not done: other conditions (finite, range).
- (integ2, D65, user decision: option b; D85-D87 after rev5's review) **`defnan`: any NaN is the zero-payload quiet NaN
  of either sign**, `(u & 0x7fffffff) == 0x7fc00000`: 0xffc00000 (the x87 indefinite, SSE's default NaN) or 0x7fc00000
  (arm64's default NaN for 0/0, inf-inf, sqrt(-1), and the negation of 0xffc00000). The game does pass NaNs to the
  matrix blocks (play3 frame 37080: slot 24 of FUN_0027f2a0's render table hands FUN_0022ca90 a matrix whose 3x3
  rotation is all 0xffc00000), so `notnan` trapped the Wine build there. With these as the only NaNs, x87, SSE and arm64
  hand on the same bits up to the sign (a NaN meeting the same NaN, or a generated NaN; a NaN's sign is unspecified, and
  sign-only NaN differences are inconclusive natively, `nansign`). `HULK_PRE_DEFNAN(x)` / `HULK_PRE_DEFNAN_N(p, n)` trap
  only on another NaN (a test on the bits: no float load); MSVC 7.1: nothing. Annotation `defnan(LOC)` (floats only).
  The checker (`--wine`):
  - a contract word holding another NaN gets a finite value or an allowed NaN (sign by the seed);
  - one input in four plants allowed NaNs (`level3.inputs_defnan_planted`) in one contract word, all words of one item,
    every contract word, or a random third of them, so the contract's NaNs are compared alone and together;
  - the trap check plants, per word, five NaNs outside the contract (0xffffffff, 0xffc00001, 0x7f800001, 0xff800001,
    0x7fc00001, and (rev5's re-review) the even payloads 0x7fc00002, 0xffe00000, 0x7fa00000 plus one NaN per word drawn
    from the seed; under `notnan` also the two allowed ones; doubles four) and wants a trap on each (D86: a macro blind
    to the sign, to signalling NaNs or to even payloads fails); each allowed NaN per word must not trap and must compute
    as the original (`pre_defnan_words`); and three runs with every defnan word holding an allowed NaN (signs
    alternating; all 0xffc00000; all 0x7fc00000) must not trap and must compute as the original (`pre_defnan_all`:
    differences that need several NaN operands at once). Any of these failing, or skipped because the time budget ran
    out, fails the block (`pre_trap_missing`).
  Level 2 wants, per condition named, its own macro: a notnan macro under a defnan contract traps on the allowed NaNs
  (`pre_without_trap`, and `trap_without_pre` for the stray macro). Cases `0x0022ca90_native_defnan` (equivalent,
  `_msvc`), must-fail `_notnanmacro`, `_overtrap` (a hand trap on any NaN in a->m[1][1]), `_nanbranch` (ours stores 1.0
  on a NaN), `_partial`, `_off`, and rev5's `_signblind` (traps only on positive quiet NaNs), `_oddpay` (misses
  even-payload NaNs), `_rotneg` (differs only when a's diagonal is all 0xffc00000), `_rotnan` (differs only
  when a's three diagonal words are NaN, the frame-37080 shape), `_pairnan` (only when a->m[0][0] and b->m[1][1] both
  are), plus `_onlyneg` (D65's first test, allowing only 0xffc00000). Used by 0x0022ca90, 0x0022cc10, 0x0022cdb0,
  0x00308ba0.
  - (D87) **0x00308ba0's trap is wider than its use.** `HULK_PRE_DEFNAN_N(&periodScale, 2)` runs at entry on every
    call, but periodScale and dampingScale are read only when `dirty` is set and `owner->properties` has a positive
    mass; a NaN outside the contract in a call that never reads them traps the builds where the original returns
    normally. The checker trap-checks the words on an input that reaches them, so it does not see the extra width.
    Accepted as the contract (the game's values stay inside it in play3); a check placed at the reads would follow the
    use exactly (not built).

(integ3, D152; the user's decision) **Range contracts: HULK_PRE_RANGE / GT / GE / LT / LE.** The user's rule: a function
that the game only ever calls inside a domain says so in code, and the port asserts it ("put an assert if the function
is ever called with an out of range input"), one reusable mechanism with the NaN contracts above.
- **Code** (include/compat/pre.h): `HULK_PRE_RANGE(x, lo, hi)`, `HULK_PRE_GT(x, c)`, `_GE`, `_LT`, `_LE`, at the top of the
  body, the subject a bare parameter name. MSVC 7.1: nothing (32-bit bytes and proofs unchanged). clang (the Wine and
  native builds): the check; every condition is false for a NaN, so a NaN traps too. A failure writes "hulk: contract
  failed: FUNC: EXPR (value 0x...)" and traps. `HULK_CONTRACTS` (compile time): 2 trap (the default; the Wine build and
  every native release build, tests/test_contract_flags.py checks no build defines it), 1 log, 0 off (debug builds only;
  such a build proves nothing). A generic `HULK_PRE(cond)` exists outside proofs; a proven block refuses it.
- **Annotation**: `// pre: range(argN, lo, hi)` / `gt(argN, c)` / `ge` / `lt` / `le` (constants: decimal, hex, inf), the
  parameter's kind from the signature (float, double, integer); memory LOCs are refused for now. The macros and the
  items must state the same claims (by parameter name and constants: L2 `pre_macro_mismatch`), and the block cites every
  reference to the function in the XBE (`// pre-callers: 0x...`: E8/E9 rel32 calls and jumps and absolute words, found
  by `pre_callers`: L2 `pre_census` when one is missing), with the trace evidence next to it (reviewers judge it).
- **Checker**: --wine repairs drawn inputs into the domain (a float redrawn inside, an integer to its nearest bound; one
  input in twenty at the extreme inside value of a finite bound), never skipping one; the trap check plants each finite
  bound's value just outside (must trap), NaN (must trap) and just inside (must compute as the original), which pins
  the bound's sense (GE vs GT). equiv64 repairs alike and the contract is in the x64 gate's AST digest.
- **Callers**: every tree block's range contracts are indexed (and the checked file's); an input on which the ORIGINAL
  passes a contracted callee an argument outside its range makes the run `unsupported`, class
  `pre_violation_in_original`: the caller's domain needs its own contract or the callee's contract is wrong.
- A directed patch of an argument word no longer overrides an earlier repair (the repair is applied last; it could only
  cause a false failure before). Cases `0x0009fb20_native_range` (equivalent), `_mismatch`, `_census` (fail),
  `0x0009fb20_x64_range`; tests tests/test_pre_contracts.py, tests/test_contract_flags.py.


(integ4, post; rev5) **Postconditions on out-parameters.** A caller's stub of a callee that returns an index through an
out-parameter drew it unconstrained, so `encounters[index]` after a true return landed outside the array, a false
`layout` natively (0x001fa7d0 calling 0x001f87e0). The callee states what it returns:
`// post: ge(*arg3, 0) lt(*arg3, *this+0xc68) when ret` (when its result is nonzero, al for a byte result, the integer
*argN lies in the bounds: constants or the signed word at the original's 32-bit offset of the object in ecx), with
`HULK_POST_GE((int)*outIndex, 0); HULK_POST_LT((int)*outIndex, encounterCount);` right before that return
(include/compat/pre.h: the same check and trap as HULK_PRE_*, nothing under MSVC).
- The callee's own runs (equiv.py) check it on every compared input where the ORIGINAL returns nonzero, reading *argN
  and the field from the original's memory after its run (the post-state); a violation fails the run (`post_refuted`).
  A promotable run needs POST_MIN (50) such checks with POST_PAIRS (10) distinct (out, bound) pairs, a bound counting
  only where the original's compares read its field; short of that it is `inconclusive`, class `post_unverified`. When
  the random and directed inputs reach too few (0x001f87e0 returns true on 18 of 3,000: three equalities at once), the
  post phase re-runs the original's own true inputs with only the bound field redrawn (every word the deciding compares
  read stays), each compared in full (`post_phase`; `post_checked`, `post_pairs`, `post_ret0` in the report). A constant
  bound must hold over the harness's fields, which are not bounded (`lt(*arg3, 16)` is refuted where the fuzzed count
  passes 16). L2 `post_macro_mismatch` when the items' and macros' operators differ.
- equiv64 checks the operands (the subject `*param`, the bound's field by name at the item's offset, own or a base's;
  unsupported otherwise), and the items and the resolved operands are in the x64 gate's AST digest.
- Callers (equiv64): a stub of a callee whose tree block states a post (found by FUN_<addr> or by the block's `// sym:`
  symbol) draws *argN inside the bounds when its result is nonzero, the field read after the call on each side at that
  offset's leaf (stubs leave it as it was, so it agrees with the callee's post-state check); no value inside -> the stub
  returns 0. Only when the proof ledger holds a passing line for the callee's current code and view (else the plain
  fill). `EQ64_OFF=postproof` takes a case file's own statement without a proof: development only, proves nothing.
Cases `0x001f87e0_post` (equivalent; `_proof` at 3,000), `_wrong` (post_refuted), `_nomacro` (L2), `_const`
(post_unverified), `0x001fa7d0_x64_post` (equivalent), `_readfalse`, `_stride`, `_wrongcount` (layout); tests
tests/test_post_contract.py.

(integ8, D165; rev5) **Return postconditions.** `// post: ge(ret, 0)` (gt/ge/lt/le/range on `ret`, no `when`) states that
every return of the function lies in the range, and never a NaN; the source returns through the macro on every return
statement (`return HULK_POST_RET_GE(v, 0.0);`, include/compat/pre.h: a statement expression natively, `(v)` under MSVC 7.1,
so a matches block keeps its bytes). It compiles into the Wine image, so a new or changed one lands with a Wine pair.
- The block's own runs: the original's return (eax, eax:edx or st0 by the signature's return kind; a pointer, struct or
  void return is unread) is checked on every run; one outside (a NaN too) fails the run (`post_refuted`). A promotable run
  needs >= 50 checked returns (`post_ret_checked`) and >= 2 distinct values (`post_ret_values`, a union over shards),
  else `post_unverified`. L2 `post_macro_mismatch`: items and HULK_POST_RET_* macros differ, or a `return` without one.
- The view: every block's `// post:` lines (return and out-parameter items alike) are in its checker view, so a post
  added or edited after a proof is another view: re-proved, never carried (`rest`).
- Matches blocks: a run of a matches block that states a return post gives a `post` line in config/proof-ledger.jsonl
  (kind post: addr, mode, the block's code hash in that mode, view, checker, post and domain (`// pre:`) lines,
  post_ret_checked/values, job), written only by `tree_tu.py hash --proven` from a promotable run of the code and view
  as they are now; `revoke --kind post` revokes one. It proves nothing else (ledger_line_proves refuses the kind: no
  pin, no unproven list).
- Callers (equiv.py, per mode): a run in mode M relies on a direct callee's return post only when it is proven in M: an
  equivalent callee's equiv line of M for its pinned code whose view, with the other mode's line, is the pin's @v; a
  matches callee's live post line of M for its code and view now, recording its post and domain lines as they are now.
  A line of the other mode never serves. Then the stub of a direct, non-tail call draws its result inside the range
  (st0 or eax; one input in twenty at the inner bound), identically on both sides. A virtual call is never drawn. The
  accepted callees go into the caller's view (`callee_posts`: post and domain lines, the accepting line), so a callee
  proved, edited or revoked makes the caller re-prove; tree_tu's view cache keys on `equiv.ret_post_state()`.
  `EQUIV_OFF=postproof` accepts a stated post without a line (regress only, proves nothing); `calleepost` switches the
  draw off.
- x64 callers (integ9; rev5): equiv64 draws a direct callee's return inside its range when the post is accepted in BOTH
  32-bit modes (`equiv.accept_ret_post` msvc and wine; equiv64.ret_post_accept). The harness compares the 32-bit and
  64-bit clang objects of one source, so it has no x64 evidence for the callee; it needs none: natively the callee
  returns through HULK_POST_RET_*, so it returns in range or traps, and the 32-bit proofs say the original never
  leaves the range. The stub is drawn only after a `call rel32` to it (Side.direct_call: never a vftable slot, a
  function pointer or a tail jump), never for the function under check, never when its `// sym:` names two return-post
  blocks; float, double and integer results (a pointer or record never), one input in twenty at the inner bound
  (equiv._pre_range_fix), the same on both sides. The AST digest's `calleepost` part holds each accepted callee's
  evidence identity per mode (post and domain lines, kind, code, view; not the line key), so x64_gate re-runs a caller
  when a callee is proved, edited or revoked. `EQ64_OFF=postproof` accepts a stated post without lines (regress only),
  `calleepost` switches the draw off. post_fill skips return items (it raised TypeError on them).
Cases `0x00085f80_retpost` (+`_wine`), `_wrong` (post_refuted), `_nomacro`, `_othermacro` (L2), `0x001c04e0_calleepost`
(+`_wine`; equivalent only with the draw), `_lined` (+`_wine`: the landed post lines, no switch), `_off` (fail); tests tests/test_ret_post.py (the refusals: no line, the other mode's line, a stale post or domain).
x64: `0x001c04e0_x64_calleepost` (equivalent only with the draw), `_lined` (no switch), `_off` (layout), `_inrange`
(+`_lined`: a write inside the range fails with the draw), `_indirect` (through a function pointer: not drawn, layout);
tests/test_x64_ret_post.py.

(integ5, D155a; rev5) **Speed: the unicorn binding's hot calls.** A slow proof's time is the Python hook logic
(`_on_code` per instruction, `_stub` per stubbed call); Unicorn's emulation is negligible. `_fast_uc` takes the
binding's per-call wrappers out of the Machine's register and memory reads and its four hooks (same values; a register
cache emptied wherever the CPU state can change; tests/test_fastuc.py), 1.05-1.2x; a run's inputs, verdict and digests
are unchanged (the selftest is identical). The wall-clock lever for a 10-hour proof is sharding (below).

(integ5, D155c; rev5) **Sharded proofs.** A slow block's 3,000-input proof can run as N queue jobs at once:
`equiv.py TU ADDR --json --inputs 3000 --shard K/N` for K = 0..N-1 (N >= 2, proof-sized runs only). Shard K draws its
inputs from the seeds K + N*j (the input, its memory, its planted contract values: everything `build` and `_pre_fix`
draw), a fixed slice no other shard touches, and compares ceil(3000 / N) of them; each shard is otherwise a whole run
(exploration, directed inputs, proof draw) on its own inputs. `--shard` absent is the unsharded run, unchanged (the
selftest's summaries are identical). A shard proves nothing alone (`proves`: "one shard of a sharded proof").
`tree_tu.py hash --proven` takes the shards' reports with any others: the shards of one block and mode
(same symbol, code hashes, view, checker, asked inputs; grouped without the job) merge into one report
(`merge_shards`), which the whole run's rules then judge (`equiv.level3_verdict`). Merge rules, by level-3 field
(a field no rule names refuses the merge: default-deny):
- refused: a shard missing or twice, shards cut another number of ways, other code/view/checker/contracts, any
  EQUIV_ON/OFF switch, a shard `unsupported` (stubexit, split_unpinned, pre_dominated, pre_violation_in_original, ...)
  or cut by the CPU cap (`time_cut_wall`), shards that disagree on `pre_trap` / `pre_trap_words` (the contract trap
  must have fired in every shard: each shard's own run already fails without it).
- a difference anywhere: the shards' mismatches are the merged run's; `ok` only when every shard's is; a failing
  shard makes the merge fail.
- summed, then judged as one run's totals: inputs_* counters, statuses (so the wild/both_fault, copy_overlap and
  pre_outside_dropped shares and the inconclusive caps read the totals), post_checked, post_phase, post_ret0,
  post_unread, sentinel/stubexit/vsplit run counts, work, workn, cpu, unexplained, the defnan/range repair counts.
- compared inputs: the distinct ones (each shard lists its compared inputs' keys, `compared_keys`: a hash of the
  input's own seed, overlay and stack patch); an input compared twice counts once (`compared_duplicates`), and a shard
  without the list refuses the merge. run_shortfall then needs 3,000 distinct.
- post pairs: the union of the shards' distinct (out, bound) pairs (`post_pair_list`), never a sum.
- coverage: an edge counts as covered when any shard took it (the intersection of the shards' uncovered edges,
  `missing_all`, is what stays uncovered); the shards must agree on the edges to cover (dead edges a shard took
  count once); then the same ACCEPT_COVERAGE bar.
- informational: the largest long_steps / rep_allow_max / static_counts / early_returns, any of huge_rep /
  probe_skipped / covcap / inconclusive_cap_hit / time_budget_hit, per-shard lists of proofcap / proofdraw /
  long_skipped / input_digest / coverage_with_inconclusive, the first post_refuted / pre_violation note.
The ledger line of a merged proof has `shard_n` and `shard_jobs` (every shard's job) and no single `job`; its D154 line
key includes the sorted shard jobs (other lines keep their keys). `hash --proven` prints each shard group's outcome
(`shard_merge`: merged, or refused and why).
Tests: tests/test_shard_merge.py; regress `0x001f87e0_post_wrong_shards8` (shard 7 alone is equivalent, the merge
fails post_refuted, seven shards don't merge).

(integ6; rev5) **Distinct compared inputs.** Every run, sharded or not, counts distinct compared inputs toward --inputs:
an input is identified by what `build` makes it from (its own seed, overlay and stack patch: `compared_keys`, listed
in every report). Some phases can build one twice: the post phase redraws a bound field to a value it drew before
(0x001f87e0's seed 2649), two tie compares plant the same overlay (0x00230800). Such an input is still compared in full
(a difference fails as anywhere) but counts as `inputs_repeated`, not in inputs_run, nor in the compared subcounts
(inputs_compared_small, inputs_sentinel, inputs_nan_eq, inputs_memfwd) or post_checked; the proof draw then draws on
until 3,000 distinct inputs are compared. (The bool-fix counterfactual re-run, `_bf`, never counted: it returns before
the count.) regress checks inputs_run == the number of distinct keys on every case, and that `0x001f87e0_post_proof`
reports its repeat.

(integ6, D159; rev5, lead) **Carrying a proof to a moved view (`tree_tu.py hash TU --carry [--addr A]`).** A block's
checker view (`@v`, checker_view) holds, besides the signature and the rest, our declarations of its callees (`decls`),
their pointer parameters' pointee sizes (`pointee_sizes`, both per callee address) and the level-2 bindings (`bindings`,
per symbol). Those entries are read only when a run calls or tail-jumps to their callee; an edit elsewhere (a gen
include, a header) that moves the entry of a callee no run reached changes the view and nothing the proof ran. Each
report now has `view_parts` (a hash of every view key but those three, `rest`, and per entry a hash of its value;
symbols hashed: the ledger holds addresses and hashes only) and level3 `touched`: `callees`, every call / tail-jump
target either side reached in any run of the check (directed, discarded and inconclusive runs included), and
`symbols`, every bound symbol except those our code (with the helpers that run in place) references only by calls
(REL32) to an address no run reached: a data reference, a symbol bound to a reached callee, an unresolved or an
unreferenced one counts as touched. A ledger line written by hash --proven records both (a sharded proof: the union of
the shards' touched sets; a shard without them leaves the merged line without them). `hash --carry` re-pins a block
without a run, per mode, only when a ledger line of the same block, mode, code hash and checker digest (the same
equiv.py and XDK list) exists that
- is a run line (never a carried line: a carry always goes back to the run's own touched sets) recorded with view parts
  and touched sets (a line recorded before D159 never carries) and proves (ledger_line_proves);
- has the same `rest` as the view now (signature, return kind, conventions, narrowing, issues, conflicts, contracts,
  switches and any key a later checker adds: default-deny), and its parts' and touched sets' keys are exactly the known
  ones;
- differs from the view now only in decls / pointee_sizes entries of callees outside `touched.callees` and bindings
  entries of symbols outside `touched.symbols` (an entry added, removed or changed).
- (rev5) passes level 2 under the view now with the run's own outcome: level 2 reads every callee's declaration and
  binding, reached or not, so the carry's view-only run does levels 1 and 2 in full (decl_arity too) and its
  `l2_parts` (level 2 ok, a hash of its issues and of the declared-arity findings) must equal the run line's (recorded
  since D159); a new arity finding on an unreached callee refuses the carry.
The view now is recomputed by that view-only run and must equal the block's view. The carried line is the run line with
the new view and parts, `carried_from` (the run line's D154 key) `carry_delta` (the entries that moved) and `carry_l2`; it proves
only while its run line does: revoking the run line (by key or by its code and checker) revokes it, and ledger_index
counts it only after its proving run line. Tests tests/test_carry.py (mutation-checked: each condition's removal fails
it).

(integ6; rev5) **Checker epochs: carrying across a non-semantic checker change.** equiv.py changes several times a day
(36 commits 11-13..11-20), and every change is a new checker digest. A carry needs the run line's checker *epoch*,
not its digest. A digest is its own epoch, unless config/checker-epochs.jsonl (append-only, merge=union) marks it
as the same semantics as the digest before it:
`tree_tu.py epoch-mark DIGEST --same-as PREV --why TEXT --review TEXT --selftest JOB... --prev-selftest JOB...
--regress JOB... --prev-regress JOB...` (queue job ids only: the evidence is read from build/jobs/out, a job whose
output is missing refuses the mark, never a file handed in).
The mark is refused unless all of the following hold:
- (a) the host_selftest jobs under DIGEST and under PREV each ran the digest they are given for and passed, DIGEST ran
  on every host PREV did, and every job's summaries are identical (input digests, edges and uncovered hash, work,
  statuses, first differences);
- (b) the full regress suite's queue jobs under each digest (each run with `REGRESS_SUMMARY=jobsrc/regsum.jsonl`)
  cover exactly the suite's cases once per digest, pass every case under DIGEST, ran each case under its own digest,
  and have the same facts per case (status, class, distinct compared count, repeats, input digest,
  compared-keys hash, edges, work, first difference);
- (c) `--review` cites the reviewer's approval of that specific change. Only changes that cannot alter what is
  generated, executed, compared or counted qualify: binding shortcuts such as fastuc, pure refactors, logging.
  Anything touching input generation, stub models, budgets or the workclock constants, comparison, classification or
  promotability starts a new epoch, whatever the tests say.
The mark records the jobs, hosts and a hash of the regress facts. A digest marked twice, or a cycle, keeps its own
epoch (default-deny). `tree_tu.py epoch-split DIGEST --why --review` appends a split that cuts a mark later found to
be semantic. Epochs are read when used, against the file as it is now: a carried line records `carry_checker`, and it
proves only while its run line's checker and carry_checker share an epoch, so a split stops every carry made across
that link without rewriting anything (the D154 pattern). A mark widens carry only, never what a run line proves:
ledger lines keep their raw digests, and revocation stays keyed on (code, raw checker). Tests tests/test_carry.py
(carry across a mark, then split; marked twice; cycle; the evidence rules; mutation-checked).

(integ4, `stubexit`; rev5) **Loops a stub ends.** A loop whose condition is a stubbed callee's result (`while
(registry->Pending())`, drained by real code elsewhere; `do r = Status(v); while (r != 2)`) never ends on random stub
results that keep it going, so its inputs time out and its body is never compared. Static half (`_stubexit_sites`, the
original's code only): `call f` (direct; not a constructor-like `returns_this` or noreturn callee; CRT helpers and
intrinsics never reach a stub), then only `add esp, imm`, register copies and one `test r, r` / `cmp r, imm`, then
`je`/`jne`, where the jcc is the loop's back edge, a jump out of it from inside, or a guard in front of it (jumps past its
end, falls into its head through padding). Dynamic half: when the original runs out of steps, a site whose call repeats
and whose jcc is among the hot compares (or, `sealed`, a guard in front of a loop nothing leaves, no ret, no jump or jcc
out, no indirect or noreturn call, where the run is stuck: 0x00088020's anti-piracy `if (FUN_00209a8e("D:\\") != 0x800)
for (;;) ...`) re-runs the input (label `+sx`) with those callees ending their loops. The original's run decides at its
own call site, per callee: n results that continue, then one that ends the loop, n redrawn per loop entry from the seed
(0..3 three times in four, else 3 + 2^k, capped at 64 and at a quarter of the step budget at the timed-out run's cost
per round; 0 for a sealed guard), and records them per call index (`ret_override`); ours gets the same result for its
call of that index, so an extra or missing call shifts the indices and fails. Values: `test al` ends on a zero low byte
(eax 0, or other bits set: a side that tests the whole eax goes on) and continues on a nonzero one; `test eax` continues
on 1, 0x100, 0x80000000 or another nonzero word (a side that tests only al ends at 0x100); `cmp r, imm` ends on imm and
continues on imm ^ 1. Every such input is compared in full. Report: `stubexit_runs`, `inputs_stubexit`,
`stubexit_sealed` (inputs through a sealed guard), `stubexit_n` (the drawn n). `EQUIV_OFF=stubexit` switches it off
(proves nothing). The evidence it matters: 0x00088020 compared 170 of 3,000 inputs with it off (96703/96704, 7,656
timeouts); the 3,000-input runs with it on are 101394 (MSVC) and 101395 (--wine). On small functions the old loop
repair already ends such a loop at its first round, so random inputs reach few rounds: case `0x001f67c0_stubexit` (a wait loop) and its must-fails (`_inverted`, `_extrabody`, `_round6`: an
extra call on the sixth round only), `0x00086240_stubexit*` (a drain loop: inverted, extra condition call, extra body
call, wrong exit constant, width), `0x00088020_stubexit_sealed` (the guard inverted: ours never returns), tests
tests/test_stubexit.py (the sites; a noreturn call unseals a loop). A loop whose exit tests memory a stub doesn't
write (0x002731d0 DriveThread, `while (!s->stopped)`) is not this rule's.

(integ4, D152b; rev5) **Contracts along a call chain.** A contract on a callee makes every caller whose original passes
it an out-of-range argument unsupported (`pre_violation_in_original`); with fuzzed inputs that is every caller that
passes its own parameter or a global on (0x0009faa0's `ge(a, 0)` broke 0x000a1b30, whose dt is the frame time).
- The caller states its own domain: a range item on its parameter, and on a global it passes (`ge(*0x0049ec8c.f32, 0)`,
  the word's type after the dot; macro `HULK_PRE_GE(*(float*)&DAT_0049ec8c, 0.0f)`; the global's census `// pre-writers:`
  must cite every XBE reference to it). Range items are repaired in MSVC mode too (notnan/defnan stay --wine only); a
  contracted global is drawn inside its range at every memory epoch, the same on both sides (a callee may still write
  it). An input still outside the caller's domain with a complete `// pre-callers:` census is dropped
  (`pre_outside_dropped`; half the inputs dropped: unsupported `pre_dominated`); an input inside it that breaks the
  callee's contract still makes the run unsupported. `EQUIV_OFF=premsvc` / `grange` / `preoutside` prove nothing.
- Landing: `verify --changed-since` adds the TUs of every XBE caller of a function whose `// pre:` lines changed and
  probes each caller block (600 inputs, at least 300 compared, MSVC and --wine): a caller whose original breaks the new
  contract fails verify (`contract caller breaks the contract`); references through data words (vftable slots) are
  listed as `unprobed_slots`. TREE_TU_OFF=contractcallers off. Cases `0x000a1b30_pre_{domain,nocensus,nowriters,
  wrongglobal}`.

(integ7, item 8; rev5) **Range contracts on object words.** A range item can name a word of the object the member
function runs on: `// pre: ge(*this+0xf4.f32, 0)` (one 4-byte word; the type suffix `.f32` / `.i32` is required).
- The macro names the field: `HULK_PRE_GE(shake[0].time, 0.0f)` (a field path of `this`, constant indices only; a trap
  natively as for parameters). tools/pre_field.py's probe resolves the path in a libclang i386 parse of the TU (the
  definition's class, its bases at their offsets) to (32-bit offset, type, size): items and macros must state the same
  words with the same type and bounds (`pre_field_probe`, `pre_macro_mismatch`).
- Inputs: the word at ecx + OFF is drawn inside the range by the Machine in every memory epoch (after the sentinel fill,
  before overlays, so the trap check's plants win): each stubbed call's havoc redraws it in range on both sides, as a
  contracted global. Stub out-parameter fills write only frame words, never the object. An input whose word lies outside
  the drawn memory (ecx null, on the stack, our object) is set aside (`pre_base_unmapped`; over 10% of the inputs keeps
  the run from promotion). `EQUIV_OFF=orange` proves nothing. tools/equiv64.py draws the `this` record's leaf at that
  32-bit offset inside the range (the leaf must be the item's type, 4 bytes on both targets).
- Census (`pre_census`): the writers of the words, cited in the block's own `// pre-writers:` lines. Typed: every tree
  TU that names the class or an RTTI class derived from it is parsed; an assignment, compound assignment, `++`/`--` or
  address-of on a member lvalue of one of those classes (any namespace: gen's classes and TU-local views) whose 32-bit
  offsets (every element for a variable index) overlap a word: its block must be cited. Raw: every store to
  [reg + disp] (not esp/ebp) overlapping a word in the classes' methods (their RTTI vftables' slots and the functions
  referencing those vftables: constructors, destructors): cited by instruction or function, or dismissed with a reason
  (`// pre-writers-dismissed: 0xINSN (why)`). A writer (found or cited) the block calls directly refuses the items
  (`pre_writer_callee`). Residual, a reviewed claim: pointer-strided stores outside these methods, other-named views
  outside them, whole-object copies, memset, reference bindings.
- (integ7, rev5 (a), D164) **Initialization leg** (`pre_uninit`): a word nobody writes is any stale value, so every
  constructor of the family must store it: the functions referencing a family vftable, less its destructors (a
  vftable slot that stores the vftable, and any vftable-referencing function that calls a destructor: a destructor
  body ends in its base's). A constructor stores the word itself (a 4-byte store to [reg + OFF]) or through a family
  constructor it calls; an immediate must lie in the range, another value is cited (instruction or constructor in
  `// pre-writers:`); a function the heuristic misreads as a constructor is dismissed with its reason
  (`// pre-writers-dismissed: 0xF (why)`). Fail closed (rev5): a destructor is left out only when the block lists it
  in `// pre-dtors: 0xF (why)`; an unlisted one counts as a constructor, and a listed function the code doesn't show to
  be a destructor refuses the items (cases `_init_dtorunlisted`, `_init_dtorwrong`); tests/test_pre_field.py covers
  the static-instance leg on synthetic items (a word past its data item's end is refused, never skipped). Every static instance (a config/data.json item typed as a family class)
  holds the word in range in its initial image (XBE bytes, bss zero). A whole-object copy of a family class (its
  `operator=` or copy constructor) is a typed writer to cite; memcpy of the object stays residual. 0x000a97e0's time
  items fail it (the constructors store only the durations): play3 trapped at frame 8,730 on an idle shake's stale time
  (ckpt1's control 106054; the contract was reverted in cf100e24e). Cases `0x000a97e0_native_orange` (now must-fail),
  `_init` / `_init_msvc` (the durations' items: pass), `_init_uncited`.
- (integ7, rev5 (b), D164) **Guarded items**: `ge(*this+0xf4.f32, 0) if gt(*this+0xf8.f32, 0)` is an object invariant:
  wherever the guard word is in its range, the word is in its. The macro sits after the guard:
  `HULK_PRE_GUARD(shake[0].duration > 0.0f) HULK_PRE_GE(shake[0].time, 0.0f);` (include/compat/pre.h: `if (g)` in
  clang, nothing under MSVC 7.1); item and macro pair by both fields' probed offsets, types and bounds. The Machine
  draws the pair together every epoch and repairs the word only where the guard holds (the guard on another page is
  read from that page's draw), so a havoc redraw can't make guard-true / word-out; the entry repair and the --x64 leaf
  draw follow the guard alike. The trap check plants the word outside with the guard true (must trap) and with the
  guard false (must not trap and must compute as the original, `pre_guard_off`). Census: the guard words' writers are
  cited too, and a function that writes a guard also writes the word or is listed in `// pre-guard-off: 0xF (why)`
  (it only makes the guard false); a constructor may make the guard false instead of storing the word (an immediate
  outside the guard's range, or listed there); a static instance whose guard is false may hold anything. Cases
  `0x000a97e0_native_orange_guard{,_idle,_active,_outside,_writer}`, `_orange_guard_msvc` (_idle: play3's crash state,
  an idle shake's stale time -0.34, now no trap). tests/test_orange_pair.py checks the pair draw after havoc directly (a guard-true redraw
  never leaves the word out; the mutant without the pair logic does): 0x000a97e0 reads its shakes before any call that
  redraws memory (its runs with EQUIV_OFF=orange stay equivalent), so no case of it reaches that path.
- 0x000a97e0 (the six shakes' times, >= 0; writers 0x000a9390 time = 0 and the block's own time += dt): MSVC 105757 and
  --wine 105758 equivalent at 3,000 (46/46 edges; no x87_range inputs; EQUIV_OFF=orange 105760 too: the epoch-0 repair
  already covers this block). Only the MSVC proof is recorded (rev5): dt is still free, and dt below about -709 with
  time 0 overflows clang's exp(-t) where the x87 stays finite (`0x000a97e0_native_orange_negdt`, a planted input:
  `EQUIV_ON=plant:sK=0xV,plant:this+0xOFF=0xV`, regress only; 12,000 random --wine inputs never drew it). --wine and
  --x64 wait for its dt contract (D152b on the five derived vfunc_35s). Cases
  `0x000a97e0_native_orange{,_nosuffix,_wrongfield,_i32,_nowriters,_calleewriter,_negdt}`, `0x000a97e0_orange{_msvc,
  _negdt_msvc}`. The checker digest covers tools/pre_field.py.

(integ1, D39, `nanpayload`) **Dropped (user decision D50, 2026-11-15).** A rule to set aside quiet-NaN words that differ
only in payload (x87 hands on the larger significand when two NaNs meet, SSE the first operand) was written (a07ba065a),
rejected by rev3 (integer -1/-2 words are qNaN-shaped: an int mutant passed), restricted to words both sides last stored
as whole 4-byte floats (71ed04064), and then rescued none of the blocks that motivated it (0x0022ca90, 0x0022cc10,
0x0022cdb0: clang copies the result into `*this` as integer words; 0x00308ba0: the original copies the word with `mov`).
The code is removed; NaN words that differ in payload are differences (those blocks are fixed in source or stay failing).
What stays: reports record `equiv_on` / `equiv_off`, a non-default switch enters the checker view, and `tree_tu.proves()`
/ `wine_gate.judge()` refuse a run made with any switch (`EQUIV_ON` names no rule now). Its cases stay as regressions of
the plain checker (`0x0022ca90_native_nanpayload{,_wrong,_nanconst,_share}`, `0x00035ce0_native_nanpayload_byte`,
`0x000a92c0_native_nanpayload_sret`, `0x0021e080_native_nanpayload_int`: all fail).

**Wild control flow** (`statuses`: `wild`). A run stops (`fault:wild_jump`) where control leaves the
function's own code: a return through a return address that a fuzzed pointer or an overflowed stack buffer
overwrote, or a call through a fuzzed function pointer into junk. Before, the junk ran on, with effects that
depended on each side's frame layout. An indirect call through a fuzzed pointer that lands *inside* the
function under test (`fault:wild_call`) is caught too: an unaligned read across a heap pointer and a small
int spells `0x0013400c`, and the original ran its own code from there while ours, whose code is elsewhere,
stubbed a call (or the other way round, for a pointer into our object). An input is inconclusive when the
original goes wild, or ours makes such a call; ours going wild where the original returns is still a
failure. An input on which both sides fault, with the same calls and writes up to there and only the fault
kinds differing (`statuses`: `both_fault`), is inconclusive too. When more than 10% of the completed count
is set aside this way, the run isn't `promotable`: a model of some call is probably off (a stack that
drifts until the final `ret`), and that hides the code. A call through `[0xffffffff]` reads its target
wrapping around to address 0, as the CPU does. An input on which the original doesn't return (step limit 50k, or the 1000-page limit) is inconclusive. If
the first 4 inputs all run out of steps, the rest get 1M steps (and 3x the time budget): long but
deterministic code such as string building. If 6 of the first 8 still run out, the budget goes back down and loop repair
takes over (rb-tree inserts on fuzzed, cyclic trees: 3 completed inputs became 84). One where the original faults is compared up to the fault, but
not counted as a pass, and its branches don't count as covered. While fewer than 8 inputs have completed,
faulting inputs don't stop the search (up to 192 of them). The step budget isn't raised when the early
timeouts come from a `rep` string instruction with an absurd (fuzzed) count or from a loop that a stubbed
callee keeps going (hundreds of calls). Then input 0 is run once with 8M steps: if it returns, the code is long but finite (100 objects with 66 stub calls each, a 2048-slot scan)
and the rest get twice the steps it took (at least 1M) and 3x the time budget; and an input where such a fill or copy got through in the original
but our semantic copy hit the page limit is inconclusive. (Round 11.) While every input that ran out of steps did so in
a loop over a constant count, inputs whose original returns within 256 steps (`if (start == 0) return`) don't count
toward those first 4: the budget is decided at the 4th other input. When three of
the first four ran out of steps, each in a loop that counts down from a constant (`mov ebx, 0x800; ... dec ebx; jne`),
and the fourth returned through a stub result that skips the loops, the 8M-step probe runs too. Long code the probe
proved finite gets up to 8x the time budget (not 3x) while fewer than 50 inputs have completed and the original
returns on at least four in five. When the first four ran out of steps in walks over fuzzed links (below), the long
budget is skipped: they are runaway walks.

**Return type** comes from our mangled name. For a C name it is inferred from the original's call sites.
If ours returns `void` but the original's direct callers read `eax` (or `st0`) after the call, the return
value is compared anyway, and `return_note` says so.

**Coverage** counts taken/not-taken for every conditional branch (except dead sides: a jcc right
after `cmp r, r`/`sub r, r`/`xor r, r` that nothing else jumps to; the zero side of `lea ecx, [esi + 4]; ...;
test ecx, ecx` where esi is a pointer, the null check of `&this->member`, also when the lea's result is kept in
a register across calls and branches (`lea edi, [esi+0x1f58]; call f; ...; test edi, edi; je`: a forward data
flow; a call ends it for eax/ecx/edx only, since the original keeping it in ebx/esi/edi/ebp relies on the callee
preserving it); the wraparound side of `lea ecx,
[ebp + 3]; cmp ebp, ecx; jae` when either register is used as a pointer; a jcc whose flags come from
registers that hold the same constant on every path (`xor eax, eax` before a loop, `test eax, eax; jne`
after it); sides a source declares with
`// equiv-dead: +0x63 taken, +0x70 not taken: why` after hand review, listed in `coverage.declared_dead`;
and everything only a dead side reaches; a side a rule calls dead that a run takes anyway counts normally
and is listed in `coverage.dead_taken`, a checker bug to report), 0/1 for every `setcc` (also one that
stores to memory, `sete byte ptr [esp+0x1c]`), and every
jump-table case index of the original (round 15: every index the bounds check lets through, not every distinct target) (a table is read up to its first non-code word, and ends where the
next table of the function starts, so two back-to-back switches keep their own cases). It comes only from inputs that ran to completion (not from faults)
and (chk1, `maskedges`) were compared to a verdict: an input set aside as inconclusive after the original returned (a
masked difference, ours not compared) takes back the edges it added. `level3.edges_withdrawn` counts them, and
`level3.coverage_with_inconclusive` is the covered count those inputs would have given (diagnostic only).
Directed inputs can also patch a word a stub filled through an out-parameter, when the original compares
it. `level3.coverage.complete` is false when some edge never ran, and the
uncovered edges are listed.

## Report (JSON)

```jsonc
{
  "addr": "0x001b77e0", "src": "...", "target": "FUN_001b77e0", "symbol": "?Run@Target@@QAEXXZ",
  "status": "equivalent", "level": 3, "byte_identical": true, "time": 6.0,
  "level1": {"ok": true},
  "level2": {"ok": true, "issues": [], "warnings": [],       // missing_call, extra_data_ref, ...
             "mapping": {"?Fn@Mgr@@QAEXXZ": {"addr": "0x002088a0", "how": "paired"}},
             "conflicts": []},
  "signature": {"cc": "thiscall", "this": true, "ret": "void", "params": [], "param_types": []},
  "level3": {"ok": true, "inputs_run": 68, "inputs_inconclusive": 0, "inputs_faulted": 0, "inputs_failed": 0,
             "inputs_directed": 4, "statuses": {"ret": 68},
             "coverage": {"edges_total": 16, "edges_covered": 16, "complete": true, "uncovered": []},
             "mismatches": [{"input": 4, "diffs": ["call #3 went to 0x00232660 instead of 0x0008d690"]}]}
}
```

`level` is the highest level passed. A `fail` also has `failed_levels` (`[3]` for a level-3 mismatch, `[2]` or
`[2, 3]` with level-2 issues), and the text header says `fails level 3 (passes level 2)`.

Mismatch strings are written for a model to act on. Examples:

- `write to this+0x40 before call #2 was 0x3f000000 (0.5f), expected 0x3f800000 (1f)`
- `call #3 to 0x0008d690: argument 1 is 0x25, expected 0x24`
- `call #1 to 0x00337700: the local passed as argument 1 differs at +0x8`
- `missing call #2 to 0x00232660`
- `returned 0x0, expected 0x1`

## Validation

Previous run (2026-10-20, checker round 17, cl5; rounds 18-21 report their regress runs in their own sections above): `regress.py` 195/195 (8 new cases: 0x0027dca0 event words, 0x0009faa0 and
0x00097320 exact floats, 0x00042930 and 0x00336f10 thiscall declarations, each `_wrong` is `equivalent`/`match` under
round 16; a case can run with `"equiv_off"` switches: six older float-sensitive cases keep the tolerance, 0x001b4d00's
free declaration of FUN_00080cd0 keeps `thisdecl` off); `test_equiv.py` 14/14; `replay_regress.py` 16/16.
60-function sample of `equivalent/` at 3000 inputs (25 x87 functions the scanner lists with extra rounding, 15 with a
frame object passed by pointer, 20 random; `build/cl5/sample60.txt`), round 16 vs 17: 56 identical, 4 `equivalent` ->
`fail` (0x0003d350, 0x00134330, 0x0015f6b0, 0x0022ff50: a float differing in the last bit(s), exact comparison), none
the other way; time 3514.8 s vs 3560.8 s of summed per-function time (+1.3%). All 288 `equivalent/` sources among
`build/x87/scan-o0.json`'s candidates at 3000 inputs and the 2,113 sources with x87 code or a pointer-to-frame-store shape
at 300 inputs (`build/cl5/static.json`): 99 newly fail (`build/cl5/flips.txt`): 90 exact floats, 7 `ptrext`, 2 both
(attributed by re-running each with one switch off); 12 of the float ones are +0/-0 differences. `thiscall.json`: all
5,138 `equivalent/` sources and the 4,790 `matches/` sources that can hit: one finding (0x00321ea0, a vtable function
declared free `__stdcall`), none in `matches/`. `build/cl5/recheck.txt`: 2,114 sources (the 99 observed flips first).

Previous run (2026-10-20, checker round 16, cl4): `regress.py` 187/187 (6 new cases: 0x003388d0 literal, 0x0030ed60
recursive edx, 0x002f2fc0 vcall, each with a `_wrong` that the previous round passes); `test_equiv.py` 14/14.
60-function sample of `equivalent/` at 3000 inputs (9 whose callees changed register writes, 31 with indirect calls,
20 random; `build/cl4/sample60.txt`), round 15 vs 16: 60 equivalent under both, no verdict change; time +2.9% (a
shared machine; the runs are time-budgeted). All 1,691 `equivalent/` sources with an indirect call at 200 inputs: no
`vcall` hit (the rule without its "original takes words" condition flags 0x0013d7b0 and 0x002b2040 only).
`literals.json`: no violations (39 sources with a wide or escaped-NUL literal). `build/cl4/recheck.txt`: 11 sources
(9 whose callees' register writes shrank, 2 for the pop-0 `vcall` shape). Pending 0x0030ed60 (native13): EQUIVALENT.

Previous run (2026-10-19, checker round 15, cl3): `regress.py` 181/181 (12 new cases; every new `_wrong` case is
`equivalent` under round 14, and `0x0029a190_tree_ctor_map` fails there; `0x000991b0_chained_vcalls` now fails, as it
should: its source declares FUN_000fd8a0 (`ret 0x10`) with 2 of its 4 words, see `argcall`); `test_equiv.py` 12/12.
60-function sample of `equivalent/` at 3000 inputs (20 with jump tables of more indices than targets, 20 with chained
callee-popped calls, 20 random; `build/cl3/sample60.txt`), round 14 vs 15: 59 equivalent under both, with 21 gaining
index edges, all covered (0x0028aea0 12/12 -> 23/23); 0x000991b0 newly fails (the declaration above; a real bug for the
Wine build); time 1358.6 s vs 1360.7 s (+0.2%). Level 2 over the 939 committed equivalents with float immediates:
no `float_immediate_differs` (fx20 fixed the known ones). Initializers (`verify_relocs.py --initializers`): 119
violations in 116 `matches/` sources (89 a `gNegOne = -1.0f` propagated to functions whose original reads another
constant, 15 placeholder vftables defined as zeros), none in `equivalent/` (`build/cl3/initializers.json`).

Previous run (2026-10-18, checker round 13; details in [tasks/equiv-round13.md](tasks/equiv-round13.md)):
`regress.py` 164/164 (the library-span cases 0x00212641 and 0x003468c0 replaced or dropped; every new `_wrong` case
is `equivalent` under round 12); `replay_regress.py` 16/16; selftest 292/300 (all 8 fail the same under round 12);
mutation suite identical to round 12 mutant by mutant; `equivalent/` random 300 (seed 2041, library excluded) at
3000 inputs: 298 promotable, no newly failing file. `fconst` fails 43 `equivalent/` sources at level 2 (a float
literal a few ulps off: `build/equiv/fconst-failing.tsv`). 0x0026dc20 newly promotable (`popret`).

**Recipes for batch agents (round 13).** `float_constant_differs`: write the original's value (`original=`) with 9
significant digits, not one derived from the math (the game's 180/pi is 0x42652ee0). Use `// cl-flags: /GS` and a
plain buffer instead of a hand-written cookie (candidates: `build/equiv/gs-candidates.tsv`). An `N+obj` failure
(`argument 1 is 0x00000808, expected 0x00000707`) is a wrong field offset behind a pointer: 0x707 is word 7 (+0x18),
0x808 word 8 (+0x1c).

Previous run (2026-10-17, checker round 12; details in [tasks/equiv-round12.md](tasks/equiv-round12.md)):
`regress.py` 157/157 (every new `_wrong` case is `equivalent` under round 11); the new `replay_regress.py` 16/16
(the 11 non-guard cases all fail under round 11); selftest 290/300 (ten template scalar deleting destructors with
an unresolved destructor, identical under round 11); mutation suite identical to round 11 mutant by mutant;
`equivalent/` random 300 (seed 2036) at 3000 inputs: 297 promotable, one newly failing file, 0x0030e0a0, a real
`<=`/`<` bug found by the tie inputs. Replay over every local session (on mac1): 10 mismatching functions -> 1
(0x002e22c0, newly comparable), 14,227 -> 14,258 agreed; confidence tier 0 12 -> 6, tier 3 1,945 -> 1,963.

**Recipes for batch agents (round 12).** Re-run the replay (`tools/equiv_replay_fn.py --changed`) before
rewriting a source for a replay mismatch: upper-half register diffs (0xd004xxxx), stale partial words and pad
garbage are no longer reported. `no_replay` "differs only through recorded stack bytes ... the original never
read" is inconclusive (a pad in the original, a live value in ours): matching the original's frame turns it into
`agreed`, but promotion doesn't need it. Ignore `incomplete` "captured before the ST(0) fix" (s1, t1, t2). A
`__CI*` intrinsic written as a plain call fails with `x87 argument st(0) is empty`: write the libm call with an
`equiv-map`. `writes 0x8 bytes through argument 2 ... ours has only 0x4` at a virtual call: make the local as big as
the slot's implementations' object. A failure on an `N+tie` input is a `<`/`<=` difference: read the original's
`test ah, ...` to choose.

Previous run (2026-10-16, checker round 11; details in [tasks/equiv-round11.md](tasks/equiv-round11.md)):
`regress.py` 145/145 (the 10 new cases all fail under round 10); selftest 297/300 (three unresolved-destructor
failures, identical under round 10); mutation suite identical to round 10 mutant by mutant on the pinned 120;
`equivalent/` random 300 (seed 2035) at 3000 inputs: 296 promotable, no newly failing file. 6 of 7 work-list
sources newly promotable (0x0026bac0 with a by-value return).

Previous run (2026-10-15, checker round 9; details in [tasks/equiv-round9.md](tasks/equiv-round9.md)):
`regress.py` 125/125; selftest 298/300 (the 2 fail identically under round 8); mutation suite identical to
round 8 on the pinned 120; `equivalent/` random 300 at 3000 inputs: 299 (0x0028e160 as under round 8). 12 of
26 work-list sources newly promotable.

Previous run (2026-10-14, checker round 7; details in [tasks/equiv-round7.md](tasks/equiv-round7.md)):
`regress.py` 99/99; selftest 300/300; mutation suite identical to round 6 on the same 120 functions; merged
source tree, first 300 `equivalent/` functions on their tree objects: 300/300 (round 6: 281); `equivalent/`
random 200 at 3000 inputs: 199, the other (0x00215790) a newly reached seed round 6 fails too (`ecx` at an
indirect cdecl call). 20 logged sources newly promotable (21 with a one-line fix to 0x001d2190).

Previous run (2026-10-14, checker round 6; details in [tasks/equiv-round6.md](tasks/equiv-round6.md)):
`regress.py` 76/76; selftest 300/300; mutation suite identical to round 5 on the same 120 functions (362
caught, 10 false passes, 0 false failures). `equivalent/` in random order, 824 of 3,348 files: the first 200
are all equivalent. Four newly fail. Two show real differences on seeds round 5 never ran (0x0022f960,
0x0001c430). 0x0028e160 is a compiler temporary in a reused argument slot. 0x00336dd0 fails under round 5
too.

Previous run (2026-10-13, checker round 5; details in [tasks/equiv-round5.md](tasks/equiv-round5.md)):
`regress.py` 60/60; selftest 300/300 (both standing failures fixed); mutation suite 363 caught, 5 false passes
(also false under round 4), 0 false failures; `equivalent/` random 200 all equivalent, and of ~1,200 files the
changes could touch, one newly fails (0x00195560: its local is 4 bytes smaller than the callee's object).

Previous run (2026-10-12, checker round 3; samples drawn from the current `matches/`):

- Selftest: 298/300 equivalent; with `/O1` 296/300 and with `/Oy-` 297/300. Every failure (0x003388d0,
  0x00312db0, and under other flags 0x0029b3a0, 0x00327c70) fails the same way with the previous checker
  (the match sources changed or don't bind a string).
- Mutation suite (120 functions): 325 caught, 19 false passes, 1 false fail (a commute mutant). The
  previous checker on the same mutants: 321 caught, 23 false passes, the same false fail; the 4 differences
  are all newly caught mutants.
- `equivalent/` re-checked: 980 of 983 still equivalent. The 3 that fail now reach paths the previous
  checker never covered: a callee declared `ret 8` that really has a plain `ret` (0x00277810), and two
  argument values on directed inputs (0x00332310, 0x00355e2d).
- `build/farm/equiv-lowcov/` (functions that passed with thin coverage): 24 of the original 56 now pass
  with at least 75% branch coverage (7 before), 32 of the current 75.
- `tests/equiv/regress.py`: 36/36.

The harnesses:

- `tests/equiv/selftest.py`: a size-stratified sample of 300 matches must be `equivalent` against itself.
  `--flags /O1` or `--flags /Oy-` recompiles the same sources with other options: different bytes (other
  register allocation, frames, inlining and CRT calls), same behaviour. Those must pass too. Symbols are
  bound with the exact match's ground truth.
- `tests/equiv/mutate.py`: for each function, one mutant per operator must `fail`. The operators swap
  non-commutative operands, change a literal, drop a call, shift a field offset, and flip a comparison. A
  commutative swap must pass. Mutants that don't compile, or that give identical bytes, are excluded.
  Hand-checked semantically equivalent mutants are listed in `EQUIVALENT_MUTANTS`. Symbols are bound
  with the unmutated match's mapping.
- `tests/equiv/test_equiv.py`: quick unit and end-to-end tests.
- `tests/equiv/regress.py`: sources a checker bug once got wrong (`tests/equiv/cases/`), each with the
  status it must get and the mismatch that shows why.
- `tests/equiv/replay_regress.py` (round 12): sources a replay artifact once got wrong
  (`tests/equiv/replay_cases/`), each replayed on a local capture session (skipped when that session is absent)
  with the status it must get; `EQUIV_REPLAY_MODULE=path` and `EQUIV_MODULE=name` pick the versions.

## Trace replay (`tools/trace_capture.py`, `tools/equiv_replay.py`)

Fuzzing can't reach some paths, and its stubs return made-up values. Trace replay runs both sides on game
states recorded once from the real game, and replays them on every build.

```sh
PY=build/venv/bin/python
$PY tools/trace_gate.py --session g2 --script build/replays/play2.json --minutes 150   # record: every target armed
$PY tools/trace_capture.py --session s2 --minutes 30 --per-func 30    # record, the older way (96 breakpoints)
$PY tools/equiv_replay.py --session build/traces/s2 --equivalent      # replay every captured equivalent/
$PY tools/equiv_replay.py --src OLD.cpp 0xADDR                        # any source against the recording
$PY tools/equiv_replay.py --matches all                               # control: matches must all agree
$PY tools/equiv_confidence.py                                         # -> build/equiv-confidence.json
$PY tools/patch_xbe.py --matches all --equivalent --classes identical,local,equivalent --tier-min 3 ...
$PY tools/bisect_hybrid.py ...      # orders candidates by tier, lowest first, when the file exists
```

Captures live in `build/traces/SESSION/trace.sqlite`. They hold game memory, so never commit them.

**Two recorders, one format.**
- `tools/trace_gate.py` (preferred): the build arms every target itself. Each target's entry jumps to a
  trampoline that counts the call in a per-function table in the guest. When the host has asked for that
  call, the trampoline stops at a single shared gate address, the only permanent breakpoint, with the
  function's entry registers. The host then records the call exactly as below.
  - Which calls: the first call of every target is always recorded. After that the default is one call
    (`--burst`), then one more each time the game has moved `--spread-polls` 1,800 polls on, within a `--duty`
    share of wall time, up to `--per-func`.
  - The table also gives a census of every target: call count, and the poll and frame of its first call.
  - Design and numbers: [tasks/ingame-trace.md](tasks/ingame-trace.md).
- `tools/trace_capture.py`: a GDB breakpoint per target, at most `--window` at a time (below).

Both write the same `trace.sqlite`, and `equiv_replay.py` reads either.

Play3 sharded over two hosts (2026-10-20): 1,368 more functions reached tier 3, 6 disagreements, and 1,700 targets that
play3 never runs. See [tasks/record-replay.md](tasks/record-replay.md), "Trace sessions of play3 on two hosts".

**Capture.**
- The game is the original XBE plus only the test hooks: fixed frame time, constant seed, `skip-intro`,
  `no-fmv`.
- Input comes from `tests/replays/capture-gameplay.json`, keyed by pad polls (hooks flag `pollkey`;
  after the new-game load the frame counter races, while polls stay at about one per frame). The script
  goes title → New Game → Normal, taps A through the opening, then loops run / turn / X combo / Y /
  jump / grab in the junkyard tutorial.
- xemu runs with `-S -gdb` and `-snapshot`, with the copied config.
- A breakpoint on a target's entry starts a **co-simulation**. The original bytes run in Unicorn with
  equiv.py's `Run`:
  - registers, the stack window and the game's stack contents come from the game;
  - every page touched in a memory epoch is read from the paused game and recorded. Code pages
    (`.text`, BINK) come from the XBE; `.rdata` comes from the game, because the kernel thunks are
    patched at load.
- At each call Unicorn would stub, the game runs the callee: a breakpoint on the return address, checked
  against esp and the callee-saved registers. Recorded per call:
  - eax/edx/ecx;
  - ST(0);
  - the game's frame afterwards, plus the bytes the callee changed in it, located relative to the
    pointer argument they lie behind;
  - the bytes the callee's static write extent covers.

  Pages touched later are re-read; that is the next epoch.
- Unicorn's entry esp gets the game's low 12 bits, so `and esp, -8` lays frames out alike.
- **Self-check:** at the end the game runs to the return address. Unicorn's esp, eax/edx, ST(0) and the
  memory written since the last call must equal the game's. A callee that changes frame bytes the
  function wrote itself, with no pointer reaching them, aborts the capture. Failed captures are kept but
  never replayed.
- No screenshots by default (`--shot-every 0`): the QMP `pmemsave` of the framebuffer wedges xemu's main loop
  during level loads. The GDB stub runs on that loop too, so the session ended with `gdb connection lost:
  TimeoutError`. Reproduced at play2's new-game load, poll ~47,815, every time.
- (trace_capture.py) QEMU slows down with every breakpoint set: 800 never-hit ones make it 6x slower. So at
  most 96 functions are armed at a time (`--window`):
  - a queue rotates through the targets;
  - a function idle for 20 s, or captured 5 times in a row, makes room;
  - functions in `hybrid/exclude.txt` and `build/farm/equiv-demoted/` stay armed.
- A target hit inside a callee is captured too, nested up to depth 3 with its own Unicorn thread.
  Otherwise it is parked until the outer capture ends.

**Replay.**
- `equiv.verify(..., level3_fn=...)` does levels 1–2 and the binding as usual. The replay then runs the
  original and ours on each recorded call with `equiv_replay.TraceRun`, a `Run` whose stub results are the
  recorded ones, in order.
- Both sides start with `STACK_FILL` stacks.
- Callee frame writes are placed relative to the pointer the call passed. The original's run decides each
  placement:
  - a write into the incoming argument slots goes to the same slot in ours, unless the original passed a
    pointer into its argument slots (a dead parameter reused as a local) and ours a local of its own:
    then it goes behind ours;
  - a write the capture keyed to a register (`ecx` left over from `mov ecx, edi`) that the call also
    passes as a stack argument is placed through that argument (ours may not have it in the register);
  - a write the original can't place is skipped on both sides.
- A real callee write that starts inside our local and runs past its end fails, as equiv.py's
  undersized-local check does ("writes 0x40 bytes through ecx ... ours has only 0x20").
- Round 12 (details in [tasks/equiv-round12.md](tasks/equiv-round12.md); `REPLAY_OFF=name` switches each off):
  - `x87arg`: a callee with x87 register arguments gets the recorded ST(0) too.
  - `scratchkey`: a write keyed to a register the callee doesn't take (eax after `fnstsw ax`, after `mov al, ..`,
    a loop's end pointer) goes behind the nearest stack-argument pointer below it, else nowhere.
  - `xlate`: a recorded word of the function's own frame holding a game stack address that translates to
    exactly what the original holds there (a pushed `&local`, 0xd004.. vs 0x7eff..) is no write at all. Other
    stack-looking words stay the game's (bytes of a string can spell 0xd004....).
  - `widen`: a run that changes part of a word gets the game's other bytes where the original's code never
    wrote them (stale return-address bytes in padding).
  - `unknown`: bytes that were below the stack pointer since the last call (interrupt frames, the gate
    trampoline's words) may not be callee writes. A mismatching call is re-run on both sides without those of
    them the original's code never read; if the original still reproduces the recording and ours agrees, the
    call is `incomplete` ("differs only through recorded stack bytes ..."), never agreed.
  - `deadarg`: a frame-keyed write into our incoming-argument slots (ours keeps a local in a dead
    parameter) is placed when the original's own slots there are dead after the call.
  - `st0fix`: sessions captured before b566e0d3 (s1, t1, t2): a call whose original takes a recorded x87
    result is `incomplete`; `equiv_confidence.py` drops their results made by older replays (no `st0fix` mark).
  - `steps`: an original that runs out of the 2M steps where the recording returned gets 16M once.
- The comparison is `compare_runs`, the level-3 rules.
- The original's replay must reproduce the recorded outcome: status, call targets, eax/edx and the final
  memory writes. Otherwise that call is counted `incomplete`, not compared.
- Statuses per function:
  - `agreed`;
  - `mismatch` (first diff given);
  - `no_replay` (captured, but nothing replayable);
  - `not_reached`;
  - `unsupported` (the function itself has `equiv-conv`).

**Confidence tiers** (`tools/equiv_confidence.py`):

| Tier | Meaning |
|---|---|
| 0 | replay mismatch, or listed in `hybrid/exclude.txt` |
| 1 | fuzz only (not reached, or nothing replayable) |
| 2 | replay agreed on 1–2 calls |
| 3 | replay agreed on 3 or more calls |

Fuzz evidence comes from `build/equiv/fuzz-cache.jsonl` (`--fuzz` fills it), or else from the source's
`// STATUS:` line. `patch_xbe.py`/`hybrid_test.py`/`bisect_hybrid.py` take `--confidence FILE` and
`--tier-min N`. The bisect orders candidates by tier, lowest first, so the first half it tries holds the
least-trusted functions.

**Validation (2026-10-12, session `s2`).**
- **Capture:** 31 min unattended, boot → title → New Game → opening → junkyard tutorial gameplay; 203 MB.
  Of 1,648 targets in equivalent/, 439 were reached and 429 captured, for 7,675 calls; 88 calls (1.1%)
  failed their self-check.
- **Replay** of every captured equivalent, at most 30 calls each, took about 75 min on 3 jobs:
  - 7,205 calls replayed, 137 incomplete;
  - 396 functions agree, 14 mismatch, 5 had nothing replayable, 14 are unsupported (`equiv-conv`).
- **`hybrid/exclude.txt`:** the five sources as they were when excluded (9429e0a5) replay as mismatches
  for 4 of 5, each with the cause the bisect found:
  - 0x241390: a ctor writes 0x40 bytes into a 0x20-byte local;
  - 0x324e00: QueryPerformanceFrequency writes 8 bytes into 4;
  - 0x26ce10: void, but the original returns the allocation in eax;
  - 0x259610: a local passed to 0x3c9ea7 differs. This one was previously unexplained.
  - 0x329f70 (the menu stall) agrees on 30 calls.

  The current, fixed sources of all five agree.
- **`build/farm/equiv-demoted/`:** the 7 captured ones agree. Their known faults are on paths the
  session never ran: 0x277810's bad callee 0x272bc0 and 0x332310's 0x329f20 were never called.
- **False failures:** 0 among 29 captured matches and 0 among the 20 byte-identical equivalents.
- **Bugs fuzzing missed:** among the 14 mismatches, 0x2a9920 (the real callee 0x28aa20 writes a 16-byte
  object into a 12-byte local), 0x2b8b30 (0x35 bytes into 0x30) and 0x293ef0 (a callee declared to pop
  4 bytes that pops 8).
- **Triage of the other 11 (round 4).** Checker/replay artefacts, now fixed: 0x13ab50, 0x25d7f0, 0x2952e0
  (`xor edi, edi; push edi` taken for a register save when `edi` was 0 on entry), 0x201f20 (a callee
  write into a reused parameter slot in the original, a local in ours), 0x256420, 0x321310, 0x324270 (a
  write keyed to a leftover `ecx` that ours doesn't hold). Source bugs: 0x2b9ce0 (two locals set before
  a call that the original sets after it; fixed), 0x228da0 (ours divides by the unrounded 80-bit sum,
  the original by the stored float: 1 ulp; not fixed). Not resolved: 0x308fe0 (compares uninitialised
  bytes of a local that the call-0 delta fills on one side only), 0x201850 (`ebp` at return; most of
  its calls are incomplete).

### Routine replay after promotion (`tools/equiv_replay_fn.py`)

Replaying a whole session costs 30-75 minutes, but replaying given functions only needs the captures already
on disk. Measured (20 random captured functions, 8 local sessions, 3 jobs, Mac): 11 s total, about 0.5 s per
function; 70% of that is setup (compiling our source and loading the original), the rest is the recorded calls
(about 20 ms each; a few heavy functions take 5-15 s, bounded by `--budget`). So it replays every session in
one pass per function: ours is compiled once, then each session's calls run through it, at most `--max-calls`
(default 30, spread evenly over the recording, so rare late mismatches are still sampled) per session.

Sessions: `build/traces/*/trace.sqlite` here (s1, s2, t1, t2, x-*) and on mac1 (m-combat, m-menus, m-roam;
`--remote mac1` syncs `tools/*.py` and the function sources there, replays in parallel and pulls the result
back as `build/traces/replay-fn-mac1.json`). `--index` lists what each session captured.

Not every function can be replayed: only those a session reached. About 43% of `equivalent/` was captured
in some session, but functions promoted since the last captures are 0% (the last two batches: 0 of 31). They print
`not-captured` and are appended to `build/traces/capture-wanted.txt`: those need to go into the target list of the
next capture; no replay can help.

After each promotion batch (commit):

```sh
PY=build/venv/bin/python
$PY tools/equiv_replay_fn.py --since HEAD~1 --changed --remote mac1   # ~10-30 s: the batch + anything stale
$PY tools/equiv_confidence.py                                         # merges the results into the tiers (~5 s)
```

- `--since REV` adds the functions `equivalent/` gained or changed in REV..HEAD (use the batch's parent commit
  if the batch was several commits); `--functions 0xA,0xB` or `@file` names them directly; `--sessions s2,x-menus`
  limits sessions.
- `--changed` adds every `equivalent/` source changed since its last replay: a per-function record with a
  different source hash, or a session result written before the source's last commit. Run it on its own
  (`--changed --remote mac1`) after fixes or re-promotions. `tools/equiv_confidence.py` drops the same stale results
  (`replay_stale` in `build/equiv-confidence.json`), so a function is never trusted on a replay of an older source.
- Exit status 1 and a `mismatch` line (with the session, call and first difference) mean the new equivalent
  disagrees with the real game: demote it as for a fuzz failure.
- `--src-dir DIR` replays sources from DIR first (demoted or experimental ones); `--out` redirects the result file.
- A full re-check of everything captured (`--functions @list` of all `equivalent/`) takes about 10 minutes for the local sessions and over 30 on a loaded mac1 (its sessions are big);
  a batch of 20 takes 10-30 s on either.
  Whole-session replays (`equiv_replay.py --session ... --equivalent`) are only needed after a new capture.
- mac1 is shared: the remote side runs niced with at most 3 jobs.

Evidence per (function, session) is merged newest-first by `tools/equiv_confidence.py`, so tiers stay current
without re-running whole sessions. Results live in `build/traces/` (never committed).

**Limits.**
- Coverage is what one scripted session reaches: boot, front end, the opening and the junkyard tutorial.
- Writes a callee makes into the caller's frame through a pointer stored earlier (not passed in that
  call) can't be placed in our frame. Such calls go `incomplete` when the original depends on them.
- Uninitialised stack is `STACK_FILL` on both sides in replay, but the game's own bytes at capture.
- Threads and DMA writing memory during a capture show up as failed self-checks (about 1%).
- `equiv-conv` functions aren't replayed.

## x87 operation order check (cl7)

`tools/x87_order.py` finds sources whose float arithmetic is *grouped* differently from the original's. MSVC 7.1
reassociates float sums and products (and turns `x/W` into `x*(1/W)`), so a source can byte-match, or be proven
equivalent, while its C++ text computes `(a+b)+c` where the original computes `a+(b+c)`. clang (the Wine build)
evaluates in source order, and at 53-bit precision random inputs almost never show the different rounding (native16
found `Mat::Transform` 0x22c2b0 and normalize 0x22d180 by replay divergence).

```sh
build/venv/bin/python tools/x87_order.py SRC.cpp [0xADDR] [--json] [--no-msvc]
build/venv/bin/python tools/x87_order.py --list FILE --jobs 4 --out findings-raw.jsonl
build/venv/bin/python tests/equiv/test_x87_order.py     # unit cases + the cases in tests/equiv/x87_order_cases/
```

**Method.** The x87 code of three functions is executed symbolically into expression trees: (a) the original (XBE),
(b) the source compiled as the Wine build does (`equiv.compile_native`: clang i686 -O0 x87
`-ffp-eval-method=double -ffp-contract=off`), (c) the source's MSVC object. The model has integer registers and
stack slots (so clang's spilled `this`/arguments and MSVC's register arguments name the same loads), the x87
stack including `fxch`, `fld st(i)` and the reverse/pop forms, float and int conversions, stores (a store to a
`float` slot is a rounding point), `fabs`/`fchs` done with integer masks (`and 0x7fffffff`, `and byte [x+3], 0x7f`),
`sqrt` and `sin`/`cos`/`atan2` as calls or instructions, `__ftol`, calls (an opaque leaf named by target and
ordinal; the callee's `ret N` decides the stack), same-object helper functions (clang does not inline them, MSVC
does: they are executed in place), constants in `.rdata` (read from the XBE; `__real@...` literals by name), and
branches (see the cl7b paragraph below: decided branches are followed, joins merge, values that differ become a `phi`). Symbols of
the object are bound to addresses by aligning its instructions with the original's (as `tools/wine_link.py` does
for a `matches/` source) or, for an `equivalent/` source, by its `DAT_<addr>`/`FUN_<addr>` names and `equiv-map` lines.

The *roots* are the trees stored to memory, returned in `st(0)`, compared, or converted to int. An original root is
paired with a root of the other side by its multiset of leaves (a reassociation keeps the leaves; a lone `1.0` is
ignored for the reciprocal case), and the two trees are compared modulo **commutativity of + and \*** (plus
`x + -y` = `x - y`, an exact identity). A difference is reported as
`assoc` (same operators, different grouping: **the finding that matters**), `recip` (`x/y` against `x*(1/y)`),
`round` (same tree, a rounding point on one side only: low priority, `tools/x87_scan.py` covers these), `other`
(same operators, different shape). The same comparison runs against the MSVC object, so each finding is classed
`native_only` (MSVC reassociated it back: the source text's order is wrong for native, fix it by writing the
original's order, which MSVC still compiles to the same bytes) or `src_differs` (the source differs from the original
even under MSVC).

**Limits (conservative by construction).** A root with an unknown leaf (loop-carried value, memory the model lost, a
call it cannot name) or without a counterpart of the same leaves is `unmatched`, never a finding: about 41% of the
original's roots are unmatched in the tree-wide scan (spills, partial sums with no counterpart, big functions with
many calls and loops, `equivalent/` sources that are not structurally close to the original). A clean verdict
therefore means "no grouping difference among the matched roots", not "none anywhere". Operand-position
differences of non-commutative operators (`a-b` vs `b-a`) are findings only through a leaf match. Calls are matched by
target and ordinal, an indirect call by its address expression. Memory written through pointers is only forwarded
to later loads of the same base. A subtraction rewritten as an addition of a negation is folded; other algebraic
rewrites are not (so they are `unmatched`). The tool does not look at SSE code, at the CRT, or at integer code.
Hazard seen in the scan: a `matches/` source whose names say one address while the byte match bound another by
position (`bind_name_conflicts` in the JSON: MSVC emits the later constant of `x*A*B` first, so `matches/0x000bbc50.cpp`
names `DAT_00407b04` for the address `0x3f3358`); the Wine link follows the position. The way out is a text that
keeps both the match and the order: `DAT_00407b04 * ((*(volatile float*)&input) * DAT_003f3358)` (names and addresses agree,
MSVC still emits the original's bytes).

**Coverage work (cl7b).** The scan started with 72% of the roots unmatched (10,694 of 14,774 distinct original roots;
reasons in `unmatched_why` of the `--json` output); it now leaves 41% (7,172 of 17,551), with 10,379 roots matched
instead of 4,080. What changed in the model, each with unit cases in `tests/equiv/x87_order_synth/*.cpp` (a `ref`
and a `test` function compiled from one file, `ref` by clang or, with `// ref-msvc`, by MSVC; the file says the
statuses it must give, always with a negative case) and `tests/equiv/test_x87_order.py`:

- **Control flow is followed, not linearised.** A conditional jump the constants decide (a loop over a constant
  count, `for (i = 0; i < 3; i++)` against three unrolled statements) is taken or not; such a loop is unrolled
  (up to 64 iterations, 200,000 instructions per run, else it is treated as a loop of unknown count). A loop of
  unknown count is simulated once on the state it was entered with (those roots are real roots and are compared)
  and once generically with what its body writes forgotten (registers by `regs_access`, stack slots, memory, x87
  stack; those roots are counted in `orig_generic`, not compared). The paths of a function join in address order.
- **Callee outputs.** A local whose address was passed to a call (`push eax` / `mov [esp+4], eax` / `ecx` of a
  thiscall) and then read is the leaf `out(call#n).arg+delta`, the same on both sides whatever the frame layout. A
  pointer argument is assumed not to be kept by the callee (only an address stored to memory is "retained" and
  clobbered by every later call), so a loop whose calls do not receive the address keeps the value.
- **Helpers executed in place.** A function of the same object (clang does not inline, MSVC does) is run on the
  caller's state, not on a copy: its stores through pointer arguments and its roots count. Calls to unknown
  symbols pop what their decoration says (`@@YA` cdecl, `_f@8`, thiscall) instead of a guess.
- **Integers.** Constants fold through `add/sub/and/or/xor/shl/shr/sar/imul/neg/inc/dec/cdq` with flags, so branches
  can be decided; other operations are pure atoms (`iop`) of their operands, so the same bit twiddling on both sides
  names the same value (a random float built from a mantissa mask pairs). Pointer differences cancel
  (`a + (b - a) = b`), `x*c`/`x<<k` are one atom, `movzx/movsx`, `div/idiv/mul`, `rep movs/stos` of a known count
  (a struct copy by the original, `memcpy` by clang), a value that is a phi of pointers on two paths.
- **Equal in IEEE, equal here.** `-(a-b) = b-a`, `(-a)+(-b) = -(a+b)`, `(-a)-b = -(a+b)`, `x*1`, `x*-1`; an unsigned
  `int` to float (`fild` and `+2^32` against clang's 64-bit `fild`); a float stored on one path as bits and as a float
  on the other; a compare after a branch join against the compares in each arm, and any tree whose phis were joined
  elsewhere (the set of phi-free alternatives is equal); a virtual call as `call [vtable+n]` or `call reg` after the load.
- **Original conventions.** `// equiv-conv: FUN_<addr> ecx stack ...` on the function under test maps the original's
  register and stack parameters to the source's parameters.
- **Pairing is stricter.** When several roots of one side share the leaves of the unpaired root (a symmetric
  computation, the same value stored again with a constant added) a finding needs the closest kind of difference
  (`assoc`, then `recip`, then `other`) to be unique on both sides, else the root is `unmatched` (`ambiguous`).

Still unmatched (largest first): roots whose counterpart is missing or has an unknown leaf (loop-carried values,
dynamic indexing of a stack array, spills of a layout the other side does not have), call-result leaves whose
counterpart differs in call order or arity, stack slots written by callees through pointers inside bigger
objects (windows are 16 bytes), branch joins of registers that are undefined on one path.


## 64-bit check (`--x64`, eq64)

```sh
build/venv/bin/python tools/equiv.py SRC 0xADDR --x64 [--inputs 200] [--time-budget 120] [--json]
build/venv/bin/python tools/equiv64.py SRC 0xADDR [--seeds 3,7]          # the same, plus a seed list (regression)
build/venv/bin/python tools/equiv64.py batch LIST OUT.jsonl --name ME [-- --inputs 200]    # batches through the queue
```

`batch` is tools/jobq_equiv.py with `--x64` that also ships libclang's Python binding (`clang`, docs/toolchain.md) with
each job, for checker hosts whose venv lacks it (`jobq_equiv.py ... -- --x64` works once the hosts have `pip install
clang`). libclang itself comes from the host's LLVM (`clang_probe.LLVM`'s `lib/`).

**What it proves.** The supported targets are 64-bit (x86-64 SteamOS, arm64 macOS; MS C++ ABI on both,
259ef1d11:docs/native-mac.md). `--x64` checks the source's **x86-64 object against its own 32-bit clang object** (the object
`--wine` checks against the original). With the promotion gate's `--wine` run (original == Wine object), the chain
gives original == x86-64 object, without ever comparing 4-byte-pointer memory with 8-byte-pointer memory directly.

**Design choices, and why.**

- *Reference side: the Wine object, not the original.* Both objects come from the same text through the same clang
  front end, so they share every declaration, mangled name (modulo `__ptr64`) and type; only the target differs. The
  original has no types: its memory could only be mapped to 64-bit layouts by guessing. The original's own quirks
  (MSVC evaluation order, x87 temporaries) are the Wine check's business and stay there.
- *What is compiled.* SRC in the tree's native spelling (`gen_tree.native_spelling` + `crt_guard_text`, behind
  `tree_prelude.h`: what the native builds compile). 32-bit: `equiv.compile_native` (i686-pc-windows-msvc, SSE with
  clang_probe's IR passes, the x87-keep list: exactly the `--wine` object). 64-bit: the native front end of
  tools/native_mac.py (removed 2026-11-29, last in 259ef1d11; its front end is tools/front64.py) (`-O0`, `compat/native.h`, `-fno-strict-aliasing -fwrapv`, `-fcheck-new`,
  `-ffp-eval-method=double -ffp-contract=off`) for `x86_64-pc-windows-msvc`, plus `-fdump-vtable-layouts`. arm64
  shares this front end and layouts (only the retarget differs); running AArch64 code is not done yet (Unicorn
  supports it; the call/return conventions would be the new part).
- *Typed inputs, laid out twice.* libclang parses the prepared source once per target. Every input is an object
  graph generated from the source's types: `this`, arguments, the globals the object references, what stubs return.
  Each object has a type and is generated once as abstract values per *leaf* (scalar, float, pointer, vfptr, a run
  of raw bytes for `char` arrays and pads) and written into each side's memory at that target's offsets. Pointers
  are objects (or null); a pointer field of a record type points to one object, a scalar pointer to an array of up to
  16; the later of two pointers of one record with the same pointee type (`begin`/`end`) points into the earlier's
  array, so `end - begin` is an element count on both. A pointer the 32-bit run decides is the same object for the
  64-bit run. The 64-bit heap is above 4 GB (as on arm64 macOS), so a truncated pointer never works by accident.
  An untyped parameter (`void*`, `char*`, a pointer-width integer such as the `hulk_intptr __p0` of generated
  wrappers) that the body casts to a typed pointer (`(LexState *)ls`, `{ T * x = (T *)__p0;`) is generated as that
  pointer (libclang finds the first such cast; `EQ64_OFF=casts` turns it off).
- *Nothing typed is compared by byte offset.* Everything observed is decoded back through the types into
  target-independent values: pointers become (object, 32-bit offset) (a 64-bit offset maps through the paired
  layouts; one that lands inside a field is a difference), floats are bits, records are their leaves. Compared:
  every call to a function the object doesn't define, in order, with its arguments (and the contents of a const or
  record local passed by pointer); the return value; the final value of every leaf either side wrote outside its
  stack; callee-saved registers and the stack pointer.
- *Stubs* are keyed by declaration (file:line:column of the first declaration in either parse), so the two mangled
  names of one function meet. Their signature (libclang) places arguments per ABI: thiscall/stdcall/fastcall/cdecl
  pops on i386, rcx/rdx/r8/r9/xmm0-3 and the stack on Win64, records by value inline or by reference, hidden return
  pointers (MS rules: always for methods, else unless a C++03 POD of 1/2/4/8 bytes). Both sides get the same
  abstract return value (a float via st(0) / xmm0); a typed non-const local passed by pointer gets the same fresh
  contents (out-parameters). Virtual calls through input objects reach a stub per (class, slot); the slot's method
  comes from the vftable dump, its signature from libclang. The memory/string CRT routines run on each side's memory;
  `operator new` / `malloc` / the game's allocators return a raw object of the size each side asked for (integ2,
  D107: the 32-bit run comes first and reserves the object's region on both heaps at its size; when the 64-bit
  request is larger, `count * sizeof(T)` with T twice as large natively, the 64-bit side gets a new region of its
  own size (Heap.regrow; refused if a page of the old one was already mapped), so the allocation's tail no longer lies
  under the objects placed after it, which had read as a 64-bit write past the next object: 0x002a4cb0's `layout`.
  Cases `0x002a4cb0_x64_regrow` (sizeof: equivalent) and `_regrow_16` (a hard-coded 16: still `layout`, a real
  overrun of the 64-bit allocation); EQ64_OFF=regrow turns it off. rev5's finding: a regrown object lies after the
  objects created since, so the 64-bit heap's allocation order can differ from the 32-bit one; code that compares
  two allocations' addresses then reads as a difference (his probe: class `int`), a loss of precision, never false
  credit. Reserving the 64-bit region larger at creation would make regrow rarer; not done). (D107 follow-up, rev5's
  probes) The size is read at its parameter's declared width on each side (a `size_t` / `hulk_uintptr` is 8 bytes
  natively: its upper half is part of the request), and the 64-bit request is bounded as the 32-bit one is: past
  ALLOC_MAX, or above four times the 32-bit request plus 0x100, the run stops with class `layout` (gating), not a skip
  (cases `0x002a4cb0_x64_alloc_wide`, `_alloc_big`; EQ64_OFF=alloc64); it and any
  other untyped object (a `void*` a stub returned) is typed after the run by the vftable the 32-bit run stored at +0
  or the largest type it was passed as. A pointer outside every object (an index from fuzzed data) is not compared
  (`wildptr`); one into a null object (`&((T*)0)->field`) compares as `nullrel`, since its value is the layout. The scalar deleting
  destructor clang doesn't emit is synthesized as tools/wine_link.py does (both targets).
- *Inputs that are not comparable are not used* (reported in `skipped`): the 32-bit run faults, runs away, writes or
  reads past an object its source types (a stub class smaller than the real one, an index from a fuzzed int), or
  reads memory no object covers at an address the 64-bit run doesn't (32-bit address arithmetic wraps).

**Report.** `status` `equivalent` / `fail` / `inconclusive` (< 8 completed) / `unsupported` / `compile_error`;
`inputs`, `completed`, `skipped` (by reason, `skip_first` gives the first of each), `coverage` (32-bit instructions
reached / instructions of the function), and for a fail `diff` (the first difference) and `class`:

| class | meaning |
| --- | --- |
| `layout` | a 64-bit access lands elsewhere: an allocation smaller than its type on 64-bit, a write or read past an object's 64-bit end, a pointer into the middle of a 64-bit field, a field read at its 32-bit byte offset (a 4-byte read of an 8-byte pointer), a store only one side made |
| `ptrtrunc` | a pointer kept in 32 bits (`(int)p`, a pointer in an `int` field) |
| `crash64` / `hang64` | the 64-bit run faults (e.g. an address assembled from 32-bit data) or runs away where the 32-bit run returned |
| `float` | only float values differ (the faithful spellings should give the same bits; float->int overflow and anything the x87-keep list runs differently show here) |
| `intwidth` | integers equal modulo 2^32: pointer-width integer arithmetic (`hulk_uintptr b - x`) that wraps on 32-bit only; usually an input no game state has (a small "address"), sometimes a real difference |
| `int` / `call` | integer values, or a different callee sequence |
| `untyped` | a difference in memory no type describes (a raw allocation never typed, a `void*` the code casts) |
| `stubsize` | (status `unsupported`) the 32-bit run itself writes past the end of an object the source types (a stub class smaller than the real one: an empty class whose vfptr the source stores by hand, a `unsigned char DAT_x[4]` data declaration): the source's types are too small to judge |
| `tool` | a construct this checker doesn't model (status `unsupported`) |
| `wild64` | (x64eq) a pointer the 64-bit run computes outside every object where the 32-bit run's lands in one (or is null): pointer arithmetic whose index wraps at 2^32 on i386 only, mostly a fuzzed count; an unsigned "negative" step (`p += (unsigned)-k`) is the real-bug case |

`layout`, `ptrtrunc` and `crash64` are 64-bit bugs in the source (or in a header it uses) until shown otherwise;
`untyped` and `tool` are gaps of the checker.

**Pilot (eq64, 2026-11-03).** 400 random sources (200 `matches/`, 200 `equivalent/`), 200 inputs, 60 s budget, through the
queue (`equiv64.py batch`; every non-equivalent one and 60 of the equivalent ones re-run locally with the final checker:
59 of the 60 stayed equivalent): **322 equivalent (80%; matches 170/200, equivalent 152/200)**, 51 fail, 26 unsupported,
1 inconclusive. Fails by class: layout 25, untyped 12, int 4, crash64 3, ptrtrunc 2, intwidth 2, call 2, float 1;
unsupported: tool 18, stubsize 8. Reading the sources behind the layout / ptrtrunc / crash64 / int fails, most are real
64-bit bugs of the source or of the declarations it uses (list: build/eq64/final2.txt of that run); the common shapes:

- an allocation sized by the 32-bit size (`operator new(0x10)`, `FUN_0008d690(0x14)`) for a class with a vfptr or pointer
  fields (the TrackFactoryTemplate/ConditionFactory family, `MethodBase`, `ParamValueName`, `ColourChannel`, ...);
- a byte offset that is the 32-bit layout's (`(char*)this + 4` as a tree's end sentinel, `this + 0x1a8` into a pad,
  `(char*)&DAT_x + 7364` into a `void*[]` data declaration);
- a pointer kept in, or read through, a 4-byte int (`*(int**)&this->f_10`, `volatile int* p = this; *p = (hulk_intptr)&vt`,
  `x < *(unsigned int*)&this->f_0c` comparing an address with a truncated bound, a pointer returned as `unsigned int`);
- a member-function pointer in a 4-byte field (`*(bool (T::**)(int))&this->f_18`): 8 bytes on 64-bit;
- the `__fastcall` trick that calls a thiscall slot with a dummy `edx` argument: on Win64 the dummy is the method's first
  argument (core::TimerList::vfunc_5).

Known false positives: a pointer computed past an object from a fuzzed index that lands in another object on one side
(0x00038f90 at some seeds), and an uninitialised local passed by pointer whose leftover stack bytes differ (0x000a89c0,
`float`). `untyped` fails are mostly the checker not knowing what a `void*` or a pad holds (but also stub classes whose `char pad[]`
stands for a vfptr); `tool`/`stubsize` sources are ones whose 32-bit run never completes (calls through member pointers
kept in int fields, stub classes smaller than what the function writes, null-object writes).

**ptr1's checker changes (2026-11-04)**, made while fixing the pilot's work list (259ef1d11:docs/native-build.md "64-bit pointer
and layout fixes"); each has an `X64_CASES` regress case:

- string literals keep their names when the x64 symbol is paired with the i386 one (`??_C@_07DIJKPEDD@compare`'s hash
  holds `PE`, which the `__ptr64` rule stripped: 15 false `int` failures among the fight registrations);
- more allocators: the game's allocators declared with C++ linkage (`?FUN_0008d690@@YAPAXI@Z`) and the
  `thunk_FUN_0008d690` operator-new thunk, pure3d's bump allocator (0x002888c0, a member, size first) and Lua's
  `luaM_realloc` (0x0021add0, size fourth); a 32-bit request over 16 MB (a size computed from a fuzzed count) sets the
  input aside as `wild`;
- allocations are typed by a template class's vftable at +0 too (`??_7?$ParamEnumConstList@...`, demangled with
  llvm-undname; the class is the implicit instantiation the source uses);
- a stub's `void*` result that the source casts straight to `T*` (a record, a pointer or a pointer-width integer)
  is generated as a `T`; from an allocator, the allocation is typed as an array of `T` (`(CClosure *)FUN_00219520(L,
  n)`, `(Ref **)FUN_0008d6d0(bytes)`); the casts are read from the definition, not an in-class declaration;
- a pointer into the middle of a scalar of the same size on both targets (a byte offset into an `unsigned` array) is
  the same place on both; a `hulk_intptr` argument holding a local's address compares as a stack pointer;
- a pointer-sized integer leaf (a `hulk_intptr` field) is generated as a small integer or an object's address, never as
  a large 32-bit number (which compares with heap addresses one way on i386 and the other above 4 GB).

**x64eq's checker changes (2026-11-12)**, from the tree-wide sweep (259ef1d11:docs/native-build.md "The tree-wide 64-bit
equivalence sweep"); each has an `X64_CASES` / `CASES` regress case:

- a scalar deleting destructor the 64-bit object defines itself (a native-only explicit instantiation emits the vftable
  and clang's `??_G` beside it) is synthesized on the 32-bit side only: it was a compile error (the symbol twice);
- sized `operator delete(void*, size_t)` (what clang's own deleting destructors call) is the same callee as the unsized
  one: the pointer is compared, the size is the class's size on each target;
- `rawint`: an integer leaf with the same bits on both targets is the same integer, even where its 32-bit value lands in
  a heap object (a byte field's untouched neighbours in a fresh allocation read as a pointer: a false `ptrtrunc`);
- the i386 C names of the stack probes (`__chkstk` is `_chkstk`) are the probe, not a callee without a signature;
- an MS adjustor thunk (`?f@C@@W3AEXXZ`) is paired with the 64-bit thunk of the same method and typed by the method;
- `wild64` (above) is reported apart from `call`.

And one in equiv.py's level 3 (`argpop`): a known callee that ends `ret N` takes exactly N bytes of stack arguments, so
Program.callee_reads no longer lets its analysis of higher argument indices (16 words escaped behind an argument whose
address it takes) speak for the caller's own words. Write-only out-parameters are then seen as such through such
callees (rdcap), and an uninitialised local passed to one is not compared: 0x001a9b10's `--wine` failure.
The rule assumes such a callee never addresses a stack slot past its N bytes of arguments (its caller's locals, return
address or own arguments): `argbound` (gate1, from rev1's review) enforces it, a `ret N` function whose own code
addresses `[esp/ebp + k]` at or past argument N/4 is unknown to callee_reads (`EQUIV_OFF=argbound` lifts it). rev1's scan
of the XBE found no real case (three `_chkstk` frames whose locals the scan keys wrongly, unknown either way). The
regress pair: `0x001a9b10_outparam_stale` (equivalent) and `0x001a9b10_outparam_wrong_uninit` (a never-written second
local read in place of the out-parameter: fails with argpop; without it a false positive on the stale slot masked it).
equiv64's `rawint` and truncated-pointer tests rely on the 64-bit heap's low 32 bits (0x1234xxxx) never being a
32-bit heap address (0x23450000-0x43450000): Heap._region refuses to grow either heap past its span; the sized/unsized
`operator delete` pairing relies on the platform's sized delete only forwarding to the unsized one.

**x64t13's input annotations (2026-11-15, D34).** Two facts of the game's data the fuzzer could not know, written in
the source where a field or parameter is declared and seen only by equiv64's libclang parse (`-DHULK_EQ64_PARSE`;
include/compat/hulk_annot.h (integ4: moved from records.h so include/gen can use them) defines the macros empty for every
compiled build, so no code changes). Inputs are drawn
from the annotated domain; nothing compared changes:
- `HULK_RANGE(lo, hi)` after an integer field (`int bucket HULK_RANGE(0, 1);`, records.h CoreCementLibrary): the
  field is drawn from lo..hi (`field_range`, Leaf.range, in the layout fingerprint). A fuzzed list index read
  `head[bucket]` outside the list on both runs and, when it landed in a neighbouring object, the 64-bit run followed
  different garbage (0x002775b0's `crash64`);
- `HULK_INTO(field)` after a pointer parameter in a member function's definition (`void* value HULK_INTO(base)`,
  0x0008ff00): the pointer is generated inside the array `this->field` points to, at a fuzzed offset (`param_into`,
  `Side.arg_into`). Fuzzed as an object of its own, `value - base` is a difference of two unrelated objects that the
  two heaps place differently (0x0008ff00's `layout`).
Regress: `0x002775b0_x64_bucket_range` (equivalent), `0x0008ff00_x64_into_pool` (equivalent) and
`0x0008ff00_x64_into_none` (the same without the annotation: fail, layout).
(integ2, D102) **`HULK_RANGE` on a parameter.** `void* FUN_00266e00(int a HULK_RANGE(0, 45), int b)`: an integer
parameter the code uses as an index into a table of known size is drawn from the range on both sides
(`param_range`), as a field is. The parameter's declaration (its line or the one before) must cite the evidence with a
0x address (the table, the call sites), else the run is unsupported; the 32- and 64-bit parses must agree. A cited
address that names an array the TU declares (`MemoryHeapSlot DAT_00527c60[46]`, anywhere in the comment block above
the declaration) bounds the range: lo >= 0 and hi < the element count, else unsupported (rev5's review; case
`_pasttable`). Every use of the parameter in the body must be (i) the whole index of a subscript on a constant array
the TU declares (through parentheses, casts and implicit conversions only), which bounds the range by its count, (ii) a
whole call argument passed by value (not to a non-const reference: `_refarg`) or (iii) a comparison or switch operand,
everywhere in the function including a constructor's member initializers (`_ctorinit`); anything else (a copy, index + 1, index * 2, pointer
arithmetic, `&T[0] + index`, a pointer local) is refused, and without a use of kind (i) a cited table must bound it
(rev5's design after his spot-checks: cases `_nocitetable`, `_local`, `_plus1`, `_times2`, `_ptradd`, `_addr0`,
`_ptrlocal` must be refused). Each function cites its own call sites. Used by
0x00266e00 / 0x00266f00 / 0x00266f20 (DAT_00527c60 has 46 slots; rev5 found the 98 call sites pass the constants
a constant, the current heap 0x004cdbb0, a caller's parameter or an object field): a fuzzed negative heap id had crashed
the 64-bit run only (non-canonical address); with the range they run without it (view_trusted: the slot's `void*`
allocator is read through a view). A wider range still crashes on 32-bit (no input completes: never a pass); without
the annotation the crash64 stands (jobs 88358 / 88362 on the real TU). Cases `0x00266f20_x64_paramrange`,
`_uncited` and `_pasttable` (refused). EQ64_OFF=paramrange ignores it. The report lists them (`hulk_range_params`); the gate's AST
digest covers them (D97).
(integ2, D111) **Untyped pointer-word globals read through a cast.** A generated declaration types a global the
code reads as an object pointer as `void*` or `void*[1]`; the body reads it through `(*(T**)&DAT_x)` (253 TUs do).
Without a type the word pointed at a raw object whose "vptr" was fuzz: a virtual call fetched at 0 and no 32-bit
input completed (0x001bc0c0's `unsupported:no32`). Now (`global_casts`) such a global, read through casts to one
T* only (every cast of its value counts too: `(U*)DAT[0]`, static_cast / reinterpret_cast<U*>(DAT[0]), `(U*)DAT`
of a scalar `void*`; rev5's review), is generated as a T* on both sides: a class of include/gen outright (RTTI evidence, as a pinned view
types it), a local stand-in as a view taken on trust (D93's rule: the run is no clean equivalent, class
`view_trusted`). Cast to two different T*, it stays untyped (`view_ambiguous` when nothing else fails). A global
with C++ linkage (declared inside a namespace) stays untyped: its 32- and 64-bit names don't pair (fails safe). Only
pointer-word globals: a larger untyped array, an incomplete `DataLayout_*` record (0x001bc0c0's DAT_00527c58) or a
typed global keep their model. The report lists them (`global_casts`), the AST digest covers them, EQ64_OFF=gcasts
turns it off. 0x001bc0c0 now completes inputs: its globals are local stand-ins (view_trusted), and the Loader word in
DAT_00527c58 (an incomplete DataLayout) still reads as raw bytes (class `int`, reported, never gating). Cases
`0x001bc0c0_x64_gcast{,_local,_ambiguous,_array,_amb2,_valuecast}`.

(integ2, D103; rev5's review) **Data annotations on a global.** When the out-of-range index is a word of game data,
not a parameter, the global's declaration carries the claim (a TU's redeclaration of a name its generated header
declares, at global scope; every declaration is read, matched by linkage name). Both need the global's DAT_ address
name and a config/data.json item that starts there with the declared size (R2), and both are refused when the global
has no typed layout of its own (a pinned view), when the 32- and 64-bit parses disagree, or when two declarations
carry different annotations:
- `HULK_RANGE(lo, hi)` on a global: every word is drawn from lo..hi on both sides. Every leaf must be an `int`-kind
  integer of one size on both targets and the range must fit it; the game's initial image (the section's file bytes,
  zero fill past them) must lie in lo..hi (R1). As for a field (D61), the declaration's line or the one before cites
  the writers, and the census is mandatory (R3): the annotated declaration's comment block must cite every reference
  the XBE has from 0x40 below the table through its end (the one-past-the-end address too unless another item starts
  there; the whole enclosing data.json item if there is one): a code word inside a listed function by that function's
  start, a code word in no listed function by its own site (at most 0x10 before the word), a data word by its own
  address. The census is a byte scan of every 64 KB page of the range (a coincidental word asks for one more citation,
  never lets one through). The roles it cites (which references write, what they store) stay human-reviewed. Known
  limit (rev5): a writer that reaches the table from a base more than 0x40 below it (another item's address plus an
  index) is invisible to a byte scan; the window catches a base biased a little below the table, and case
  `_grange_below` exercises it through the neighbouring items' own references (0x001fdd9c ... below 0x00425260), not
  through a biased base.
  0x00356fa0 (Perlin noise): `extern "C" int DAT_0056bfc8[514] HULK_RANGE(0, 255);` in unk_356bf0.cpp. The permutation
  table is writable .data, filled by its only writer NoiseInit 0x003572b0 (a permutation of 0..255 and its copy; zero
  before); the other references (0x00356e50, 0x00356fa0, and the loads 0x00356dfe / 0x00356e0b of the unreferenced
  0x00356de0) only read it, and no data word points into it. Fuzzed words had indexed far past the table and crashed
  the 64-bit run only.
- `HULK_RDATA` after a const global's declarator: both runs start from the table's bytes in the player's XBE. Refused
  unless the declaration is const, the data.json item is a plain scalar table (table, float_table, float, double or
  scalar; no pointer type, no vftable), its address is file data of a non-executable XBE section without the WRITABLE
  flag (.text and the BINK sections lack it too), and its leaves are scalars (i, f, d, b) at the same offsets and sizes
  on both targets; no aligned word of its image may be an address of the image, its header (0x10000) through the end of the last
  section (rev5's R7: data.json
  types some pointer tables as int, e.g. 0x0040cc74's {id, string} pairs and SEH scope tables); a store into it by
  either run refuses the check. 0x001fe380: `extern "C" const int DAT_00425260[4]
  HULK_RDATA;` ({2, 3, 4, 5} in .rdata, read only by 0x001fe380), which had indexed `Finder::lists[64]` past its end
  when fuzzed.
They apply to `--x64` runs only (equiv.py's MSVC and Wine checks still fuzz the words). The report lists them
(`hulk_data`); every block's AST digest covers every data-annotated global of its TU's parse, with the text of the
annotated declarations' comment blocks, read from the parse's own tokens (R4: a global read through a helper, an
edited citation), and a hash of the other inputs its checks read: the data.json items at the address, at its end and
around it, and the census sites with the listed function holding each (R8: a changed data.json or function list). EQ64_OFF=gdata ignores
them and EQ64_OFF=census skips the census: development switches, a run with them proves nothing. Cases
`0x00356fa0_x64_grange{,_none,_uncited,_both,_float,_rdata,_wide,_census,_c30}`,
`0x001fe380_x64_grange_{initial,below}` and `0x001fe380_x64_rdata{,_none,_nonconst,_store,_ptrs,_writable,_oneside,
_vtable,_text,_addrs}`.

(integ4, x64bounds; rev5) **Counted pointers and relational contracts.** A pointer field the code indexes with a
caller's index (`(*(float**)&this->f_38)[i * 2] = a`, 0x00327590) was a fuzzed pointer and a fuzzed index: 32-bit address
arithmetic wraps into some mapped page, the 64-bit one doesn't (a false `crash64`).
- `HULK_COUNT(field)` after a typed pointer field, `HULK_COUNT_BYTES(field, n)` after a `void*` one (elements of n bytes):
  the field points at an array of exactly `this->field` elements (`field_count`, Leaf.count, in the layout fingerprint).
  Only on a single pointer leaf whose declaration cites its writers (0x addresses); the count must be a sibling integer
  field with a cited `HULK_RANGE`. The generator draws the count, then the array (null for 0): the count's whole range up
  to COUNT_MAX (1,024) elements and COUNT_BYTES (1 MB); a count past that sets the input aside (`count_cap`), never a
  shorter array. gen pure3d.h d3dPrimBufferStream: `f_1c HULK_RANGE(0, 15)` (0x00326e90 stores the format's flags & 15),
  `f_38 HULK_COUNT_BYTES(f_1c, 8)` (its float pairs).
- Relational range items: `// pre: ge(arg3, 0) lt(arg3, this->f_1c)` with `HULK_PRE_GE(i, 0); HULK_PRE_LT(i, f_1c);` (a bare
  member name in the macro is `this->name`). Items on one parameter now intersect (they used to overwrite). equiv64 reads
  the bound from the this-object's field as generated for the input (an integer field, its own or a base's, with a
  cited HULK_RANGE) and repairs the argument into the domain; an empty domain sets the input aside (`pre_empty`). The
  items and macros must agree both ways and the block cites every reference (`// pre-callers:`), else unsupported.
  equiv.py refuses relational items in its own runs (L2 `pre_relational`: only matches blocks can use them until the
  32-bit runs read the field) and doesn't index them for callers.
- Most inputs set aside as `pre_empty` or `count_cap` make the run `unsupported`, class `pre_dominated`.
- A partial access to a pointer field of a typed object (counted or allocty) is `layout` (ptrpart for reads, allocty's
  ptrstore for writes): a hard-coded 32-bit stride over an array holding pointers gates.
Cases `0x00327590_x64_count` (equivalent), `_nocount` (crash64), `_norange`, `_nocite`, `_nomacro`, `_wrongfield`,
`_nocensus`, `_capall` (unsupported), `_stride`, `_strideread` (layout), `_cap` (a range past KMAX, compared whole).
`EQ64_OFF=countattr` / `preand` / `predom` switch the parts off (a run with them proves nothing).

(integ1, rev5's review, D61) Checks on the annotations: `HULK_RANGE` only on a scalar integer field whose declaration has a
comment naming a 0x address, meant to be the field's writer sites; the checker only sees that an address is cited, not
that it is a writer (reviewers check that; the bucket case cites the constructor 0x00277a70, its only writer). `HULK_INTO`
refused (unsupported) when the 32- and 64-bit parses disagree, `this` has no typed object, the field is not a pointer
field of `this`, or the pointee is one byte (`rev5`'s `0x002775b0_x64_bucket_range_nocite` must fail). The `--x64` report
lists the annotations a run used (`hulk_range`, `hulk_into`) and the EQ64_OFF switches it ran with (`eq64_off`:
`rangecheck`, `intocheck`, `rngloc`, `recone`, `retcasts`, ...); tools/x64_gate.py keys its cache on them, takes a
switched result for no result (`unchecked`), and `accept` refuses one. Its cache key hashes the transitive closure of the
equiv.py names equiv64 uses (`x64_gate.equiv_closure`; a unit test fails when equiv64 names an equiv.X outside it).

**What a promotion gate needs.** (1) `pip install clang` in the checker hosts' venvs (or keep `batch`/`job_files`);
(2) a policy: `equivalent` required except for an allow-list of `unsupported`/`untyped` sources reviewed by hand, and
the existing fails fixed or listed (they are the 64-bit work list); (3) a regress run of `X64_CASES` after any change to
tools/equiv64.py; (4) for arm64: running the AArch64 object (same front end and layouts; the calling convention and
Unicorn's arm64 mode are the new part).

**Limits.** The check is per source: a source's own stub types are laid out consistently on both targets, so a stub
class whose `char pad[0x1c]` stands for a pointer and two ints of the real class passes here while the real 64-bit
class puts its fields elsewhere. Agreement of stub types with the real classes across sources is
tools/stub_layout.py's and tools/layout64.py's business (and the include/gen/ typing). Fuzzing, not proof, as for level 3. Callees are opaque. A `void*` whose pointee the code casts to a record
is raw memory (byte for byte the same on both sides), so a punned pointer behind it shows as `untyped`. Classes
whose vftable codegen never laid out get unknown slots. Virtual bases, `long double`, varargs callees beyond their
fixed parameters, member-function pointers in records (compared as raw words) are not modelled. Unicorn's x86-64
SSE is exact; transcendental CRT functions are stubs (same value both sides), so they never differ here (the
Wine/replay checks cover them).

(integ2, `fieldcasts`; D93 with rev5's review) **A pointer field read through the record the code casts it to**
(`(Result_2aecb0*)builder.image`): `field_casts()` collects the casts of a record's pointer field to another record
in the function's body, and the object such a field points at is built from both types (`Types.extend`):
- the cast record a record of include/gen (RTTI evidence, checked by gen_headers --probe) derived from a declared
  pointee that lays out words (a real downcast with evidence of its own): that record, outright (rev5's re-review, F4:
  "derived" alone is no evidence: a locally declared derived view, or one over an empty placeholder base, is a view
  taken on trust, cases `_downcast`, `_wrongderived`, `_placeholderderived`; `_gendowncast` is the trusted one);
- a field the body casts to more than one record (a tagged union, 0x0019e910's `f8`: a Node or an Actor by type;
  F5): the object keeps its declared type and a run that reads it is `unsupported`, class `view_ambiguous` (case
  `_ambiguous`; it had been built as the first cast's record, a false `layout`);
- otherwise (the declared pointee void, incomplete, a placeholder, or an unrelated record): the declared layout
  extended by the view's leaves and member starts past its end on both targets, and the view is listed in
  `view_trusted`. The code's view is then the only description of those words, so any view passes (rev5's
  _wrongview): an equivalent run is reported `unsupported`, class `view_trusted` (no clean --x64 equivalent, no
  baseline removal); a difference found through it still fails;
- a view word past the declared end on one target and inside it on the other: class `view_straddle` (inputs that
  build such an object are skipped and named, never passed on the others).
The view enters the declaring record's layout fingerprint (`cast`), the report's `field_casts`, and the x64 gate's
fingerprint check (`type_fingerprints(..., field_casts)`). Cases `0x000ac780_x64_fieldcast_downcast` (equivalent),
`_view` / `_wrongview` (view_trusted), `_declwins` (the declared type wins: fails), `_realstraddle` (view_straddle).
`EQ64_OFF=fieldcasts` turns it off. rev5's sweep of the 419 blocks with such casts: 0x002aecb0's native view fix
(Entity words at +0xc) checks as view_trusted instead of a false `layout`; 12 blocks that moved to equivalent are now
view_trusted (no credit) or (0x002bdcf0) equivalent without fieldcasts at HEAD; new results: crash64 on 0x00266e00 /
0x00266f00 / 0x00266f20 (a fuzzed heap id indexes DAT_00527c60[46] past its end, as D99's table; their callers pass
constants, the current heap or fields: artifacts, baseline accepts pending the user's D102), layout on 0x0019e910
(F5's first-cast-wins, now view_ambiguous), tool on 0x00283340 / 0x000bc750 (an interior pointer into a view object
at an offset with no 64-bit counterpart: not modelled).

### Typed allocations (integ3, allocty; D142, rev5)

An allocation's untouched bytes used to be raw and the same byte for byte on both targets. Code that reads a pointer
field of a fresh allocation before writing it (its stubbed initializer would have set it: 0x0008c470's
`slot = FUN_0008d6d0(sizeof *slot); thunk_FUN_00271530(slot, ...); if (slot->drive) ...`) then read a 4-byte word on
i386 and an 8-byte one on x86-64 from the same bytes: the 32-bit run saw 0, the 64-bit run a garbage pointer, a false
`crash64` (drive1's suspicion that the stubs overwrite the slot was wrong: they write nothing).
Now an allocation the allocator returns as a record (the cast of its result, `ret_casts` / `site_casts`, else the
allocator declaration's own return pointee) is typed:
- the record's leaves are drawn over element 0 as any typed object's (a pointer field is null or an object on both
  sides); every whole record (up to KMAX = 16) only where the call site's size argument is `n * sizeof(T)` for that
  record (`alloc_site_arrays`, per call site as `call_site_index`; the allocator's size parameter by ALLOCATOR_AT);
  any other size (`sizeof(Hdr) + len`, a hard-coded `count * 16`, `n * m * sizeof(T)`) types the header alone;
- the bytes past the typed records (a header's payload) are raw, the same byte for byte counted from the records' end
  (payload byte i is one value on both sides; a payload reached at a hard-coded 32-bit offset still differs);
- a 32-bit request that holds a whole record and a 64-bit request that holds none stops the run as `alloc64`
  (`layout`: the declared record allocated short natively);
- the record is the allocation's hint (a pointer to element e translates by the record's size).
The trust is the one given to a stub's typed out-parameter: the declared type says what the initializer would have
written. Bytes the code writes before reading are compared as before. The report counts the inputs that drew a typed
allocation (`allocty`). The x64 gate's AST digest includes every callee's declared result type (`callret`): a
`void *` -> `Slot *` change leaves the code bytes alone. Known limits: elements past KMAX stay raw (a pointer field
there read before written can still be a false crash64). Cases `0x0008c470_x64_allocty` (equivalent), `_elem1`
(`2 * sizeof` site, equivalent), `_hdr` (header + fuzzed payload, equivalent), `_offset` (layout), `_size32` (alloc64
layout), `_stride` (32-bit stride, crash64), `_straddle` (fails, class wild64, not gating). `EQ64_OFF=allocty`
switches it off (proves nothing).
(integ3/integ4, allocty regions) An allocation the body casts at an offset, `int* raw = alloc(n * sizeof(Elem) + 4);
Elem* e = (Elem*)(raw + 1)` (an array-new cookie, 0x000afbf0), is typed from that offset as Elem records (`n * sizeof(T)
+ c` or the byte form `(Elem*)((char*)raw + 4)`: as many as the 32-bit request holds past the offset; any other size:
one record), the prefix keeping its raw bytes (`alloc_site_regions`, in the AST digest as `aregions`; a local assigned
again gets none). Past the region's records the bytes are raw and counted from the records' end, for the image and for
offsets alike (normalize, off32, off64: `EQ64_OFF=regiontail`): a pointer into the tail of a literal-size request
(0x002fdc90's `count * 100 + 4`) maps by the difference of the records' sizes. A 64-bit write into part of a pointer
field (`ptrstore`) is `layout`, as a partial read is (ptrpart). Cases `0x000afbf0_x64_allocregion{,_bytes,_payload}`
(equivalent), `_stride` (layout), `0x002fdc90_x64_rawint` (equivalent), `0x002fdc90_x64_regiontail_ptr` (a
pointer-bearing element under the literal 32-bit size: layout).


## 64-bit gate (`tools/x64_gate.py`, gate1)

```sh
build/venv/bin/python tools/tree_tu.py verify . --changed-since origin/main --x64   # verify, then the gate
build/venv/bin/python tools/x64_gate.py check [--changed-since REF] [--local | --jobq] [--out OUT.jsonl] [--json]
build/venv/bin/python tools/x64_gate.py check --changed-since C^ --head C          # what the gate says about commit C
build/venv/bin/python tools/x64_gate.py check --changed-since REF --update-baseline # ratchet: drop improved blocks
build/venv/bin/python tools/x64_gate.py accept 0xADDR --why TEXT [--class layout]  # admit a new difference, reason kept
python -m unittest tests/test_x64_gate.py
```

`--x64` as a regression gate: a change may not make a block newly differ in one of the three classes that are real
64-bit bugs, **layout**, **ptrtrunc** and **crash64** (`crash64/ptr32` when the 64-bit fault is through a pointer
read from 32-bit data). Every other class (int, intwidth, untyped, float, call, wild64, hang64, tool, inconclusive,
unsupported) is reported and never fails: x64eq's sweep found those to be mostly the fuzzer's or the checker's limits.

**Baseline.** config/x64-baseline.json lists the blocks known to differ in a gating class: address -> class, nothing
else (no game bytes). It started from x64eq's sweep (259ef1d11:docs/native-build.md "The tree-wide 64-bit equivalence sweep",
96cba7a7c, 1,166 blocks: 788 layout, 162 ptrtrunc, 204 crash64/ptr32, 12 crash64) and was brought to ea6ce3693 (1,128
blocks) by replaying the gate over every commit since (259ef1d11:docs/native-build.md "The 64-bit equivalence gate"). It only
shrinks by itself: `--update-baseline` removes a block whose fresh result is `equivalent`, and a block that no longer
exists; a failure of another class keeps the entry (often the same bug seen first elsewhere: a crash through a garbage
pointer that now returns garbage, `float` or `wild64`), as does an `unsupported` / `inconclusive` / unfinished result
(it says nothing). An entry is added only by `accept ADDR --why TEXT`, which records the reason (and the date) under
`"why"`; the class is the gate's last result for the block's current code unless `--class` names it.

**Which blocks run.** Per block a *code key*: sha over the code hash (tools/code_hash.py, the `@`/`@w` hash's rules)
of its function in the 32-bit clang object and in the x86-64 object, both compiled the way equiv64 compiles them
(the tree's native spelling, the same front end; a canonical `#line` so `__FILE__` strings don't hold the checkout's
path). The other blocks of the TU are keyed by address, so editing a callee block doesn't change its caller's key.
The x86-64 name of a block comes from its pinned symbol: its clang 32-bit name, then the x64 spelling (calling
conventions and `__ptr64` taken out), else the one function with its qualified name in both objects, else libclang's
declaration pairing (equiv64's own); a block with no pair (MSVC `$L` funclets, `_$E` initializers) has no key and runs
whenever its TU is a candidate. Candidate TUs are those whose text differs between REF and the working tree (or
`--head C`), every TU when a header under src/ or include/ changed; REF's side is keyed from a `git archive`
snapshot. Only blocks whose key differs, that are new, or that have no key are run, and (integ2, D118) a baseline
block of a candidate TU whose code key is the same but whose run's AST digest (equiv64.ast_digests, D97: its
declaration, the casts and annotations its inputs are generated from, D103's data models, D111's global casts)
differs between REF and the working tree (or `--head C`): an annotation or a view that fixes a block without
touching its code can leave the baseline with `--update-baseline` (D103's two blocks needed a hand ratchet), and a
model change that makes a known block worse is seen. A digest that can't be computed on either side counts as
changed. The digests are cached per TU text, include closure and checker inputs (equiv64.py, config/data.json,
the function list), so REF's side is parsed once per commit, and computed over the --jobs pool. X64_GATE_OFF=astbase
turns it off. A header edit that only moves a
field on x86-64 changes the 64-bit key, so it is seen even when the MSVC object and the `@`/`@w` hashes stay put.

**Runs.** `equiv.py --x64` at the sweep's settings (200 inputs, 60 s budget), through the queue (jobq_equiv, 4 blocks
per job, libclang's binding shipped; the working tree's dirty files ship as usual, or with `--head C` the hosts check
out C and get only the current tools) when more than 4 blocks need a run, here otherwise (`--local`/`--jobq` force
one). Results are cached in build/tree-cache/x64gate/res/ by the code key, the checker's source (equiv64.py,
equiv_batch.py, compare.py, clang_probe.py, and of equiv.py only what the 64-bit check uses: `Obj`, `Program`,
`pick_symbol`, `compile_native`, `deleting_wrapper_asm`, `_linkable`, `main`; integ1, D47: the whole equiv.py's hash threw
every cached result away at each 32-bit checker edit, so an `--update-baseline` re-ran ~126 jobs) and the settings; keys in build/tree-cache/x64gate/keys/ by the TU's text, its include closure and the
toolchain. Unchanged code is never run twice, and an unchanged TU is never compiled twice. A result also carries the
fingerprints of the type layouts its run built (`types` in the `--x64` report: equiv64 `Types.fingerprints`, per layout
key its sizes and leaves); before a cached result is used, `equiv64.type_fingerprints` lays the same keys out from the
TU's current text (one libclang parse per TU) and a block whose types disagree runs again: a field whose type changed
without changing the block's code (x64t11's 0x00270740: gen's `f_24` became `char**`, same code key, a stale `layout`
verdict) is re-checked (x64t12).

**Verdicts.** `new` (a gating class, not in the baseline: **fails**), `unchecked` (no result: the job gave up;
**fails**: the gate can't vouch for it; since integ1/D47 a block without a result is run once more first: gx3's six
`??_G` were equivalent on a re-run; `X64_GATE_OFF=noretry` turns that off), `known` (in the baseline), `improved` (in the baseline, now equivalent:
`--update-baseline` drops it), `known-unclear` (in the baseline, now another class, unsupported or inconclusive: kept), `ok`, `other` (a
non-gating class, reported), `triage` (a `wild64` failure: listed apart for a look, never failing; mostly fuzzed indexes
wrapping at 2^32 on i386, but an unsigned negative step `p += (unsigned)-k` is a real bug of that shape). Key errors (a
TU the gate couldn't key) fail too.

**Cost.** Keys: one i686 and one x86-64 clang compile per candidate TU per side (~0.2 s per TU each on a quiet machine).
A header edit makes every one of the ~2,700 TUs a candidate: the validation keyed the whole tree on both sides in ~12
minutes from cold (the laptop at load ~100, 2 processes), ~6 minutes with one side cached, seconds once both are. Runs:
about a minute of queue slot per changed block; 200-700 changed blocks (x64t8's records, unb4's batches) took 3-30
minutes of wall time on the queue, while x64eq's full sweep of 27,438 blocks took ~2-3 hours, the bound for an edit that
changes code everywhere (common.h, a record every class derives from). Because the budget is CPU seconds, a loaded host
completes fewer inputs: a difference found only at a late seed can come and go between runs.

**Limits.** The key covers the function's code on both targets, not the types the fuzzer lays out its inputs from: a
declaration change that alters a stub's or callee's type without changing any code (a callee's return type that
both targets return in the same register) isn't seen. The candidate list follows text changes under src/ and
include/ only (a change to tools/gen_tree.py's native spelling or to clang flags changes every key through the
base key, so everything is re-keyed). Like `--x64` itself: fuzzing, not proof.

(integ2, D97 with rev5's review) **What a cached gate result rests on.** The code key (`KEYVER` x64key2) includes the
block's 32- and 64-bit symbols (a member moved to another class keeps its bytes but not its `this` type; x64t18's
stale 0x002aed60 result), and each result carries `ast`: a digest of the function's parsed inputs besides bytes and
layouts (its declaration, HULK_INTO parameters, the parameter, return, call-site and field casts that type its
objects; `equiv64.ast_digest`). `types_current` runs a cached result again when the digest of the current source
differs or the result has none (results made before D97). Tests `Keys.test_class_move`, `Keys.test_ast_digest`
(HULK_INTO added, a view type swapped: same key, another digest), `Flow.test_stale_ast_rerun`.

## Limits

- **Known issue, 0x001b05a0 (not investigated).** With `seeds=[0]` or `[3]` the directed inputs 0+patch and 3+patch fail
  with "call #9 went to 0x0027d4f0 instead of 0x001d72e0" (equivalent/0x001b05a0.cpp, which passes 3,000 random inputs).
  It fails the same way with `EQUIV_OFF=x87conv`, so it predates round 28; whether the source or the checker is wrong is
  open (eqx87, 2026-11-07).

- **Loops kept going by callees.** A loop that ends only through a callee's side effect (a teardown
  `while (head) remove(head)` over a global) still runs out of steps: 0x0024ad20 stays unsupported. (A
  fixed 2048-slot loop with several calls per slot now gets the long step budget: 0x001dec10 completes.)

- **Coverage, not proof.** A pass means no difference on the inputs run, so check `coverage.complete`.
  Code behind conditions the fuzzer can't satisfy (deep pointer chains, specific global state, values
  computed from several loads) stays unverified. Branch coverage is also not path coverage: a difference
  that needs a combination of conditions can survive full branch coverage.
- **Callees are opaque.** A stub's out-parameter values are arbitrary, not what the real callee would
  write. How far a callee writes is a static under-approximation: loops that advance the pointer, string
  instructions and indirect calls inside the callee aren't followed.
- **Argument counts** for calls through fuzzed pointers come from tracked pushes in the original, and are
  reused by our run call by call. A rare mix of cdecl and thiscall indirect calls sharing one deferred
  cleanup can still be miscounted. That shows up as a false failure, not a pass.
- **Data-dependent loops:** a difference that only shows with particular data, such as a byte copy whose
  source and destination happen to hold equal bytes, can pass even with full branch coverage. Two of the
  final mutants are like this.
- **Inline-vs-call differences** of game functions fail. If the original calls `FUN_x`, our code must
  call it too: declare it `extern` rather than defining a body. Only CRT routines are exempt.
- **Unspecified evaluation order:** MSVC may evaluate call arguments in a different order under other
  flags (seen once with `/O1`). The call order differs, so it fails; arguably correctly, since the binary
  differs.
- **Not modelled:** exceptions (SEH frames work, but nothing throws), threads, timing, hardware/MMIO,
  self-modifying code, `in`/`out`. LTCG register-argument functions work when registers carry the
  arguments, because all registers start as valid pointers. Callee-saved registers are never compared as
  callee inputs.
- **x87:** float results, stores and float arguments compare exactly (round 17; a returned `st(0)` over its full
  64-bit mantissa, and the control word at return must be the same). Both emulated runs start with the original's
  control word 0x027F (round to nearest, 53-bit precision; Unicorn honours the precision bits:
  `build/cl5/pctest.py` stores 1/3 with 53, 64 and 24 mantissa bits for 0x027F, 0x037F and 0x007F). MSVC-compiled
  code that is not byte-identical can still differ in the last bit (a `float` local stored and reloaded where the
  original keeps the register); that is a real difference for the Wine build (docs/wine-float.md).
- **Function bounds** come from `build/functions.csv`. Code past the listed size is still followed, as a
  chunk, but some sizes are wrong: 0x001bb0b0 is listed at 320 bytes but returns at +0x47d, so its
  packet showed only part of the function.

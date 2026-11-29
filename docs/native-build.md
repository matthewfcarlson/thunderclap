# Moved

This document is now [docs/wine-build.md](wine-build.md). The 32-bit clang image run under Wine is called the "Wine build" ("native" is reserved for the future 64-bit builds); this stub keeps old links working.

## x86-64 Linux (SteamOS): the native build on ELF (elf1, 2026-11-03)

The 64-bit native builds are documented in [native-mac.md](native-mac.md) (arm64 macOS) and
[native-android.md](native-android.md) section 13 (the ELF targets). x86-64 Linux shares `tools/native_elf.py` with
arm64 Android:

1. The front end for `x86_64-pc-windows-msvc` (MS C++ ABI, LLP64).
2. `native_mac.retarget()`.
3. The ELF steps: `m:e` datalayout, COMDATs kept as `any`, `win64cc` on game variadics, and `@` -> `#` in MS names.
4. The backend for `x86_64-unknown-linux-gnu` with `-fPIC`.
5. lld into a PIE.

The toolchain is the tree's LLVM (22.1.8) with lld. The sysroot is Debian 11's glibc 2.31 and GCC 10's libstdc++,
the base of Steam Runtime 3 "sniper". `tools/linux_sysroot.py` builds it from pinned, SHA-256-checked packages
(about 70 MB, under build/).

```sh
PY=build/venv/bin/python; export HULK_CLANG_PROBE_DIR=<dir with snap/>
$PY tools/linux_sysroot.py                                   # build/elf1/sysroot-x64 (HULK_LINUX_SYSROOT elsewhere)
$PY tools/native_elf.py compile --target linux-x64 --jobs 4  # build/native-linux-x64/ (HULK_NATIVE_ELF_DIR)
$PY tools/native_elf.py link --target linux-x64 --ld         # link/hulk-linux, link-report.json, unbound.txt
sh tests/linux/host_link.sh                                  # the host-layer tests, linked for glibc
```

**Status (snapshot of clean1's proof build 42504):**
- Tree TUs: 2,655 / 2,658 compile. The 3 failures are the same as on macOS.
- Data TUs: 1,078 / 1,078.
- Unbound: 46,369. That is macOS's 46,370 without Darwin's `bzero`; `floor` moves to the host-libm rows.
- lld links with every unbound name stubbed (rc 0). The image is a 41 MB PIE for `/lib64/ld-linux-x86-64.so.2`.
- **Link only:** there is no Linux machine yet, so neither the image nor the host tests have run on Linux.

On the first run, check:
- the start-up trace's `low-4gb reserved` line (about 4,095 MB; the reservation is on by default on Linux);
- the game-`va_list` glue on glibc (it ran as x86-64 macOS under Rosetta: the same System V convention);
- `tests/native_host/*`.

## Varargs on the 64-bit builds (va1, 2026-11-03)

**The problem** (A0, [native-android.md](native-android.md) section 12). 18 game functions built their `va_list` the
32-bit x86 way, from the address of their last named parameter (`(char*)&fmt + 4`, `&fmt + 1`, `&c`), 10 of them
with the variadic part declared as fixed parameters, and three consumers walked lists in 4-byte slots. On a 64-bit
target the parameter is a spilled register copy, so the list was garbage (`"%d-%d", 11, 22` printed `22558-22558`).
Callers also had to agree with the definition: 142 caller sources declared these functions with fixed parameters,
which on arm64 macOS (variadic arguments on the stack) and with `win64cc` on ELF (a different register order from the
host's System V convention) passes the arguments where the callee does not look.

**The conditional.** `include/compat/ptr.h`'s pointer-size test (the one that makes `hulk_intptr` 64-bit) now also
defines `HULK_PTR64`. A source that must say something else on a 64-bit build includes `compat/ptr.h` and tests
`#if defined(HULK_PTR64)` *inside the function body*. A top-level `#if` would make gen_tree wrap the source ("macros"),
so the signatures carry no conditional: they are what they are on both builds.

**Definitions: variadic on both builds.** MSVC 7.1's `__cdecl` code is the same for `f(a, b, ...)` and `f(a, b, c)`,
so every producer is now spelled with `...` on both builds; the body keeps the 32-bit spelling under `#else` and uses
`__builtin_va_start` on 64-bit (the MS front ends' `va_list` is a `char*` over 8-byte slots on every 64-bit target).
All 15 matches/ definitions still MATCH with verify_relocs ok; the 7 equivalents stay promotable.

| pattern | functions | 64-bit spelling |
|---|---|---|
| `...` with `(char*)&fmt + 4` / `&fmt + 1` | 0x000964a0, 0x000dfcc0, 0x0023fde0 `Fn`, 0x00245b00 `Err`, 0x00246f50, 0x00238bb0, 0x0021f800, 0x00232cc0 | `va_start(ap, fmt)`, pass `ap` |
| fake fixed parameters, list after the last one (`&c + 1`) | 0x00267760, 0x00213470, 0x000fc000, 0x000fc020 | `, ...` appended; `va_start(ap, c)` |
| fake fixed parameters, list *at* the last one (`&c`) | 0x00216320, 0x00214a90, 0x0023fef0 `Target`, 0x00338e20 `target` | `c` dropped for `...`; 32-bit `(char*)&b + 4` (same bytes); `va_start(ap, b)` |
| a pointer read through a 4-byte parameter slot (not varargs) | 0x0025fba0, 0x0025fad0 | the parameter is `hulk_uintptr` / `hulk_intptr`, so `&p` holds the whole pointer |
| consumers walking 4-byte slots | 0x002160c0 (Lua's pushvfstring), 0x000fbc00, 0x000fbe00 (wide formatters) | `__builtin_va_arg(ap, T)` per conversion |
| `va_list` passed as `int` | 0x00213440 (lua_pushvfstring wrapper) | `hulk_intptr` parameters |

Named parameters that carry a pointer (formats, the Lua state, buffers) became `hulk_uintptr` / `hulk_intptr` where the
32-bit type was an integer (the consolidation's "pointer beats integer" rule: the same type on 32-bit).

**Callers: one shape per address.** Every caller's declaration (by relocation: `verify_relocs.py --json`'s map for
matches/, the binding map for equivalent/) keeps the definition's named parameters and ends in `...` on both builds:
138 sources (57 matches/, 81 equivalent/), names kept (`F2`, `Match`, `Check`, `fmt`, `c`, ...). The callers keep
their own parameter types; what must agree across a call on the 64-bit targets is the variadic shape (the number of
named parameters, then `...`), which this makes one per address. `build/va1/scripts/rewrite.py` did the rewrite;
`census.py` lists the candidates from a Wine build's binding map.

**Tests.** `tests/native_host/va_tree_test.sh` compiles the real sources of the producers and consumers one TU each
through the tree's front end and the target's retarget, with `tests/native_host/va_tree_game.cpp` as their callers and
callees (a small vsnprintf over the game's list, a Lua stack, the wide formatters, recording stubs): 17 cases, ints,
doubles, chars, narrow and wide strings, up to 12 arguments (past the registers).

| mode | target | result |
|---|---|---|
| `mac` | arm64 macOS, `native_mac.py retarget` (Darwin variadics) | 17/17 |
| `x64` | x86-64 macOS under Rosetta, System V host + `native_elf.add_win64cc` (SteamOS's convention) | 17/17 |
| `android` | arm64 Android 15 emulator, `native_elf.py retarget --target android-arm64`, NDK r30 | 17/17 |

With HEAD's 0x000964a0 linked in instead, the `mac` binary dies with SIGBUS.

**Gates.** Batch gates: 72 matches/ sources MATCH + verify_relocs ok; 88 equivalent/ sources promotable at 3,000 inputs and
at 600 with `--wine`; `--x64` (equiv64 batch) on the 88 against their HEAD versions: 63 -> 64 equivalent (0x0025fad0
newly passes), no new failure. gen_tree (`--fresh`, `PYTHONHASHSEED=0`) against HEAD: 6 mode changes, all
canonical-variant ties in three TUs (0x00089f80 / 0x0008b560 swap, 0x0033c2b0 and 0x0033cb70 to wrapped, 0x0033c7e0
to merged, 0x0025c6d0 to wrapped).

| | control 42913 (HEAD 362e4aa7a, mac2) | batch 42914 (mac2) |
|---|---|---|
| strict link rc / Wine unbound | 0 / 1,324 | 0 / 1,324 (the same set) |
| build_tree fallbacks | 20 compile-error wraps, 213 isolated | 0 compile-error wraps (the overload ambiguities between fixed and variadic declarations are gone), 214 isolated (0x000b86b0: code differs from its standalone build, isolated plain) |
| image (PE time stamp zeroed) | - | differs (the merges above) |
| x87 keep list | - | identical |
| play3 checkpoints | 2,004 to 60,090 | identical at all 2,004 common frames (batch to 60,150) |
| native arm64 macOS unbound (front-end failures) | 46,370 (3) | 46,350 (3) |
| native x86-64 Linux / arm64 Android unbound | 46,369 / 46,369 (3) | 46,349 / 46,349 (3) |

All native links rc 0 (ld64, lld). The batch has one more tree TU (0x000b86b0's isolation): 2,656 / 2,659.

**Left.**
- Four callers keep a fixed-parameter declaration: 0x00062180 (`owners.h` types its parameter `float`, so `...` would
  push a double: its owner class needs the real type, `const char*`), and 0x000c9bd0, 0x001fa3a0, 0x00233c50, whose
  equivalence checks are not promotable at HEAD either (30 `--wine` inputs; a `--wine` fault; unsupported, every
  input a frame overrun).
- Pointer-size problems next to the varargs: callers that pass a pointer through an `int` parameter of their own
  declaration (`Format(int, int, const char*, ...)`, `Setup(void*, int, int, ...)`, `Grow(int, int, ...)`), the Lua
  stub structs whose 32-bit pads put `Obj_213470::p` where the 64-bit `lua_State` keeps `base`, and 0x00213470 /
  0x00216320 returning a `const char*` as `int`.
- The game's `snprintf` (0x000964a0 bound under the C name `snprintf` in 0x00203740) binds to the C library's on the
  native link; harmless (same contract).

## 64-bit pointer and layout fixes (ptr1, 2026-11-04)

The `--x64` check ([equivalence.md](equivalence.md) "64-bit check") runs a source's x86-64 object against its own
32-bit clang object. eq64's pilot, clean2's registration batch and va1's leftovers left a work list of 107 sources.
Most of their failures are shapes that recur across the tree, so ptr1 fixes the shapes tree-wide, most common first.
Every fix spells the same code on the 32-bit builds: MSVC 7.1's object is identical to HEAD's (`tools/ptr1.py proof`)
or the source still byte-matches, and equivalents stay promotable.

**Checker fixes first** (tools/equiv64.py, listed in equivalence.md "ptr1's checker changes"; regress `X64_CASES` 8 -> 18
cases, all ok; the full suite 423/424, the one failure 0x000ffef0_compare_chain fails on mac2 at HEAD too). 15 of the list's `int` failures were the checker pairing string literals by a rule meant
for `__ptr64` qualifiers; the game's allocators under C++ linkage, template classes' vftables and `void*` results the
source casts were not typed, so many real layout bugs showed as `untyped` or not at all.

**Batch 1: allocation sizes.** `operator new(0x10)` / `FUN_0008d690(24)` with the 32-bit size of the class the
memory becomes (placement-new'd or cast right after): every class with a vfptr or a pointer field is larger on 64-bit
(the TrackFactoryTemplate and ConditionFactory families, the fight parameter registrations' `ParamFloatConstRange` /
`ParamEnumConstList` / `ParamValueName` stubs, ...). The literal becomes `sizeof(T)`, kept only where MSVC's object
stays identical (the literal *is* the 32-bit `sizeof`): `build/ptr1/scripts/sizeof_rw.py` proposed 1,540 sources, the
object identity kept 1,238 (619 matches/, 619 equivalent/); the other 302 allocate more than their stub class
declares (the stub is short of the real class) and keep their literal.

| | control 44161 (06bcabc77, mac1) | batch 44162 (mac2) |
|---|---|---|
| gates | - | 619/619 MATCH + verify_relocs ok; 619/619 promotable at 3,000; 619/619 equivalent at 600 `--wine` |
| `--x64` over the 1,238 (same checker) | 99 equivalent | 1,182 equivalent, none newly failing |
| gen_tree merge modes | - | 0 changes |
| strict link rc / Wine unbound | 0 / 1,324 | 0 / 1,324 (the same set) |
| x87 keep list | 268 | identical |
| image | - | differs: 0x002b5770 no longer needs a compile-error wrap (one fewer: 737) |
| play3 checkpoints | 2,004 to 60,090 | identical at all 2,004 common frames |
| native unbound (macOS / Linux / Android) | 46,350 / 46,349 / 46,349 (va1) | 46,350 / 46,349 / 46,349, 3 front-end failures each (the same 3), all links rc 0 |

The first native compile of the batch lost 10 TUs: in a merged TU that declares the allocator twice
(`FUN_0008d690(int)` and `FUN_0008d690(hulk_uintptr)`), a 64-bit `size_t` argument converts to both. The argument is
now `(int)sizeof(T)`, the type the replaced literal had, so every TU resolves the call as before (the objects are
still identical: 1,238 / 1,238; 0x002b5770 is wrapped again as at HEAD, its call now resolving as the literal did). Native numbers without a Wine build: `build/ptr1/scripts/mksnap.sh` makes a clang-probe
snapshot from a workspace's gen_tree output with a proof build's `state.json` (on the batch's own sources it
reproduced that build's snapshot exactly), and the queue compiles it for the three targets (`native_jobs.sh`).

**Batch 2: hand-stored vptrs, pointer arrays, member-function pointers, the list's remaining shapes.**

| shape | sources | fix |
|---|---|---|
| `volatile int* p = (volatile int*)this; *p = vt; q = (T*)p[8];` (the 80 propagated `fight::Action` destructors, "Same code shape as 0x0010bd90") | 80 matches/ | the stub's pad starts with `hulk_intptr vtable;`, `p` is `volatile hulk_intptr*`, `q = *(T* volatile*)&m_20` |
| a non-virtual stub whose leading `char pad[N]` receives a hand-stored vptr (`*(hulk_intptr*)this = vt`) | 9 matches/ | `hulk_intptr vtable; char pad[N - 4];` (only stubs without a vfptr of their own and without byte-offset accesses into the pad: the other 101 candidates keep their spelling) |
| a non-virtual stub whose first `int` field receives the vptr, its fields reached by byte offsets (ConditionFactory `vfunc_5`s) | 9 matches/ | the field is `hulk_intptr`, the byte offsets name their fields (`p->c = 0`) |
| `(T **)FUN_0008d6d0(count * 4)` | 21 (19 + 0x002d3980 / 0x002d3b80) | `count * sizeof(T *)` |
| constructors called as members on raw memory (`((T *)mem)->FUN_...()`), pure3d's pool allocator (`pool->FUN_002888c0(0x1c, 7)`), `Method1` then `Closure1` placement-new on one block, a registration naming its classes by typedefs after the allocation | 28 equivalent/ | `(int)sizeof(T)` of the final class |
| member-function pointers in `int` fields (`*(bool (T::**)(int))&this->f_10`; 8 fight `Param*` templates, ~860 sources) | include/gen/fight.h | `f_10` / `ParamEnumConstList::f_18` are `hulk_intptr` (evidence-rn.json `ptr_fields`) |
| `core::MemoryDlAllocator` arena bounds `f_0c` / `f_10` compared with addresses | core.h, 0x0026cb20, 0x0026cb40 | `hulk_intptr` fields, compared as `(hulk_uintptr)this->f_0c` |
| `core::ICementLibrary` slot 7 takes a pointer as `int` | core.h | `vfunc_7(hulk_intptr, ...)` (evidence-rn.json `sigs`) |
| `owners::Obj_62180::FUN_00062180(float)` passed to `"%s"` (va1's leftover) | owners.h, 0x00062180 | `const char*`; FUN_00267760 declared variadic |
| Lua: `lua_State` stubs with `char pad[0x10]` before `l_G` (0x00213470, 0x00213440); `lua_pushfstring` / `luaO_pushfstring` returning `int` (0x00213470, 0x00216320) | 3 matches/ | the head as pointers (`next`, `tt`/`marked`, `top`, `base`), `const char*` returns (tests/native_host's harness follows) |
| byte offsets of the 32-bit layout: `(char*)this + 0x1a8` (0x000983d0), `(char*)this + 4` as a tree's end sentinel (0x00230ba0, nodes typed) | 2 matches/ | the stub's fields; `sizeof(void*)` |
| the `__fastcall` trick calling a thiscall slot with a dummy `edx` (0x00268020) | 1 equivalent/ | `this->vfunc_4(result)` |
| a callee declared `unsigned int` for the pointer it is given (0x0013a5f0), a pointer list copied as `unsigned int` (0x002347b0), png `pCAL` params `nparams * 4` (0x002e9880) | 3 | the pointer type, `hulk_uintptr`, `sizeof(char *)` |

Left out of the batch: six sources whose change is object-identical but whose equivalence runs are thin or fail at HEAD
the same way (0x0027def0, 0x002a6a20 under 50 inputs; 0x0028cd80, 0x00297680, 0x00297ba0, 0x0029a630 fail `--wine`),
and the 101 pad-vptr candidates whose class has a vfptr of its own or reaches the pad by byte offsets.

| | control 61835 (HEAD 93b84c383) | batch 61836 |
|---|---|---|
| sources | - | 153 (108 matches/, 45 equivalent/) + include/gen (core.h, fight.h, owners.h and their evidence) + tests/native_host's varargs harness |
| gates | - | 108/108 MATCH + verify_relocs ok; 45/45 promotable at 3,000; 45/45 equivalent at 600 `--wine`; `va_tree_test.sh` mac and x64 0 failures |
| `--x64` over the 153 | 15 equivalent | 141 equivalent, none newly failing |
| `--x64` over the 2,960 other sources naming a retyped header class | 2,609 | 2,777, none newly failing |
| gen_tree merge modes | - | 0 changes |
| strict link rc / Wine unbound | 0 / 1,324 | 0 / 1,324 (the same set); x87 keep list identical |
| image | - | differs: 0x002ea3c0 (libpng, a TU-mate of 0x002e9880) is isolated, its tree code differing from its standalone build |
| play3 checkpoints | 2,011 to 60,300 | identical at all 2,011 common frames (batch to 60,630) |
| native unbound (macOS / Linux / Android) | 46,350 / 46,349 / 46,349 | 46,350 / 46,349 / 46,349 from the batch build's snapshot, the same 3 front-end failures, links rc 0 |

**Totals.** `--x64` over the 1,391 sources ptr1 changed: 115 -> 1,326 equivalent; over every source checked (4,406:
those plus the header classes' users and the work list), 2,729 -> 4,108, none newly failing. eq64's work list of 107:
7 -> 54 equivalent.

**What is left of the list** (53): 18 `tool` and 8 `stubsize` sources whose 32-bit run never completes (calls through
member pointers kept in `int` fields, null-object writes, stub classes smaller than what the function writes); `untyped`
pads and `void*` the checker cannot type (0x0004ee60, 0x0005b230, 0x000e9160, 0x00251720, 0x002dbd90, 0x002ee260,
0x0032b6c0, 0x00362860); bool setters whose `int` return keeps a pointer's upper bits by accident of the register
(0x00035e70, 0x0010c8d0, 0x0012e710, 0x0012ee50: the callers read `al`; the checker compares the whole register);
byte offsets into include/gen/ classes' pads that need the real fields (0x00292ba0, 0x002a78c0 `pure3d::Camera`,
0x00217c80, 0x00219c30); checker artefacts of fuzzed indices and unrelated objects (0x000e8cf0, 0x001df4c0,
0x0033c6e0, 0x002fa7c0, 0x000a89c0's uninitialised local, the `intwidth` pair 0x0026d320 / 0x0026f7b0); a by-value
record with a destructor on Win64 (0x001f8670); 0x00277500 (crash64 at one seed after its slot is typed), 0x002e9880
(png `pCAL`: the `sizeof(char*)` fix is in, an aliasing artefact remains). va1's caller declarations that pass the Lua
state through `int` (`Format`, `Setup`, `Grow`, owners `Obj_1d19f0::field`) need the script classes' 64-bit layout.

## Unbound names of the 64-bit links (unb1, 2026-11-04)

A2 item 1 ([native-android.md](native-android.md) section 13). Before this work the native links had 46,350 unbound
names on arm64 macOS and 46,349 on x86-64 Linux and arm64 Android. The Wine build's strict link had 1,324. Five
name-unification batches had barely moved the native number.

**Why the two numbers differ.** They are not comparable. Before binding, the Wine build's strict link has about the
same undefined names as the native links: 47,639 symbols with 53,291 references (its `report.json`,
`undefined_before`). Its 1,324 is what is left *after* `tools/wine_link.py` binds 49,137 aliases. 39,129 of those
aliases come from the binding map, where each relocation is bound to the address it was proven to reach. Another
6,208 are stub-vftable slot aliases, and 1,488 are stand-in bodies. The native links bound nothing by name, by
design ([native-mac.md](native-mac.md) section 9).

Most names are undefined because of the tree, not because of how they are spelled:
- gen_tree puts every TU's own declarations in a TU namespace (`fn_f<7 hex>`), and wraps sources in `fn_<addr>`
  ([source-tree.md](source-tree.md)).
- So a call from one TU to a function another TU defines names a symbol nobody defines:
  `fn_00031310::FUN_0002b380` for the definition `fn_ff0a839e::FUN_0002b380`. Only include/gen/ and include/decls/
  names are global.
- A caller that spells its callee perfectly still does not meet the definition by name. That is why renaming alone
  moved the number so little.

**Classification** (`tools/native_unbound.py classify`; the same snapshot as ptr1's batch 2 build, HEAD d02bb4336).
The "Wine build" column says how the Wine link binds the same names: its binding map, looked up by demangled form.

| class | macOS | Linux | Android | how the Wine build binds them | fix |
|---|---|---|---|---|---|
| **A. the name carries an address, the tree defines it, the IR signatures agree, and the Wine map binds the name there** | 11,420 (11,809 refs) | 11,428 | 11,427 | equiv.py by name: 9,471; relocation position: 1,949 | **bound now** (below) |
| B. the name carries an address, but the caller's declaration passes differently on 64-bit | 9,961 (10,088 refs) | 9,953 | 9,954 | by name / position (on 32-bit the two shapes are the same stack and `eax`) | the sources' declarations (below) |
| C. the name carries an address, other reasons: the Wine map has no binding (474) or says another address (113); no tree definition (303); interior data address (250); a class named by address (126); no unique 64-bit definition (99); outside .text (36); bound in some objects only (19); ambiguous in the map (12) | 1,432 | 1,432 | 1,432 | by position, or stubbed | per case |
| D1. invented: virtual members of stub classes, referenced only by clang's stub vftables | 7,570 | 7,570 | 7,570 | stub-vftable slot aliases 6,224; stubbed 1,170 | include/gen/ classes (consolidation) |
| D2. invented: non-virtual members of stub classes | 6,908 | 6,908 | 6,908 | relocation position 6,374 | names that carry the address (clean2's convention) |
| D3. invented: free functions (`thunk_FUN_` included: the thunk is not at the address in its name) | 3,357 | 3,357 | 3,357 | relocation position 2,981 | the same |
| D4. invented: vftable variables (`CondVtable`, `g_vftable_1916c0`) | 2,121 | 2,121 | 2,121 | relocation position | `DAT_<addr>` / the class's own vftable |
| D5. invented: variables | 1,902 | 1,902 | 1,902 | relocation position | `DAT_<addr>` (include/decls/data) |
| D6. invented: constructors / destructors of stub classes | 1,308 | 1,308 | 1,308 | relocation position | include/gen/ classes |
| D7. invented C names (311) and RTTI descriptors (60) | 371 | 370 | 370 | relocation position, ambiguous renames | names in the sources |
| total | 46,350 | 46,349 | 46,349 | | |

Class B, by kind (macOS; the ELF targets differ by a few names):

| kind | names |
|---|---|
| argument count (`FUN_00019420()` called on a destructor that takes `this`; a member declared as a free function) | 3,504 |
| pointer / `int` argument | 2,721 |
| pointer / `int` result | 833 |
| `float` result for a `hulk_freg` (double) definition | 676 |
| `float` / `int` argument | 468 |
| pointer / `__int64` and `int` / `__int64` arguments | 526 |
| integers of other widths (`bool` / `char` / `short` / `int` / `__int64` results and arguments) | 1,011 |
| the rest (a void definition read for a result 102, `float` / pointer 48, code / data 15, sret and by-value aggregates, variadic / fixed) | 222 |

The B and D classes are the sources' work, not the link's. Two measurements:
- Even the rejected name table would not do it. Use the Wine map to bind the D names, with the same IR check:
  4,876 would bind. 7,452 have no binding in the map, 5,997 are bound to an address with no 64-bit definition, and
  the rest pass differently on 64-bit (`classify --whatif`).
- A definition-side fix would bind 2,585 B names in one go. These are 733 definitions that take or return an `int`
  where every caller passes a pointer (`build/unb1/scripts/defside.py`): 487 members, 148 free C++ functions, 87 C
  names and 11 `owners::` members. The fix is `hulk_intptr` / `hulk_uintptr` or the pointer type. Those spell the
  same on the 32-bit builds, so the MSVC and Wine objects stay identical.

**The fix: binding by the address in the name** (tools/native_unbound.py, called by both native links).

1. **Which names.** A name binds if it carries an address: `FUN_<addr>`, the suffix convention (`SetArc_000480a0`),
   or `DAT_<addr>` / `PTR_` / `hulk_at_` (tools/addr_names.py).
   - Every checker reads these names the same way (equiv.py name_address, wine_link name_address).
   - The tree's definition at that address is the tree build's report matched to the 64-bit symbols, as
     native_mac.TreeDefs does. If the types differ (a `hulk_freg` result, `hulk_intptr` parameters), the one
     function with that qualified name is used.
   - A data name binds to the data TU's item. A vftable or RTTI record binds to its link-table label.
2. **The ABI check.** Both native compiles now write `<obj>.sig.json` beside every object:
   - It holds the IR signature of every function the TU defines or declares, after the MS front end's lowering
     (`this`, sret / byval with their sizes, a constructor's returned `this`, `signext` / `zeroext` / `inreg`,
     `win64cc`), and the size of every global.
   - A reference binds only where its signature in that object equals the definition's.
   - `ptr` and `i64` count as equal: one 64-bit integer register or stack slot on all three ABIs.
   - A caller that ignores a result the definition returns is accepted.
   - Data binds when the referenced global is no larger than the item.
   - Signatures are compared per object, so a C name declared two ways in two TUs binds only where it agrees.
3. **The verification.** The sources' `FUN_` names are claims that no checker verifies. verify_relocs checks only
   the suffix convention.
   - 113 of them are wrong. Sources propagated from a function of the same code shape keep that function's callee
     names: matches/0x00024170.cpp calls `ThisCall_00067a20::FUN_00019420()`, and the call goes to 0x00067a20.
   - So the link takes the Wine build's binding map of the same tree (`--bindings`) and binds only names that the
     map binds to the address the name says.
   - Without a map, nothing binds by address.
   - The map is a check here and never a source of bindings: a name it binds elsewhere stays unbound.
   - All 11,420 bound names agree with the map (`classify`'s cross-check).
4. **Applying it.** The link renames, per object, the references to the definition's symbol (`llvm-objcopy
   --redefine-sym` on copies). This uses the step native_bind.py uses for the CRT table (its `extra` renames), on
   Mach-O and ELF alike. `--no-addr` turns it off.

`thunk_FUN_<x>` names carry no address. Ghidra names the thunk *to* x; the thunk sits elsewhere: 0x00263ea0 for
`thunk_FUN_0008d690`.

| | before (ptr1 batch 2's objects) | after |
|---|---|---|
| native compile | - | objects byte-identical to ptr1's (3,736 / 3,736 per target), plus a `.sig.json` sidecar |
| arm64 macOS unbound / ld64 | 46,350 / rc 0 | **34,930** / rc 0, 0 CRT binding problems |
| x86-64 Linux unbound / lld | 46,349 / rc 0 | **34,921** / rc 0, 0 problems |
| arm64 Android unbound / lld | 46,349 / rc 0 | **34,922** / rc 0, 0 problems |
| references renamed | - | 12,686 in 1,333 objects (macOS) |
| tests/native_host | - | crt_bind (3 targets), shim (3), replay_native, va_tree (mac, x64), rtti, entry: all ok; native_unbound_test 4/4 |
| macOS start-up | stops in init 1 at `FUN_0027b020` | init 1 runs; init 2 (0x0035c700) stops at `owners::String_23fc40::FUN_0023fb20`, a class B name: the definition takes `unsigned int` for the caller's `const char*` |

No Wine build input changed. The Wine build does not import the native tools, and no source, header or gen_tree
changed.

```sh
PY=build/venv/bin/python; export HULK_CLANG_PROBE_DIR=<dir with snap/>
$PY tools/native_mac.py link --ld --bindings <Wine build's bindings.json of the same tree>
$PY tools/native_elf.py link --target linux-x64 --ld --bindings B.json
$PY tools/native_unbound.py classify --dir build/native-mac [--fmt elf] [--unbound U.txt] --bindings B.json \
    --wine-unbound <Wine unbound.txt> [--whatif] [--json OUT]     # the table above
$PY tests/native_host/native_unbound_test.py
```

The Wine build's binding map lives in the lineage workspace on the build host: `~/hulk-jobs/nb/ws/<lineage>/build/native/bindings.json`.

**Left, largest first.**
1. **Stub vftables (D1, 7,570).** Clang emits vftables for stub classes, and their slots reference stub members. The
   Wine link points those vftables at the game's and aliases their slots by the binding map. Native code that
   installs a stub vftable would call stubs. The consolidation (include/gen/ classes with their real vftables) is
   the fix.
2. **Invented callee names (D2, D3, D6: 11,573).** Callers name the callee by an invented stub name. The fix is
   renaming to the clean2 convention (`Fin_00165d30`), which the link now binds. name_unify.py has the machinery. At
   most about 4,900 of them have a matching IR signature today.
3. **Declarations that pass differently (B, 9,961).**
   - The definition-side batch: 733 definitions, 2,585 names.
   - Callers' declarations: the argument-count class, and 676 `float` callers of `hulk_freg` functions.
   - These are real 64-bit bugs, not naming problems.
4. **Data and vftable variables (D4, D5: 4,023).** `DAT_<addr>` names and include/decls/data.
5. **Class C (1,432).** Of these, 113 `FUN_` names in sources are wrong. A `name_address_mismatch` sweep of
   verify_relocs over `FUN_` names (clean2's open item) would find them in matches/.

## Definition-side retyping: the B names a definition can bind (unb2, 2026-11-04)

unb1's top source batch. A class B name stays unbound when the caller passes a pointer (`ptr`) where the definition
takes or returns an `int` (`i32`). On 32-bit the two are the same stack slot or `eax`; on 64-bit they are not, so the
IR check refuses the binding. When every caller passes a pointer, the definition is what is wrong: the original held a
pointer in an `int`. Retyping the definition's parameter or result to `hulk_intptr` / `hulk_uintptr` (or
`hulk_longptr` / `hulk_ulongptr` for `long`) binds those callers. These typedefs are the same type as before on the
32-bit builds ([ptr.h](../include/compat/ptr.h)), so the MSVC and Wine objects do not change.

**The plan** (`build/unb2/scripts/plan.py`, on unb1's objects and the Wine map of the same tree):
- For each definition, every reference the address binding resolves to it, bound or not.
- The fix sets the callers ask for (argument positions plus the result), and which set binds the most names.
- The net gain: names the fix binds minus names that bind today and would stop (a caller that does pass an `int`
  there). unb1's 2,585 counted gains only.
- 735 definitions have a candidate. 672 gain names: 2,321 net.

**The rewrite** (`build/unb2/scripts/rw.py`, libclang on the x86-64 MSVC target):
- Finds the definition by its 64-bit mangled name (TU namespaces stripped, back references compared demangled).
- Maps IR positions to source parameters (`this` and sret skipped).
- Rewrites every declaration of that function in its source: the stub class's member declaration, forward
  declarations, the definition. The int keywords or the typedef name of the parameter / result become the
  pointer-sized typedef.
- 628 rewritten. Left out:
  - 18 declared in include/gen/ headers (owners.h 10, global.h 4, pure3d.h, physics.h, Render.h): 34 names. One
    was done by hand (batch 2 below).
  - 24 sources that libclang cannot parse for x86-64 (`operator new(unsigned int)`, `memset` declarations). The
    13 that parse leniently bind 16 names only.
  - 1 replay pin (`0x00086450`) and 1 not found.

Every rewritten source was MSVC-identical to HEAD: `tools/ptr1.py proof`, 628 / 628.

**What the 64-bit front end found.** gen_tree hoists every declaration variant of a function into the TUs that use it,
as C++ overloads. On 32-bit `int` and `hulk_intptr` are one type, so a retyped parameter changes nothing there. On
64-bit, an argument of the new type can make another call ambiguous between `f(int)` and `f(unsigned int)`, or fail
to bind an `int*` parameter (`&param`):
- The first native compile had 9 front-end failures (3 at HEAD).
- `build/unb2/scripts/fe.py` runs the native front end (`-fsyntax-only`, every error) over the batch's TUs and maps
  each error to its source.
- It named 8 sources: 0x002e6b20, 0x00339dc0, 0x001d1e50, 0x001af650, 0x002722b0, 0x000ceb80, 0x002eb140,
  0x00339e60. They were taken out.

Also taken out:
- Three `--x64` regressions: 0x00213b20, 0x000e2800, 0x0008ca70.
  - 0x00213b20: the checker pairs a local static by a mangled name that carries the function's signature.
  - 0x000e2800: a `-1` result, `intwidth`.
  - 0x0008ca70: a 9-input run.
- Three equivalents whose `--wine` run fails the same way at HEAD: 0x000aa450, 0x000bc900, 0x00264050.

**Batch 1: 614 definitions** (474 matches/, 140 equivalent/; 125 results, 513 with parameters; planned net 2,208).

**Batch 2: the start-up stop.** unb1 left the macOS start-up stopped in init 2 at
`owners::String_23fc40::FUN_0023fb20`. Its definition `owners::Obj_23fb20::FUN_0023fb20` is declared in owners.h,
so batch 1 left it out:
- The function stores the string pointer in the stub's first field.
- On the copy path, it passes that field's address to `FUN_0023fa40`, which writes a new buffer pointer through it.
- The fix: `Obj_23fb20` holds `const char *value` (include/gen/evidence-owners.json, owners.h regenerated: 12 ->
  16 bytes on 64-bit), and the definition takes `(const char *, hulk_uintptr, hulk_uintptr, int)`.
- `FUN_0023fa40` takes `char **out`, written through as a pointer. It used to read the stored pointer back as `int`
  (`*out - 2`).
- Both still byte-match, with verify_relocs ok. The 32-bit name of 0x0023fb20 changes (`QAEXPBDIIH`); the Wine map
  binds it by address.
- `--x64`: 0x0023fa40 goes from `layout` fail to equivalent, and 0x0023fb20 stays equivalent. The variant that keeps
  `hulk_uintptr` for the pointer failed `intwidth` / `call`: the callee's stub wrote 4 bytes through an `int*`.

| | control 62465 (HEAD 04cce9abf, mac2) | batch 62466 (batch 1 + 2, mac2) |
|---|---|---|
| sources | - | 616 (476 matches/, 140 equivalent/) + owners.h, evidence-owners.json |
| gates | - | 476/476 MATCH + verify_relocs ok; 140/140 promotable at 3,000; 140/140 equivalent at 600 `--wine` |
| `--x64` (same checker, before / after) | 523 equivalent of 616 | 525, none newly failing (newly equivalent: 0x001fa7d0, 0x0023fa40) |
| gen_tree merge modes (27,474 blocks) | - | 0 changes |
| strict link rc / Wine unbound | 0 / 1,324 | 0 / 1,324 (the same set); x87 keep list identical (268); image differs |
| play3 checkpoints | 2,016 to 60,450 | identical at all 2,004 common frames (batch to 60,090) |
| native front-end failures (each target) | 3 | 3 (the same) |
| arm64 macOS unbound / ld64 | 34,930 / rc 0 | **32,870** / rc 0 |
| x86-64 Linux unbound / lld | 34,921 / rc 0 | **32,861** / rc 0 |
| arm64 Android unbound / lld | 34,922 / rc 0 | **32,862** / rc 0 |
| tests/native_host | - | crt_bind (3 targets), shim (3), replay_native, va_tree (mac, x64), rtti, entry: all ok; native_unbound_test 4/4 |
| macOS start-up | init 2 (0x0035c700) stops at `FUN_0023fb20` | init 2 and 3 run; init 4 (0x0035c740) stops at `Hash` |

The native numbers come from the same tree as the Wine build, bound with that build's own binding map (`--bindings`).
Batch 1 alone (its own tree, the control's map): 32,871 / 32,862 / 32,863.

The proof builds are lineages built fresh (`--state fresh --map full`) and then linked and replayed with `--gfx`
(`--state resume --map reuse`). The batch's checkpoints are identical to the control's, so they agree with the Xbox
exactly as far as HEAD does (to 43,170).

**Notes for the next batch.**
- A Wine build without `--gfx` cannot replay. wine_link wraps GameClock::Update with `hulk_native_frame`, the
  checkpoint hook, only for the pddi backend. Without it the image crashes in `main` after 54 imports.
- gen_tree's output depends on the hash seed (`struct` / `class` spellings of stub forward declarations, declaration
  order). The Wine builds run it with `PYTHONHASHSEED=0`. A native snapshot made from a workspace tree must use the
  same seed, or the two A/B trees differ in hundreds of lines, and in mangled names (`V` / `U`), that no source
  changed.
- The next start-up stop: `matches/0x0035c740.cpp` calls `FUN_0027b020` under an invented name, `Hash` (class D3).
  The callee's name with the declaration most of its callers use (`extern "C" __int64 __cdecl FUN_0027b020(const
  char*)`) binds it.

**What is left of class B.**
- Definitions: the 18 header-declared ones, the 24 sources libclang cannot parse for x86-64, and the 14 taken out
  above. The 63 definitions whose net gain is zero or negative are mixed: some callers pass a pointer, others an
  `int`. The callers are wrong there, not the definition (0x00266a30, a chunk reader's `unsigned int` result: 33
  callers bind today, 27 want a pointer).
- **`float` callers of `hulk_freg` results (676 names, 81 definitions) are not done.** The fix is to declare the
  callee's result as `hulk_freg` in the callers: 758 declarations in 453 sources.
  - On MSVC the object stays identical (`hulk_freg` is `float` there).
  - On the Wine build it changes code: each caller would take a `double` from `st(0)` instead of rounding it to
    `float` first. The original MSVC callers do keep the full register value, so this would be closer to the
    original. But it changes float results wherever a caller computes with the value before storing it, so the play3
    checkpoints can move.
  - Unifying the declarations also changes which sources merge.
  - It needs its own batch, proof and float review.
- **Argument-count mismatches (about 3,500 names):** a destructor or member called through a free-function
  declaration that does not pass `this`, or extra and missing arguments. None has a one-line fix at the definition.
  They need the callers' declarations: the member through its include/gen/ or owners class, as name unification
  batch 4 did.

## Start-up stops and the name/address sweep (unb3, 2026-11-05)

Two steps toward native links that bind by name without the Wine build's map:
- **The macOS start-up.** It stopped in initializer 4 of the game's 466 static initializers, which `entry_posix`
  runs in a loop.
- **The names.** The sources' `FUN_` / `DAT_` names were claims that no checker verified. unb1 found 113 wrong
  ones among the native links' names.

### Placeholder names are checked

`tools/verify_relocs.py` already checked the suffix convention (`SetArc_000480a0`, clean2). It now checks Ghidra's
placeholders the same way (`placeholder_address()`):
- **Which names:** a relocation whose symbol's leaf is `FUN_<addr>` / `LAB_<addr>` (a function; `thunk_FUN_x` is not
  at x), or `DAT_` / `PTR_` / `hulk_at_<addr>` (a data item).
- **The rule:** the relocation must reach that address. For data, the addend is taken off first, so
  `(char*)&DAT_x + 4` reads x.
- **Failure:** a hard issue, `name_address_mismatch`. `RELOC_OFF=placename` turns the check off.
- **Regress:** `RELOC_CASES` gains `0x00024170_fun_name` / `..._wrong` and `0x00068cc0_dat_name` / `..._wrong`.
  All 11 reloc cases pass.

Equivalents have no relocation map. Their names bind by rule 3 of equiv.py's binding order. Only a `// equiv-map:`
line can bind a placeholder name to another address, and the sweep reads those from the level-2 mapping.

**The sweep** covered every source, as queue jobs on `git archive HEAD` (`build/unb3/scripts/sweep_job.py`, 40
shards): 22,340 matches through `verify_relocs.check`, and 5,140 equivalents through equiv.py level 2.

| | names | sources |
|---|---|---|
| wrong placeholder names found | 1,214: 1,039 data, 171 `FUN_` in matches/; 4 `FUN_` in equivalent/ (all four through `equiv-map` lines) | 771: 767 matches, 4 equivalents |
| other hard verify_relocs issues found | none | - |
| fixed | 1,211 | 768: 766 matches (one of them, 0x0035fa80, in batch A), 2 equivalents |
| left | 3 | 3, listed below |

Almost all of them come from propagation. A source made from a function of the same code shape kept that function's
names (`// Same code shape as 0x000482e0 (propagated; names are from that function)`):
- 80 fight-track registrations read `DAT_004dc3f8` / `DAT_004dc3fc` for their own pair of globals.
- About 100 getters return `DAT_004dd780` / `DAT_004dd6e4` for their own item.
- Destructors call `FUN_00019420` for their own base destructor.

**How each one was fixed** (`build/unb3/scripts/fixmm.py`):
- The leaf is renamed to the address the relocation reaches. This is done only when every reference of that leaf
  in the source goes to the one address.
- A data name gets the `include/decls/data/` header that declares it (573 sources).
- If the new item's declared type does not fit the code (an array or a pointer where the old name was an `int`),
  the use becomes a view of the old type: `(*(int*)&DAT_x)`, 141 sources (`castfix.py`).
- 21 items are not in the data inventory's headers. They are declared in the source with the old type
  (`declfix.py`).
- MSVC's object stays identical. Only relocations change, and compare.py masks them.

Some fixes needed more than a rename:
- **0x000fc020.** The wide variant of `FUN_000fc000` called `FUN_000fbc00`, the narrow formatter. The call goes to
  0x000fbe00, the wide formatter.
  - The source now declares 0x000fbe00 with its own types.
  - `tests/native_host/va_tree_game.cpp` had encoded the wrong pairing. It now passes a wide format and expects
    0x000fbe00. va_tree: 0 failures on macOS and on x64.
- **Four getters of pointer items.** 0x0027f250 and 0x00240780 read their item through `*(hulk_intptr*)&`.
  0x001eb200 and 0x00328510 also return `hulk_intptr`.
  - 0x00328510's definition was named `FUN_00085cd0`. It is now `FUN_00328510`.
  - With the `int` view these failed `--x64` (`ptrtrunc`).
- **0x00336f10.** It calls 0x003352b0 as `SetVtable_003352b0`, a suffix name. The name `FUN_003352b0` collides with
  a member of that name in another source, and gen_tree then isolated it.
- **Two equivalents** dropped their `equiv-map` lines with the rename (0x0003f090: 0x002325f0; 0x00093600: 0x000c2c10).
  - 3,000 inputs: 873 / 3,045 inputs, equivalent.
  - `--wine` 600: 650 / 718 inputs, equivalent.

**Left (3 names in 3 sources).**
- `matches/0x000964d0.cpp` is a replay pin, not touched (dec1 has since renamed it, with the user's approval). It names `DAT_004dd6e4` for 0x004e5acc, the seq-rng pointer
  that the native replay hook table also wants named by address. It now fails verify_relocs (`name_address_mismatch`)
  and needs its owner's change.
- `equivalent/0x0013e070.cpp` and `0x002b3340.cpp` call the thunk 0x00263ea0 under `FUN_0008d690`, the function it
  jumps to. Their `equiv-map` line says so. No tree source defines 0x00263ea0, so renaming would lose a binding that
  behaves correctly.

Definition names have the same disease, and this sweep does not check them. 152 sources define a `FUN_<x>` that is
not their own address. (dec1 renamed 125 of them by address: "Definition names by address" below.) Some of those definitions are helper bodies of a callee; others are propagated names, such as
0x00328510's.

### The start-up stops

**Method.** Each iteration builds a private workspace (HEAD plus the batch), then:
1. gen_tree with `PYTHONHASHSEED=0`;
2. a clang-probe snapshot, compiled for arm64 macOS as a queue job;
3. a local link, with a map that adds the batch's own verified address names to a base Wine map;
4. a run with `HULK_TRACE_FILE`.

The scripts are in `build/unb3/scripts/`: `iter.sh`, `gtfe.sh`, `augmap.py`, `reach.py`, `initnames.py`.

Two traps:
- **The 64-bit front end.** An early iteration seemed to reach initializer 316. In fact the merged TU
  `src/game/init/dynamic_initializers.cpp` failed the 64-bit front end, so all its initializers were skipped (the
  trace's `skip` lines).
  - The cause: an `extern "C" unsigned __int64 FUN_0027b020(const char*)` at global scope, where `decls/address.h`
    declares the same function with C++ linkage.
  - Every iteration tree now goes through `fe.py`: the 64-bit front end, `-fsyntax-only`, every error mapped to its
    source. Its failures must equal HEAD's.
- **The build_tree state.** The tree that counts is the proof build's, generated with that build's own build_tree
  state (`nb-out/tree-state.json`), not a stale `state.json`.
  - With the old state, batch A's image left initializer 7 unbound. 0x0035c7a0 was wrapped there for a C2732 that no
    longer happens; the batch's map is of the real tree.
  - `mksnap2.sh` makes the native snapshot from the proof's own state, and the numbers below come from it.

`reach.py` reads the image's disassembly and the link's `stubs.s` / `startup.s`. For each initializer in run order, it
lists the missing-name stubs that direct calls (`bl` / `b`) reach, with the path:
- unb2's image: 246 stubs;
- batch A: 106;
- batch B: 101.

Calls through vftables are not followed, so the run decides.

`initnames.py` lists each initializer's references whose names carry no address, with the targets from verify_relocs
(matches) or level 2 (equivalents).

| initializers | stop (64-bit name) | class | fix | batch |
|---|---|---|---|---|
| 4 (0x0035c740) and 52 more | `Hash`, `GetHash`, `Lookup`, `parse`, `MACRO_LOOKUP`, ... for the hashers 0x0027b020 / 0x002672f0 | invented C / C++ names (D3) | `FUN_0027b020` / `FUN_002672f0`. Merged sources use `decls/address.h`'s declaration. A by-value result that is 16 bytes on 64-bit (`{char*, char*}`, `{void*, unsigned}`) becomes `unsigned __int64`: on 64-bit it comes back through memory | A, B |
| about 60 | `Registry::init`, `Manager::Register`, ... (0x002584d0, a constructor called as a member); other members | invented member names (D2) | the leaf becomes `FUN_<addr>` and the stub class stays. The shared `Registry` stub takes one signature, with casts | A |
| 25, 149, 189, 211 and 11 more | `Sound::Sound`, `T::T`, `G::Reg`, `Obj::Init(const char*, float)` for 0x0023fc40 | stub constructors / members for `owners::String_23fc40::FUN_0023fc40` (D6 / D2) | the form 0x0035c700 uses, `((owners::String_23fc40 *)&X)->FUN_0023fc40(s, (hulk_intptr)0)`. Dynamic initializers (`Sound gSound(...)`) get a class derived from `owners::String_23fc40` whose inline constructor makes the call | A (25, 189: B) |
| 290, 313-316, 342, 358, 375 | `Obj::Obj()`, `Thing::Thing()` called directly | stub constructors (D6) | the member `FUN_<addr>()`; inline constructors for dynamic initializers | A |
| 71 | `FUN_0027b020` returning `{void*, unsigned}` | B: result passed through memory | `unsigned __int64` | B |
| 213 | `Obj::FUN_002fb160(int, int, int)` | B: the definition takes `unsigned short` | the caller's declaration | B |
| 247 | `Reg(void*)` | an invented name for `atexit` | `atexit` (the CRT table binds it) | B |
| **67** (B stops here) | `init@16` (0x00011520, the vector-constructor iterator) | invented stdcall C name | not done: naming it merges 0x0035d2d0, and then its `target()` and its stub `Item` clash with TU-mates (0x0035dc90, 0x0035ee50) | - |

Atexit handlers mostly keep their invented names (`cleanup`, `Done`, ...). They only run at exit.
- Naming a handler by address makes gen_tree's emitter give the merged caller's declaration C++ linkage, beside the
  handler's C definition. The TU then fails the 64-bit front end, or the handler's block wraps.
- 0x00364200 and 0x003640a0 lost their wrapping conflicts as a side effect, so their callers' declarations did not
  have to change. Their definitions now have C++ linkage instead, to match.

**What is left after 67** (batch B's image, static reach):

| initializers | what | class |
|---|---|---|
| 67 | as above | gen_tree merge |
| 216 | the allocator 0x0008d690, then `FUN_0026da80`, then `FUN_0026d990`, then `XAPILIB::ConvertThreadToFiber` / `SetThreadPriority` | XDK imports have no native binding ([native-android.md](native-android.md) 14.3, item 2). The allocator's own `Init` / `first` / `second` can be named by address, but that changes 0x0008d480's and 0x0008d6d0's modes (`void` / `int` variants of `FUN_00266d90`) |
| 253 | 0x0035ee50 `Item::init` (0x0027af00) | the member rename changes `Item`, and gen_tree merges that class with a TU-mate's |
| 255-280 (14) | `FUN_002672f0` declared `(int, int, int)` / `(unsigned, ...)`, with the name passed as an `int` from a getter (0x003469f5) | B: pointer / `int` argument and its source |
| 284, 290, 316, 358 | a base-class constructor in a constructor's initializer list (0x00242010, 0x002455e0, 0x0024dae0, 0x00253120), defined as a stub class in another TU's namespace | D6: include/gen/ classes with constructors (`om::MetaEntityType`, `audio::SeqEventType`, ...) |
| 308-312 | `MetaType::FUN_0025fa00(const char*, int)`. The definition stores the name pointer in an `int` key (`Pair_25fa00`) | layout |

### Batches and proofs

| | control | batch A (start-up) | batch B (start-up 2 + the sweep) |
|---|---|---|---|
| sources | HEAD 2446ba9bb | 183 matches/ (181 committed in a276e8d7e; 0x0035e340 / 0x0035e640 changed again in B) | 773: 771 matches/, 2 equivalent/ |
| gates | - | 183 / 183 MATCH + verify_relocs ok (the new check included) | 771 / 771 MATCH + verify_relocs ok; 2 / 2 promotable (3,000) and equivalent `--wine` (600); regress reloc cases 11 / 11 |
| `--x64` (same checker, HEAD -> batch) | - | 129 -> 130 equivalent of 183, none newly failing | 734 -> 736 of 773, none newly failing |
| 64-bit front end (failing TUs) | 3 | 3 (the same) | 3 (the same) |
| merge modes (proof trees, against the batch before) | - | 10 changes. 8 wrapped -> merged (0x0035ca70, 0x0035d720, 0x0035d890, 0x0035dfc0, 0x0035ea90, 0x0035f640, 0x0035fc50, 0x00360670: their invented names conflicted, and both sides are now named by address); 0x00364200 merged -> wrapped; 0x0035c7a0 wrapped -> merged, not in the batch (its C2732 compile-error wrap is gone) | 5 changes. 0x0035d3a0 / 0x0035ed90 wrapped -> merged; 0x003640a0 merged -> wrapped; 0x000b86b0 / 0x002ea3c0, not in the batch, isolated -> wrapped (build_tree no longer finds their tree code different from the standalone build) |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400) | 62531 on mac1; 63151 (= batch A) on mac2 for B | 62646 (mac1) vs 62531 | 63161 (mac2) vs 63151 |
| strict link rc / Wine unbound | 0 / 1,324 | 0 / **1,321**. Gone: two ambiguous invented names (`Cleanup`, `Obj::Init`). Two TU-local `~Sound` stubs became one, and `registry` is now spelled `class` | 0 / 1,321 (the same set as A) |
| x87 keep list | 268 | identical | identical |
| play3 checkpoints | 2,014 to 60,390 | identical at all 2,014 common frames (batch to 60,870) | identical to A at all 2,011 common frames (to 60,900) |
| arm64 macOS unbound / ld64 | 32,870 / rc 0 | **32,671** / rc 0 | **32,631** / rc 0 |
| x86-64 Linux unbound / lld | 32,861 / rc 0 | **32,662** / rc 0 | **32,622** / rc 0 |
| arm64 Android unbound / lld | 32,862 / rc 0 | **32,663** / rc 0 | **32,623** / rc 0 |
| macOS start-up | stops in initializer 4 (`Hash`) | runs 4-24, stops in 25 (`G::Reg`) | runs 25-66, stops in **67** (`init@16`) |

The proof checkpoints are identical to the control's. The batches therefore match the Xbox exactly as far as HEAD
does (to 43,170).

The native numbers come from each proof build's own clang-probe snapshot, copied from the lineage workspace's
`build/clang-probe/snap`, and each is bound with that build's own Wine map (`--bindings`).
- A snapshot regenerated locally with the same state has the same tree, but an older `report.json`.
- With it, two merged initializers (7, 30) have no definition, and the start-up skips them.
- Commit a276e8d7e's message gives batch A's numbers from that older snapshot: one name more on each target. All native links have 0 CRT
binding problems. tests/native_host all pass: crt_bind and shim (3 targets each), replay_native, va_tree (macOS and
x64), rtti, entry, native_unbound_test 4 / 4.


## Start-up stops 67 to 216 (unb4, 2026-11-05)

Continues unb3's start-up work on a2s2's image (the XDK tables bound, the replay layer linked). The macOS start-up
stopped in initializer 67. It now runs initializers 0-215 and stops in **216**, on a layout problem that naming
cannot fix.

### The stops

Each iteration is unb3's method: a private workspace (HEAD plus the batch), gen_tree with `PYTHONHASHSEED=0` and
unb3 batch B's proof state, a clang-probe snapshot compiled for arm64 macOS as a queue job, a link with the B map plus
the batch's own address names, and a run, normal and in a2s2's survey mode (`HULK_NATIVE_MISSING=continue`). Scripts:
`build/unb4/scripts/` (`gtt.sh`, `iter.sh`, `run.sh`).

| initializer | stop | class | fix |
|---|---|---|---|
| 67 (0x0035d2d0) | `init@16`: the vector-constructor iterator 0x00011520 under an invented stdcall C name; its callback `destroyItem` (0x000b06e0, the 8-byte object's constructor), `cleanup` (0x00363dc0), `items` (0x004ddb68) | invented names (gen_tree merge) | every name by address. The source now merges, so its declarations must agree with its TU-mates: 0x0035d340 (the same pattern for 0x004ddab0) takes the same `extern "C"` declarations of 0x00011520 / 0x000b06e0 and the same `Obj_b06e0` record; the definition is `FUN_0035d2d0`, not `target` (0x0035dc90's); the row type is no longer `Item`, which 0x0035ee50 defines differently |
| 67, at exit | 0x0035d340's handler `cleanup` = 0x00363d90 | invented C name | left: only runs at exit. Naming it needs the gen_tree fix below |
| 99 (0x0035d720) | `FUN_0027b020(0x400488u)`: the source pushed the address of the string `"{"` as an integer, so the 64-bit image passed 0x400488 to the hasher | **B: an address written as an integer literal** (the bytes are the same, so compare.py and verify_relocs.py could not see it) | `FUN_0027b020("{")` with decls/address.h's declaration; the two result words by address (0x004ddfb0 / 0x004ddfb4) |
| 216 (0x0035e6b0) | the allocator 0x0008d690: `Obj::Init` (0x0008d480), `first` (0x00266d90), `second` (0x00266e00) | invented member and free names (D2) | by address, with the declarations its twin 0x0008d6d0 and the TU-mate 0x0008d480 use: `Storage::FUN_0008d480`, `extern "C" int FUN_00266d90()`, `extern "C" void* FUN_00266e00(int, hulk_intptr)`. 0x0008d480 (an equivalent) declared `FUN_00266d90` `void`: now `int` (3,020 inputs equivalent, complete coverage; `--wine` 620 equivalent) |
| 216 | `FUN_0026da80` called through `g_initCS`, the kernel slot RtlInitializeCriticalSection (0x003f2d38) under an invented name: a zero data stub, so a call to 0 | invented name for library data | `DAT_003f2d38`, which a2s2's XDK table binds to the shim's slot. The same for the other slot users of the TU: `enterFn` / `leaveFn` (0x0026d8f0), `gInit_26d820` / `_26d840` / `_26d850`, all spelled as 0x0026dad0 spells the slots (`extern "C" void(__stdcall* DAT_003f2c8c)(void*)`) |
| 216 | `FUN_00267280` (the loader registry's set-up) calls `InitA` / `InitB` (0x00270510 / 0x002705f0) and stores `Vftable` (0x0042af2c) | invented names | by address; the vftable as `DAT_0042af2c`, the label the native link gives a vftable's slot 0 |
| **216** (stops here) | `FUN_00266f40` returns the registry table's object pointer as an `int` (0x0ded570 in one run), and 0x0008d480 calls through it | **layout**: the table at 0x00527c58 | not fixed, below |

The normal run now ends with `crash signal=11 ... ?FUN_0008d480@Obj_8d480@...+0x70 phase=init 216`; the survey run
ends the same way (a crash ends it).

**Why 216 is a layout stop.** 0x00527c58 is a 744-byte `.bss` item: a pointer, then 46 records of 16 bytes from +8.
config/data-ptrs.json's evidence (0x00267110) gives the record as `{Object* object; unsigned value; Entry* next;
List* list;}`, three pointers. 55 sources touch the item, and they disagree: 0x00267280 writes `{void* p; int a, b, c;}`
at a byte stride of 16, 0x00266e00 indexes `{Item* p; char pad[12];}` (24 bytes on 64-bit), 0x00266f40 reads the
pointer as `int`, 0x00267110 uses the three-pointer record. On 64-bit the record is 32 bytes, so the table needs
8 + 46 x 32 bytes, but data_gen emits the `.bss` item with its XBE size and only the first word typed as a pointer
(`struct DataLayout_00527c58 { void* p0; unsigned int w4[185]; }`): data_gen's record views
(`config/data-ptrs.json` `records`) are not applied to `.bss` items. The fix is one record type for the table in every
source that touches it, and record emission for `.bss` in data_gen; a data-step change with its own proof.

What that fix involves (not done here):
- **The record.** Read together, the accessors describe one record of four pointers: `{Object* object; Entry* head;
  Entry* next; Entry* list;}`. 0x002670b0 links an entry into the list of entry `b` (its `head`, +4), 0x00267110
  unlinks it (`list->head` is the same +4 word), and 0x00527f40 is a sentinel entry of the same type, the fallback
  list. 0x00527f50 is a static object (its vftable 0x0042af2c), and 0x00527f58 points to it.
- **The sources.** Nine index the records: 0x00266e00, 0x00266eb0, 0x00266f00, 0x00266f20, 0x00266f40, 0x002670b0,
  0x00267280 (matches) and 0x00267110 (an equivalent, 73 inputs, incomplete). The other 46 read only the first word
  (the registry pointer).
- **data_gen.** `record_item()` gives up on a record view whose base is not 0. This table's records start at +8, after
  the pointer, so the generator needs a prefix before the records (the `pointers` evidence types it) and the `.bss`
  path. The 32-bit layout stays the XBE's (the size assertion checks it).

### Pointer-width fixes on the way (initializers 255-280, 253, and the hashers)

Static reach (unb3's `reach.py`; disassembly with `llvm-objdump -d`) showed what follows 216, so the batch also takes
the initializers after it whose fixes are names or signatures:

- **The hashers' name pointer (255-280, 24 sources).** `FUN_002672f0` declared `(int, int, int)`, `(unsigned, ...)`
  or `(u32, ...)`, with the name read from its data item through an `int` view. The declaration is now decls/address.h's
  (`unsigned __int64 FUN_002672f0(const char* s, int a, int b)`), the argument `(*(const char**)&DAT_x)` (the
  inventory types these items `const char*`), and the 8-byte result goes to its two 4-byte items as two stores (an
  8-byte store across two data items is wrong on 64-bit, where the items are separate variables: `--x64` reported it as
  a write past the item). `build/unb4/scripts/fixhash.py`, `normhash.py`, `splitstore.py`.
- **typeid names (5 sources).** Five initializers hash `typeid(T).name()`: the call is type_info::name (0x003469f5,
  the native CRT table's `hulk_ncrt_type_info_name`) on the type descriptor (`DAT_004c8040` ..., which the native link
  emits as 64-bit type_info objects). They declared it as `int` on invented objects (`gSource`, `gThing`, ...): now
  `const char* TypeInfo_3469f5::FUN_003469f5()` on `DAT_<descriptor>`.
- **253 (0x0035ee50).** `Item::init` is 0x0027af00 (`Item_35ee50::FUN_0027af00`), `entries` 0x004e37b8, `cleanup`
  0x003640f0.
- **0x0035f230** reads 0x004ca298 as the name pointer. The data inventory types that item `int` (`scalar`), but its
  value (0x0042777c) is a string's address: the native data holds the 32-bit number. A data_inventory fix (with
  0x004ca29c, typed the same way) is needed before this initializer can run.

### A gen_tree bug, found and left for a decision

gen_tree compares the shapes of a TU's C-linkage declarations so that two different C declarations of one name
don't share the TU (the second gets C++ linkage). A declaration's parsed signature keeps its closing `;`, so it never
has the same shape as the C definition of the same name and type. When that definition is a merged block (the same
namespace as the TU's shared declarations), the declaration is emitted `extern "C++"`: clang rejects the definition
("declaration of 'FUN_00363d90' has a different language linkage") and MSVC reports C2732, so build_tree wraps the
definition. This is why unb3 kept the atexit handlers' invented names: naming one by address makes its caller's
declaration collide with the handler's C definition.

The fix (`build/unb4/gen_tree-unb4.py`: the shared declarations take a merged C definition's shape with the `;`) is a
no-op on a tree generated with HEAD's build_tree state (0 lines differ). A fresh build_tree converges differently:
proof 63227 (this batch plus the fix, on the control's host) had 389 merge-mode changes against the control. 311 were C2732 wraps that
were gone, mostly the init TU's atexit handlers. The other 78 were the cascade: 44 merged -> wrapped ("code differs
from its standalone build", "lost its match in the tree", new conflicts) and some isolations. The proof itself passed:
strict link rc 0, Wine unbound 1,319, the x87 keep list identical, and the checkpoints identical at all 2,009 common
frames. The fix is left out of this batch because these mode changes are not removals of invented-name conflicts.
Taking it is a decision for the user.

**Taken (dec1, 2026-11-07, user-approved).** The fix is in `tools/gen_tree.py`. A fresh build on the control's host,
with and without it on the same sources (HEAD 3234e788e plus dec1's B2 batch, mac2, fresh state, full map, `--gfx`,
play3 to 60000): control 65100, proof 65216. Both strict-link rc 0 with 1,314 Wine-unbound names (identical lists),
the x87 keep list is identical, and the checkpoints are identical at all 2,016 common frames (to 60450). Trees made
from the two proofs' own build_tree states differ in **365 merge modes**:
- 312 C2732 wraps are gone (311 wrapped -> merged, 1 isolated -> merged): the C definitions whose callers' shared
  declarations had been forced to `extern "C++"` (equivalent/ 0x0026..., 0x0021..., 0x002d..., 0x0022...; matches/
  0x0036... the init TU's atexit handlers).
- 53 are the cascade of the fresh convergence: 45 merged -> wrapped (24 "code differs from its standalone build",
  7 "lost its match in the tree", 6 conflicts on a stub type: `physics::CollisionVolume` x3, `CollisionOBB`, `Stream`,
  `Result`, and 6 with no reason recorded), 4 other wrapped -> merged, 2 merged -> isolated, 2 isolated -> merged.
- The 64-bit front end over the 78 TUs holding the 365 sources: 0 errors before and after.
The port onto build2's faster gen_tree (feb1354fc) generates a byte-identical tree to the proven version (same
sources and state). Lists: `build/dec1/realmodes-a.txt` (local).

### Addresses written as integers

0x0035d720's `push 0x400488` was an integer literal in the source: the same bytes as the original, but no
relocation, so the 64-bit build passes a 32-bit address. Neither compare.py (it masks relocations, and the XBE has none
to compare) nor verify_relocs.py (it checks the relocations the object has) can see a missing one. A scan of the
sources' code for hexadecimal literals in the data range (`build/unb4/scripts/addrlit.py`, less FourCC codes) finds 40
more, almost all `__RTDynamicCast` calls (0x00344e74) that pass the source and target type descriptors as integers
(`FUN_00344e74(a, 0, 0x491ca8, 0x492108, 0)`): 0x00050680, 0x0006d590, 0x001110e0, 0x001fb140, ... (list in
`build/unb4/addrlit-all.txt`). They need `&DAT_<descriptor>`. A checker could flag an operand of our object that equals
an address of a data item and carries no relocation; that would tighten verify_relocs, not relax it.

(adr1) That check now exists: `address_as_integer`, in `verify_relocs.check` (a byte match: the original's
instruction at the same offset) and in equiv.py's level 2 (an address the original function references that our
object has only as a plain immediate). `tools/addr_literal.py` decides from the original instruction what is an address
(the XBE has no relocation table; rules in docs/equivalence.md round 28); `RELOC_OFF=addrlit` / `EQUIV_OFF=addrlit` turn
it off. The sweep over HEAD 77b9475d2 (`verify_relocs.py --addrlits`, 12 queue shards) found 44 matches/ and 1
equivalent/ source. 41 matches/ were real and are fixed: the 34 RTTI casts, 0x001a1880, 0x000dd8b0 (a table of index
pairs, spelled as its sibling 0x000dd8d0), 0x0014e220 (the HealthTrack vftable stored by number), 0x001922e0 (pi/180
by address: now the float literal), 0x00278060 (XPP's gamepad type), and 0x00321b70 / 0x00321c30, which stored D3D
render-state cache words through `*(int*)0x39de28`. The other 4 (0x0028f280, 0x00297150, 0x002c1480 and
equivalent/0x00291dc0: the sizes 0x11000, 0x13000, 0x120100 passed to the loader registry, which are also function
starts) were constants, and function starts are no longer taken as immediates. A Wine proof of the batch on the
control's host had no merge-mode changes and identical checkpoints.

### Batch and proof

| | control | batch (unb4) |
|---|---|---|
| sources | HEAD f6f05de96 | 37: 36 matches/, 1 equivalent/ (0x0008d480) |
| gates | - | 36 / 36 MATCH + verify_relocs ok (with name_address_mismatch); 0x0008d480 3,020 inputs equivalent (complete coverage), `--wine` 620 equivalent |
| `--x64` (HEAD -> batch) | - | 15 -> 35 equivalent of 37; none newly failing (the 2 failing are HEAD's: 0x00267280 layout, 0x0026d8f0 ptrtrunc) |
| 64-bit front end | the 4 TUs: 0 errors | 0 errors |
| merge modes (the proofs' own build_tree states) | - | 24, all wrapped -> merged: 22 batch sources (their conflicts were invented names or hasher declarations that now agree), and 0x00363800 / 0x00363d10, not in the batch, whose conflicts with batch sources' invented names (`Entry`, `items`) are gone |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400; both on one host) | 63216 | 63234 |
| strict link rc / Wine unbound | 0 / 1,321 | 0 / **1,319**. Gone: `gInput` and `gResult`, two invented names that 0x0035f170 and 0x0035f1b0 shared in the init TU's namespace for different addresses (ambiguous) |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,012 to 60,330 | identical at all 2,008 common frames (batch to 60,210) |
| arm64 macOS unbound / ld64 | 32,005 / rc 0 | **31,958** / rc 0 |
| x86-64 Linux unbound / lld | 31,996 / rc 0 | **31,949** / rc 0 |
| arm64 Android unbound / lld | 31,997 / rc 0 | **31,950** / rc 0 |
| macOS start-up | stops in 67 (`init@16`) | runs 0-215, stops in **216** (the registry table, layout) |
| static reach (stubs reachable from initializers by direct calls) | 98 | 76 |

### What is left

(216's table: fixed by reg1, "Start-up past the allocator registry" below; the next stop is the dl allocator.)

| initializers | what | class |
|---|---|---|
| **216** | the loader registry table 0x00527c58 (55 sources, data_gen `.bss` records) | layout |
| 216, after it | 0x0026cfa0 / 0x0026cf20 (the dl allocator): `MemoryDlAllocator_nv_26cfa0::Do`, `lookup`, `run` | invented names |
| 2 | 0x00247610 `Tmp_247610::init` / `cleanup` | invented member names (unb3's list) |
| 284, 290, 313-317, 329, 332, 340-346, 354-375 (about 25) | a derived type's constructor calls its base constructor (om::Type 0x00243310 / 0x0025e6c0, audio::SeqEventType 0x002605e0, ...) of a stub class, with invented names for the name temporary (`Temp::Init` = 0x0023fc40, `~Temp` = 0x00240060) and the hasher (`lookup`, `GetId`, `MakeId`). Recipe: a class named by the constructor's address (`struct FUN_002605e0`, the "class named fun" rule of native_unbound.name_address, 89 sources use it) for the base and for the temporary (`FUN_00240060`, whose destructor is 0x00240060), the hasher by address. 0x00243310's own definition takes the two key pointers as `int` (B, definition side). The derived classes' own vftables (verify_relocs' `vftable_of_other_class`) are a further native gap | D6 + B |
| 308-312 | `MetaType::FUN_0025fa00` stores the name pointer in an `int` key and lays out the tree node with 32-bit offsets; 0x0025f170 (Register, an incomplete equivalent) reads the same node with pointers | layout |
| 331, 333, 335, 338, 383 | `FUN_002672f0` declared with a `hulk_intptr` third parameter: the reference's IR signature (an `i64` argument) is not the definition's (`i32`), so native_unbound's plan does not bind it | signature (decls/address.h's `int`) |
| 348 | `FUN_002673a0` | signature |
| 456, 457 | `Obj::FUN_00337d20` | invented class |

The native numbers come from each proof's own clang-probe snapshot and binding map (the lineage's
`build/clang-probe/snap` and `build/native/bindings.json`), compiled as queue jobs and linked locally
(`build/unb4/scripts/natproof.sh`). The Linux and Android figures are a2s2's key (`unbound (undefined less the native
CRT and XDK tables' rows)`); `tools/native_unbound.py classify` gives the same macOS totals. Every link has 0 CRT
binding problems. tests/native_host all pass: crt_bind, xdk_bind and shim (3 targets each), replay_native, va_tree
(macOS and x64), rtti, entry, native_unbound_test 4 / 4.

## Start-up past the allocator registry (reg1, 2026-11-05)

unb4 stopped in initializer 216 (0x0035e6b0) on the table at 0x00527c58. The macOS start-up now gets through the
allocator registry and the malloc allocator of 216 and stops in the same initializer on the next layout: the dl
allocator (`MemoryDlAllocator`).

### The table was two variables

0x00527c58 was carved as one 744-byte item because sources wrote `(char*)&DAT_00527c58 + 8` for the slots; the code
says otherwise. 0x00527c58 is the content loader registry pointer (46 sources read it; +4 is unused), and the
"records from +8" are the **memory allocator registry** at 0x00527c60 (the code addresses 0x00527c60 directly): 46
slots, and a 47th of the same record at 0x00527f40, the root of a tree of allocators, which the inventory had split
into four 4-byte items because 0x00267280 stores its words by address. Read together, the accessors give one record,
`MemoryHeapSlot {allocator; child; next; parent;}`: 0x002670b0 links an allocator in as the first child of a slot (of
the root for 45 or a slot without a parent), 0x00267110 unlinks it, 0x00266f50 / 0x00266f90 walk `{item, child,
next}` from the root to find the allocator that owns an address, 0x00267280 points every slot at the static malloc
allocator 0x00527f50 (vftable 0x0042af2c).

- **Inventory** (config/data.json): 0x00527c58 744 -> 8 bytes; 0x00527c60 a new 736-byte `.bss` item (owner
  unknown/unk_266950.cpp, shared by 3 objects, as data_inventory's link-order rule places it); 0x00527f40 4 -> 16
  bytes (0x00527f44 / 48 / 4c become its interior). These are the items data_inventory itself carves once the sources
  use `DAT_00527c60[i]` and the root's fields (its source-offset merge); the coverage counts are adjusted (bss items
  2,500, `refs` 10,425, `shared` 2,038).
- **One record type**: `include/decls/data/records.h` (hand-written) defines `MemoryHeapSlot` and declares
  `DAT_00527c60[46]` and `DAT_00527f40`; data_gen defines the items with that declaration (docs/data.md "Typed
  records"). On 64-bit the slot is 32 bytes, so the table is 1,472 bytes; the 32-bit size is the XBE's (asserted).
- **The sources** (all byte-matched, verify_relocs ok): 0x00266e00, 0x00266eb0, 0x00266f00, 0x00266f20, 0x00266f40,
  0x002670b0, 0x00267280, 0x00267070, 0x00267090 and the equivalent 0x00267110 (3,009 inputs equivalent, `--wine`
  73 equivalent; 7 / 8 edges as before). Pointer-width fixes on the way: the allocate calls return `void*` (they were
  `int`: the allocation truncated), 0x00266f00 / 0x00266f20 pass the freed pointer as `void*`, 0x00266f40 returns
  the allocator pointer (it returned `int`), 0x00267280 loops `46 * sizeof(MemoryHeapSlot)` (it stepped 16 bytes to
  0x2e0), 0x00266e00's invented `gCallback_266e00` is 0x00527f64 (as 0x00266eb0 names it).

### The malloc allocator (0x00527f50)

Slot 0's allocator is the static `core::MemoryAllocatorMalloc`; 216's first allocation (`FUN_00266e00(0, 0x20800)`)
calls its slot 3.

- 0x00267210 (slot 3, allocate) was a propagated `int __stdcall FUN_00267210(int)`: on 64-bit the vtable call passes
  `this` first, so it allocated `this` bytes, and returned the pointer as `int`. Now a member returning `void*`.
- 0x00267230 (slot 6, aligned allocate) returned `void` (the pointer only survived in eax on x86): returns it.
- 0x00270570 / 0x002705b0 (aligned malloc / free) kept the block in a 4-byte word below the aligned address: now a
  pointer-sized word (`sizeof(void*)`; the 32-bit code is the same).
- 0x00267220 / 0x00267250 (slots 4 and 7, free) called an invented `thunk`: now `thunk_FUN_003479bc` (0x00270560, the
  thunk to free; it has no tree definition, but the native CRT table binds the name by the address in it: reg2) and
  `FUN_002705b0`.
- 0x0026d8f0 (the thread list append; unb4's survey crash) links `{next, previous}` as pointers. Its callers'
  thread objects keep 8 bytes for the two links (`char reserved[8]`), a layout still to fix.

### Where it stops now

Normal run: `missing ?Do@MemoryDlAllocator_nv_26cfa0@...` from `FUN_0026cfa0+0x58` in 216: 0x0008d480 creates the
"Temporary Heap" (and 0x0008d3a0 fifteen more heaps) with the dl allocator, whose constructor 0x0026ce90 0x0026cfa0
calls under an invented name. Naming it is not enough: the native link binds a name by address only when the
reference's IR signature equals the definition's, and the definition (`MemoryDlAllocator(unsigned char, int base,
int count, int unused)`) takes the heap's base pointer and name as `int`. The class keeps `start` / `end` /
`current` as `int` and a 0x474-byte state block that dlmalloc (0x0026c040 and the family, about 22 sources,
`gen/core.h`'s `core::MemoryDlAllocator`) uses with 32-bit chunk constants (8-byte headers, 16-byte minimum chunks
with two pointers in them). That is the next layout job: the dl allocator family on 64-bit.

Survey run (`HULK_NATIVE_MISSING=continue`): the skipped constructor returns 0, and 0x002670b0 crashes installing it.

### Method

As unb4, with unb4's final proof as the base (build_tree state and report from its clang-probe snapshot, its binding
map), the data TUs from this change (`HULK_DATA_DIR`), and the tree report's symbols of the renamed definitions patched
for the iteration links (`build/reg1/scripts/`). Merge modes (that state): one change, 0x00267230 wrapped -> merged
(its conflict on the invented `MemoryAllocatorMalloc` is gone). 64-bit front end of the 5 TUs: 0 errors.
`--x64` HEAD -> batch, 17 sources: the same statuses (7 equivalent, 4 unsupported, 6 failing: 0x00266f40, 0x002670b0,
0x00267110, 0x00267280 on the indexed table's 64-bit stride, which the harness does not map; 0x00270570's header
word, 8 bytes by design; 0x0026d8f0's declared `unsigned int*`).

### Batch and proof

| | control | batch (reg1) |
|---|---|---|
| sources | HEAD 77b9475d2 | 17 (16 matches/, 1 equivalent/: 0x00267110) + records.h, the 2 regenerated data headers, config/data.json, tools/data_gen.py |
| gates | - | 16 / 16 MATCH + verify_relocs ok; 0x00267110 3,009 inputs equivalent, `--wine` 73 equivalent |
| data_gen (MSVC 7.1) | 18,832 / 18,832 items | 18,830 / 18,830 items verified (two items fewer: 0x00527c58's split adds one, the root's merge removes three), 1,078 TUs |
| merge modes (the proofs' own build_tree states) | - | 1: 0x00267230 wrapped -> merged |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400; both on mac2) | 63381 | 63414 |
| strict link rc / Wine unbound | 0 / 1,319 | 0 / **1,318** (gone: the invented `thunk` that 0x00267220 and 0x00267250 shared for two addresses) |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,013 to 60,360 | identical at all 2,005 common frames (batch to 60,120) |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (proof 64998's own snapshot and map) | 31,958 / 31,949 / 31,950 (unb4) | 31,957 / 31,948 / 31,949, all rc 0 |
| macOS start-up | 216: the registry table | 216: the dl allocator's constructor (`FUN_0026cfa0+0x58`) |

Both proofs build their data TUs from a private `HULK_DATA_DIR` (`--data-src`): the control from HEAD's inventory
(identical to the shared build/data/src), the batch from this one.

## Definition names by address (dec1, 2026-11-05)

unb3's sweep checked the names a source *references*; this one checks the name a source *defines*. A propagated
source ("Same code shape as 0x00025410 (propagated; names are from that function)") kept the definition name of the
function it was copied from, so 91 sources defined `FUN_00025410` (an empty function), 9 `FUN_00086320`, and so on.
In the tree each such block was either wrapped ("same definition as 0x... in this TU") or bound under a name that
belongs to another address.

**Which sources.** A definition scan (`FUN_<x>(...) {` with x not the file's address) finds 163 sources. compare.py's
matching symbol says which definition is the function itself:
- 128 matches/ sources: the matched symbol is the foreign `FUN_<x>`. Renamed to `FUN_<own address>` (one
  occurrence each; comments untouched). 3 of them are skipped: 0x00267050, 0x002671a0 and 0x002671b0 sit in the
  allocator registry's range that reg1 is changing. **125 renamed.**
- 7 matches/ and 5 equivalent/ sources define their own `FUN_<own>` plus a helper body named for the callee it is
  (0x00234cc0, 0x00234960, ...): correct, left.
- 4 matches/ (0x001312d0, 0x0028b9c0, 0x0035d7d0, 0x0035ead0) define themselves under a non-FUN_ name (`target`,
  a constructor, `Init`, `RegF`), and the FUN_ hits are callee helpers: left.
- The other equivalent/ hits were base-class constructor calls in initializer lists (`: FUN_000e9240(arg)`), not
  definitions.

**Gates.** All 125: compare.py MATCH and verify_relocs ok. MSVC's code is unchanged (only the symbol). A tree made
with one build_tree state (63234's) for HEAD and for HEAD + this batch: 37 merge-mode changes, all wrapped ->
merged and all batch sources (the "same definition as ..." wraps are gone); the 64-bit front end over the 76 TUs
holding them: 0 errors, as HEAD.

**The replay pin 0x000964d0** (user-approved one-time edit): its `DAT_004dd6e4` became `(*(int*)&DAT_004e5acc)`, the
seq-rng pointer the code reads. Byte-identical, verify_relocs ok (was `name_address_mismatch`). Nothing else changed,
so it still returns the pointer as `int`: `--x64` now fails `ptrtrunc` (HEAD's version read a different item and
passed); a `hulk_intptr` return would fix it and needs the pin's owner.

**Wine proof** (B, C and D together, mac2, fresh state and full map, `--gfx`, play3 to 60000): control 63437
(77b9475d2) and proof 63958 both strict-link rc 0 with 1,319 Wine-unbound names (identical lists), the x87 keep list
is identical, and the checkpoints are identical at all 2,002 common frames (to 60030). Trees from the two proofs'
own build_tree states: the same 37 wrapped -> merged changes, nothing else.

## Start-up past 216: the dl allocator, the heap set and the fiber scheduler (reg2, 2026-11-05)

reg1 stopped in initializer 216 on the dl allocator's constructor. The macOS start-up now runs initializers 0-259 and
stops in **260** (0x0035efb0) on a data item that holds a string's address as an integer.

### The dl allocator, 64-bit clean in source

`core::MemoryDlAllocator` (0x0026b910-0x0026cfa0, 28 functions) is the game's dlmalloc-style heap: the object (0x4a4
bytes on 32-bit) has the arena (start, end, size, break at +0x0c..+0x18), a 0x474-byte heap state at +0x1c, and the
statistics. The family is now one code path for both widths:

- **One record type.** `include/decls/data/records.h` defines `DlHeapChunk` (the chunk header: two pointer-sized
  words, then the bin links) and `DlHeapState` (285 pointer-sized words: the fast-bin limit and flags, 10 fast bins,
  top, last remainder, 256 bin links, a 4-word bin map that uses 32 bits per word, and 12 parameters and counters).
  On 32-bit that is the XBE's layout (8-byte headers, 16-byte minimum chunks, 8-byte alignment, 0x474 bytes); on 64-bit
  it scales (16-byte headers and alignment, 32-byte minimum chunks, 2,280 bytes). The chunk constants are
  `DlHeapChunk::kWord`, `kHeader`, `kAlign`, `kAlignMask`, `kMinSize`, all from `sizeof(hulk_uintptr)`; the
  request rounding (`n + kWord + kAlignMask`, at least `kMinSize`), the maximum request (`-2 * kMinSize`), the bin step
  (two words), the fence words sysmalloc leaves at the old top (`kWord | 1`) follow from them. The bin indices
  (`size >> 3` below 0x200, the large-bin shifts) and the fast-bin index stay as they are: they are byte counts, not
  layout. The game sets no fast-bin size (the limit is 8, below the minimum chunk), so the fast bins stay empty.
- **The heap globals.** The methods point the heap functions at an allocator through 0x0052839c (the state), 0x005283a0
  (arena start), 0x005283a4 (size), 0x005283a8 (arena end) and 0x005283ac (the address of the break word). 0x005283a0
  and 0x005283a8 hold addresses: records.h types them `hulk_uintptr` (typed `.bss` items, as reg1's).
- **The object.** include/gen/core.h's `core::MemoryDlAllocator` gets the break as `hulk_intptr f_18`
  (evidence-rn.json `ptr_fields`) and the state as `hulk_uintptr f_1c[0x11d]` (gen_headers.py `CURATED_FIELDS`);
  on 32-bit the class is unchanged. The sources that keep their own view of the object use the same fields.
- **The constructors** 0x0026ce90 (memory the caller owns: 0x0026cfa0, 0x0026cf60) and 0x0026ca80 (an arena from
  another heap: 0x0026cf20) are members named by their address with the vftable stores spelled out
  (`DAT_0042b36c` / `DAT_0042b364`, the labels the native link gives the vftables), so the callers' references bind
  by address and the object gets the game's vftables; the callers allocate `sizeof(core::MemoryDlAllocator)` (0x4a4 on
  32-bit) and take the arena as `void*` and the name as `const char*`. The destructor body 0x0026cc00, slot 11
  (0x0026cbc0, was a propagated fastcall `target`), slot 1 (0x0026cc40, the release) and slot 10 are named and laid out
  on the header.

The alternative, a native-only hook that sends these heaps to the host's malloc, was not needed: the bin arithmetic is
width-independent once the header words are pointer-sized.

### The heap set, the threads, the content loader's fiber

With the allocator constructed, 216 stopped on three more `.bss` objects that the inventory had carved into 4-byte
items or kept at their 32-bit size (each now a typed record in records.h; config/data.json changed to match):

| item | record | was | users |
|---|---|---|---|
| 0x004dd780 (96 B) | `HeapSet`: the size, one allocator per heap id (19, the heap table 0x00400520's rows), the Temporary Heap's arena | `int` + a 92-byte table | 0x0008d480 (builds it), 0x0008d3a0, 0x0035d090, 0x0008ceb0, the five first-allocation entry points 0x0008d660 / d690 / d6d0 / d710 / d750 (invented `init`, `run`, `delay`, `DoThing`... now by address; 0x0008d710 / 0x0008d750 took the size and heap id in each other's widths) |
| 0x0052a130 (76 B) | `CoreThread`: the thread list links, the thread's own `CoreFiber`, the fiber list, the current fiber, id, priority, handle | 16 B + three interior items | 0x0026d990 (the main thread becomes a fiber thread), 0x0026da20, 0x0026da80, 0x0026dad0, 0x0026db70, 0x0026dbb0, 0x0026dbf0 (returned the current fiber as `int`), 0x0026dc00, 0x0026dc20, 0x0026dc50, 0x0026dd10, 0x0026dd70, 0x0026d7a0 |
| 0x00527c28 (36 B) | `CoreFiber`: the content loader's fiber | the tail of the 40,460-byte item 0x0051de40 | 0x00264d20 (the loader's yield: `GetId`, `Use`, `Conv` were 0x0026dbf0, 0x0026dc00, 0x00266da0), 0x002656b0, 0x00265bf0, 0x00265c40; 0x00527c4c (the game's fiber) and 0x00527c50 / 0x00527c54 (each side's heap) hold pointers: `hulk_uintptr` |

The fiber's argument is pointer-sized (the content loader passes its object). The main thread's handle is -2, the
current-thread pseudo handle: the host layer took it for an object (`hulk_host_SetThreadPriority` crashed reading it);
`as()` in src/platform/sdl/host/win32_posix.cpp now rejects the pseudo handles.

Merged definitions of C functions whose TU-mates declare them `extern "C"` meet gen_tree's linkage bug (unb4, "A
gen_tree bug"): with the invented names gone, 0x0026d990, 0x0026dc50 and the others now merge, and their declarations of
0x0026d8f0 / 0x0026d940 / 0x0026d990 / 0x0026db70 would get C++ linkage. Those calls use class-scope declarations
(`ThreadList_26d990::FUN_0026d8f0`), bound by the address in the name like any other.

### On the way: 229 and the hasher callers

- 0x0027afb0 (a name's hash key, 229's callee) took the name as `hulk_intptr` and passed it on as `int`: now
  `const char*` with decls/address.h's 0x002672f0. 0x00023d30 and 0x00106230 still pass it an `int` (not on the path).
- unb4's 331, 333, 335, 338, 383: 0x0035fe60, 0x0035ff30, 0x00360000, 0x003600f0, 0x003611d0 declared 0x002672f0 with a
  `hulk_intptr` third parameter (the IR signature the native link compares): now decls/address.h's.
- reg1's thunk 0x00270560 (`thunk_FUN_003479bc`) was not a gap: the native CRT table binds the name by the address in it
  (0x003479bc, free) on all three targets, and the Wine link binds it too.

### Where it stops now

`crash ... FUN_002672f0+0x34 phase=init 260 0x0035efb0`: 0x0035efb0 hashes the name `*(const char**)&DAT_004ca248`, an
item the inventory has as `scalar int` (source type `const char*`) that holds 0x00427834, a string's address, so the
native data has the number. The same class as unb4's 0x004ca298 / 0x004ca29c (the data inventory's pointer evidence,
dec1's change): 0x0049ed3c, 0x004a06a4, 0x004c5cf8, 0x004ca248, 0x004ca254, 0x004ca298, 0x004ca29c. Changing their
kind in data.json alone does not make them pointers (data_gen takes the pointer words from the inventory's evidence).

Next, seen statically:
- 284, 290, 313-375: the derived om types' constructors call their base constructors (0x00243310, 0x0025e6c0, ...)
  under invented names, and those definitions take the two key references as `int` (unb4's recipe: classes named by
  the constructor's address).
- 308-312: `om::MetaType` (0x0025fa00) takes its name as `int`, lays out its node with 32-bit offsets, and registers in
  a red-black tree whose root, sentinel and count (0x004e79b8-0x004e79cc) are six 4-byte items; 0x0025f170 (insert) reads
  the node through pointers.
- Static objects of classes with pointers that the inventory keeps as raw `.bss` byte arrays of their 32-bit size (the
  om type objects at 0x004e6394, 0x004e63c8, 0x004e63fc, ..., 52-108 bytes) overflow into their neighbours on 64-bit.
  A typed record for each is one way; a general one would be data_gen giving untyped `.bss` arrays headroom on the
  64-bit builds (twice the size: 32-bit unchanged). A data-step decision.

### Method, batch and proof

As reg1 (scripts in build/reg2/scripts/), with reg1's proof as the base (its build_tree state, report and binding map),
the data TUs from this change (`HULK_DATA_DIR`), and the iteration reports' symbols of the changed definitions taken
from the tree TUs compiled with MSVC (`treesym_patch.py`).

| | control | batch (reg2) |
|---|---|---|
| sources | HEAD d05b666ea | 54 (32 matches/, 22 equivalent/) + records.h, 5 regenerated data headers, include/gen/core.h, evidence-rn.json, gen_headers.py, config/data.json, src/platform/sdl/host/win32_posix.cpp |
| gates | - | 32 / 32 matches MATCH + verify_relocs ok (HEAD's verify_relocs with address_as_integer); 22 equivalents equivalent at 3,000 inputs (complete coverage except 0x0026be70 30/34, 0x0026c040 93/94, 0x0026c6a0 25/26, as before) and `--wine` equivalent |
| `--x64` (HEAD -> batch, HEAD's tools, 60 sources) | - | 39 equivalent -> equivalent, 8 fail -> fail, 2 unsupported; 5 better (0x0026b970 inconclusive, 0x0026cbb0, 0x0026cc40, 0x0026da20, 0x0026d7a0 fail -> equivalent); 6 equivalent -> fail by design: the 64-bit object is the 64-bit layout (0x0026c6a0 / 0x0026c840 request sizes from the 16-byte alignment, 0x0026cd90 / 0x0026ce10 / 0x0026ce90 pointer-sized arena words, 0x0026cfa0 `sizeof` 2,360) |
| merge modes (the proofs' own build_tree states) | - | 13, all wrapped -> merged: 12 batch sources (their conflicts were invented names or local records) and 0x0026d940 (not in the batch: its `Node` conflict is gone); 64-bit front end 0 errors |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400; both on mac2) | 64085 | 64041 |
| strict link rc / Wine unbound | 0 / 1,318 | 0 / **1,314** |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,006 to 60,150 | identical at all 2,006 common frames (batch to 60,420) |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (proof 64998's own snapshot and map) | 31,957 / 31,948 / 31,949 (reg1) | **31,928 / 31,919 / 31,920**, all rc 0 |
| macOS start-up | 216: the dl allocator's constructor | runs 0-259, stops in **260** (0x0035efb0, `DAT_004ca248`) |

Both proofs build their data TUs from a private `HULK_DATA_DIR` (`--data-src`). The shared build/data/src was stale
(2026-10-26, before reg1's inventory change: a 4-byte `DAT_00527f40` that no longer matched config/data.json, so a
fresh-HEAD Wine link of it failed on `_DAT_00527f40`); it is now regenerated from HEAD 50dd6fb59.

## Start-up past 260: the om type constructors and the type trees (reg3, 2026-11-06)

reg2 stopped in initializer 260 on `DAT_004ca248`, a name pointer the inventory typed `int` (dec1's change, taken here
only as a private data tweak for the survey runs). Past it, the macOS start-up now runs **every initializer** (0-465;
the normal run prints `initializers done`), enters the game's main and stops in **0x0026f070**, the platform set-up
main calls first.

### The stops

Each iteration as reg2 (scripts `build/reg3/scripts/`), with reg2's proof as the base and the private data step
(`dgen.sh`: HEAD's inventory plus this change, plus dec1's five pointer words for the survey only).

| initializers | stop | class | fix |
|---|---|---|---|
| 284-317 | the om type constructors: a derived type calls its base constructor under an invented name (`EntityType_242010`, `Base`, `MetaEntityType_24d7d0`, `ListenerEffectGcBase`, ...), the hasher as `lookup` / `findThing` / `getid`; om::EntityType's constructor (0x00243310) and om::MetaEntityType's (0x0025e6c0) took the two type keys as `int` | invented names (D6) + B | the bases are classes named by their constructor's address (`class FUN_00243310`, `FUN_0025e6c0`, `FUN_002584d0` for om::Type), the hasher decls/address.h's; 0x00243310 / 0x0025e6c0 take the keys by address (`const unsigned __int64*`, the callers' references: the same IR), and the leaf types pass `&(const U64&)hash` |
| (all) | the native link never bound a constructor or destructor of a class named by address (`??0FUN_00243310@...`: "special member of a class named by address"), so unb4's recipe could not work | link | `native_unbound.plan_link` binds them like a `FUN_` name, under the same checks (the Wine binding map's address, the IR signature): a destructor of a class named by its constructor is bound by the Wine link elsewhere, and the map vetoes it. tests/native_host/native_unbound_test.py has the case. 142 such names were left unbound in the first iteration's link |
| 308-312 | `om::MetaType` (0x0025fa00) stored its name in an `int` key and laid its tree out with 32-bit offsets; the tree of meta types (0x004e79b8) was six 4-byte items; the five static meta types were raw `.bss` arrays (two inside one 108-byte item and one inside 0x004e635c) | layout | records.h: `OmTreeNode`, `OmTree` (root, sentinel, count) and `OmMetaType` (vftable, its node, a tree of its own, the name, flags); `DAT_004e79b8` is one 24-byte `OmTree`, the meta types `DAT_004e6360` / `6394` / `63c8` / `63fc` / `6430` are `OmMetaType` (0x004e635c 56 -> 4 bytes, 0x004e63fc 108 -> 52 + `DAT_004e6430` + the unreferenced word 0x004e6464). 0x0025fa00 / 0x0025fa80 / 0x0025fc30 / 0x0025f170 (insert) and the initializers, accessors and exit handlers by the records |
| 326-337 | the sequence event types (audio::SeqEventType, 0x002605e0): the same invented bases and name temporaries (`Temp::Init` = 0x0023fc40, `~Temp` = 0x00240060); 0x0023fc40's option was `hulk_intptr` (owner_classes reconciled it for one caller's pointer), so the 67 `int` callers could not bind; 0x00240170 called `Helper` (0x00240090); 0x0035ff90 read a constructor's result as `int` | D6 + B | the temporary is `class FUN_00240060` with `FUN_0023fc40`, the base `FUN_002605e0`; 0x0023fc40 takes `int` (include/gen/evidence-owners.json, owners.h regenerated); 0x00240170 calls `FUN_00240090` |
| 329 | the tree of sequence event types: 0x002605e0 put the node after om::Type's 0x44 bytes (0x50 on 64-bit), 0x002601d0 / 0x002603e0 / 0x0025fca0 / 0x00260680 / 0x00260950 used 0x48 / 0x58; the tree (0x004e7a18, 20 bytes) and its count (the first word of 0x004e7a2c) were separate items | layout | records.h: `OmString` and `SeqEventTypeHead` (vftable, om::Type's bytes, the node, the name); `DAT_004e7a18` is an `OmTree`, 0x004e7a2c's two om::Type objects are `DAT_004e7a30` / `DAT_004e7a78`. The users of the tree go by the record (`entry_of`), the three C functions of the TU that merged sources call are declared at class scope (gen_tree's linkage bug, reg2) |
| 340-375, 390 | the other sequence event types (13 constructors), 0x00256c20 (`EntityType_256c20`), 0x003604b0 (0x002673a0 returns an `int`), 0x00361510 (`AtExit`) | D6 + B | as above |
| 456, 457 | 0x00337d20 took its buffer as `int` | B | `void*`, the buffer pointers `char*` |
| main | `hulk_game_main` was a reporting stub on the native links | link | native_mac / native_elf: a thunk to the tree's definition at 0x0008ee30 (wine_host.MAIN_ADDR), as the Wine link aliases it |
| **main, 0x0026f070** | `InitPlatform` (invented) and `XAPILIB::XInitDevices` (an XDK call in an invented namespace, not the XDK table's name) | invented names | next |

Also: 0x00023d30 and 0x00106230 pass the name to 0x0027afb0 as `const char*` (reg2's leftovers; 0x00106230's callers
0x00175060, 0x00106440 and 0x001df400 still declare an `int` key).

**Survey run** (`HULK_NATIVE_MISSING=continue`): main goes on to `thunk_FUN_002709b0` / `thunk_FUN_00270f10` (Ghidra
thunk names carry no address), `Obj_265b70::Init`, and crashes in 0x0008fca0 on a skipped `thunk_FUN_002710d0` (a file
open). The exit handlers (`atexit`) are mostly invented names (`f`, `Run`, `Cleanup`, `wrapper`) and only run at exit.

### Static objects in .bss

The om type objects (about 60 initializers construct one: om::Type 72 bytes, the effect and sequence event types
104-280) are `.bss` byte arrays of their 32-bit size, several carved into one item (`(char*)&DAT_004e5cf8 + 112`). On
64-bit each has a pointer-sized vftable and tree links, so it is larger and the next object's constructor writes over
its tail. The start-up gets through all initializers without more room (no constructor reads a neighbour's tail before
main), but the objects are corrupt. Typed records were given here only where the start-up needed them (the meta types
and the sequence event tree).

The general fallback, measured (not implemented: a data-step policy change): `.bss` items of 8 bytes or more that code
takes the address of (`mov` / `push` / `lea` of the address: static objects and buffers) or that config/data-ptrs.json
has pointer evidence for, and that records.h does not type: **390 items, 502,838 bytes** of 604,404 `.bss` bytes; 379
of them are 4 KB or less (52,158 bytes). Defining those twice as large on the 64-bit builds costs about 0.5 MB and stops
the overflow; it does not fix objects packed into one item, whose 64-bit offsets are still the 32-bit ones. A private
run with every untyped `.bss` array of 8+ bytes doubled (`build/reg3/scripts/headroom.py`, a patch of data_gen's
definitions only, headers unchanged) ran every initializer in survey mode, as the run without it did.

### Method, batch and proof

As reg2, with reg2's proof as the base (its build_tree state, report and binding map) and the iteration reports'
symbols of the changed definitions from the tree TUs compiled with MSVC. Iterations x0-x4 (`build/reg3/`): x0 HEAD (260
passes with dec1's words, stops in 284), x1 the om constructors and meta types (stops in 329), x2-x3 the sequence event
tree and types, x4 everything without the private `.bss` headroom (all initializers, then main).

| | control | batch (reg3) |
|---|---|---|
| sources | HEAD a42c96d86 | 62 (54 matches/, 8 equivalent/) + records.h, 3 regenerated data headers, config/data.json, include/gen/evidence-owners.json + owners.h, tools/native_unbound.py (+ test), tools/native_mac.py, tools/native_elf.py |
| gates | - | 54 / 54 MATCH + verify_relocs ok (address_as_integer on); 8 equivalents equivalent at 3,000 inputs and `--wine` (0x0023fc40 2,999, 0x0024df00 2,918, 0x0025f170 822 (54/56 edges, as before incomplete), 0x002601d0 3,126 (now complete), 0x002603e0 2,947, 0x002605e0 2,995, 0x00261d10 3,015, 0x00251170 2,971) |
| `--x64` (HEAD -> batch, 124 sources: the batch and the gen classes' users) | - | 81 equivalent -> equivalent, 23 unsupported, 12 fail -> fail; 7 better (0x00242010, 0x0024d7d0 unsupported -> equivalent; 0x0024d8e0, 0x0024d9e0, 0x0024dae0, 0x0025fa00, 0x003604b0 fail -> equivalent); 1 equivalent -> fail by design: 0x00260950 releases the name at the record's 64-bit offset (0x70; HEAD's view 0x5c) |
| merge modes (one build_tree state, HEAD vs batch) | - | 4, all wrapped -> merged: 0x0025f170, 0x002601d0, 0x002603e0 (their `Node` conflicts are gone), 0x003604b0 (its `void*` 0x002673a0); 64-bit front end of the 33 TUs: 0 errors. The proofs' own build_tree states: the same wrap / isolate sets |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400; both on mac2) | 64239 | 64283 |
| strict link rc / Wine unbound | 0 / 1,314 | 0 / 1,314 (identical lists) |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,006 to 60,150 | `ckpt_gate.py`: ok at all 2,002 common frames (to 60,030; the known transients only), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (proof 64998's own snapshot and map) | 31,928 / 31,919 / 31,920 (reg2) | **31,741 / 31,732 / 31,733**, all rc 0 |
| macOS start-up | 260 (`DAT_004ca248`) | 260 until dec1's pointer words land; with them (x4): every initializer, then main to 0x0026f070 |

The proof's inventory also carried dec1's six `kind: pointer` lines (they were in the working copy it was taken
from); the committed inventory is HEAD's plus this change only. data_gen output from the two differs in those six
items' declarations only (`unsigned int X[1]` / `int X`, the same bytes).

## The static om types as records, and main's platform set-up (reg4, 2026-11-06)

reg3 ran every initializer but left the static om type objects as raw 32-bit-sized `.bss` arrays (several packed into
one item), and main stopped in its platform set-up. Both are done here (the user's decision of 2026-11-06: typed
records per object, no general `.bss` headroom).

### om::Type as one record

om::Type (0x002584d0) is 0x48 bytes: the vftable, a word nobody reads, its node in the red-black tree of types by key
(0x004cd1a8: om::Type::vfunc_0 0x002588d0 inserts with 0x00258530, vfunc_1 0x002588f0 removes with 0x00258730,
0x00258950 finds with 0x00258870), 16 unreferenced bytes, the data kind's key (+0x28), the type's own key (+0x30, the
tree's key), an instance's size and alignment (+0x38 / +0x3c, which the om allocator's slot 0x002474c0 allocates), and
8 unreferenced bytes. The sources disagreed: the tree functions found the key at node+0x28 (`char pad[0x18]` after the
links) and the type at node-8, the constructor wrote ints after `int pad[9]`, the sequence event types put their node
after `char data[0x44]`, om::EntityType's own word after `char pad[0x64]`, and the stack temporaries were `char[0x40]`
to `char[0x48]`.

- records.h: `OmKey {lo, hi}`, `OmTypeBody` (node .. reserved words), `OmType {vftable; reserved04; body}` (72),
  `OmEntityType {type; reserved48[8]; flags}` and `SeqEventTypeHead {type; node; name}` rebased on it. The keys are
  word pairs: with an `__int64` member MSVC 7.1 pads the vftable pointer's slot to 8 (0x002584d0's body moved to
  +0x10). The 104- and 112-byte objects are `__declspec(align(8))` (their items keep the 4 bytes after the class).
- The classes that derive from om::Type spell `virtual ...; unsigned int reserved04; OmTypeBody body;`, so they have
  the record's layout on both builds (0x002584d0, 0x00243310, 0x002605e0, 0x0024df00, 0x0024e4c0, 0x00261120); the tree
  functions go by the record (`entry_of` / `KeyOf` from the node's offset), the temporaries are `sizeof(OmType)`.

### The static objects

88 objects (58 `OmType`, 8 `OmEntityType`, 22 `SeqEventTypeHead`) in what were 64 items (initializers 284-396 construct them, the exit handlers 0x00364150-0x00364760 destroy them):
`extern "C" OmType DAT_x[1];` (an array of one: sources pass `DAT_x` as a pointer). 25 items held several objects
(`(char*)&DAT_004e5cf8 + 112`): one item per object now, the three with an id word first (0x002673a0's result, 4
bytes of padding, then the sequence event type), 0x004e7808's second type takes 0x004e7888 (its size and alignment
words, read by 0x0025c0d0 / 0x0025c190) as its interior, and 0x004e7be0's tail (the stream buffers) is
`DAT_004e7c28`. 99 sources name the parts (objs.py), 21 getters that declared a part's name themselves
(`extern "C" int DAT_004e5d68;`) use the record, 0x00245720 the key field. The inventory: 30 more `.bss` items.

data_gen: a generated header that leaves items to records.h now includes records.h, so a source naming them needs
nothing else (docs/data.md "Typed records").

### Main

| stop | what | fix |
|---|---|---|
| 0x0026f070 | `InitPlatform` (invented, 0x002705f0), `XAPILIB::XInitDevices` (the thunk 0x003eba7c to the XDK row 0x003eac33) | `FUN_002705f0` by its definition, `thunk_FUN_003eac33` (the native XDK table binds the name by the row address in it); 0x0026f020 the same. The static core::Platform's vftable is still stored as the invented `platformObject` (a placement-constructed local `core::Platform` was tried: the TU wraps it, and its clang vftable is a stub in the Wine build, one more Wine-unbound name) |
| main's thunk calls | `thunk_FUN_002709b0` / `thunk_FUN_00270f10` reach `jmp` thunks (0x00269680 / 0x00269780); the native link never bound `thunk_FUN_x` | `native_unbound.plan_link`: `thunk_FUN_x` binds to x's definition when the Wine binding map has its relocations reach x or a `jmp` thunk to x (test case added) |
| 0x00273530, 0x00276650, 0x00275d20 | `Init` / `Register` (0x0026d820 / 0x002702a0, a propagated shape) | address names with the definitions' types |
| 0x002702a0 | `MemoryPool_2702a0::Create` (core::MemoryPool's constructor 0x00270170), 0x34 bytes allocated | a stand-in named by the constructor's address with the class's layout, `sizeof` |
| 0x00265b70, 0x002656b0 | `Obj_265b70::Init` (the content loader, 0x3c bytes), its two hash tables (36 bytes, 0x00231550 calls `init`) | the loader's and the tables' layouts, `sizeof`; 0x00231550 `FUN_002310a0`, its slots as pointers |
| 0x0008ee30 | CGame's constructor as `CGame_8ee30::Ctor` (0x00087e80), 0x54 bytes | `FUN_00087e80` with CGame's layout |
| 0x0008fca0 -> 0x002710d0 -> 0x00270f10 / 0x00270c80 -> 0x00277260 -> 0x00278a40 / 0x0026fcf0 | the file open of `args.txt`: the path passed as `int` (0x002710d0, 0x002697c0's two results kept in `int`s, 0x00278a40, 0x0026fcf0), core::File allocated as 0x168 bytes, invented names for the drives' constructors (0x00278500, 0x0026f570) | pointers by the definitions; `FUN_002764d0` with core::File's layout; the constructors by address; 0x00270b70's destination `char*` |
| 0x00272d00 | core::Drive's constructor calls `Hook` (0x002705f0) and `Sub_272d00::Init` (0x00277a40) | address names |

Where main stops now (the iteration links, with dec1's pointer words added privately): after the platform set-up,
the content loader and its fiber, the file system's drive registry, CGame's allocation and the open of `args.txt`
through the save drive, core::Drive's constructor (0x00272d00) stores its vftables as invented data names
(`vt0_272d00`, `vtD_272d00`, ...: unbound on the native links), and main's next virtual call on it jumps to a bogus
address; the drive thread it started misses `FUN_002731d0` (a wrapped declaration whose types differ from the
definition's). One normal run hit a corrupted malloc free list (`FUN_00270540`); with libgmalloc it did not
reproduce: the 32-bit allocation sizes that remain (the XboxDrive's 0x1e4, the XboxSaveDrive's 0x910, the om types'
instance sizes, which the leaf types pass as 32-bit constants to 0x002584d0) are the suspects.

### Method, batch and proof

As reg3 (scripts `build/reg4/scripts/`; `objs.py` builds the object table from the initializers, the inventory edits
and the source rewrites). Iterations x1-x8 with reg3's proof as the base and gen_tree with unb4's fix (dec1 is
landing it; the om/Type.cpp TU needs it to merge the record-based tree functions, and build_tree wraps them without
it). The x64 check: improved 0x002474c0 (fail -> equivalent), 0x002702a0 (fail -> unsupported); 0x00278a40 /
0x00277260 return `void` (their only callers ignore the result; a pointer returned as `int` was a 64-bit truncation).
Not equivalent on x64 after (HEAD: equivalent): 0x0008ee30 and 0x0026fcf0 (unsupported: the harness cannot run a
placement-constructed object's or an untyped slot's virtual call), 0x00258530 / 0x00258870 (inconclusive: the
node-to-type cast), 0x0025c0d0 (fail, layout: it now reads the type's size through the record).

| | control | batch (reg4) |
|---|---|---|
| sources | HEAD 3234e788e (the batch's HEAD cb545e026 changes only native tools) | 125 matches/, 40 equivalent/, records.h, 8 regenerated data headers, config/data.json, tools/data_gen.py, tools/native_unbound.py (+ test) |
| gates | - | 125 / 125 matches MATCH + verify_relocs ok (and every source that includes a changed header: 1,168 MATCH + ok); 40 equivalents equivalent and promotable at 3,000 inputs and `--wine` |
| data_gen (MSVC 7.1) | 18,826 items | 18,856 items verified, 1,078 TUs |
| merge modes (the proof's build_tree state) | - | 2 merged -> wrapped (0x00270f10, 0x00270d40: declarations spelled by the definitions); 64-bit front end of the 50 TUs: no new error |
| Wine proof (`--gfx`, play3 to 60,000, limit 14,400) | 64872 (studio, 3234e788e); 65111 (mac1, 60956479a) | 64998 (studio, with a placement-constructed core::Platform in 0x0026f070, since reverted); the committed batch against 65111 on mac1 is the confirmation run (seeded from 65111) |
| strict link rc / Wine unbound | 0 / 1,314 | 64998: 0 / 1,315 (the local core::Platform's stub destructor: reverted) |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,007 to 60,180 | 64998: `ckpt_gate.py` ok at all 2,007 common frames (the known transients only), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (proof 64998's own snapshot and map) | 31,741 / 31,732 / 31,733 (reg3) | **30,514 / 30,505 / 30,506**, all rc 0 |
| macOS start-up | 260 (`DAT_004ca248`) | 260 until dec1's pointer words land; with them: every initializer, then main to core::Drive's vftables (above) |

## Instance sizes (reg5, 2026-11-07)

The om types' initializers and constructors passed their instances' 32-bit sizes to om::Type's constructor
(0x002584d0; om::EntityType 0x00243310, audio::SeqEventType 0x002605e0), and the om pool (0x002474c0) allocates
`body.size` bytes per instance; the file-system drives were allocated as `FUN_00266e00(heap, 0x1e4)` (core::XboxDrive)
and `0x910` (core::XboxSaveDrive), their worker thread as `0x94`. Every one of these classes holds pointers, so on 64-bit
the blocks were too small (reg4's corrupted malloc free list in 0x00270540 was one of them). The literal is now
`(int)sizeof(T)` and the alignment `(int)__alignof(T)` of a class with the instance's layout (the alignment literal 8
of Mix / Clip / Sequence is kept: their records are 4-aligned word pairs, as OmKey), and each site checks the XBE's
size with `HULK_SIZE32(T, n)` (records.h: a block-scope typedef that is a compile error on the 32-bit builds unless
`sizeof(T) == n`, nothing on 64-bit). MSVC 7.1's object is unchanged (the constant is the same).

- **Not include/gen classes.** 29 sites first took the generated class of the literal's size; a wrapped source that
  includes an include/gen/ header is isolated into a TU of its own, and 18 initializers became isolated TUs that each
  define a global `target()` (strict link: duplicate symbols). Records instead, the gen class's proven fields checked
  word by word (gen's audio::SeqEvent also declares none of its 6 virtual functions, so several gen SeqEvent* classes
  lack the vftable pointer).
- **records.h instance records** (106 new names, prefixed Audio / Om / Core): the SeqEvent instances on a shared
  `AudioSeqEvent {vftable; link}` / `AudioSeqEventContainer` head; the SeqAction / SeqCommand ones on
  `AudioSeqActionBase {vftable; link; event; state}`, the fade behaviours on `OmDynBehaviour`; Mix / Clip / Sequence on `OmEntity`; the mixer,
  sequence player, track, layer, buss and beat records; the Hal voice / buffer / stream player / RSD header /
  circular buffer records and `AudioOmHalStream`; om::MetaTypeAttribScalar, om::DynAttrT<om::String>, om::Property
  (`OmMetaProperty`); `CoreDrive` (0xbc: its library list at +0x14, the 0x44-byte label union at +0x70),
  `CoreXboxDrive`, `CoreXboxSaveDrive` (four 0x208-byte find slots), `CoreDriveThread` (a CoreThread at +0x18).
  Each field is commented with its 32-bit offset and the function that reads or writes it; a word is a pointer
  where some accessor dereferences it, stores an address in it or links objects through it. 0x0024df00 sizes its
  temporaries by its own placed class (`om::MetaTypeAttribScalar<int/float>`).
- **Left as literals:** HalListener (0x0035f960), Properties (0x00361110) and PointerUid (0x00361700), whose pool
  getters have no caller (no instance is ever allocated); the 0x4000-byte aligned stream buffer (0x003611d0, raw
  bytes). Other literal-size allocations outside the om types remained: `FUN_00266e00` in 0x00269640 (0x12a8),
  0x00277b70 (0x74), 0x0026e9e0 (0x1d8), 0x00334010 (0x1dc) (typed by reg6, below), and the `FUN_0008d690` /
  `operator new` literals of ptr1's 302 sources whose stub is shorter than the class.
- **Checks:** 77 matches/ MATCH + verify_relocs ok; 9 equivalents equivalent at 3,000 inputs and `--wine`. `--x64`
  (HEAD -> batch): 64 equivalent -> fail by design, each at the size / alignment argument (the 64-bit object passes
  the 64-bit size, e.g. SeqPlayer 184 -> 312, XboxSaveDrive 2,320 -> 2,472); the 4 pointer-free records (the two
  volume arrays, HalPositionalInfo, the RSD header) stay equivalent; 12 unsupported and 6 fail as at HEAD.

### gen_tree: a C++ declaration beside its definition

`compatible()` never paired a C++ declaration (`func`) with the TU's definition of the same function (`def`): the
declaration's canonical signature keeps its closing `;` (`char(T *,int);`), the definition's has none, so the two
compared as a conflict, not as a redeclaration, and the source that declared the function was wrapped or isolated
(the C-linkage pair had the same defect, fixed by dec1/unb4 in 416dc2082). The `{func, def}` comparison now drops
the `;` (`_sig_noqual`; `HULK_GEN_TREE_OFF=defsig` switches it off), tests/test_gen_tree_compat.py covers it. reg4's
workaround is gone: 0x00258530 / 0x00258730 and their callers 0x002588d0 / 0x002588f0 are C++ functions again
(the spelling before reg4), and om/Type.cpp merges all six tree functions. Fresh generate on HEAD + this batch: 27
blocks in 17 TUs change mode, all to merged (25 wrapped "conflict: FUN_x" -> merged, the two om::Type slots isolated
-> merged); without the fix the two slots would be isolated.

### Proof (instance sizes + the gen_tree fix)

| | control 65235 (HEAD 416dc2082, mac1) | proof 65292 (mac1, seeded from 65235) |
|---|---|---|
| sources | - | 79 matches/, 11 equivalent/, records.h, tools/gen_tree.py (+ test) |
| gates | - | 79 / 79 MATCH + verify_relocs ok; 11 / 11 equivalent at 3,000 inputs (0x00258530 / 0x00258730 at their usual 1,055 / 2,941) and `--wine` |
| merge modes (the builds' own states) | - | 36 changes: 25 wrapped -> merged (the `;` conflicts), 9 merged -> wrapped and 2 -> isolated (the cascade: "code differs from its standalone build", inlining in unk_2e6780.cpp) |
| strict link rc / Wine unbound | 0 / 1,314 | 0 / 1,314 (the same list) |
| x87 keep list | 268 | 268 (0x000a1b30's namespace changed: wrapped -> merged) |
| play3 checkpoints | 2,013 to 60,360 | `ckpt_gate.py` ok at 2,006 common frames (the known transients only), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 30,497 / 30,488 / 23,904 | 30,493 / 30,484 / 23,903, all rc 0 |

A first proof (65247) failed the strict link: with gen/audio.h included, 18 wrapped initializers were isolated and
five of them define a global `target()`. The records replaced the gen classes.

### The remaining 0x00266e00 allocations (reg6)

Four more sites passed a class's 32-bit size to the heap allocator; each now passes `sizeof` of a records.h record
with the class's layout (fields commented with their 32-bit offsets and the functions that use them) and checks the
XBE's size with `HULK_SIZE32`:

| site | class | 32-bit | 64-bit | record | where it runs |
|---|---|---|---|---|---|
| 0x00269640 | core::ControllerSystemXBox (four core::ControllerXBox pads inline, each with 20 input and 2 output points) | 0x12a8 | 0x1c78 | `CoreControllerSystemXBox`, `CoreControllerXBox`, `CoreControllerInputPointXBox`, `CoreControllerOutputPointXBox` | CGame start-up (0x00088530 -> 0x00088020 -> 0x0008e880), before the first .rcf mount |
| 0x00277b70 | core::CementLibrary (a drive's archive) | 0x74 | 0xa8 | `CoreCementLibrary` (+ the on-disk `CoreCementLibraryHeader`) | CGame start-up: the .rcf mounts (0x0008e880 for rcfs.txt, 0x00088020 for sound_*.rcf) through 0x00271560 |
| 0x0026e9e0 | core::ConsoleClient (the debug console's host link; its network calls are stubs in this build) | 0x1d8 | 0x1f0 | `CoreConsoleClient` (+ `CoreConsoleTxBuffer`) | debug only (0x0026ed80) |
| 0x00334010 | movie::PlayerBink | 0x1dc | 0x1f8 | `MoviePlayerBink` (+ `MoviePlayerBinkTrack`) | the movie screens (0x001b77e0) |

- ControllerXBox keeps the XInputSetState feedback inline (+0x458 status, +0x45c the header's event handle as
  `hulk_uintptr`, the motors at +0x49a / +0x49c, the `connected` byte at +0x49e): a nested struct would round to
  0x48 and move the byte. The sources still address it by 32-bit offsets, as the shim (input_xpp.cpp) does.
- 0x00334010 also takes the heap id as `int` and returns `void*`: it stored its `void*` parameter into the `int`
  DAT_004cdbb0 (`--x64`: a write past the end of the global) and returned the player as `int`.
- **Left as a literal:** 0x0008d480's 0x20800 bytes of heap 0 for the "Temporary Heap" are a raw arena, not an
  object: the dl allocator object itself is allocated by 0x0026cfa0 with `sizeof(core::MemoryDlAllocator)`
  (pointer-scaled) and carves its chunks out of the arena. On 64-bit the arena holds less (16-byte chunk headers,
  32-byte minimum chunks, larger objects); whether it needs to grow is a capacity question (the heap's peak, which
  DlHeapState's systemPeak records), not a layout one.
- Still literal, not object sizes: the core::File allocations `FUN_00275d50(0x168)` (0x00277b70, 0x00276df0,
  0x00276f00, 0x00277460) pass a size the pool allocator ignores (0x00275d50 takes no argument; the pool's item size
  is set where it is created). Follow-ups found on the way: core::ConsoleClient's pool is created with 0x110-byte
  items (0x0026e2a0) and 0x0026e140 clears 0x110 bytes, but its `CoreConsoleTxBuffer` (next pointer at +0x10c) is
  0x118 on 64-bit, and 0x0026e2a0 keeps the pool pointer in an `int`; 0x00275d50 returns the File pointer as
  `unsigned int`.

### Proof (reg6)

| | control 65297 (HEAD edaf49b8e, studio) | proof 68254 (studio) |
|---|---|---|
| sources | - | 2 matches/, 2 equivalent/, records.h (a tree input, so the proof built fresh, not seeded) |
| gates | - | 2 / 2 MATCH + verify_relocs ok; 2 / 2 equivalent at 3,000 inputs and `--wine`; `--x64`: the 3 that were equivalent fail only at the size (4,776 -> 7,288, 116 -> 168, 472 -> 496), 0x00334010 fails only at its size (476 -> 504; at HEAD: the layout write) |
| strict link rc / Wine unbound | 0 / 1,314 | 0 / 1,314 (the same list) |
| x87 keep list | 268 | 268 (identical) |
| play3 checkpoints | 2,011 to 60,300 | `ckpt_gate.py` ok at 2,006 common frames (the known transients only), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 30,469 / 30,460 / 23,893 | 30,468 / 30,459 / 23,892, all rc 0 |

## Start-up through the file system: drives, requests and the args.txt read (boot1, 2026-11-07)

reg4 left main at core::Drive's constructor (vftables stored under invented names) and saw a corrupted malloc free
list once; reg6's proof binary crashed on that corruption every time. The macOS start-up now gets through the
platform set-up, the drive registry, the save and D: drives with their worker thread, the content loader's fiber and
the open of `args.txt` through the drive thread's request queue: with the proof's own binding map the normal run opens,
sizes, reads and closes args.txt (CreateFileA, GetFileSize, SetFilePointer, ReadFile, CloseHandle on the drive
thread), parses it and enters CGame's start-up, where it stops creating the Lua state: 0x002150e0 calls the allocator
callback 0x001d0990, which the native link leaves unbound (the callback's declared type is not the allocator's). The
survey run (`HULK_NATIVE_MISSING=continue`) stops next in the Lua VM (0x00212ed0, `getData`: below).

### The stops

| run | where | cause | fix |
|---|---|---|---|
| reg6 proof | malloc (0x00270540): free list corrupt | core::MemoryPool was allocated as 0x002702a0's stand-in (two pointers, 11 words: 60 bytes on 64-bit) while 0x00270020's owners view wrote to +0x40; gen's core::MemoryPool kept its block (+0x18) as `unsigned int` | records.h `CoreMemoryPool` (with `CoreObjectBase`: on the 64-bit MS ABI a base class's members end at its rounded size, so gen's f_0c is at +0x18, not +0x14); gen f_18 pointer-sized (evidence-rn ptr_fields), owners `Pool_270020` on the record, 0x00270170 / 0x0026ff90 / 0x002702a0 / 0x002701d0 on it, 0x002700f0 onto gen's class; 0x002701d0's child pool by address names (`gTag`, `Alloc`, `Init`, `Setup` were invented) |
| 1 | FUN_0026fcf0: slot 21 of the new XboxDrive jumps to 0x4000000000 | core::Drive's constructor stored invented vftable names; 0x0026f570 / 0x00278500 let the compiler emit stub vftables | the constructors on records.h `CoreDrive` / `CoreXboxDrive` / `CoreXboxSaveDrive` with explicit `DAT_` vftable stores; the library list 0x00277a40 on `CoreDriveLibraryList`; the label `DAT_00445644`, not the literal 0x445644 |
| 1 | the drive thread misses FUN_002731d0 | a wrapped C++ declaration | the worker (0x002731d0, `extern "C"`), the thread object (0x002733c0) and its queue (0x00272fc0 push, 0x00273140 pop, 0x00272f70, 0x00272fa0 / 0x00272fb0, 0x00273120) on `CoreDriveThread`; semaphores pointer-sized (0x0026d860 / 0x0026d880 / 0x0026d890 / 0x0026d8a0: the shim returns host pointers), the XDK rows by address |
| 2 | `?FUN_0026f570@XboxDrive_nv_26fcf0` unbound | the callers' IR signature (the heap as `const char*`) differs from the definition's (`int`) | 0x0026fcf0 / 0x00278a40 pass `int` |
| 3 | 0x0026dd10: the content loader's fiber has no thread | 0x0026dbb0 *defined* `DAT_0052a180` / `DAT_0052a188` itself; the tree wraps the TU, so they became `fn_0026dbb0` C++ variables: a private, always empty thread list | the shared declarations (decls/data/platform/xbox/core.h) |
| 4 | 0x0008fca0: no file for args.txt | the drive registry was two inventory items (0x00528418 20 bytes, 0x0052842c 7,392) that each source indexed with its own 32-bit stride view (0x11c, 0x120 on 64-bit) | records.h `CoreDriveRegistryEntry DAT_00528418[26]`, the critical section its own item `DAT_0052a0f0` (config/data.json; config/data-ptrs.json's 0x0052842c record dropped); 14 sources on it (0x00271070 also wrote the flag 0x0052a11d as lock + 0x2d) |
| 5 | core::Drive's AddRef reads the wrong word | gen_tree **merges** two classes of one TU that have the same name (`Drive` in 0x0026f130 and 0x0026f790) into one with `char _m_pad_4[0x8]`: a 32-bit-offset union that drops the pointer members | layout classes get unique names (`Drive_26f130`, `DriveThread_272f70`, ...: 23 sources) |
| 6 | the File slots call invented or devirtualized names | `init`, `Sub_275db0::F0` (a member object's virtual call is direct), `Allocate`, `Set`, base constructors of invented classes | core::File on records.h `CoreFile` (gen's core::File agrees: its +0x12c word is the library view's pointer, evidence-rn fields); the File slots (0x00275db0-0x002762f0, 0x002765d0), the request constructors (0x00274e60 core::FileRequest, 0x00274f20 / 0x002751a0 / 0x00275110 / 0x00275230 / 0x002752e0 / 0x00275390 / 0x00275430 / 0x002754d0 / 0x00275570) on `CoreRequest` with buffer and result pointers as pointers, the completion requests (0x00274ca0 / 0x00274ba0, `CoreCompletionRequest`), the nine FileRequest deleting destructors (one template), the pool allocators 0x00273560 / 0x00276680 / 0x00275d50 return `void*` and take the callers' size, the pools' item sizes by `sizeof` (0x00273530 core::DriveFindFirstRequest, 0x00276650 core::InstanceDrive, 0x00275d20 `CoreFile`) |
| 7 | the drive thread's slot 3 call reaches `hulk_x_00273880` | core::Request's slot 3 returns the drive: widened to `hulk_intptr` (evidence-rn sigs), but `native_mac.TreeDefs` keyed the slot's definition by its demangled form, `int` on i686 and `__int64` on 64-bit | tools/native_mac.py: `loose()` fallback key when the exact form matches nothing (tests/native_host/treedefs_test.py); every slot ptr_slots widened had this gap |
| proof map | CGame start-up: 0x002150e0's allocator callback FUN_001d0990 unbound | the Lua state's allocator: 0x001d3c90 passes FUN_001d0990 (`int (State*)`) where 0x002150e0 calls an allocator | next (and the survey's 0x00212ed0 `getData`: the Lua VM's invented names, TObjects copied as two 32-bit words) |

Also on the way: the request processes on the drive thread (open 0x00273920, read 0x00273f00, get-size 0x00274260,
close 0x00273da0, FileRequest::vfunc_4 0x00273890, FileCompletionRequest 0x002736e0 / 0x00273700 / 0x00274d20),
the XboxDrive slots on `CoreXboxDrive` (0x0026f130-0x0026fcb0; the error converter 0x0026f3e0 is a member: its
callers pass the drive in ecx), the XboxSaveDrive forwards (0x002786a0 / 0x002786c0 / 0x002786e0), 0x00272fc0
returns the semaphore release's result on 64-bit (the 32-bit spelling with a result does not match in 11
variants, so `Result_272fc0` is `int` only under `HULK_PTR64`).

**Then (batch D, proof 68765 vs control 68764):** the Lua state's allocator 0x001d0990 (`Realloc`'s `Alloc` is
FUN_00266e00) and its type in 0x001d3c90, the protected call 0x002152f0's argument as a pointer in its callers
(0x002150e0 / 0x002151e0 / 0x00215de0), the luaopen callback 0x00214e80 declared with its parameter, and its
luaM_realloc 0x0021add0 declared as defined. The start-up now runs into luaopen's table creation. The Lua VM is the next
subsystem and needs one batch for all of it: a TObject is 8 bytes on 32-bit and 16 on 64-bit, 38 VM sources index the
stack by `n * 8`, luaM_realloc has about 35 different declarations, and sizes are written as `stacksize * 8`, so the
records (TObject, lua_State, CallInfo, Table / Node, Closure) have to replace every user at once.

### Rules this batch found

- **Unique names for layout classes.** gen_tree merges same-named classes of one TU by their 32-bit layout; a record
  view must not share its name with another source's class in the TU.
- **MS-ABI bases round up.** A record that flattens a class with a polymorphic base (core::Object: vftable + heap)
  must keep the base as a member struct (`CoreObjectBase`), or its 64-bit offsets differ from gen's class; checked
  with static_asserts of gen against the record on i686 / x86_64 / aarch64 (build/boot1/lay.cpp: MemoryPool, File;
  core::Drive's gen class is still 32-bit-padded, so the drive sources go by the record only).
- **The native link's IR rule.** A name binds by its address only when the reference's IR signature equals the
  definition's (`ptr` and `i64` alike; `i8` vs `i32` parameters, a read result vs `void` are mismatches).
- **Equivalence and caching.** A rewrite that keeps a member in a local across calls fails level 3 when the original
  re-reads it (the stubs may write the object): read through `this` as the original does.

### Not done (follow-ups)

**0x002786f0** (XboxSaveDrive's IMutable slot 2) byte-matches only as a compiler-generated adjustor thunk of an
invented class (a written `this - 0xc` compiles to `add ecx, -0xc`), which on 64-bit adjusts by the invented layout and
jumps to an unbound name. The source keeps that form under `#if !defined(HULK_PTR64)` (the MSVC and clang i686
objects are unchanged: compare MATCH, the i686 object's code, relocations and symbols identical) and on 64-bit defines
the thunk explicitly as `Thunk_2786f0::FUN_002786f0`: back from the IMutable sub-object by
`offsetof(CoreXboxSaveDrive, drive.vftableMutable)`, then the deleting destructor `FUN_00278a80`. The top-level `#if`
makes gen_tree wrap the TU ("macros"). The vftable slot binds through a third `TreeDefs` key in tools/native_mac.py:
a definition named by its own address (`FUN_<addr>`), when neither demangled form matches.


DriveCompletionRequest 0x00273780 /
0x002737a0; the cement read 0x00278010 (owners `Obj_278010`, pointers through `int`); FileRequest::vfunc_2
0x00273860 (compares a file pointer with an `int`); core::ConsoleClient's record (reg6) has the RefCount base
flattened (64-bit offsets differ from the MS ABI's); XboxSaveDrive's save state `DAT_0052c270` is a packed DataRec the
sources index by 32-bit offsets.

### Method, batch and proof

Iterations as reg4's, but every MSVC step on the queue (the laptop's Rosetta was wedged: x86_64 processes hung in
state U): one queue job per iteration runs gen_tree with the base proof's state, the iteration report and the arm64
compile (build/boot1/scripts/iterjob.sh); the link and the runs are local. build/boot1/scripts/native_mac_why.py dumps
the link's per-name binding reasons. Iterations it1-it9 with reg6's proof 68254 as the base.

| | control 68254 (HEAD caa806d0a, studio) | proof 68701 (studio, HEAD 3655ceb29 + the batch) |
|---|---|---|
| sources | - | 121 matches/, 35 equivalent/, records.h, gen core.h / owners.h + evidence-rn / evidence-owners, config/data.json + data-ptrs.json, engine/unknown.h, tools/native_mac.py + tests/native_host/treedefs_test.py |
| gates | - | 121 / 121 MATCH + verify_relocs ok (and the 16 other core::MemoryPool users, 22 gen core::File users); 35 / 35 equivalent at 3,000 inputs and `--wine` (0x0008fca0 50 inputs and 0x002731d0 as at HEAD: slow loops) |
| `--x64` (HEAD -> batch) | - | matches: 45 eq -> eq, 11 fail / unsupported -> eq, 25 eq -> unsupported (virtual calls through a record's `const void*` vftable field: the harness), 11 eq -> fail by design (pool item sizes, pointer-sized handles and slot 3, gen views of the drives vs the record); equivalents: 16 eq -> eq, 5 fail -> eq, 3 eq -> unsupported, 1 eq -> fail by design (0x002733c0's pointer-sized argument) |
| data_gen | 18,856 items | 18,856 items verified, 1,078 TUs |
| merge modes | - | 25 wrapped -> merged (the renamed classes), 0x002761c0 isolated -> merged, 0x00272fc0 merged -> wrapped (macros) |
| strict link rc / Wine unbound | 0 / 1,314 | 0 / 1,254 (68 fewer; 8 new: the stub-vftable members of 0x0026f540's invented classes, now merged into XboxDrive.cpp) |
| x87 keep list | 268 | identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 30,468 / 30,459 / 23,892 | **30,263 / 30,254 / 23,688**, all rc 0 |
| macOS start-up | stops at the malloc corruption (0x00270540) | args.txt read; stops in CGame's start-up at the Lua state's allocator (above) |
| play3 checkpoints | 2,006 to 60,150 | `ckpt_gate.py`: ok at 2,006 common frames (the known transients only), PRNG hashes identical |

A first proof (68566, without 0x002741d0's fix) stopped at the Wine start-up: 0x002741d0 defined its own `CoreFile`,
the name clash isolated it, and its member object's devirtualized call `FileIface::f0` was unbound.

## The Lua VM on records (lua1 / lua2, 2026-11-08)

boot1 left the macOS start-up in CGame's start-up creating the Lua state. The game embeds a Lua VM (0x00212bb0-
0x00221ae0 core, 0x00338d90-0x0033eb6f lauxlib and the libraries): a Lua 5.1 work version (lua_newstate with an
allocator callback, the incremental collector's white/black bits and barriers, a ZIO that carries the state, upvalue
descriptors as byte pairs) that keeps Lua 5.0's lua_State, the pseudo-indices (registry -10000, globals -10001) and
the Node layout, with a `float` lua_Number. The version was identified from the game's code (allocation sizes,
constructors, accessors, the error strings), not from any Lua source. A TObject is 8 bytes on 32-bit and 16 on
64-bit, and the sources viewed every VM object through per-source pad structs with 32-bit offsets, indexed the stack
by `n * 8`, copied TObjects as two 32-bit words, held pointers in ints and called invented names (`getData`, `Alloc`,
`target`): every VM source moved onto one set of records in one batch.

### The records

`include/decls/data/lua.h` (new): `LuaVMTObject` / `LuaVMValue`, `LuaVMGCObject`, `LuaVMString` (+ `LUAVM_GETSTR`),
`LuaVMUdata`, `LuaVMProto` / `LuaVMLocVar`, `LuaVMUpVal`, `LuaVMCClosure` / `LuaVMLClosure` / `LuaVMClosure`
(`LUAVM_SIZECCLOSURE` / `LUAVM_SIZELCLOSURE`), `LuaVMNode` / `LuaVMTable`, `LuaVMCallInfo`, `LuaVMLongjmp`,
`LuaVMBuffer`, `LuaVMZio`, `LuaVMState` (0x58), `LuaVMStringTable`, `LuaVMGlobal` (0xb0), `LuaVMLG`, `LuaVMDebug`;
the compiler's `LuaVMSemInfo`, `LuaVMToken`, `LuaVMLexState`, `LuaVMExpDesc`, `LuaVMUpvalDesc`, `LuaVMFuncState`,
`LuaVMBlockCnt`, `LuaVMConsControl`, `LuaVMLHSAssign`; the loader's `LuaVMSParser`, `LuaVMLoadState`,
`LuaVMDumpState`; ldo's `LuaVMCallS` / `LuaVMCCallS`; the libraries' `LuaVMLBuffer`, `LuaVMReg`, `LuaVMCapture`,
`LuaVMMatchState`, `LuaVMLoadRefs`, `LuaVMFile`, `LuaVMLoadF`, `LuaVMLoadS`. Every field carries its 32-bit offset and
a function that uses it; `LuaVMLayout32` checks the XBE's offsets and sizes on the 32-bit builds (`LUAVM_CHECK32`).
`LUAVM_NILOBJECT` is `DAT_00426824` (now an 8-byte struct item), `LUAVM_SETOBJ` copies tt then value. The data:
`DAT_00426948` (luaT_typenames, `const char*[11]`) and `DAT_00426bf0` (luaX_tokens, `void*[31]`) are pointer tables
with their strings split out (config/data.json, the forced pointer words in config/data-pointers.json, the nil object's
record in config/data-ptrs.json).

Rules the batch kept: strides and sizes by `sizeof` (slot counts stay counts: `L->top + 20` for LUA_MINSTACK); the
on-disk chunk format's sizes (lundump / ldump header checks) stay 32-bit literals; every callee `FUN_<addr>` with the
definition's record-typed signature (`extern "C"`, every lua_CFunction `int __cdecl (LuaVMState*)`); casts at the use
where a record field's signedness changed MSVC's code.

### Batch

- 241 matches/ and 296 equivalent/ sources: the core (lapi, ldebug, ldo, lgc, lmem, lfunc, lobject, lstate,
  lstring, ltable, ltm, lvm, llex, lparser, lcode, lundump, ldump, lzio), lauxlib and the libraries (base, string,
  table, math, the loaders), and the game's callers (ScriptHandler 0x001d0990 / 0x001d1080 / 0x001d10e0 /
  0x001d2020 / 0x001d29b0 / 0x001d36f0 / 0x001d3960 / 0x001d3c90 ..., 0x001d17f0, 0x001d0a40 ...).
- 0x0033b7d0 (math.floor) now calls floor: HEAD called `__ceil_default`, the original calls `__floor_default`
  (0x0034557c). The proof's play3 checkpoints are unchanged, and `___ceil_default` left the Wine unbound list.
- gen_tree merges the Lua TU: two declarations of one `FUN_` name with different C++ types (an `unsigned int` vs
  `int` parameter) become two `extern "C++"` overloads and the call is ambiguous (0x0021c490 / 0x0021c5f0 /
  0x0021c9b0 declared luaM_growaux 0x0021ae40's element size `unsigned int`; unk_212bb0.cpp failed the 64-bit front
  end). The IR check (`build/lua1/scripts/sigcheck.py`) cannot see this: declare the definition's exact types.
- 0x001d2020 pushes a name 0x001d0c60 does not take (cdecl: the caller pops it): the 64-bit build declares and calls
  the one-argument form under `HULK_PTR64`.

### Gates

| | |
|---|---|
| matches | 241 / 241 compare.py MATCH + verify_relocs ok (queue, with the batch's headers) |
| equivalents, 3,000 inputs | 296 / 296 equivalent; 199 at 3,000+; the rest at their own ceilings (slow or stale-coverage inputs), each at or above the original source's STATUS count, or (0x0021d4b0 at `--inputs 3200`, 0x00217830, 0x0021b720) within 2 inputs of the original run on the same host; except 0x002134a0 (lua_pushcclosure: 79 inputs, 6/6 branches; the original 150 on the same host: the record-typed inputs end its random phase earlier; time budget does not change it) |
| equivalents, `--wine` | 287 / 296; the 9 others fail identically on the untouched originals: 0x00216340, 0x00219a60, 0x0021aa00, 0x0021b230, 0x0021b720, 0x0021fb50, 0x0033d400, 0x001d36f0 (fail), 0x002142d0 (inconclusive). Since wine1 (below, "The nine `--wine` exceptions"): 296 / 296 |
| `--x64` (informational) | 227 equivalent, 42 fail (by design: the realloc sizes, stack strides, 16-byte TObjects past 32-bit allocations, pointer-sized fields read by 32-bit views), 23 unsupported (no input completes on the 32-bit side), 4 inconclusive |
| sigcheck (64-bit IR, declarations vs definitions) | 0 in the Lua set; left: 0x001d29b0 -> 0x001d17f0 (gen owners.h holds the lua_State in an `int`), 0x00278ef0 -> 0x00278180 (not Lua), 0x0033ed20 -> 0x0033eb90 (the aligned allocator, below) |

### Proof

| | control 68765 (boot1's proof, studio) | proof 69769 (studio, HEAD c459a542a + the batch) |
|---|---|---|
| data_gen | 18,856 items | 18,861 items, 1,078 TUs (dg-n2) |
| strict link rc / Wine unbound | 0 / 1,254 | 0 / 1,253 (`___ceil_default` gone) |
| x87 keep list | 268 | 268, the same functions (0x00222180's namespace and 0x0033b880's `extern "C"` name changed) |
| play3 checkpoints | 2,002 to 60,030 | `ckpt_gate.py` GATE ok at 2,002 common frames (the known transients only), PRNG hashes identical; 2,016 to 60,450 |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 30,248 / 23,676 / 30,240 | **29,654 / 23,556 / 29,646**, all rc 0 |
| macOS start-up | luaM_realloc | lua_newstate, the allocator and luaopen run; stops in luaL_openlib (0x003390d0) at lua_setfield (0x00213790): the luaL_reg tables' names are 32-bit XBE addresses (`strlen(0x434f60)`) |

### Follow-ups

- The luaL_reg tables: done (below).
- getF 0x00339770 / luaL_loadfile 0x00339800 read the Xbox FILE's `_flag` directly (`LuaVMFile`): the native build
  needs a feof / ferror shim in src/platform/sdl.
- 0x001d22a0 packs its arguments into 4-byte slots; gen owners.h classes hold the lua_State in an `int` at +0x08
  (0x001d29b0's cast, 0x001d17f0's `void*` context).
- The aligned allocator 0x0033eb70-0x0033ed20: Bink's, replaced (bink1, "The Bink allocator is library code" below).
- Game bug kept: generic_reader and luaB_load call luaL_unref 0x00339710 with (ref, LUA_REGISTRYINDEX) swapped.

### The library tables, the heap's free and ScriptHandler's Lua callers (lua2, 2026-11-08)

- **luaL_reg tables as pointer data.** luaL_openlib (0x003390d0) reads name / function pairs; the inventory had
  dropped every name word whose bytes read as text (`60 4f 43 00`), so the data TUs emitted 32-bit addresses
  (`strlen(0x434f60)` on 64-bit). config/data-pointers.json forces the name words of the six tables (math
  0x00434970, string 0x00434af8, base 0x00434d90, debug 0x00434710, table 0x004348a0, ScriptHandler 0x00422458);
  config/data.json ends the math, string and debug tables at their terminators (the strings after them, e.g.
  "randomseed", "gsub", "traceback", are their own items now) and makes 0x004348a0 and 0x00422458 one 72- and
  16-byte item each (they were a 4-byte "string", a pointer table and zeros). The data step types them
  `const void* const[2n]`, the 64-bit LuaVMReg layout.
- **Library-owned strings.** Eight of the math names (0x00434a4c-0x00434a7c, "exp" .. "ceil", "mod") were owned by
  library/xgrph.obj (an XGraphics string shares "exp"); once the table pointed at them they were unbound library data
  in the Wine build and play3 diverged at frame 24,450 (proof 69780; the sound RNG count moved first). They belong to
  unk_338d90 now (`data` / `data-shared`). 0x00434b9c "char" and 0x00434bbc "sub" (string library) stay library-owned
  and unbound as at HEAD.
- **The heap's free took the block as an int.** 0x00267090 passed the pointer as `hulk_intptr` to the heap tree's
  lookup 0x00266f50 and as `int` to the owner's slot 4 (core::IMemoryAllocator's free): a truncated free of the first
  block the Lua allocator released (macOS: "pointer being freed was not allocated"). Both take `void*` now (the tree
  node is `Node_266f50`, the name `Node` collided in merged TUs).
- **ScriptHandler's Lua callers.** 33 matches (0x001d0620-0x001d47c0) called the Lua API under invented names (`A`,
  `F2133d0`, `Reg`, `Post`, ...), with the state as `const char*` and lua_pushnumber's float as an int bit pattern:
  all on `FUN_<addr>` with the definitions' types (`1.0f`), the luaL_reg tables as `LuaVMReg`, the closures built by
  placement new on the callees' real constructors. 0x001d3c90 (`target` -> `FUN_001d3c90`) calls 0x001d1740 as
  `void` on 64-bit (MS mangling carries the return type; the 32-bit source returns what 0x001d1740 left in eax).

| | control 69769 (HEAD 741fd13b2) | proof 69791 (studio) |
|---|---|---|
| gates | - | 41 / 41 matches MATCH + verify_relocs ok (queue, the batch's headers); 0x0033ea90 equivalent at 3,000 inputs and `--wine` |
| data_gen | 18,861 items | 18,874 items, all verified (dg-n4) |
| strict link rc / Wine unbound | 0 / 1,253 | 0 / 1,252 (the invented `_Check` gone) |
| x87 keep list | 268 | identical |
| play3 checkpoints | 2,016 to 60,450 | `ckpt_gate.py` GATE ok at 2,012 common frames (the known transients only), PRNG hashes identical |
| bisect of 69780's divergence | - | 69784 (heap + 0x001d3c90 only): ok; 69783 (data with the ownership fix): ok |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 29,654 / 23,556 / 29,646 | **29,556 / 23,559 / 29,548**, all rc 0 (Linux +3: the ScriptHandler callers now name real members the Linux link does not bind yet, e.g. `SortedList::FUN_001d1180`) |
| macOS start-up | luaL_openlib's names | the Lua state, every luaopen and ScriptHandler's registrations run; stops in ScriptHandler's constructor (0x001d4830) at SortedList::FUN_001d1180: ScriptHandler is a 32-bit view (`HandlerTable data[0x1000]` for 0x400 entry pointers, `WatchList data[0x4404]`), allocated by 0x001d4c90 with its 32-bit size |

Next: ScriptHandler (0x001d4830's view, SortedList 0x001d1180, WatchList 0x001d27d0, the closures' 0x24-byte
literal sizes in 0x001d4580-0x001d47c0) as records; then the rest of reg6's CGame literal-size list
(build/reg6/lit-startup.txt). Found on the way: the closure constructors 0x001d40d0 / 0x001d4320 and 0x001d4210 /
0x001d3250 take object and function pointers as `int` / `const char*` and keep them in `hulk_intptr` members; gen
owners.h holds the lua_State as an `int` at +0x08 in ten ScriptHandler-area classes; 0x001d3410 names the
ScriptHandler vftable 0x00422684 by an invented data name.

### The nine `--wine` exceptions (wine1, 2026-11-09)

The nine Lua sources that failed `equiv.py --wine` after the records batch (and before it): two kinds of cause, three
source fixes and five checker rules (docs/equivalence.md round 29, `EQUIV_OFF=rowrite,fescape,intrub,natobj,fillrel`).
None of them is a difference a real input reaches; the three source changes put clang's order of two stores where
the original has it.

| function | cause | kind | fix |
|---|---|---|---|
| 0x00216340 luaO_chunkid | a fuzzed `out` at the literal `"[string \""` it copies (`out` overlaps the literal pool) or `out == source` (an overlapping strcat) | checker | rowrite, intrub |
| 0x00219a60 numuse | `nums[luaO_log2(k - 1) + 1]++` with the stubbed log2's fuzzed result: an index beyond the whole stack, landing where each frame layout puts it | checker | fescape |
| 0x0021aa00 DumpConstants | `D->writer(L, &bits, 4, ud)`: a function pointer, so the 8 bytes behind `bits` were compared, another local in each frame (the original's loop counter) | checker | natobj (clang's DWARF bounds the object) |
| 0x0021b230 read_numeral | `b->buffer[b->n++] = c` and `*z->p++`: clang stores n + 1 / p + 1 before the character store / load, MSVC after; a buffer overlapping its own LuaVMBuffer / Zio header (undefined behaviour) tells them apart | source | the statements in the original's order |
| 0x0021b720 read_string | `*z->p++` in NEXT, as above (its SAVE already had the original's order) | source | the same |
| 0x0021fb50 LoadLocals | the original keeps the locals still to read in the frame word behind `f.w` (`dec` per loop); the source's frame struct set `f.count = n` once | source | `f.count--` per local |
| 0x0033d400 str_format | a directed input planted the original's frame address (its luaL_Buffer's end - 1) in the stub-filled `b.p`; clang's buffer is 4 bytes lower | checker | fillrel (the same offset into ours's object) |
| 0x001d36f0 ScriptHandler::DoLuaBuffer | `buffer[length] = 0` with fuzzed buffer/length lands in the original's `.rdata` initializer of `script[]`, which the original then copies | checker | rowrite (source unchanged; sh1's area) |
| 0x002142d0 symbexec | none: `--wine` at 600 inputs is equivalent (2,095 inputs, 89/120); inconclusive only at a low input count | - | - |

| | control 69791 (lua2's proof, studio, HEAD 8310fb004) | proof 69964 (studio, HEAD + the three sources, seed:69791) |
|---|---|---|
| gates | - | `--wine` 600: 9 / 9 equivalent (with the round-29 checker); MSVC mode: 0x0021b230 1,806 inputs 40/40, 0x0021b720 5,851 (`--inputs 8000 --time-budget 1500`) 46/48, 0x0021fb50 106 (its STATUS count) 17/18; regress 466 / 467 (0x001fe380_tiny_counts at 70% coverage, the same with HEAD's equiv.py) |
| strict link rc / Wine unbound | 0 / 1,252 | 0 / 1,252 |
| play3 checkpoints | 2,012 to 60,330 | `ckpt_gate.py` GATE ok at 2,012 common frames (the known transients only), PRNG hashes identical; 2,014 to 60,390 |

Not done: the other lexer sources (save_and_next 0x0021b1c0, llex) spell `*z->p++` the clang-ambiguous way too; fuzzing
did not reach an aliasing input there. natobj finds the function by its DWARF name; a C++ member's definition DIE
carries its name through DW_AT_specification, which the parser does not follow (such a call is compared as before).

## ScriptHandler and the script-binding closures on records (sh1, 2026-11-09)

lua2 left the macOS start-up in ScriptHandler's constructor (0x001d4830) at the function list's insert (0x001d1180):
ScriptHandler was a 32-bit view (`char data[0x1000]` for 0x400 pointers), and the script-binding objects it keeps
(RTTI `Function`, the base of every `Method<N>` / `Closure<N>`) held their name and key in `int`s, were viewed
through per-source pad structs with 32-bit offsets and were allocated with the literal 0x24.

### The records

`include/decls/data/script.h` (new): `ScriptFunctionFields` (Function's fields after the vftable: name, key, argc,
argTypes[8], retType), `ScriptFunctionView`, `ScriptClosureView` (the fields, the bound member-function pointer at
+0x1c, the object at +0x20; `sizeof` is the 0x24 the game allocates), `ScriptBoundClass` / `ScriptMemberFn`,
`ScriptFunctionList` (ScriptHandler's 0x400 sorted pointers), `ScriptWatchList`, `ScriptCallArgs` (0x001d2190's
by-value arguments), `ScriptHandlerFields` / `ScriptHandlerView` (0x5494 bytes on 32-bit), with 32-bit layout
checks. A class that has the vftable derives from a `*Fields` record (MSVC and clang's MS ABI put the vfptr at 0,
before a base without one); a source that only reads through a pointer uses the `*View`. include/gen follows:
`Function`'s f_04 / f_08 are `hulk_intptr` (evidence-rn ptr_fields), so the gen `Method<N>` / `Closure<N>` that
~1,200 Invoke sources use agree with the records on i686, x86-64 and arm64 (checked with static_asserts); 30
ScriptHandler-area owners.h stubs (evidence-owners) are `void* vftable; int status;` and a pointer-sized state.

Pitfall: a class that derives from a `*Fields` record and declares a pointer to its own member function before it
is complete gets MSVC's general member-pointer form (16 bytes; 0x001d4830's Method<N> slots grew to 0x30). 0x001d4830
keeps the fields as a member (`ScriptHandlerFields h`) instead; clang rejects `__single_inheritance` there.

### Batch

- ScriptHandler: 0x001d4830 (constructor), 0x001d4c90 (allocation `sizeof(ScriptHandlerView)`), the list
  0x001d1180 / 0x001d1220 / 0x001d1360, 0x001d3410 (destructor), 0x001d22a0 (dispatcher: argc / types from the
  record; its 4-byte argument slots remain), 0x001d2190 (`(name, ScriptCallArgs, L)` instead of one struct with
  the state at the end) with its callers 0x001d3b00 / 0x001d4460, the AddFunction helpers 0x001d4580-0x001d47c0
  (sizeof), the closure constructors 0x001d40d0 / 0x001d4170 / 0x001d4210 / 0x001d3250 / 0x001d4320 / 0x001d43b0
  (name, object and member-function pointer typed), 0x001d0480 / 0x001d04b0 (the name and key as pointers), and
  ~30 members that read the state at +8; 0x001d2790 / 0x001d27b0 call the `__stdcall` 0x001d1010 / 0x001d10e0 on
  64-bit (the 32-bit source keeps the member call that leaves ecx alone).
- The closure family game-wide (helpers cf0-cf3): 316 sources (231 matches, 85 equivalents), every manager's
  registration function and the Method / Closure / Function constructors and initializers: records, typed
  member-function pointers, allocations by sizeof with `HULK_SIZE32`.

### Gates

| | |
|---|---|
| matches | 298 / 298 compare.py MATCH + verify_relocs ok (queue, the batch's headers) |
| equivalents, 3,000 inputs | 100 / 100 equivalent; each at or above its STATUS count, or (0x001e7470 50, 0x001f6990 56, 0x00094fb0 14) equal to the untouched original on the same host |
| `--wine` | 98 / 100; 0x0008e880 and 0x00094fb0 fail identically on the originals |
| `--x64` (informational) | 88 equivalent; fail by design: 0x001d1180 / 0x001d1220 / 0x001d1360 / 0x001d16a0 (pointer-sized list and watch entries past the 32-bit object), 0x000b0500 / 0x001c0cd0 / 0x001ea8b0 (allocation sizes); 4 unsupported, 1 inconclusive |

### Proof

| | control 69791 (HEAD 8310fb004, studio) | proof 70226 (studio, the batch) |
|---|---|---|
| strict link / Wine unbound | 0 / 1,252 | 0 / 1,252 (the same symbols) |
| x87 keep list | 268 | 268, identical |
| play3 checkpoints | 2,012 to 60,330 | `ckpt_gate.py` GATE ok at 2,006 common frames (the known transients only), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 29,556 / 23,559 / 29,548 | **29,488 / 23,297 / 29,480**, all rc 0 |
| macOS start-up | ScriptHandler's constructor at 0x001d1180 (the 32-bit list) | the constructor registers sh_DoString .. sh_GetString and stops in 0x001d46d0 at 0x001d3250, which its source calls by the invented name `Create` (next batch: `FUN_001d3250`); with missing calls continued, CGame's start-up runs through every manager's script registrations to 0x0008ee30 |

HEAD moved during the proof (wine1's d80351e06 / b7354686b: Lua lexer and undump sources, equiv.py); none of
this batch's files.

### Follow-ups

- 0x001d22a0 still packs Lua arguments into 4-byte slots that the Invoke bodies read as `const char**` / `int*`:
  pointer arguments need pointer-width slots on 64-bit (and the vector arguments a layout decision).
- Manager classes in the registration sources keep 32-bit pads (CScenarioManager 0x001cf690 / 0x001cfb20,
  MessageOverlay 0x000d6640, CRenderManager 0x001bb990, CUnlockablesManager 0x00094fb0's `memset(this, 0, 0x2fe * 4)`
  over a pointer array, CFEManager, CControllerManager, CPlatformManager); 0x001c0cd0 allocates its subtitle
  callback (vftable + owner) with the literal 8.
- 0x001a16b0 (LuaAction) passes a chunk pointer to 0x001d2890 through an `int` field and takes the ScriptHandler
  from an `int`-returning 0x001d4c90 declaration.
- 0x001d4530 names its globals `g1_1d4530` / `g2_1d4530` (DAT_004dd6ec / DAT_004dd700) and views +0xc of the latter.
- The aligned allocator 0x0033eb70-0x0033ed20: confirmed Bink's and replaced (bink1, below).

## Library names must hit their table address (libname1, 2026-11-09)

0x0033b7d0 (Lua's math.floor) had been propagated from math.ceil 0x0033b7a0 and called floor under the name
`__ceil_default`. compare.py masks the call and verify_relocs.py only held names that carry an address (`FUN_`, `DAT_`,
the `Foo_000480a0` suffix) to their target, so the wrong name passed (fixed in 741fd13b2).

**The check.** `verify_relocs.check` now reports `libname_address_mismatch` when a C-linkage symbol (`_floor`,
`___ceil_default`, `_x@8`) or a global C++ function (`?floor@@YANN@Z`) has a plain name that the CRT tables
(src/platform/sdl/crt/host_crt_table.h and native_crt_table.h) list in a row with a nonzero address, and the
relocation reaches another address. Rows with address 0 constrain nothing (`malloc` stays the game's allocator in
some sources). `RELOC_OFF=libname` turns it off. Regression: tests/test_verify_relocs.py (the old 0x0033b7d0 fails,
the current one and 0x0033b7a0 pass).

**Table fixes.** A row's address is the entry the game's calls reach: ceil's tree names (`ceil __ceil_default`)
moved from an address-0 row onto 0x003481ba; `_CIpow` 0x00346672 -> 0x00346670 (all 31 calls go to 0x00346670,
two bytes before the body Ghidra split off; nothing calls 0x00346672); the tree name `_atol` moved from 0x003454a6
(no game caller) to 0x003454fe, the 5-byte stub the calls reach. Binding is unchanged: each row's target is the
same host function. tools/wine_conv_check.py's x87-argument helpers gained 0x00346670.

**The scan.** `verify_relocs.py --names OUT --src-root DIR --shard K/N` writes every external name of each source
with the address it reaches (matches/: the relocation map; equivalent/: equiv.py's level-2 mapping). The sweep
over 22,342 matches and 5,138 equivalents (24 queue shards) found 290 names that reach two or more addresses:

| class | count | outcome |
|---|---|---|
| invented per-source names (`Alloc`, `Free`, `g1`, `?Apply@Obj@@`, vftable stand-ins) | 280 | legitimate: each source's own stub; the tree keeps them apart (`fn_` namespaces, per-TU binding) |
| `thunk_FUN_x` reaching another thunk of x (`thunk_FUN_00267090_a`/`_b`, 0x003eba7c for XInitDevices, fastcall spelling) | 6 | legitimate |
| `FUN_0008d690` reaching its thunk 0x00263ea0 (equivalent/0x0013e070, 0x002b3340, through an `equiv-map` line) | 1 | renamed `thunk_FUN_0008d690` |
| `thunk_FUN_00267090` reaching 0x0024e460 / 0x0024e4c0 (matches/0x0024e440, 0x0024e4a0, a propagated deleting-destructor shape) | 2 | renamed `FUN_0024e460` / `FUN_0024e4c0` |
| `free` reaching the game's free thunk 0x0008d340 (matches/0x0012e4d0, 0x001a3e60) | 1 | renamed `thunk_FUN_00267090` |

Library names against the tables: `free` above, and `_CIpow` / `_atol`, fixed in the tables. The wine_link binding
map of control 69791 shows the same set (plus families of `FUN_x(const char*, ...)` calls that are ambiguous only
inside a merged TU, a binding artefact: each source's own relocations are right). The renamed sources bind by
address as before; the matches still MATCH with verify_relocs ok, the two equivalents pass at 3,090 and 2,550
inputs, and `--wine` / `--x64` give the same results as the old sources.

**Proof.** Control 69828 (HEAD 8310fb004, fresh) and proof 70239 (fresh: the tools changed) on studio, play3 to
60000: `ckpt_gate.py` GATE ok, 0 of 2005 common frames differ (the control also gates ok against 69791); Wine unbound
1252 before and after; the link's conv_check report unchanged.

## The Bink allocator is library code (bink1, 2026-11-09)

The "aligned allocator" 0x0033eb70 / 0x0033eb90 / 0x0033ec00 / 0x0033ec30 / 0x0033ed10 / 0x0033ed20 (481 bytes,
six sources, in the low-confidence object `unknown/unk_338d90.cpp` with the Lua libraries) is Bink's, not the
game's. The user approved replacing the Bink library (2026-11-09), so the range is a library span now, like
XAPILIB and LIBCMT: `library/bink_mem.obj` 0x0033eb70-0x0033ed90 in config/splits.json, in every `LIB_SPANS`
table (tools/packet.py, wine_host.py, clang_probe.py, x87_scan.py, fix_function_list.py, platform_map.py,
infer_splits.py, farm/src/farm.ts) and in docs/platform-boundary.md "Where library code lives". Nothing of
the span's code was read beyond identifying its callers.

**Evidence** (link layout, the XBE's call graph and the one game call site only):

- Callers. A scan of every executable section for immediates naming the six functions: 0x0033eb90, 0x0033ec00,
  0x0033ec30, 0x0033ed10 and 0x0033ed20 are called only from the BINK section (0x00364880, 0x00364fe0, 0x003677c0,
  0x00368530, 0x003689d0, 0x00368ae0, 0x00368c20, 0x00368d70, 0x00369810, 0x00369b10, 0x0036a4a0, 0x0036a510) and
  from each other; no game function, data word or vtable names them. 0x0033eb70 is called once, from the movie
  player's init 0x00333b50 (`platform/xbox/movie`), which passes two of the game's own `__stdcall` hooks:
  0x003338a0 (an allocation from the movie heap `DAT_00555ba0`, 16-aligned) and 0x003338c0 (free).
- Shape. All six are `__stdcall` (RAD's convention on x86; the game's own libraries are `__cdecl` / `__thiscall`):
  "store two hooks", then an allocator that calls the first hook (or `malloc`) and records the second in the block's
  header for the free. That is Bink's public `BinkSetMemory(alloc, free)` interface, exactly as the game uses it.
- Layout. The span's `.bss` (`DAT_005660d8` / `DAT_005660dc`, the tables `DAT_00566100` / `DAT_00566180`,
  `DAT_00566200` / `DAT_00566204`) lies between `.bss` words referenced only from the BINK section (0x00565fd8 from
  0x003648a0; 0x005660e0-0x005660f8 from 0x00368660; 0x00566208 from 0x0036ec50): the allocator's object was
  linked with Bink's objects, its code in `.text` (the memory hooks must be callable before the BINK section is
  loaded) while the rest went to the named section. In `.text` the span starts right after Lua's last function
  (luaopen_base 0x0033eb30, game code) and ends at the FFT object `unk_33ed90`.
- Neighbours checked: 0x0033eb30 is luaopen_base (Lua, game); 0x0033ed90 is an FFT twiddle table in
  `unknown/unk_33ed90.cpp` (30 functions, 0x0033ed90-0x003440e0), untouched here. Note for a decision: none of
  those 30 functions has a game caller; the only external callers (of 0x00343e10 and 0x00343f50) are in the BINK
  section (0x00369550). The object is probably Bink's audio transform and would fall under the same rule.

**What changed.**

- Removed (library code is never in the tree): matches/0x0033eb70.cpp, matches/0x0033ec00.cpp,
  matches/0x0033ed10.cpp, equivalent/0x0033eb90.cpp, equivalent/0x0033ec30.cpp, equivalent/0x0033ed20.cpp.
  tools/progress.py counts 6 functions / 481 bytes less game code (27,467 functions; still 100.0% verified).
  docs/game-functions.csv is not regenerated here (another agent holds uncommitted changes to it), so the treemap
  lists the six as game until the next `progress.py --readme`.
- The game's one call, `FUN_0033eb70(alloc, free)` in matches/0x00333b50.cpp, binds like every other library call:
  a row `X(0x0033eb70, BinkSetMemory, ...)` in src/platform/sdl/xdk/library.h and a stand-in
  `hulk_lib_BinkSetMemory` in library.cpp that records the pair (`hulk_lib_bink_memory_hooks`) and never calls
  it: movies decode through FFmpeg (src/platform/sdl/movies/). The Wine link binds the address to the stand-in
  (wine_host.library_shim), the 64-bit links by the address in the name (native_bind;
  tests/native_host/xdk_bind_test.py --target mac: 901 names bound right with the new row).
- The span's statics are library data now (config/data.json: the nine items above owned by `library/bink_mem.obj`,
  so data_gen leaves them out and include/decls/data/engine/unknown.h loses their declarations). No remaining
  source names them.
- gen_tree skips library objects ("verified functions in library objects (not in the tree)"); the hybrid build's
  patch set is matches/ + equivalent/, so the six leave it with their files; hybrid/exclude.txt needs no entry.

**Proof** (studio, play3 to 60,000, limit 14,400). The control is HEAD 5d4b7e82c with its own private data
(`build/bink1/data-ctl`); the proof is the same HEAD plus this change (workspace overlay; HEAD moved to c6b3cbee0 /
96b18cb18 during the runs, neither touching these files).

| | control 70413 | proof 70448 (seed 70413) |
|---|---|---|
| build / map / probe / link stages | 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 (fresh: data.json, splits.json and unknown.h differ) |
| strict link rc / Wine unbound | 0 / 1,252 | 0 / 1,252 (the same symbols; `_FUN_0033eb70@8` is bound, not unbound) |
| library.h code rows bound (wine_host.library_shim) | 9 | 10 (BinkSetMemory) |
| play3 checkpoints | 2,014 to 60,390 | 2,002 to 60,030; `ckpt_gate.py 70413 70448` GATE ok: 0 of 2,002 common frames differ (the known transients 5880, 5910, 34260, 52620, 52650 on both), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (each side's own snapshot and binding map; compiles 70457 / 70450 / 70451 and 70497 / 70498 / 70508) | 29,485 / 23,295 / 29,477 | **29,481 / 23,294 / 29,473**, all links rc 0 (macOS: 4 fewer `FUN_` by address) |

Notes from the runs: the Linux compile (mac2 / mac1) has 226 retarget failures (`FileNotFoundError`, a host
environment issue, the same set on both sides; the Android compile on mac2 shows them too, so the Android proof
compile was re-run on studio, the control's host, where both sides fail only the 3 known front-end TUs). The proof's
tree has one TU more than the control's, `physics/unk_2e6780.iso_002e9c60.cpp` (a build_tree fallback-round
placement, unrelated to this change). tools/native_mac.py's compile reads src/platform/sdl/crt/native_crt_table.h,
which a queue job's clone lacks: ship it with `--files src/platform/sdl/crt/native_crt_table.h=src/platform/sdl/crt/native_crt_table.h`
(build/bink1/scripts/native_jobs.sh).

## The Bink audio transform is library code (bink2, 2026-11-09)

bink1 left a note: the object after its allocator, `unknown/unk_33ed90.cpp` (0x0033ed90-0x003440e0, 30 functions,
20,897 bytes, all in equivalent/), starts with an FFT twiddle-table builder and seemed to have no game caller. The same
evidence as bink1's (the XBE's call graph, the data it names, link layout, calling convention; nothing of the span's
code read beyond identifying callers; build/bink2/scripts/scan.py) confirms it is Bink's audio transform, and the
user had approved treating it like the allocator ("Yes please", 2026-11-09): `library/bink_fft.obj` is a library
span now, in config/splits.json, every `LIB_SPANS` table (tools/packet.py, wine_host.py, clang_probe.py, x87_scan.py,
fix_function_list.py, platform_map.py, infer_splits.py, farm/src/farm.ts; the range-only tables carry one Bink span
0x0033eb70-0x003440e0, the labelled ones a row each) and docs/platform-boundary.md "Where library code lives".

**Evidence.**

- Callers. A scan of every XBE section for `call` / `jmp` rel32 targets and 4-byte immediates naming any of the 30:
  every reference but two is from inside the span (the object calls itself: twiddles -> butterflies -> plans);
  the two external ones are `call 0x00343e10` and `call 0x00343f50` from BINK's 0x00369550. No game function,
  data word or vtable names any of the 30; nothing in `include/`, `src/`, `hybrid/` or another source declared them.
- Data. The span owns no statics (config/data.json has no item for it); its code names only three shared `.rdata`
  constants (`flt_00427608`, `dbl_0042c508`, `dbl_0042d9d0`, each also used by game and XDK code) and nothing in
  `.data` / `.bss`. Nothing to re-own in data.json, nothing for data_gen to drop.
- Shape. The functions take their arguments in registers (`eax`, `ecx`, `edi`; `eax`, `edx`, `esi`; `eax`, `esi`,
  `edx`, `ebx`, ...: the `equiv-conv` lines of the removed sources), not MSVC's `__cdecl` / `__thiscall` /
  `__fastcall`: RAD's hand-scheduled x86. The code is sin/cos twiddle generation, radix-4/8 butterflies and plan
  builders (`FftPlan`, `TwiddleTable` in the removed sources' own names), Bink's audio decoder's transform.
- Layout. In `.text` the span sits between Bink's allocator (0x0033eb70-0x0033ed90, bink1) and LIBCMT
  (0x003440e0-), i.e. among the library objects linked after the game's. 0x00343154-0x003431d0 (124 bytes) is
  code the function list never had (unreached from the game, it calls the span's own helpers): inside the span, so
  it goes with it.

**What changed.**

- Removed (library code is never in the tree; the user approved replacing the Bink library): the 30 sources
  equivalent/0x0033ed90 0x0033eef0 0x0033ef80 0x0033f6d0 0x0033fed0 0x0033ffb0 0x003400e0 0x00340130 0x003401b0
  0x00340a10 0x00341290 0x00341660 0x00341bd0 0x00342180 0x00342800 0x003429f0 0x00342c20 0x00342cc0 0x00342d90
  0x00342e50 0x00342f10 0x003430f0 0x003431d0 0x003435d0 0x00343a70 0x00343b10 0x00343bb0 0x00343ce0 0x00343e10
  0x00343f50 (.cpp), and the two checker regression cases built on 0x0033ed90's source
  (tests/equiv/cases/0x0033ed90_msvc_cast.cpp, 0x0033ed90_native_cast.cpp, with their rows in tests/equiv/regress.py:
  the "MSVC drops an explicit `(float)` cast" rule has no regression case now; 0x00150a10, the other example in
  docs/equivalence.md, passes `--wine` as it stands, so a game-code case is still wanted).
- tools/progress.py: 27,437 game functions / 2.73 MB (30 functions, 20,897 bytes less), 100.0% verified; README
  table by hand (progress.py --readme would rewrite docs/game-functions.csv, which another agent holds), docs/tech-debt.md
  regenerated (four `volatile`-heavy sources of the span leave it), docs/splits.md's unattached list, tools/reach.py's
  script-libs group.
- No platform replacement: no game code calls into the span (the BINK section, whose 0x00369550 does, is replaced
  by the FFmpeg movie player). gen_tree skips library objects; the hybrid build's patch set is matches/ +
  equivalent/, so the 30 leave it with their files.

**Proof** (studio, play3 to 60,000, limit 14,400; control = HEAD 00b141941 with its own private data,
proof = the same HEAD plus this change; the data TUs of both are byte-identical, 1,078 TUs / 18,865 items).

| | control 70622 | proof 70644 (seed 70622) |
|---|---|---|
| build / map / probe / link stages | 0 / 0 / 0 / 0 | 0 / 0 / 0 / 0 (fresh: splits.json differs) |
| strict link rc / Wine unbound | 0 / 1,252 | 0 / 1,252 (the same symbols) |
| tree TUs | 2,652 (3 known front-end failures) | 2,651 (`unknown/unk_33ed90.cpp` gone; the same 3) |
| play3 checkpoints | 2,012 to 60,330 | 2,010 to 60,270; `ckpt_gate.py 70622 70644` GATE ok: 0 of 2,010 common frames differ (the known transients 5880, 5910, 34260, 52620, 52650 on both), PRNG hashes identical |
| arm64 macOS / x86-64 Linux / arm64 Android unbound (each side's own snapshot and binding map; compiles 70645 / 70646 / 70647 and 70661 / 70662 / 70663 on studio, linked locally with `--bindings`) | 29,284 / 29,275 / 29,276 | **29,284 / 29,275 / 29,276**, all links rc 0 |

The native totals are not comparable to bink1's table (its Linux / Android links ran without `--bindings`; these all
pass each side's `bindings.json`). The same control snapshot compiled on mac2 and mac1 gives the same reports and
totals as on studio once the queue ships `src/` (docs/compute.md "Workspaces", task 2 of this session).

## Member-function pointers in the script closures, and the start-up past CGame's registrations (sh2, 2026-11-09)

sh1 left the macOS start-up in 0x001d46d0 at its call to 0x001d3250 under the invented name `Create` (fixed first:
96b18cb18, both MATCH). The user then flagged the registration sources that declare the bound game functions as
`extern void FUN_x()` and store a plain function pointer where the game stores a C++ member-function pointer as tech
debt. This batch types them end to end and continues the start-up.

### The member-function-pointer decision

The game binds `R Owner::f(A...)` to Lua through `Method<N>` / `Closure<N>` objects whose slot at +0x1c holds a
pointer to member function (`T1 (T0::*f_1c)(T2)` in include/gen/global.h) and whose Invoke (vftable slot 2) calls
`(owner->*f)(args)`; a `Function<N>` binds a free function and its Invoke calls the slot `__cdecl`. What a pointer to
member function is depends on the C++ ABI and on what the compiler knows about the class when the pointer type is
first formed (clang, `sizeof`):

| class | i686 MS | x86-64 / arm64 MS | Itanium (x86-64 Linux, arm64 macOS triples) |
|---|---|---|---|
| complete, single inheritance | 4 | 8 | 16 |
| incomplete (forward-declared) | 16 | 24 | 16 |
| multiple inheritance | 8 | 16 | 16 |
| plain function pointer | 4 | 8 | 8 |

Every build of this tree compiles through the MS C++ ABI: MSVC 7.1 and the 32-bit clang Wine build on i686, and the
three native targets through the `*-pc-windows-msvc` front ends of tools/native_mac.py (FRONT) and tools/native_elf.py
(TARGETS front) before the IR is retargeted. So the slot is one code pointer on every build (4 / 8 bytes, the size of
a plain function pointer), `ScriptClosureView`'s `ScriptMemberFn fn` and the gen `Method<N>::f_1c` agree with the
Invoke bodies, and the Invoke's `(obj->*fn)(args)` passes `this` in the first register. The Itanium 16-byte form never
arises; it would if a source were ever compiled for a native triple directly. The plain-pointer sources therefore
worked by that coincidence; the debt was the type: a free function declared where the definition is a member (bound
by the address in the name only), and the helpers' closure views with 32-bit pads (`char pad[0x1c]` + owner, 0x30
bytes on 64-bit for a 0x38 object: the owner written at +0x28, read by Invoke at +0x30).

The rule now: the bound functions are declared as members of their owner with the game's types (`bool
CActorManager::FUN_00024480(const char*, bool)`: the `Closure2<CActorManager, bool, const char*, bool>` instantiation
the original stores, read off the vftable names with tools/packet.py), taken as `&Owner::FUN_x`; the helpers and the
closure constructors take `R (Owner::*)(A...)` (or a source's `Fn_x` typedef of a complete empty `class Owner_x {}`),
the templates keep `R (C::*f)(A...)`; the owner class is complete before any pointer to its members is formed (an
incomplete class would give the 16 / 24-byte form: sh1's pitfall). `Function<N>` bindings keep plain function
pointers, typed `R (__cdecl*)(A...)` where the source was edited (0x000436f0, 0x001b3c50, 0x00087e80); 0x000c0e40's
`StaticFn`, 0x001e7470's EF / OF and 0x001f81c0's 0x001e12b0 are unchanged. include/decls/data/script.h gains
`ScriptMethodView` (a Method<N> alone, 0x20) and `ScriptStaticFn` / `ScriptStaticFunctionView` (a Function<N>, 0x20).

MSVC pushes `&Owner::FUN_x` of a complete single-inheritance class as the function's address, so every match in the
family still matches; verify_relocs sees `function_address_as_data` relocations to the members' mangled names, which
carry the address.

### Batch

- 123 helpers (`Registry::FUN_x(name, owner, fn)`, 12 matches + 111 equivalents; build/sh2/scripts/conv_helpers.py from
  the vftable table build/sh2/helpers.json): the member-function type from the original's closure instantiation, the
  closure specializations on `ScriptFunctionFields` (`Fn fn; Owner* owner;`), allocations `(int)sizeof` with
  `HULK_SIZE32`, `operator new(hulk_uintptr)`.
- 14 registration functions: matches 0x00087e30 (also `Register` -> `FUN_00087d50`, and FUN_001d4c90 returns a pointer),
  0x000d75c0, 0x00106e90; equivalents 0x00031310 (217 members), 0x0007f950, 0x0009dd20, 0x00094fb0, 0x001e7470
  (build/sh2/scripts/conv_gstyle.py: the macro arguments and the helpers' types), 0x0008bf80, 0x000d1720, 0x00087e80,
  0x000d6640, 0x000436f0, 0x001b3c50 by hand. 0x000d6640 binds hud_MessageEx to the `jmp` thunk at 0x000d5f90
  (Ghidra's `thunk_FUN_000d4b60`): as a member it carries an `equiv-map` line for the checker; the native link binds
  the thunk_ name to 0x000d4b60's definition.
- 0x00087e80 (CGame's constructor) stores the game's vftables (DAT_003ffab4, DAT_003ffb50, DAT_003ffb70) instead of
  local classes' virtuals: a local class's vftable is a stub in the 64-bit link (`?dummy@CGame@...` was the start-up's
  slot-0 call).

### Start-up fixes on the way (the continue-mode misses sh1 listed)

- 80 matches named Function's base constructor `Ctor_001d0480`: a constructor of a class named by an address binds only
  as `FUN_<addr>` (native_unbound.name_address "class named fun"), so the class is `FUN_001d0480` now.
- 0x00088530 (CGame's start): owners.h stub `Obj_88530` had `A` / `B` / `D` for FUN_00088020 / FUN_000879c0 / FUN_00087940
  (evidence-owners.json and owners.h edited alike).
- 0x00265c40 calls two `jmp` thunks to the heap's free as `thunk_FUN_00267090_a` / `_b` (0x000fa300's spelling: one name
  for two addresses is an inconsistent relocation); native_unbound.thunk_address now reads the `_a` / `_b` suffix.
- 0x0008ee30 declares `thunk_FUN_00270f90` with the definition's signature (`bool (const char*)`; it was `void (int)`,
  which the IR signature check refuses).
- 0x00270000 (`IB_270000::helper` -> FUN_0026d280), 0x00272b80 / 0x00270f90 (the drive thread's "requests queued" is
  `bool`, as 0x002730c0 returns; the caller said `char`).
- 0x0026f540 and 0x0026f530 (core::XboxDrive's adjustor thunks to its deleting destructor 0x0026f760): explicit 64-bit
  definitions under their own address names, as 0x002786f0 (a compiler-generated adjustor thunk cannot be named).

### Gates

| | |
|---|---|
| matches | 12 helpers + 3 registration functions + 80 `FUN_001d0480` constructors + 0x00265c40, 0x0008ee30, 0x00270000, 0x00088530, 0x00272b80, 0x0026f540, 0x0026f530, 0x0008ecd0, 0x0031ba60, 0x0031ba30, 0x0031ba00, 0x002c3230, 0x00292410: all compare.py MATCH + verify_relocs ok (build/sh2/*lc*.log) |
| helper equivalents (111), 3,000 inputs | 111 / 111 equivalent, 2,991-3,000 inputs each (the originals' STATUS counts: 2,991 / 3,000); `--wine` 111 / 111; `--x64` 111 / 111 fail by design (`[intwidth]`: the member-function-pointer argument is pointer-wide) |
| registration equivalents (11) + 0x00270f90, 0x00266480 | all equivalent at 3,000 inputs or at the untouched original's count on the same host (0x00094fb0 17 / 17, 0x001e7470 50 / 50, 0x0009dd20 1,521 / 1,527, 0x0008bf80 1,107 on mac1 vs the original's 1,502 on mac2); `--wine` 13 / 13 at the originals' counts; `--x64` 11 equivalent, 0x001e7470 unsupported (`type too large: int`, the tool), 0x00270f90 fails identically on the original (a pointer read from 32-bit data) |
| 0x000d6640 | its first run failed level 2: the game binds hud_MessageEx to the `jmp` thunk at 0x000d5f90 and the checker reads a member named `thunk_FUN_000d4b60` as 0x000d4b60; an `equiv-map` line gives the thunk's address; 2,992 inputs |
| iteration (macOS, base sh1's p2 snapshot + map) | i1: the sh1 misses as before (the base map predates 96b18cb18); i2: all of them gone, the `jmp`-thunk allocator 0x00263ea0, `Init`, an `__int64` allocator declaration and a device pointer through `int*` (0x0031ba60 / 0x0031ba00: the crash in 0x002c3230) next; i3: content::LoadInventory's local vftable, 0x00292410's `alloc` / `init`, the D3D object's width; i4: see below |


### Proof

| | control 70495 (bc937de44, studio, fresh) | proof 70588 (studio, bc937de44 + the batch, seed:70495) |
|---|---|---|
| data_gen | 18,874 items (the lua2 data) | 18,874 items, all verified (dg-d2: config/data-ptrs.json + 0x005554a4, 0x00554bd8, 0x0052c2c4 as pointer words; the three data headers regenerate identically on HEAD b2a35cc05, dg-d3) |
| strict link rc / Wine unbound | 0 / 1,252 | 0 / 1,251 (`?dummy@Function4_87e80` gone; the XboxDrive stub names moved namespace) |
| x87 keep list | 268 | 268, identical |
| play3 checkpoints | 2,004 to 60,090 | `ckpt_gate.py` GATE ok: 0 of 2,004 common frames differ, PRNG hashes identical; 2,021 to 60,600 |
| arm64 macOS / x86-64 Linux / arm64 Android unbound | 29,488 / 23,297 / 29,480 (sh1's p2) | **29,055 / 29,040 / 29,047** (bound 15,502 / 15,516 / 15,509), all rc 0; the Linux link now binds by address like the others (sh1's 23,297 / 6,781 bound was the older link) |
| macOS start-up | 0x001d46d0 at `Create` | with the proof's own map: every registration runs (0x001d3250's own base call still said `Init`: batch 2), CGame starts, 0x0026f000 and the pddi device probe run; the start-up stops in pddiDevice::newDisplay (0x0031b830, `Helper_31b830::f`) and, continued, crashes on the null context in 0x00292560; the iterations i5-i8 with batch 2 reach the d3dContext constructor (0x00324e00) and pddiBaseContext (0x0031f410), see below |

HEAD moved during the proof (opt1's 3fb8c284e / b2a35cc05, bink1's fa450f451: the Bink allocator as library code); none of this
batch's files, so the batch is committed on top of them with the control's base as the proof pair's.


### Follow-ups

- The pddi D3D layer (0x0031b520 d3dDisplay, 0x0031b830 / 0x0031b860 / 0x00324e00 d3dDevice::newDisplay / newContext and
  the d3dContext constructor, 0x0031f410 pddiBaseContext): invented class and member names throughout (`Helper::f`,
  `make`, `done`, `StateCache::StateCache`, `vfunc_100`), local classes with their own vftables (stubs in the 64-bit
  link), the D3D object kept in a 32-bit word (d3dDevice +0x10, d3dDisplay +0x0c; the native Direct3D_Object stand-in
  returns 0 today), object sizes as literals (0x14, 0x49c). A pddi record set is the next layout batch: the start-up
  stops there now (below).
- `FUN_001d3250` stays "unbound" in the iteration runs only: the iteration's base map (sh1's p2) still names
  0x001d3250 `Create`, and native_mac.TreeDefs finds the definition through the Wine map's 32-bit symbol; a fresh
  map (the proof's) binds it.
- 0x001d22a0's 4-byte Lua argument slots, the manager classes' 32-bit pads (CScenarioManager, MessageOverlay 0x810,
  HUDOverlay 0x510 in 0x000d75c0, CRenderManager, CFEManager, CControllerManager, CPlatformManager,
  CUnlockablesManager's memset), 0x001c0cd0's literal 8, 0x001a16b0's chunk pointer, 0x001d4530's g1 / g2: untouched
  (not on the start-up path this batch reached).
- Local vftables: the 64-bit link reports 1,776 `unbound: vftable` (per-source `Foo_vftable` stand-ins and the
  vftables of local classes with declared-only virtuals); an object built by such a source carries a zero stub as its
  vftable. The batch stored the game's vftable by address where the start-up tripped (0x00087e80, 0x00266480,
  0x0031b520); the general fix is the link's (bind a source's local vftable to the game's by the Wine map's pairing).


## The pddi context on the tree: names by address and the game's vftables (x64t1, 2026-11-10)

The first 64-bit batch after the merge-once flip: the edits are tree blocks (src/, checked with `tree_tu.py`), the
native builds compile the clang-probe snapshot of a Wine build of the tree. Base: HEAD 8397a3314 (the committed tree),
control 71429 (studio, `--gfx --replay play3 --frames 60000`, private data TUs and a hulk_sdl.lib from a clean archive).
Native on the control's snapshot and map: arm64 macOS / x86-64 Linux / arm64 Android unbound **29,035 / 29,020 / 29,027**
(bound by address 14,706 / 14,720 / 14,713); the macOS start-up stopped in pddiBaseContext's constructor 0x0031f410 at
`vfunc_100` (sh2's stop).

**Iterating needs a fresh binding map.** A name that carries an address (`FUN_0031e610`) binds in the native link only
when the Wine binding map of the same tree knows that name (native_unbound "not verified: the Wine binding map has no
binding of the name"): a local relink against the control's map leaves new names unbound. Each iteration is therefore
a Wine build of the working tree (about 5 minutes on studio with the tree caches), whose snapshot and map the native
builds use; the same build is the batch's proof.

Batch (all on the d3dContext's construction path, 0x0031b860 -> 0x00324e00 -> 0x0031f410):

| function | change | gate |
|---|---|---|
| 0x0031f410 pddiBaseContext ctor (equivalent, wrapped) | the stack set-up / reset calls by address: `FUN_0031e610`, `FUN_0031f190`, `FUN_0031d300` (were `vfunc_100/101/103` of the block's own class, which name no definition) | 3,009 inputs, `--wine` 609 |
| 0x00324e00 d3dContext ctor (match) | the four external constructors as classes named by their address (`FUN_00328fc0` state cache, `FUN_00329430` light pool, `FUN_003224b0` d3dExtFramebufferEffects, `FUN_0032a9f0` d3dSimpleShader); the context's and the eight inline extensions' vftables stored by address (`DAT_00433164`, `DAT_00433324`, ...: a local class's own vftable is a stub in the 64-bit link); the light pool's allocation is `sizeof(Registry_329430)` (`HULK_SIZE32` 0x3cf8) | MATCH, relocs ok |
| 0x00328fc0 state cache (match) | the context parameter is `pure3d::d3dContext*` (was `int`); its reset is `FUN_00328f10` returning void (was `Init`, an invented name returning a pointer) | MATCH, relocs ok |
| 0x00329430 light pool (equivalent) | owner `pure3d::d3dContext*` (was `unsigned`); the record (Element / Entry / Registry_329430) moved to include/platform/xbox/pure3d.h so the allocating TU sizes it | 2,958 inputs, `--wine` 600 |
| 0x003224b0 d3dExtFramebufferEffects ctor (equivalent, wrapped) | owner `pure3d::d3dContext*`; its vftable stored by address (DAT_00433110) | 3,000 inputs, `--wine` 600 |
| 0x0032a9f0 d3dSimpleShader init (match) | context `pure3d::d3dContext*`; the base constructor by address (`FUN_00333520`, was `BaseInit(int)`) | MATCH, relocs ok |

The 23 TUs that include include/platform/xbox/pure3d.h: 560 / 560 matches MATCH with relocations ok, 121 equivalents
compile, the three edited ones re-proven above; re-pinned.

**Proof** 71440 (studio, HEAD + the batch, same inputs as the control): Wine image 2e8232cd = the control's (the
renamed calls and the vftables reach the same addresses), Wine unbound 1,251, x87 keep list 266; `ckpt_gate.py 71429
71440` GATE ok (0 of 2,018 common frames differ, PRNG identical).

**Native after the batch** (proof 71440's snapshot and map): **29,015 / 29,000 / 29,007** unbound. macOS: the
d3dContext constructor runs through its state cache, light pool and the pddiBaseContext constructor, and crashes in
0x0031eef0 (pddiStack<pddiLightingState>'s constructor) calling `FUN_0031e490`, which that block declares as data
(`extern char FUN_0031e490;`, the element constructor passed to the vector-constructor helper 0x00011520): the 64-bit
link stubs the data name and the call jumps into zeros. Android links fail in the shim since mp3's
src/platform/sdl/xdk/snapshot.cpp (`(char*)ap` on a `va_list` that is a struct on AArch64 Linux); the count is still
measured.

**Layouts are the next wall.** The constructors above write the context through their own local layouts, which on
64-bit disagree with include/gen/pure3d.h's (clang `-fdump-record-layouts` on aarch64-pc-windows-msvc: gen's
pddiBaseContext is 0x190 bytes on 64-bit, d3dContext's `f_14c` at 0x190; 0x00324e00's local base is 0x150; gen's
pddiObject has one int where 0x0031bac0 writes two, so gen d3dDevice's `f_08` / `f_0c` land 4 bytes off the
constructor's words; d3dShader 0x00333520 reads the context's state cache at a literal +0x150). The pddi record batch
moves the pddiObject / pddiBaseContext / d3dContext / d3dDevice constructors and readers onto one record per class.

**Batch 2** (one function): 0x0031eef0 (pddiStack<pddiLightingState>'s constructor, equivalent, wrapped) declares the
light constructor it hands to 0x00011520 as a function (`void* __fastcall FUN_0031e490(void* light)`: thiscall, the
element first; it was `extern char FUN_0031e490;`) and stores both vftables by address (DAT_004329a8 the lighting
state's, DAT_004329dc the stack's). 2,752 inputs (the original's 1,747), `--wine` 590, branch coverage 6/6. Proof 71447
(studio, seeded from nothing, same inputs as control 71429): image 2e8232cd again, GATE ok (0 of 2,026 common frames).
macOS (71447's snapshot and map, unbound 29,012): the whole d3dContext constructor runs, then the device set-up's first
texture-stage call crashes in 0x00326b00 (`owners::Obj_326b00::FUN_00326b00`, `this` = 0x100000000) called from
0x00328bf0: the state cache (0x00328fc0) is one object seen through three layouts that disagree on 64-bit
(`Obj_328fc0`: context pointer + handle; `owners::State_328f10`: 8 reserved bytes then `unsigned values08[4]`;
`Material_328bf0`: `Texture* tex[4]` at +8): the reset zeroes four ints and the material reads four pointers. The
state-cache record (one layout for 0x00328fc0, 0x00328f10, 0x00328bf0 and the setters) is next.

Infra note: from about 20:38 mac2's queue base tree for HEAD 0481a154a (`ws/base-1deab2c21708bbc2`) held symlinks to
`~/hulk-permute` (no src/, older tools: `equiv.py --wine` unknown, tools/native_mac.py missing); this batch's jobs ran
pinned to studio.

**Batch 3, the state cache record**: owners::State_328f10 (include/gen/owners.h and its evidence-owners.json entry)
starts with the context pointer and the handle (`void* context; int handle;`, were `char reserved0[8]`) and keeps the
stages' textures as pointers (`void* values08[4]`, were `unsigned`); 0x00328bf0's `Material_328bf0` view starts the same
way, and 0x00324e00 allocates `sizeof(owners::State_328f10)` (`HULK_SIZE32` 0x124). 32-bit objects unchanged (the two
TUs: matches MATCH + relocs ok, equivalents `same` as their standalone builds). The owners.h edit renumbered MSVC's
`$L` labels in src/game/init/dynamic_initializers.cpp, whose two blocks 0x0035c3e0 / 0x0035c4c0 are pinned to `$L`
symbols: `materialize` refused the first proof (71453, "pinned symbol missing") until they were re-pinned; any header
edit that this TU reaches does the same (3 such pins in the tree). Proof 71454 vs control 71429 (studio): image
2e8232cd, GATE ok (0 of 2,002 common frames). macOS (unbound 29,012): the state cache's reset and stage set-up run
(44 imports); the start-up stops in 0x00327e00's block at the base constructor `pddiShader_327e00` (an invented class
name, the d3dShader chain 0x0032a9f0 -> 0x00333520 -> 0x00327e00); continued, pddiBaseContext::vfunc_99 calls
`hulk_x_0031b500` (no verified definition at 0x0031b500) and vfunc_102 dereferences null.

**Batch 4**: 0x00327e00 (pddiBaseShader's constructor, match) names its base by the constructor's address
(`FUN_0031bac0`, pure3d::pddiObject: was `pddiShader_327e00`) and stores pddiBaseShader's vftable by address
(DAT_0043359c); MATCH, relocs ok. tools/native_mac.py `TreeDefs` (the definition behind each slot of the game
vftables the link emits) now falls back to the one 64-bit function of the same qualified name when the demangled forms
differ in types (a `hulk_freg` result is float on i686 and double on 64-bit: d3dDisplay::vfunc_16 0x0031b500 was the
start-up's `hulk_x_0031b500`), the rule native_unbound.Defs already uses for the address bindings: vftable slots bound
23,102 -> 23,826, `hulk_x_` slots 4,338 -> 3,614 (macOS, same snapshot). Proof 71456 vs control 71429 (studio): image
2e8232cd, GATE ok (0 of 2,026 common frames).

Native on 71456's snapshot and map: **29,010 / 28,995 / 29,002** unbound (Android metric 29,649; its shim still fails on
snapshot.cpp). macOS: no missing name on the path any more; the d3dContext's construction completes and
pddiBaseContext::vfunc_99 (0x0031cb60, wrapped) -> vfunc_102 dereferences null: the context's layout (0x00324e00's and
0x0031f410's local views vs include/gen/pure3d.h's pddiBaseContext / d3dContext, see above) is the next stop.

**Batch 5**: the pddiStack views of 0x0031f190 (vfunc_101: `StackA`..`StackE`) and 0x0031f290 (`StateStack_31f290`)
start with the vftable pointer and the capacity (were `char pad[8]` / `int field_00`): on 64-bit they read the
capacity as the depth and the items 4 bytes off. 32-bit objects unchanged (matches MATCH + relocs ok, equivalents
`same`). Proof 71460 vs control 71429 (studio): image 2e8232cd, GATE ok (0 of 2,026). Native: 29,010 / 28,995 / 29,002.
macOS still stops in pddiBaseContext::vfunc_102 (0x0031d2b0), now on a 32-bit-looking address read through a state's
vftable: the states are built by 0x0031ed40 / 0x0031ee00 / 0x0031efd0 / 0x0031f0a0 with local classes' own vftables
(stubs in the 64-bit link) and indexed with 32-bit strides (`index * 0x34` etc. in 0x0031f190). Next: those four
constructors store the game's vftables by address (as 0x0031eef0 does), the strides become `sizeof` of shared state
records.

## The pddi state stacks on records, and the function-as-data names (x64t2, 2026-11-10)

x64t1's follow-up. Control 71466 (studio, HEAD 65d7307ee, `--gfx --replay play3 --frames 60000`, data TUs and
hulk_sdl.lib copied privately from the fresh shared inputs): image 2e8232cd. Seeding a proof from a tree-mode control
is not possible (the control has no tree-state.json), so the proofs are fresh builds on the same host.

**Batch 1**

| function | change | gate |
|---|---|---|
| 0x0031ed40 / 0x0031ee00 (match) / 0x0031efd0 / 0x0031f0a0, the pddiStack constructors of the view, render, fog and stencil states | the stack's and the state's vftables stored by address (DAT_004329cc / DAT_00432998, DAT_004329d4 / DAT_004329a0, DAT_004329e4 / DAT_004329b0, DAT_004329ec / DAT_004329b8; were the local classes' own, stubs in the 64-bit link); the allocation is `count * sizeof(state)` (`HULK_SIZE32` 0x34 / 0x1c / 20 / 36) | 32-bit code unchanged (compare listing identical to HEAD's); 0x0031ee00 MATCH, relocs ok; the equivalents re-run anyway: 2,795 inputs, `--wine` 601 |
| 0x0031eef0 (lighting stack) | `count * sizeof(pddiLightingState)` (was 0x3ec) | unchanged code; 2,752 / `--wine` 590 |
| 0x0031f190 vfunc_101 | StackA..E hold typed state pointers (the shared records StateB_31f290 view, StateA_31f290 render, StateC lighting, StateD fog, StateE stencil), the current-state pointers are `data + index` (were `index * 0x34`, `0x1c`, `0x3ec`, `20`, `36`); the records start with `void* vftable` | unchanged code; 3,000 / `--wine` 600 |
| 0x0031cb60 vfunc_99 (default states) | merged onto gen's pddiBaseContext: writes through `f_48`..`f_58` and the display `f_0c` (its own class read them at 32-bit offsets after an 8-byte pad); the state views start with `void* vftable` (were `int reserved`); vfunc_102 is called through a slot view taking `int` (gen's takes `unsigned char`, which pushes 0xff for -1). New symbol pinned. | 2,922 inputs, `--wine` 599 |
| the 12 `extern char FUN_x;` function-as-data names (TankLocomotionAction, ProjectileMissile, unk_1f9530, CompressedQuaternion3, unk_28b970) | function declarations: element constructors `void* __fastcall FUN_x(void* element)` (0x00011090, 0x00011450, 0x000115b0, 0x00289ed0, 0x00289ef0, 0x001db770), `extern "C"` 0x0027af00 (fastcall) and 0x0027af50 as defined, 0x001f92b0 (compare) and the TU's own `extern "C"` 0x001f92f0; the pointers are passed as `(void*)&FUN_x` | matches MATCH + relocs ok; the 9 equivalents that use them have unchanged code |
| src/platform/sdl/xdk/snapshot.cpp `snap_log` | `__builtin_vsnprintf(..., ap)` on non-Windows hosts (the `(char*)ap` cast does not compile where `va_list` is a struct: AArch64 Linux); the Wine build keeps msvcrt's | Android shim compiles |

Proofs: 71482 (the stack constructors + snapshot.cpp) and 71487 (the whole batch), studio: image 2e8232cd = the
control's, `ckpt_gate.py 71466 71487` GATE ok (0 of 2,020 common frames differ).

Native on 71487's snapshot and map: arm64 macOS / x86-64 Linux / arm64 Android unbound **28,990 / 28,975 / 28,982**
(were 29,010 / 28,995 / 29,002). **Android links again** (lld rc 0, libmain.so; the shim compiles). macOS: the context's
default states are applied (vfunc_99 -> vfunc_102 -> each state's vfunc_0, 47 imports) and the start-up stops in
d3dContext::vfunc_109 (0x00323ee0, the projection set-up) reading `f_154` (the display) as 0x1900000004: the d3dContext
constructor 0x00324e00 lays its own fields after a local base of 0x150 bytes on 64-bit, gen's d3dContext puts them after
gen's pddiBaseContext (0x190 on 64-bit); the same holds for the pddiBaseContext constructor 0x0031f410's local view
(display at +0x10 on 64-bit, gen's `f_0c` at +0x18). The context layouts are next (one record per class).

**Batch 2, the context records.** One layout per class, gen's, for the pddi objects on the d3dContext's path:

| where | change | gate |
|---|---|---|
| include/gen/pure3d.h pddiObject | `int f_08` (0x0031bac0 writes both words: 0, then 1); the derived classes' own word at +8 removed (pddiBaseShader, pddiBaseContext, d3dDevice, d3dDisplay, d3dPrimBuffer, d3dTexture); evidence-rn.json follows | 32-bit layouts of all 381 classes of the header identical apart from the seven field-less bases growing 8 -> 12 (clang `-fdump-record-layouts` on i686-pc-windows-msvc, before/after); on 64-bit the derived fields move 4 or 8 bytes down to where the constructors write them |
| gen pddiBaseContext | the five matrix stacks `void* f_20..f_30` (were inside `_pad_1c`) | as above |
| gen d3dContext | `void* f_204` (the prim stream 0x00320d30 creates; was `int`) | as above |
| 0x0031f410 pddiBaseContext ctor (equivalent) | writes gen's fields (display `f_0c`, `f_10`, `f_14..f_58` cleared, identity matrix `_pad_5c`, `f_bc`, `f_c0`, 12 words at +0xfc, `f_144`, `f_148`/+0x149); vftable by address (DAT_004327cc) | 3,009 inputs, `--wine` 609 |
| 0x0031e610 vfunc_100 (equivalent) | the five matrix stacks into `f_20..f_30` (its view had a 32-byte pad, 8 bytes short on 64-bit); the stacks' vftables by address (DAT_004327b0, DAT_004327c0) | 2,986, `--wine` 619 |
| 0x0031d300 vfunc_103 (match) | gen's fields instead of literal offsets 0xa4..0xf8 (on 64-bit they fell inside the identity matrix) | MATCH, relocs ok |
| 0x00324e00 d3dContext ctor (match) | the base is `sizeof(pure3d::pddiBaseContext)` (`HULK_SIZE32` 0x14c), so the context's fields start at gen's `f_14c` on 64-bit too; `f204` a pointer | MATCH, relocs ok |
| 0x00333520 d3dShader ctor (equivalent, isolated TU) | the owner is gen's d3dContext, its state cache read as `f_150` (a pointer; was a literal +0x150 into an `unsigned`); vftable by address (DAT_00433ffc); wrapped in `fn_00333520` (new pin) | 3,002, `--wine` 602 |
| 0x00320d30 (equivalent) | the Renderer view lays its fields like gen's d3dContext (base `sizeof(pddiBaseContext)`, the display at `f_154`, the formats, the prim stream at `f_204`); the display's format word behind its vftable | 3,002, `--wine` 602 |
| 0x00321860 d3dContext::vfunc_30 (match) | returns `(int)(hulk_intptr)f_204` (the slot's result is `int` in gen's signature: truncated on 64-bit, a follow-up) | MATCH, relocs ok |
| 0x0031eab0 / 0x0031eb70 (matches) | the view/lighting state copies start with `void* vftable` (owners::Obj_31eb70 and its evidence entry) | MATCH, relocs ok |

The 156 TUs that include gen/pure3d.h: 2,232 matches MATCH with relocations ok, 659 equivalents compile (tree_tu verify).

Proof 71508 (studio, the batch) vs control 71466: image 141d7b7a (the 32-bit clang code of the re-proven equivalents
changed), GATE ok (0 of 2,022 common frames differ), x87 keep list 266. Native on 71508's snapshot and map:
**28,979 / 28,964 / 28,971** unbound; Android links. macOS: the d3dContext's construction and default states complete,
0x00320d30 (the device format probe) runs, and the start-up stops in the d3dPrimStream constructor 0x0031bfa0
(its owner view reads the display through a 32-bit offset). Many more local views of the d3dContext keep a literal
`char pad[0x154]` before the display (d3dExtFramebufferEffects.cpp, d3dRefractVertexShader.cpp: about 15): each needs
gen's offsets (a base of `sizeof(pure3d::pddiBaseContext)`) as it comes up.

**Batch 3, the d3dPrimStream record.** The prim stream's five views in src/platform/xbox/pure3d/d3dDevice.cpp
(0x0031bfa0 the constructor, a match; 0x0031bcf0 its release, a match; 0x0031bd30, 0x0031be40 vfunc_0, 0x0031c080
vfunc_1, equivalents) keep one layout with the record's pointers as pointers: +8..+0x14 the vertex component pointers,
+0x124 the context, +0x12c the vertex buffers (`void**`: the XDK's CreateVertexBuffer2 returns a pointer-sized handle),
+0x130 the current buffer, +0x150 the input, +0x154 / +0x158 the resources (were `int`s and pads in some views). The
constructor stores the vftable by address (DAT_00432578) and its owner view follows gen's d3dContext (the display at
`f_154`, the display's word +0x10 behind its vftable). gen d3dPrimStream follows (evidence-rn.json). 32-bit code
unchanged (the matches MATCH with relocations ok, the equivalents' listings identical to before); gen's 32-bit layout
of d3dPrimStream unchanged (clang record dump); the 156 gen/pure3d.h TUs verify as before.

Proof 71512 vs control 71466 (studio): image 141d7b7a (= batch 2's), GATE ok (0 of 2,006). macOS (unbound 28,979):
the prim stream is built and its vertex buffers created (48 imports); the start-up now stops in the projection set-up's
viewport call 0x00321520 (`GetViewport` / `SetViewport` declared under invented names in the shared namespace, not as
the XDK's D3DDevice_ functions: unbound), and continued, in d3dContext::vfunc_54 (0x003219f0, a local view with the
base call by its local name and the state cache at a literal +0x150). The context's state accessors in
src/engine/pure3d/pddiBaseContext.cpp (vfunc_15..vfunc_90, about 50) read the states at 32-bit offsets behind their
vftables (`(char*)state + 0xc`): the next sweep.

**Batch 4, the context's state accessors.** pddiBaseContext's accessors read the current states (`f_48` view, `f_4c`
render, `f_50` lighting, `f_54` fog, `f_58` stencil) at 32-bit offsets (`(char*)state + 0xc`), which on 64-bit land 4
bytes short (each state starts with its vftable pointer). src/engine/pure3d/pddiBaseContext.cpp now names that once:
`HULK_STATE_AT(state, k)` (byte `k`, a 32-bit offset, of a state record: `+ sizeof(void*) - 4` on 64-bit, nothing on
32-bit) and `HULK_CTX_STATE(self, f)` (a current-state pointer through gen's pddiBaseContext from a block's own view
of the context). 47 accessors (vfunc_6..vfunc_81, matches) use it, 10 wrapped views drop their `char pad[0x48..0x58]`
for `HULK_CTX_STATE` (re-reading the pointer per access, as the originals do), the pop vfunc_88 (0x0031e9b0) indexes the
stacks by `sizeof` of the state records and its stack view starts with the vftable. In
src/platform/xbox/pure3d/d3dExtFramebufferEffects.cpp: the viewport set-up 0x00321520 calls the XDK's
`D3D8::D3DDevice_GetViewport` / `D3DDevice_SetViewport` (were invented names, unbound natively) on gen's d3dContext
layout (`f_16c`), and d3dContext::vfunc_54 (0x003219f0) calls its base by address (`FUN_0031def0`) and reads the
state cache's flag through owners::State_328f10. All 200 matches of the two TUs MATCH with relocations ok; every
equivalent's listing is identical to before. Left: pddiBaseContext::vfunc_8 / vfunc_10 store a `void*` (gen's
signature) into the view state's 4-byte depth / colour words: the signatures, not the layout, are wrong there.

Proof 71514 vs control 71466 (studio): image 141d7b7a, GATE ok (0 of 2,021). macOS (unbound 28,975): the projection
set-up and the context's render-state set-up run (51 imports); the start-up stops at d3dContext::vfunc_56
(0x00321a30): the d3dContext overrides 0x00321990..0x00321ce0 call their pddiBaseContext bases by local names and the
render-state setters under invented names (`SetStencilEnable`, `SetFog`, `D3D8_D3DDevice_SetRenderState_Simple`,
18 names). Continued past those, the start-up leaves the pddi set-up and crashes in 0x0028f800 (`Widget_28f800`).

**Batch 5, the d3dContext's render-state overrides.** The overrides 0x00321990..0x00321ce0 (vfunc_35, 56, 58, 60,
62, 64, 66, 68, 70, 72, 74, 76, 78, 80; matches) call their pddiBaseContext bases by address (`FUN_0031d910`,
`FUN_0031df10`, ... `FUN_0031e120`: their local `pddiBaseContext::vfunc_N` named no definition) and the XDK by its
own names (`D3DDevice_SetRenderState_ZEnable` / `_StencilEnable` / `_StencilFail` / `_FogColor` /
`_SetRenderState_Simple`; were `SetStencilEnable`, `SetStencil`, `SetFog`, `D3D8_D3DDevice_...`, a fastcall member of a
fake object at 0x4035c). A name bound by its address must also carry the definition's signature (the native link
checks the IR signature: tools/native_mac.py's addr-why.json says "ABI mismatch" otherwise): the bases take
`unsigned char` / `unsigned long` / `int` as defined, and 0x00320d30's call of 0x00320c60 is a static member (the
definition takes no object; 0x00320d30 re-proven: 3,002 inputs, `--wine` 602). pddiBaseContext::vfunc_35 (0x0031d910)
stores the ambient colour through `HULK_CTX_STATE` / `HULK_STATE_AT` (its view had a 32-bit pad); gen's slot passes
that colour as a `void*`, the override converts it. Matches MATCH with relocations ok; the other equivalents unchanged.

Proof 71522 vs control 71466 (studio): image 6401bceb, GATE ok (0 of 2,017 common frames differ). Native on 71522's
snapshot and map: **28,952 / 28,937 / 28,944** unbound (session start 29,010 / 28,995 / 29,002); Android links.
macOS: no missing name left on the pddi path; the device, display, context, default states and render states are set
up (56 imports) and the start-up stops in the Pure3D context's constructor 0x0028f800 (`Widget_28f800`, called by
0x00292560 with the device's info block as its third object): the next stop, with 0x00292560's `FUN_0008d690(0xf8)`
(a 32-bit instance size) beside it.

## The front-end failures, the compile gate and the address renames (ren1, 2026-11-11)

docs/native-unbound-plan.md's batches 1 and 2 (plan1). Base HEAD 77214ee51; control 71527 (studio, fresh, `--gfx --replay
play3 --frames 60000`, private copies of the fresh data TUs and hulk_sdl.lib): image 6401bceb (= x64t2's 71522, the same
tree). Native on that tree: arm64 macOS / x86-64 Linux / arm64 Android unbound **28,952 / 28,937 / 28,944**.

**B0, the two TUs the 64-bit front end rejected.**
- src/engine/fight/Track.cpp, fight::Track::vfunc_3 (0x00236c50, equivalent): `FUN_002672f0((*(hulk_uintptr*)&DAT_004ca290), 0, 0)`
  was ambiguous on 64-bit between the TU's `extern "C"` (int, int, int) and C++ (unsigned int, int, int) declarations.
  The C++ declaration now takes `const char*` (the definition, 0x002672f0, hashes a string) and the call passes the
  string pointer `DAT_004ca290` / `DAT_004ca294` itself: the same 4-byte load on 32-bit, the whole pointer on 64-bit.
- src/game/global/CSoundSequence.GS.cpp:63 (0x001e8d40, equivalent): the `int*` parameter of the local
  `Manager_1e8d40::FUN_00265920` takes `(int*)&DAT_004e3694` (was `hulk_intptr*`, which does not convert on 64-bit).
- 32-bit: both equivalents' code unchanged (compare listings identical to HEAD's), every match of the two TUs MATCH with
  relocations ok. Proof 71528 vs control 71527 (studio): image 6401bceb, `ckpt_gate.py` GATE ok (0 of 2,022 common
  frames differ).
- Native (71528's snapshot and map): **28,899 / 28,884 / 28,891**. Track.cpp's 15 definitions are in the link again;
  their invented callers are B2 names for the rename below.

**The compile gate.** A TU that fails the native compile (front end, retarget or back end) used to drop out of the link
silently with every definition it has. `tools/native_mac.py` / `native_elf.py link` now refuse a compile report with a
failed tree or data TU (exit 2, each failure listed on stderr; `--allow-compile-failures` links without them, with the
same list), and `compile` lists the failures.

**The address renames (B1 / B2 / B2b), in five commits by directory.** An invented callee or data name that the Wine
binding map binds to one address A takes the address: functions `<leaf>_<A>` (the suffix convention; `Fn<leaf>_<A>`
for a one-letter leaf), data `hulk_at_<A>`; the `jmp` thunks to free / alloc (B1) the same way, `<leaf>_<thunk>` (the
native link binds a thunk's name to its target's definition, verify_relocs holds it to the thunk). The rewriter is
build/ren1/scripts/rename2.py (plan1's prototype made a tool run):
- input: the macOS link's unbound names classified on B0's proof (71528's snapshot and map; plan1's classify2.py);
- libclang on the native front end's target, cursors by their 64-bit mangled name, references by canonical declaration;
  a rename is made only where every site spells the name in the TU;
- skipped: operators (166), names declared or referenced in a header (1,685: owners.h / include/gen, a header batch),
  a new name already declared in the same scope (623), names in an `equiv-map` / `equiv-conv` line (2);
- every edited TU parsed again for aarch64 and i686 (`#if` branches); a rename named in an error is dropped;
- each TU in its own process with a time limit; libclang crashed on six TUs (Clip_2.cpp, unk_23fa40.cpp,
  DrawableContainer.cpp, ExpressionGroupLoader.cpp, ParticleController.cpp, TextBible.cpp), which keep their names;
- left alone: x64t3's pddi / d3d / Pure3D start-up TUs, the TUs of the replay-pin functions, B0's two TUs.

**The 32-bit gate (every edited TU, queue jobs; build/ren1/scripts/objcmp.py).** The TU's MSVC object before and after
must have byte-identical sections and the same relocations, with the relocation targets paired one to one and every
changed pair a rename (MSVC's `$L` / `$T` labels may renumber: 16 TUs); then tree_tu's check `--relocs` must give each
match the same status as before. The first round failed nine TUs on verify_relocs' `name_address_mismatch`: a C name
(`release`, `Init`, `Release`, `Free`) is one symbol for every TU, the map binds it to one address, and a call in that
TU reached another (free's `jmp` thunk instead of free; 0x0027af50 vs another helper). Those renames were dropped in
those TUs. ProjectileGroundShockwave.cpp (a call in a `__clang__` / `#else` branch only MSVC sees) keeps its names.
Final: **9,860 renames in 1,441 TUs** (two TUs another agent is editing left out), all objects identical modulo the renames, every match MATCH with relocations
ok as before; equivalents' objects identical, so their proofs carry over (no `equiv-map` line names a renamed symbol).

Base HEAD 652d16407 (x64t3's batch 1 landed meanwhile); control 71585 (studio, fresh): image 1155f411. The proofs
are seeded from it, each with renames 1..k (`--gfx --replay play3 --frames 60000`). From the second commit on the image
is f900b656: CSPHulkPropLoader.cpp's `_atol` is now `Fnatol_003454fe` (the CRT's atol, which the Wine link binds to
the host's), which reorders three import thunks (atol, floor, `__RTtypeid`) in the image; the 67 calls that differ
reach the same named thunks (build/ren1/scripts/imgdiff.py), the PE checksum follows.

| commit | TUs / renames | proof vs 71585 | image | native unbound macOS / Linux / Android |
|---|---|---|---|---|
| (before: 652d16407) | | | 1155f411 | 28,899 / 28,884 / 28,891 |
| renames 1/5, src/engine | 334 / 2,179 | 71598, GATE ok (0 of 2,029) | 1155f411 | 27,256 / 27,240 / 27,248 |
| renames 2/5, src/game/global | 485 / 2,923 | 71599, GATE ok (0 of 2,012) | f900b656 | 25,236 / 25,216 / 25,227 |
| renames 3/5, src/game/hulkfight/motion | 346 / 1,923 | 71600, GATE ok (0 of 2,002) | f900b656 | 23,948 / 23,928 / 23,939 |
| renames 4/5, src/game/hulkfight (ai, scenario, top level) | 177 / 1,372 | 71601, GATE ok (0 of 2,013) | f900b656 | 22,984 / 22,964 / 22,975 |
| renames 5/5, src/game (unknown, Render, init, ...) | 99 / 1,463 | 71602, GATE ok (0 of 2,031) | f900b656 | **22,146 / 22,126 / 22,137** |

All five: **28,899 / 28,884 / 28,891 -> 22,146 / 22,126 / 22,137** (-6,753 / -6,758 / -6,754; plan1's prototype measured
-6,130). The renamed names that do not bind yet carry an address now and show their real reason in addr-why.json (an
IR signature that differs: B6b; data declared wider than its item). A last proof of everything on HEAD ebc5fb247 (with
x64t3's batch 2) plus renames 4 and 5: 71627 vs control 71585, GATE ok (0 of 2,032 common frames differ; image 824d4f66, x64t3's code changes included).
Left for later batches: the 1,685 header-declared names (owners.h / include/gen), constructors / destructors of stub
classes (the class-level rename), the CRT routines under invented C++ names (`__RTDynamicCast` callers: renaming to the
CRT name needs `extern "C"`), the six TUs libclang crashed on, ProjectileGroundShockwave.cpp.

**Slot names verified by their vftable slot (the user's rule, 2026-11-11).** The Wine binding map has no binding of a
virtual member's name: the Wine link aliases the slots of local vftables and never records the slot functions. So a
stub virtual named by its slot's address (`v4_00038290`, batch 5 of the plan) stayed "not verified: the Wine binding map
has no binding of the name". tools/native_unbound.py now verifies such a name the way verify_relocs verifies a name with
an address (the relocation's original target is the address the name says), on the vftable's relocations:
- the native compiles write `<obj>.vt.json` beside each object: every local vftable's slots (`vftable_slots()`, from the
  retargeted IR);
- `SlotProof`: a code-address name (`FUN_` / suffix) the map has no binding of is verified when it sits in a local
  vftable slot, the map binds that local vftable to a game vftable V (relocation position or equiv.py), slot k is
  inside V's item (config/data.json) and the XBE word at V + 4k is the name's address, for every slot that holds it;
- the binding is then plan_link's as for any name (the tree's definition at that address, with the same IR
  signature): `bound (...), the name verified by its vftable slots`. Nothing is redirected; a name only called, or in
  a slot whose game word differs, stays unverified. Address-only references with a different declared signature are
  not accepted (the user declined that rule).
- Today no stub virtual carries its slot's address, so the counts do not move (measured on B0's snapshot: macOS 28,899
  with and without the rule); the slot-naming batch is what it enables. Test: tests/native_host/native_unbound_test.py.

## The device, Pure3D's context and the matrix stacks on records (x64t3, 2026-11-11)

x64t2's follow-up. Controls on studio (`--gfx --replay play3 --frames 60000`, data TUs and hulk_sdl.lib copied
privately): 71526 (HEAD 77214ee51) and 71540 (HEAD 3a1d62e88), both image 6401bceb.

**Seeding in tree mode.** A tree-source build wrote no `nb-out/tree-state.json`, so `--state seed:CONTROL` refused
every control built since the merge-once flip. tools/wine_build_run.py now saves the tree's state after either build
mode (`save_tree_state()`; materialize's is empty) and decides a tree-mode seed by `tree_seed_decision()`: taken when
the control's state travelled and the toolchain is the same (submit already pins the control's host). There is no
fallback state to carry, so no source comparison is needed (seed_decision()'s include/ rule would refuse every batch
that touches a header). docs/compute.md "Seeding" says so. Proof 71536 (submitted seeded from 71526, before
`tree_seed_decision()`: the host fell back to fresh): GATE ok; proof 71541 (seeded from 71540): `decision.seed` =
71540, GATE ok.

**Batch 1**

| where | change | gate |
|---|---|---|
| include/gen/pure3d.h pddiDevice / d3dDevice | slot 4 `vfunc_4(void*)` (fills a version record), slot 5 `vfunc_5(void*)` (the current render context); d3dDevice's `hulk_intptr f_10` (the D3D object; size 0x14 as 0x0031ba60 allocates) | 32-bit layouts unchanged apart from d3dDevice 0x10 -> 0x14 (clang record dump before/after, i686-pc-windows-msvc) |
| 0x0031b7d0 d3dDevice::vfunc_4 (match) | the device's member (was a free `__stdcall vfunc_4(char*)`: on 64-bit it took the device as the record and wrote 18, 11 over its vftable, the start-up's crash in 0x0028f800 at 0xb00000012) | MATCH, relocs ok (new pin) |
| 0x0031b810 vfunc_5, 0x0031b830 vfunc_7, 0x0031b9d0 vfunc_11, 0x0031ba00 (ctor), 0x0031ba60 (matches) | gen's f_0c / f_10 instead of 32-bit offsets; the device allocated as `sizeof(pure3d::d3dDevice)` | MATCH, relocs ok |
| include/gen/owners.h X_28f9a0 | Pure3D's context (DAT_0052c2b4) as one record: helper, three matrices, the colour words, the device / render context / display pointers, the two extension words (`hulk_intptr`), the flag; X_28fa30's word a pointer; Obj_28fad0 derives from it | 32-bit offsets unchanged (Obj_28fad0 0xf0 -> 0xf8) |
| src/engine/pure3d/unk_28f800.cpp: 0x0028f800 (ctor), 0x0028f920, 0x0028fa40, 0x0028fad0, 0x0028faf0 (matches), 0x0028faa0 (equivalent) | the context's views derive from the record (were pads of 0xe0 / 0xe8 bytes) | MATCH, relocs ok; 0x0028faa0 same code |
| 0x00292560 (match) | allocates `sizeof(owners::X_28f9a0)` (`HULK_SIZE32` 0xf8; was 0xf8) and reads the device / context / display through the record | MATCH, relocs ok |
| gen d3dContext `_pad_424` | `void* f_424..f_444`, the nine extensions 0x00324e00 creates (f_448 now where the constructor writes it on 64-bit); slot 89 returns `hulk_intptr` (pddiRenderContext, pddiBaseContext, d3dContext) | 32-bit layout unchanged |
| 0x00321ea0 d3dContext::vfunc_89 (equivalent) | reads gen's f_424..f_448, returns `hulk_intptr` | same code |
| src/engine/pure3d/pddiBaseContext.cpp matrix stacks | `HULK_CTX_MSTACK(self, i)`: stack i (gen f_20..f_30) as the record 0x0031e610 builds (vftable, capacity, top, matrices); vfunc_13 / 14 / 16 / 17 / 18 (matches), vfunc_93 / 15 / 21 / 22 (equivalents) use it (their views had a 0x1c-byte pad and 32-bit matrix pointers); vfunc_13 calls the identity by member (was an `int` fastcall) | MATCH, relocs ok; equivalents same code |
| vfunc_19 / 20 (+0x5c), vfunc_25 / 55 / 71 (matches) | gen's `_pad_5c` matrix; the view / render / stencil state words through `HULK_STATE_AT` | MATCH, relocs ok |
| 0x00323eb0 d3dContext::vfunc_108 (match), 0x00323ee0 vfunc_109 (equivalent) | the matrix stack record via gen's f_20; the view state's vftable before its words | MATCH; same code |

The 160 TUs that include gen/pure3d.h or use the context record: 2,290 matches MATCH with relocations ok, 684
equivalents compile. Proof 71541 vs control 71540 (studio, seeded): image 1155f411, GATE ok (0 of 2,014 common frames
differ).

Native on 71541's snapshot and map (HEAD 3a1d62e88, which also has ren1's B0 front-end fixes): arm64 macOS / x86-64
Linux / arm64 Android unbound **28,899 / 28,884 / 28,891** (control 71526: 28,952 / 28,937 / 28,944, Linux and Android
then linked without ren1's two TUs). macOS: Pure3D's context is constructed (the version record lands in the caller's
local, the device keeps its vftable) and its helper's matrix set-up runs; the start-up stops in 0x00292560 at
`Object::FUN_0028f980` (an empty function the context calls as a member, defined free: ABI mismatch, unbound) and,
continued, in 0x002a3130 (`alloc` for the thunk 0x00263ea0, an invented name; then the simple shader's construction
through the device's slot 11, whose result gen declares `void` and whose context argument is an `int`).

Left from x64t2's list: pddiBaseContext::vfunc_8 / vfunc_10 are the clear depth (`float`) and clear stencil (`int`):
the 32-bit code of `float` / `int` signatures is identical (MATCH tried), but src/platform/sdl/pddi (bgfx_pddi.h,
game_base.h) overrides and forwards both with `void*`, so the signature change has to land with the bgfx layer's (a
shared, stamped build input). d3dContext::vfunc_30 still returns its prim stream as `int`.

**Batch 2, the context's first shader.** After its construction, Pure3D's context builds the simple shader through
the device (0x002a3130 -> 0x0028edb0 -> pddiDevice slot 11 -> the factory table 0x00327c70 -> 0x00327e90):

| where | change | gate |
|---|---|---|
| 0x0028f980 (match) | a member of the context (`Widget_28f800`; 0x00292560 calls it on the new context): was a free function, an ABI mismatch natively | MATCH, relocs ok (new pin) |
| 0x002a3130 (match) | the allocator's jmp thunk by its address (`FUN_00263ea0`, was `alloc`) and the shader's constructor by its address (`FUN_0028edb0`, was `build`): both unbound | MATCH, relocs ok |
| 0x0028edb0 Shader ctor (match) | the base constructor named by its address (`FUN_0027b070`, was `Entity_28edb0`), the device read from DAT_0052c2a0 (was `gManager_28edb0`, an invented data name) | MATCH, relocs ok |
| gen pddiDevice / d3dDevice slot 11 | `void* vfunc_11(const char*, int)` (a shader by name; was `void (int, int)`); 0x0031b9d0 returns the lookup's shader and passes the context as a pointer | MATCH, relocs ok (new pin) |
| 0x00327c70 (match), 0x00327c20 (equivalent) | the factory table's entries are the data TU's record (name, the factory pointer-sized, a word); the lookup takes the context and returns the shader as pointers | MATCH; same code |
| 0x00328130 (match) | the 16 factories it registers declared as defined (namespace `factories_328130`; the `void()` declarations were overloads without definitions) | MATCH, relocs ok |
| 0x00327e90 (match), 0x0032a9f0 (match) | the simple shader allocated as `sizeof(pure3d::d3dSimpleShader)` (`HULK_SIZE32` 0x94; was 0x94) and its words written through gen's f_80..f_90 (the view's 0x7c-byte pad) | MATCH, relocs ok |
| gen slot 30 (pddiRenderContext, pddiBaseContext, d3dContext) | returns `void*` (the prim stream; was `int`); 0x00321860 and 0x0031d800 follow (bgfx's override already returns `void*`) | MATCH, relocs ok (new pins) |

The other factories still take the context as an `int` (and several allocate literal 32-bit sizes): they come up as
the start-up creates those shaders.

Proofs 71581 (the batch's first half) and 71608 (all of it) vs control 71540 (studio, seeded from it): image
0c722c7b, GATE ok. The 162 TUs that include gen/pure3d.h or use the changed records: 2,321 matches MATCH with
relocations ok, 686 equivalents compile. Native on 71608's snapshot and map: **28,879 / 28,864 / 28,871** unbound.
macOS: the context's simple shader is looked up and built; the start-up stops at 0x00327e90's call of the shader's
init (`Init`, an invented name). With that renamed (batch 3; a local binding-map copy for the new name), Pure3D's set-up
completes and the start-up reaches 0x0029f7c0 (LightsChooser's cache manager: `Init_0029f3d0` names a constructor with
another signature, the allocator declared `int`, the manager kept in a 32-bit word of DAT_0052cba0), then, continued,
0x002f2e20 (`Init_002f2d10`) and 0x002ed020 (`Alloc`) in src/engine/physics.

**Batch 3, past Pure3D's set-up into the lights.**

| where | change | gate |
|---|---|---|
| 0x00327e90 (match) | the simple shader's init by address (`FUN_0032a9f0`; was `Init`, unbound) | MATCH, relocs ok |
| src/platform/xbox/pure3d/d3dExtFramebufferEffects.cpp, d3dRefractVertexShader.cpp: 12 local d3dContext views (Mid_320160, Parent_320330, Data_3223a0, the shared view with the viewport and factory, 0x00322990's, Parent_323910, the destructor 0x00323cd0's, 0x00323df0's, 0x00324a00's and 0x00325110's `Context`, d3dRefractVertexShader's shared view and 0x0032f3b0's) | `HULK_D3DCTX_PAD(f, k, b)`: the pad up to gen d3dContext's field f (`k`, the 32-bit offset, on the 32-bit builds; `offsetof` on 64-bit) less the view's vftable; the views' display / state cache / counter fields now sit at gen's offsets | 32-bit code unchanged: matches MATCH with relocations ok, equivalents' listings identical |
| 0x00321280 d3dContext::vfunc_5 (match) | its base `pddiBaseContext::vfunc_5` by address (`FUN_0031d4c0`) and the shader-state reset as the free function it is (`FUN_00327dd0`; was `Init`, a member of a fake object); its view's pad as above | MATCH, relocs ok |
| 0x0029f7c0 (match) | LightsChooser's cache manager: the allocator returns a pointer (was `int`), the constructor 0x0029f3d0 by address with its own signature (was `Init_0029f3d0(int, int)`), the manager kept as a pointer in DAT_0052cba0 (its readers take one), allocated as `sizeof` of the constructor's layout (`HULK_SIZE32` 0x3c) | MATCH, relocs ok |
| 0x0029f3d0 (equivalent) | the entry array allocated by the entries' size and offset (were 0x1c and 4; each entry holds a Light pointer) | same code |
| 0x0029e6c0 LightsChooserCache ctor (equivalent) | Entity's and the cache's vftables as fields, the cache's stored by address (DAT_0042d604; the local classes' own vftables were stubs natively) | same code |

Proofs 71625 / 71628 vs control 71540 and, rebased on ren1's renames, 71631 vs control 71630 (HEAD ca9d88331, studio,
seeded): GATE ok (0 of 2,016 common frames differ). Native on 71631's snapshot and map (no `--allow-compile-failures`;
every tree and data TU compiles): **22,121 / 22,101 / 22,112** unbound (control 71630: 22,126 / 22,106 / 22,117).
macOS: Pure3D's set-up and the lights' cache manager complete; the start-up stops in the physics set-up:
0x002f2cb0 (owners::Obj_2f2cb0) calls `finish` (an invented name) and, continued, 0x002ed020 (src/engine/physics/
SimLength.cpp) calls `Alloc` (an invented name) and dereferences its null result.

## The physics set-up, the lights' hash table and a heap overrun (x64t4, 2026-11-11)

x64t3's follow-up. Control 71638 on studio (HEAD d2275f127, `--gfx --replay play3 --frames 60000`, data TUs and
hulk_sdl.lib copied privately). Native iteration as x64t3 (a private copy of the proof's binding map, the working
tree compiled locally against the proof's snapshot).

**Two start-up overruns that only some layouts show.** Builds that differed only in code that runs later crashed
early (the first free in the Lua parser, or malloc's free list in LightsChooser's cache manager): both were writes
past an object that land on something live in one image layout and on nothing in another.

- 0x00363230, one of the shader state-table initializers in src/game/init/dynamic_initializers.cpp, stored the
  table through a `StateBlock` view (an 8-byte callback per entry on 64-bit). The data TU defines the table's words as
  separate items, so the view wrote past DAT_004d9060's items; in one layout over the allocator registry's root
  DAT_00527f40 (the root's allocator zeroed: the first free found no owner). It now stores each word by its own item,
  as the 32-bit code does (absolute stores); re-proved (equiv.py 3,000 inputs and `--wine`). The second entry's
  callback is an `int` item (truncated on 64-bit; nothing in the tree reads the table). The rest of the family is
  not fixed: dozens of initializers in that TU write similar tables (callback, three words, a four-character name) through 32-bit views
  or through items declared `void (*)()` over `int` items; the fix is data_gen typing these tables as records with
  pointer-sized callbacks (a decision for the data side).
- LightsChooser's cache manager (0x0029f3d0) allocated its hash-table cursor (0x00231160) as 0x18 bytes, which the
  cursor's 64-bit constructor overran by 4 (malloc's free list). The cursor and the hash table (0x00231550,
  0x002310a0) are now declared with their words in 0x0029f3d0 and 0x0029f7c0's mirror (the table was a 0x24-byte pad
  that its 64-bit constructor overran into the manager's next fields), the cursor allocated by `sizeof`
  (`HULK_SIZE32` 0x18 / 0x24).

**The physics set-up** (0x002f4df0: the property table, the environment, the world):

| where | change | gate |
|---|---|---|
| 0x002f2cb0 (match) | the defaults table 0x002f2a80 by address (was `finish`, an invented name: unbound) | MATCH, relocs ok |
| 0x002f27c0 (equivalent) | the table's insert takes the key as one 64-bit hash and the values as floats, as every caller passes them (was six `int`s: natively the floats arrived in integer registers) | same code (new pin) |
| 0x002f28d0 (match) | the name a `const char*` and the values floats (were `int`s: the name cut to 32 bits); the insert by address | MATCH, relocs ok |
| 0x002ed020 (match) | the allocator thunk by address (`FUN_00263ea0`; was `Alloc`) | MATCH, relocs ok |
| 0x002ecf60 Environment ctor (equivalent) | pure3d::Entity's words and Environment's vftable stored by address (DAT_00431184): the local classes' own vftables were the native link's stubs (`Entity::v0`, unbound) | same code |
| include/decls/physics_world.h (new) | the physics world (DAT_00554c14, 0x002ef0b0): its parts' offsets (pool 0, flag 0x6c, collision detector 0x70, solver 0xb0, contact buffer 0x1b0, 0x1c4 bytes) as macros; on 64-bit each offset and the size doubled (room for parts whose words all turn into pointers) | 32-bit offsets unchanged |
| src/engine/unknown/unk_2ed240.cpp: 0x002ef0b0, 0x002ef050, 0x002ef080, 0x002ef110, 0x002ef150, 0x002ed6e0, 0x002eedd0, 0x002ede00 (matches), 0x002edb20, 0x002edb90 views (equivalents) | the world's parts at those offsets; the allocators by address (`FUN_0008d690` / `FUN_0008d6d0`; one name `Alloc` stood for both) | MATCH, relocs ok; equivalents same code |
| the world's other views: ExportInfoLoader (0x002f4df0), SimLength, unk_2e6780, CollisionMesh (+ its iso TU), unk_302fa0, unk_2fa6b0 (six) | pads up to a part's offset via the macros | matches MATCH, relocs ok; equivalents same code |

Not done: the world's views that read words inside its parts by 32-bit offsets (unk_2ed240's `Mgr` for
0x002ed240 / 0x002ed3d0 / 0x002ed730 / 0x002eea80: the detector's words at 0x78 / 0xa0 and the solver's at 0xb4) and
the pool's own views (the body pool's methods each declare its words differently; natively they disagree): these need
the parts as records.

Gates: the 12 TUs: 747 matches MATCH with relocations ok, 157 equivalents compile; edited equivalents' listings
identical to HEAD's (0x002f27c0's symbol changes: new pin) apart from 0x00363230 (re-proved). Proof 71737 vs control
71638 (studio, seeded): GATE ok (0 of 2,006 common frames differ). Native on 71737's snapshot and map: arm64 macOS /
x86-64 Linux / arm64 Android unbound **22,116 / 22,096 / 22,107** (before: 22,121 / 22,101 / 22,112), every TU
compiles. macOS: the property table, the environment and the world's allocation run; the start-up stops in the
world's collision detector (0x00301290 calls its base constructor 0x00313500 under a local class name, unbound).

**Batch 2 (87a63fbdc), the context's clear values typed on both sides.** pddiRenderContext / pddiBaseContext slot 8
takes the depth clear value as a `float` and slot 10 the stencil clear value as an `int` (both were `void*`;
0x0031d510 / 0x0031d530 store them at the state's words 8 / 0xc through `HULK_STATE_AT`, where vfunc_9 / vfunc_11 read
them: natively the `void*` store covered both words). The 32-bit code of the two signatures is the same (MATCH,
relocations ok; new pins); the 162 TUs that include gen/pure3d.h: 2,321 matches MATCH with relocations ok, 686
equivalents compile. src/platform/sdl/pddi changed with it (the user's approval): bgfx_pddi.h's bgfxContext slots 8 /
10, their bodies in bgfx_context.cpp and the GameBase forwarders in game_base.h take the same types. These files feed
the pddi/bgfx objects (tools/wine_gfx.py pddi --target win32), not hulk_sdl.lib (its sources are src/platform/sdl's
top level, audio/, input/ and replay/: tools/platform_libs.py); there is no private flag for the pddi objects, so the
batch was committed first and the proof's submit rebuilt the shared objects from the committed sources (input_guard's
"stale, sources clean" path). The same batch has the collision solver's constructor 0x002f7ee0 (the environment's
words at their 64-bit offsets; CollisionWall allocated with its words, the 0x60-byte pad being 4 short natively) and
0x00301290's base constructor by address (`FUN_00313500` with the words 0x00313500 writes; this edit was committed with
2a98ab92d, which took the working copy of unk_2feae0.cpp): MATCH, relocations ok.

**Batch 3, the solver's collision wall and the game's first allocations.** A debug-only canary allocator (a private
snapshot's copy of 0x00270540 appends 16 bytes to each block and checks the last 256 live blocks on every
allocation; build/x64t4/dbg/patch_guard.py, never committed) found the earliest native heap overrun: CGame's set-up
0x00088020 allocates its managers with the XBE's sizes (24, 8, 36, ..., 0x1d38 bytes) and the first of them, the
CPlatformManager (0x0008d850, 24 bytes), wrote 4 bytes past its block. That overrun is the corruption that crashed
malloc's free list in LightsChooser's set-up in some layouts.

| where | change | gate |
|---|---|---|
| 0x00088020 (equivalent) | the 16 managers it constructs allocated with `HULK_X2_88020(n)`: the XBE's size on the 32-bit builds, twice it on 64-bit (an upper bound for any class of 4-byte words) until each manager's class is one record to take `sizeof` from | same code (hash unchanged) |
| include/decls/physics_world.h | `HulkCollisionVolume` (physics::CollisionVolume's words as 0x003060a0 writes them; the owner and the children range pointer-sized) and `HulkCollisionWall` | 32-bit offsets unchanged |
| 0x003060a0 CollisionVolume ctor (match), 0x003065b0 (match) | the volume's words from the record (0x003065b0 stored the owning CollisionObject in an `int` at a 32-bit offset and passed it on as `int`) | MATCH, relocations ok |
| 0x0030e700 CollisionWall ctor (equivalent) | the base's words from the record and the wall's vftable stored by address (DAT_0043201c; the local classes' vftables were stubs natively) | same code; hash re-recorded (equiv.py 3,000 inputs and `--wine` 600: the vftable relocation now names the address) |
| 0x002f7ee0 (match) | the wall allocated as `sizeof(HulkCollisionWall)` | MATCH, relocations ok |
| 0x00304f50 CollisionObject ctor (equivalent) | 0x00304b40 takes the shape as a pointer (was `int`: the native link refused the binding, an ABI mismatch) | same code |
| 0x002efa90 (equivalent) | the SimState allocated as `sizeof` of its constructor's layout (0x002ef7f0: 0x88 bytes, 4 short natively) | same code |
| 0x00266480 content::LoadInventory ctor (equivalent) | its hash table's words after `limit` (the slot and entry arrays, the sentinel; was a pad): allocated by `sizeof`, the 0x24 bytes were 0xc short of the 64-bit table (the canary allocator's second find) | same code (hash unchanged) |

Native (no `--allow-compile-failures`; every TU compiles) on 72055's snapshot and map: arm64 macOS / x86-64 Linux /
arm64 Android unbound **19,076 / 19,056 / 19,067** (control 72054, HEAD a9b5f322a with ren2's batches: 19,078 /
19,058 / 19,069). macOS: the control's image gets through the physics world's construction to CollisionObject's
0x00304b40 (fixed here); with the batch the image crashes earlier, in a static initializer (init 374, 0x00360ef0:
audio::SeqEventClipType's registration walks the SeqEventType tree, 0x002601d0, into a node whose name pointer is
garbage). Images with each third of the batch reverted (LoadInventory; CGame's allocations; the physics TUs) crash the
same way, and the start-up's earlier images showed the same kind of layout-dependent damage (0x00363230's table, the
CPlatformManager's block), so this looks like another overrun of a static object that the batch's image layout
exposes rather than one of the batch's changes; the next step is a watchpoint on the tree's nodes from process entry
(the canary allocator does not cover static data).

Gates: the batch's TUs' matches MATCH with relocations ok; equivalents' listings identical to HEAD's and their code
hashes ok (0x0030e700's re-recorded). Proof 72055 vs control 72054 (HEAD a9b5f322a, studio, seeded): GATE ok (0 of
2,005 common frames differ). Batch 2: proof 72044 vs control 71967 (87a63fbdc~1), GATE ok (0 of 2,021).

**Follow-ups and decisions.**
- The shader state-table initializers in src/game/init/dynamic_initializers.cpp (the rest of 0x00363230's family)
  write tables of callbacks over separately generated data items: a data_gen decision (typed records with
  pointer-sized callbacks) rather than one block at a time.
- `HULK_X2_88020` (twice the XBE's size on 64-bit) is an interim for CGame's 16 managers; the alternative is a record
  per manager class to take `sizeof` from, as reg5 did for the om types. The physics world uses the same doubling
  (decls/physics_world.h). Worth deciding whether that rule is acceptable elsewhere until the records exist.
- The canary allocator (build/x64t4/dbg/patch_guard.py, applied to a private snapshot by
  build/x64t4/scripts/iterg.sh) finds 64-bit overruns at the next allocation; a host-side option for it (an
  environment switch in the native allocator glue) would make it available to every native iteration.
- Physics records still missing: the world's parts read through 32-bit offsets inside them (unk_2ed240's `Mgr`), the
  body pool's views, and CollisionVolume's subclasses (sphere, mesh, OBB, ...), whose views pad over the base's 0x34
  bytes.

## CRT names, deleting destructors and slot names (ren2, 2026-11-11)

docs/native-unbound-plan.md's B1 (CRT part), B4 and B3 / B3b, in that order. Base HEAD d2275f127; control 71640 (studio,
fresh, `--gfx --replay play3 --frames 60000`, private copies of the fresh data TUs and hulk_sdl.lib): image 34136c65.
Native on that tree (arm64 macOS / x86-64 Linux / arm64 Android): **22,121 / 22,101 / 22,112** unbound. Every proof
below is seeded from 71640 on studio and gated with `tools/ckpt_gate.py` against it. The native counts are compile +
link queue jobs (build/ren2/scripts/natq.sh / natq2.sh; studio, later any clang host), not the laptop: the unbound count
is the link report's, made before ld64 (mac1 has no Xcode tools, so its ld64 step reports `host glue failed`). The
code-hash pins (hash1) landed while this
ran; the batches were rebased onto them (build/ren2/scripts/rebase.py: `git merge-file` per stage) and the 32-bit
gate rerun on the rebased TUs with tree_tu's code-hash check (below).

**The 32-bit gate (every edited TU; build/ren2/scripts/objcmp.py, ren1's, extended).** The TU's MSVC object before and
after: byte-identical sections, the same relocations, targets paired as renames (several invented names may become
one CRT name), and every block's tree_tu check status (matches: MATCH and relocations; equivalents: compiled and the
code-hash verdict) as before.

**B4: the scalar deleting destructors (4 commits).** clang (MS ABI) emits a class's `??_G` only beside the class's
vftable, and the vftable only where a constructor is emitted; MSVC emits `??_G` beside the destructor. 1,888 tree
blocks are `??_G`; 1,871 had no 64-bit symbol (1,680 class-template specializations, 191 plain classes). The user's
choice is source, not the link: after the last member definition of each specialization in the TU,

```cpp
#if defined(HULK_PTR64)
template class Method6<CCameraManager, void, float, float, float, float, float, float>; // (ren2) native only: ...
#endif
```

An explicit instantiation definition marks the vftable used, so clang emits the vftable and the `??_G` there; MSVC and
the 32-bit clang build never see it. build/ren2/scripts/dtorinst.py (libclang): 1,671 instantiations in 321 TUs, each
TU compiled natively and checked to define the wanted `??_G` (by demangled form, as native_unbound.Defs matches);
all MSVC objects identical. Effect on the link (macOS): the game vftables' `hulk_x_` slots **2,958 -> 1,287**, vftable
slots bound 24,482 -> 26,153, code stubs 22,160 -> 20,697. The unbound-name count rises (+279 on macOS): the newly
emitted local vftables reference slot functions no TU defines (gen base virtuals such as `pure3d::NonCopyable::vfunc_1`,
`ClosureN<struct X>` members whose class/struct spelling differs from the tree's). Not done: the 191 plain classes
(no template to instantiate; a native-only constructor would have to be declared in each class, many of them gen
classes) and the TUs of x64t3/x64t4's start-up path and the replay pins.

| commit | TUs / instantiations | proof (image) | native unbound macOS / Linux / Android | `hulk_x_` (macOS) |
|---|---|---|---|---|
| (before) | | 71640 (34136c65) | 22,121 / 22,101 / 22,112 | 2,958 |
| B4 1/4 src/engine, src/game/global AI..CR | 108 / 556 | 71657, GATE ok (34136c65) | 22,251 / 22,231 / 22,242 | 2,402 |
| B4 2/4 src/game/global, the rest | 96 / 425 | 71658, GATE ok (34136c65) | 22,301 / 22,281 / 22,292 | 1,977 |
| B4 3/4 src/game/hulkfight/motion | 80 / 465 | 71659, GATE ok (34136c65) | 22,371 / 22,351 / 22,362 | 1,512 |
| B4 4/4 src/game/hulkfight, the rest | 37 / 225 | 71660, GATE ok (34136c65) | 22,400 / 22,380 / 22,391 | 1,287 |

**CRT names (B1's CRT part, 3 commits).** 253 unbound invented names were CRT routines under names the Wine binding
map binds to a native CRT table row: 233 `__RTDynamicCast` callers (`Cast`, `check`, `DoCast`, ...), `__RTtypeid`,
`sprintf` / `sscanf` / `fprintf` declared C++ in TU namespaces, `strncpy`, `fclose`, `isalnum`, `floor`, `atol`
(ren1's `Fnatol_003454fe`). build/ren2/scripts/crtname.py (libclang): each call becomes the CRT name with its arguments
cast to the real prototype's parameter types (pointer-sized through hulk_uintptr) and its result to the old
declaration's result type (as the source spelled it: the canonical `long long` of hulk_intptr changed the 32-bit
clang code); the TU's own declarations are removed and one global `extern "C"` prototype goes after the includes
(MSVC 7.1 takes extern "C" declarations in two namespaces as two overloads: C2668), under `#if
!defined(HULK_COMPAT_CRT)`
where compat/crt.h declares the name. `__declspec(nothrow)` is kept where every replaced declaration had it (a first
run dropped it from `fclose` and clang gave StdStream's destructor an unwind funclet in the Wine image). Left: 37
names declared in a shared header (game/unknown.h), 18 where nothrow and plain declarations mix, the atof caller
(`float Conv(int)`: `(float)atof()` changes the code), CTriggerVolume.GS.cpp (sprintf), `type_info::operator==`
(0x00344913, a member). 227 names in 168 TUs. verify_relocs' library-name rule holds each call to its row's address.
Seven equivalent blocks' code hashes (hash1) keyed the old callee by name, so they were re-proven at the new names
(equiv.py 3,000 inputs and `--wine` 600, `tree_tu.py hash --proven`): 0x00226a70, 0x00339ad0, 0x0021bbc0, 0x00217640,
0x001d5c70, 0x001d5d20, 0x000b9930. The Wine image becomes 37ae77af: the code is the same, the import thunks (floor,
atol, ...) come in another order and the calls to them are displaced (build/ren2/scripts/imgdiff.py; floor's 19
calls reach msvcrt's floor through `_floor` where they reached it through the old name).

| commit | TUs / names | proof (image) | native unbound macOS / Linux / Android |
|---|---|---|---|
| CRT names 1/3 src/engine, src/game/global | 41 / 58 | 71734, GATE ok (37ae77af) | 22,344 / 22,324 / 22,335 |
| CRT names 2/3 src/game/hulkfight | 96 / 128 | 71735, GATE ok (37ae77af) | 22,243 / 22,223 / 22,234 |
| CRT names 3/3 src/game/unknown, DollyScript, pure3d | 31 / 41 | 71736, GATE ok (37ae77af) | 22,204 / 22,184 / 22,195 |

**Slot names (B3, 4 commits; B3b, 3 commits and a second pass).** A stub virtual member takes the address of its game
vftable slot,
`<leaf>_<address>` (`v0` -> `v0_00038290`, content::LoadObject's slot 0), where the Wine map pairs its local vftable
with a game vftable and every slot that holds it has that address (plan1's slotsim.py on 71640's objects). ren1's
SlotProof rule (3b99b93f1) verifies such a name by its vftable slots and the link binds it to the tree's definition
when the IR signatures agree. build/ren2/scripts/slotname.py (ren1's rename2.py): 1,858 names in 585 TUs. A virtual
that overrides a base's, or that a class of the TU overrides, keeps its name: a rename would add a slot. B3b
(slotname2.py): where the stub declared the member `()` and the definition takes arguments, the declaration also takes
the definition's IR signature (`virtual void f0();` -> `virtual void* f0_0024edb0(char);`), only for members the TU
spells once; 1,224 names in 280 TUs. After B4 the deleting destructors' slots are definitions too; a second pass on a
new classification (after B3b 3/3) found 2,365 such slots, but nearly all are overrides (the stub base's
`virtual void v0()` overridden in each derived stub): 50 names in 20 TUs (the second pass). 0x002a7410
(ParticleController.cpp)
calls a renamed slot by name: its code hash re-proven as above.

| commit | TUs / names | proof (image) | native unbound macOS / Linux / Android |
|---|---|---|---|
| slot names 1/4 src/engine | 114 / 536 | 71750, GATE ok (37ae77af) | 21,668 / 21,648 / 21,659 |
| slot names 2/4 src/game outside hulkfight | 203 / 491 | 71751, GATE ok (37ae77af) | 21,179 / 21,159 / 21,170 |
| slot names 3/4 src/game/hulkfight/motion | 172 / 527 | 71752, GATE ok (37ae77af) | 20,652 / 20,632 / 20,643 |
| slot names 4/4 src/game/hulkfight, the rest | 96 / 304 | 71753, GATE ok (37ae77af) | 20,348 / 20,328 / 20,339 |
| slot names with signatures 1/3 src/engine | 91 / 353 | 71817, GATE ok (37ae77af) | 19,997 / 19,977 / 19,988 |
| slot names with signatures 2/3 src/game outside hulkfight | 121 / 488 | 71818, GATE ok (37ae77af) | 19,521 / 19,501 / 19,512 |
| slot names with signatures 3/3 src/game/hulkfight | 68 / 383 | 71819, GATE ok (37ae77af) | 19,141 / 19,121 / 19,132 |

**Pure slots.** 57 stub virtuals in 20 TUs whose game slot is `_purecall` (0x00344f51). A plain `= 0` changed the
MSVC object in all 20 TUs (MSVC emits those stub vftables there and the slot became `__purecall`), so they are
declared `virtual void f() HULK_PURE64;`: include/compat/ptr.h defines it as `= 0` on a 64-bit target and as nothing
on the 32-bit builds. The local vftable slot then holds the native CRT table's `_purecall`.
build/ren2/scripts/purecall.py
(MemoryTwoWayAllocator.cpp left: the TU allocates the class). Proof 71906 GATE ok (37ae77af); native 19,084 / 19,064 /
19,075.

**The last commit and the whole.** The second pass (the 50 destructor-slot names) and a proof of HEAD
a9b5f322a (all of the above and x64t4's batches 1-2) with them: proof 72053 vs control 71640, GATE ok (0 of 2,013
common frames differ; image 2fc587ca, x64t4's code changes included); native unbound **19,029 / 19,009 / 19,020**.

**Totals.** 22,121 / 22,101 / 22,112 -> **19,029 / 19,009 / 19,020** (-3,092 / -3,092 / -3,092; the game vftables'
`hulk_x_` slots 2,958 -> 1,287 besides). Left for later batches: the 191 plain classes' `??_G` (a native-only
constructor per class, many of them in include/gen); the override chains of stub virtuals (2,300 destructor slots and
~800 others: deriving the stubs from include/gen's classes, plan1's batch 4, or naming the base and every override by
one address where the game slots agree); the new local-vftable names B4 brings (gen virtuals the tree does not
define, ClosureN<struct X> vs class X); header-declared CRT callers (game/unknown.h); x64t3/x64t4's start-up TUs and
the replay-pin TUs, which every batch here left alone.


## Shader parameter tables and local data stand-ins as typed records (dg1, 2026-11-11)

x64t4's follow-up (the rest of 0x00363230's family) and the coordinator's list of local data stand-ins (x64t5: the
init 374 crash). Control 72079 (HEAD 1bd733bb7, studio, `--gfx --replay play3 --frames 60000`, private copy of the
data TUs); every proof seeded from it.

**data_gen (tools/data_gen.py).** records.h items may now be initialized (.data) records: a record of simple field
types (`char[N]`, ints, `void (*f)()`, `T*`; `record_fields` lays it out with 4-byte pointers) gets its initializer
from the XBE's bytes, pointer fields as pointers; or a plain pointer item (`extern "C" void* DAT_x;`).
`data_gen.py --merge-records` makes config/data.json's item at a records.h array span the whole array (the items
inside are folded in as `interior`; an item running into the span from before is cut), one line per item as the
inventory writes them (config/data.json is no longer reproducible from data_inventory.py: its inputs moved since F,
so the merge edits the lines). A data TU that points into a typed item takes its declaration from records.h.

| commit | change | 32-bit gate |
|---|---|---|
| 9bb57c413 (B1) | 0x00360ef0 builds audio::SeqEventClipType in DAT_004e75b8 (records.h SeqEventTypeHead), not a 1-byte local `g_360ef0` | MATCH, relocs ok; proof 72080 GATE ok (0 of 2,013), image identical (2fc587ca) |
| 7c0e6e2ec (B2) | the "sound/rsd" strings of 0x0035cea0 / 0x0035cf90 / 0x0035d7d0 in DAT_004dd260 / 4dd6f4 / 4de608 (records.h StringRecord_23fc40, 12 / 16 bytes; the 16-byte items are 12 + 4 pad), 0x0035de60 / 0x0035e7a0's hashes by item, 0x0035f380's mixer type in DAT_004e5db0 | MATCH, relocs ok |
| fb877fc02 (B3) | the controller's four name lists (records.h ControllerNameList: count + name block; 0x004dda48 [13], 0x004ddab0 [12], 0x004ddb10 [11], 0x004ddb68 [12], one item each): 0x000b10d0, 0x000b08a0, the start-up's 0x0035d2a0 / 0x0035d310 (were local `g` / `values`), 0x0035d2d0 / 0x0035d340 (vector constructors by `sizeof`), the atexit handlers 0x00363d10 (was `hulk_at_004ddb10`) / 0x00363d50 / 0x00363d90 / 0x00363dc0; DAT_004e231c (HulkShaderCallback 0x001c3d90's singleton, was a local `gObj`) and DAT_004e11e8 (RayCastCondition_3 0x0016afa0's list, was `gSlot`; its count DAT_004e11ec) pointer-sized | MATCH, relocs ok |
| d658a3bb7 (B4) | the pure3d shader parameter tables (records.h ShaderParamEntry: an 8-byte FourCC key and an MSVC general member-function pointer, 0x18 / 0x20 bytes): 51 items (370 inventory items folded in); the refract shader's 0x004d8840 has no end entry and runs on into 0x004d88b8, so both are one item of 7 (vfunc_15 0x0032ef40 returns entry 5, MATCH). The 52 initializers write each word by name in the original's order (65 view types and 96 C++-linkage local item declarations gone). data-not-pointers: d3dSimpleShader microcode words 0x004d8000 | equivalents re-proved (B5) |
| d481c09df (B5) | the 52 hashes (equiv.py 3,000 inputs promotable + `--wine` 600, `hash --proven`); 0x000b86b0 and 0x00027930 re-proved and re-recorded (below); 0x000658d0 compares against DAT_003f342c / DAT_003fb864, not local `gFive` / `gNegFive` (MATCH) | |
| 9063a0525 | dynamic_initializers.cpp's last four unhashed blocks (0x0035c0b0, 0x0035c350, 0x0035c3c0, 0x0035d090) re-proved, filled by `hash --compute` + `--init`; the TU is off config/code-hash-pending.txt (56 equivalents ok/ok, 594 matches) | |

**MSVC code that moves with the data headers.** B2's and B3's proofs stopped at the build: an equivalent's MSVC code
hash changed with no edit to its source (B2: 0x001a9b10; B3 and B4: 0x000b86b0, 0x00027930: two loads in swapped
order). Neither names a changed item; the TUs include the regenerated game/global.h / game/unknown.h (which now include
records.h). MSVC 7.1's scheduling follows the TU's declarations, so a data header edit can change unrelated
equivalents: the build gate catches it, the fix is a re-proof (B5). Matches were not affected.

**Gate.** Proof 72218 (d481c09df, data TUs regenerated) vs control 72079: GATE ok (0 of 2,025 common frames differ;
image ac90f410). data_gen: all 18,503 items verified.

**Native** (no `--allow-compile-failures`; committed native tools): arm64 macOS / x86-64 Linux / arm64 Android unbound
**19,025 / 19,005 / 19,016** (control 19,027 / 19,007 / 19,018). macOS start-up: the control crashes in static initializer 374 (0x00360ef0, as x64t4 and x64t5 saw); with the batches all 457
static initializers run and main starts; it stops in the physics world at CollisionObject's constructor
(0x00304ed0's base `Entity_304ed0`, unbound: x64t5's area).

**Left / decisions.**
- `tools/native_local_data.py BINDINGS` lists a Wine map's `local_data` stand-ins (`--strict`: exit 1). After these
  batches: x64t5's iso TUs (0x0035de40's `sound`, 0x0035e600's `gSound`, 0x0035fb20's `globalThing`, 0x00360870's
  `gThing`), d3dVertexProgram's DAT_00433774, and CHeadTrackerTrack's `kRadiansToDegrees` (a constant: by the item
  MSVC loads the operands the other way round; harmless natively). Not wired into the native links (native_bind /
  native_elf carry others' uncommitted edits); a link-report group would make it permanent.
- The tables' readers (pddiBaseShader vfunc_5..8, 0x003279e0..0x00327b00, matches) still walk them with their own
  32-bit entry views (`(char*)e + 24`, a 4-byte member pointer): natively they misread the 0x20-byte entries. Making
  them read ShaderParamEntry means calling a member-function pointer from its words; a decision for the pddi side.

## Source-defined globals, the canary allocator and eight 64-bit heap overruns (x64t5, 2026-11-11)

x64t4's follow-up (the batch-3 macOS image crashed in static initializer 374, 0x00360ef0).

**The init-374 crash: a source-defined global.** 0x00360ef0 constructed audio::SeqEventClipType into a local
stand-in, `SeqEventClipType_360ef0 g_360ef0;` (an empty class: 1 byte), where the original constructs the game's
.bss object 0x004e75b8 (which the destructor 0x00364610 and SeqActionClip name as DAT_004e75b8). The Wine link
points such definitions at the game's item (tools/wine_link.py `local_data_bindings`, the binding map's `local_data`:
21 symbols); the native link has no such binding, so natively the type was built in a 1-byte object and its tree
node, name and pool ran over the .bss after it (the "garbage node" of the SeqEventType tree: an image-layout
accident, not one of batch 3's changes). With 0x00360ef0 naming the item, all 457 initializers run. The 21
`local_data` symbols are fixed in source by name (dg1 committed the 13 in src/game/init/dynamic_initializers.cpp and
HulkShaderCallback's / RayCastCondition_3's, which need pointer-sized data items; this batch has the rest):

| where | change | gate |
|---|---|---|
| 0x0035fb20 (iso TU, match) | the 64-bit build constructs ListenerEffectWin32's type in the game's item DAT_004e65b8 (records.h OmEntityType) and destroys it there; the 32-bit definition is unchanged (the `$E1` MSVC emits for it is the match) | MATCH, relocations ok |
| 0x00360870 (iso TU, match) | the same for SeqEventVarPosDist's type, DAT_004e7038 | MATCH, relocations ok |
| 0x003290a0 (match) | the vftable pointer stored is the game's address 0x00433774 itself (`hulk_at_00433770 + 4`); it was a local one-word array holding that address, which natively made the pointer point at the array | MATCH, relocations ok |

Left as they are: the two sound-path strings of the iso TUs 0x0035de40 / 0x0035e600 (`sound`, `gSound`: only the
exit-time destructors in dynamic_initializers.cpp name their items, and the 12-byte item 0x004e2184 is too small for
the string's 64-bit record until data_gen types it); `gFive` / `gNegFive` / `kRadiansToDegrees` (constants: a copy
holds the same value).

**The heap overruns the canary allocator found next** (the allocator below, run on the image past the initializers; each
row is one find, in the order the start-up reached them):

| where | change | gate |
|---|---|---|
| include/decls/load_inventory.h (new) | `HulkLoadInventory`, content::LoadInventory's words as 0x00266480 writes them (the pool a pointer): 0x14 bytes on 32-bit, 0x20 natively | 32-bit size unchanged |
| 0x0008e880 CPlatformManager set-up (two), 0x000c1f70 / 0x000c4220 (CFEManager), 0x001ea8b0 (CSoundResourceManager), 0x000c9bd0 (Overlay), 0x00265cd0 (P3DFileHandler): equivalents | each LoadInventory allocated as `HULK_LOADINVENTORY_SIZE` (was 20 / 0x14: natively 0xc short; the first find, a 20-byte block overrun by 8 in 0x0008e880) | same code (hashes ok) |
| include/gen/pure3d.h d3dDisplay | the D3D device (`f_10`) and the capture texture (`f_498`) are pointers (were `int`): natively the words after the device sit 0xc further on and the object is 0x4b0 bytes | 32-bit layout identical (clang `-fdump-record-layouts`, i686-pc-windows-msvc, before/after) |
| include/gen/owners.h A_31b180, C_31b360, GammaControl_31b390 | d3dDisplay's words up to the device (vftable, three words, the device pointer) instead of a pad from 0 | 32-bit offsets identical (A_31b180's size 0x435 -> 0x438: tail padding) |
| src/platform/xbox/pure3d/d3dDisplay.cpp: the views of 0x0031ada0, 0x0031b230, 0x0031b5c0, 0x0031acf0, 0x0031b1e0, 0x0031ae70, the constructor 0x0031b520; d3dDevice.cpp 0x0031b830 (the allocation); d3dExtFramebufferEffects.cpp's DeviceInfo | the same words in every view (their pads spanned the device pointer, so each view put the later words somewhere else natively: 0x0031ae70 stored the texture 8 bytes past the 0x4a0-byte block 0x0031b830 allocated, the canary allocator's second find); the raw-offset reads of vfunc_6 / 8 / 10 / 11 / 12 through gen's words | matches MATCH with relocations ok; equivalents same code |
| 0x00324e00 d3dContext constructor (match) | the simple shader (0x0032a9f0) allocated as gen's pure3d::d3dSimpleShader (whose words its constructor writes): 0x94 bytes on 32-bit, 0x10 short natively (the third find) | MATCH, relocations ok |
| 0x00292410 (match) | Pure3D's owner (DAT_0052c2c4 / DAT_0052c2b0) allocated as its record, one pointer (0x00292560 stores the Pure3D object in it): it was a 4-byte "counter", which the pointer store overran natively (the fourth find) | MATCH, relocations ok |
| 0x0028f800 tContext constructor (match) | its helper (0x00293bd0 keeps the render context: one pointer) allocated by its record's size (was 4: the fifth find) | MATCH, relocations ok |
| 0x002a3130 (match) | the tContext's simple shader (0x0028edb0 constructs it) allocated by its record (the constructor's words after the service pointer: a flag, a word, and the block's last word): 0x20 on 32-bit, 8 short natively (the sixth find) | MATCH, relocations ok |
| src/engine/pure3d/pddiBaseShader.cpp: the shader factories 0x00327e60, 0x00327ec0, 0x00327f80, 0x00327fb0, 0x00327fe0, 0x00328010, 0x00328040, 0x003280a0, 0x003280d0, 0x00328100 (matches) | each shader allocated as gen's class (error, light map, layered, layered light map, refract, toon2, toon, building, bump map, frame-buffer effects), whose 32-bit size is the XBE's literal | MATCH, relocations ok |
| the same: 0x00327ef0, 0x00327f20, 0x00327f50, 0x00328070 (matches) | twice the XBE's size on 64-bit (`HULK_X2_SHADER`): gen's class is smaller than the allocation (refl, projected texture, point sprite, spheremap); logged in docs/tech-debt.md | MATCH, relocations ok |
| 0x0029f3d0 LightsChooser's cache manager (equivalent) | each light cache (0x0029e6c0, pure3d::LightsChooserCache) allocated by a record of the words its constructor writes plus the block's last word: 0x48 on 32-bit, 0x10 short natively (the seventh find) | same code (MSVC and clang code hashes identical to HEAD's; the block's hash is pending) |
| 0x0008dec0 (equivalent) | the AI collision solver agent (0x001b2e50; its base 0x002f8800 writes the vftable and two words) allocated by a record of those words: 12 on 32-bit, 4 short natively (the eighth find) | same code (hash ok) |

**The canary allocator (debug native builds only).**

A debug switch for native runs that finds 64-bit heap overruns where they happen (a constructor writing past a block
sized for the 32-bit layout) instead of where the damage shows (malloc's free list, a later object). x64t4 used it
as a private snapshot patch; it now lives in the host glue:

- **Compile it in**: link with `HULK_NATIVE_DEBUG_CANARY=1` in the environment (`tools/native_mac.py link`,
  `tools/native_elf.py link`): the host glue (src/platform/sdl/host/crt_posix.cpp) is compiled with
  `-DHULK_NATIVE_CANARY=1` (tools/native_bind.py `host_debug_flags`). Without it (every release image, every proof)
  the code is not compiled; the Wine build does not link this glue at all.
- **Turn it on**: run the image with `HULK_CANARY=1` (256 blocks checked) or `HULK_CANARY=N` (N blocks, at most 4096).
  Unset, the debug image allocates as the release image does.
- **What it does**: the game's malloc (0x003479aa, the tree's `malloc`), free (0x003479bc) and realloc (0x00347d7a)
  are glue rows of src/platform/sdl/crt/native_crt_table.h (free and realloc were `libc` rows; they now go through
  `hulk_ncrt_free` / `hulk_ncrt_realloc`, plain forwarders in a release image). Each block gets 16 canary bytes past
  its end; the last N live blocks are checked on every malloc, realloc and free, and a block's own canary when it is
  freed. A broken canary prints the block (size, allocation number, the bytes past its end), where it was allocated
  and where the damage was found (frame-pointer chains, symbolized with dladdr), then traps (`__builtin_trap`: run
  under lldb for the registers).
- **Limits**: it covers heap blocks only (not static data: see the source-defined globals below); a block the host
  frees without the glue stays in the ring, so a report naming a block that was already freed is a false one;
  calloc (0x00347aa0) blocks are not tracked.

Gates: every edited TU checked with `tree_tu.py check --relocs`: the matches MATCH with relocations ok, the
equivalents' MSVC and clang code hashes unchanged (0x0029f3d0's block, whose hash is pending, compared against HEAD's
with `tree_tu.py hash --compute`: identical); gen header edits: 32-bit layouts identical (clang
`-fdump-record-layouts`, i686-pc-windows-msvc, before/after; build/x64t5/lay). Proof 72233 (studio, HEAD 9063a0525 +
the batch, seed:72226) vs control 72226 (HEAD 9063a0525, fresh): GATE ok (0 of 2,001 common frames differ).
Native on 72233's snapshot and map, without `--allow-compile-failures` (every TU compiles): arm64 macOS / x86-64 Linux
unbound **19,024 / 19,004** (dg1's p5 on the same sources without the batch: 19,025 / 19,005); arm64 Android not counted
(the queue job's NDK front end, build/elf1/ndk-fe, is gone from this checkout). macOS with the canary allocator gets
past these finds into the physics set-up, where the next one is the environment's block (0x002ed020: the next
batch, with CollisionObject's base constructor, 0x00304ed0's `Entity_304ed0`, unbound).

**Follow-ups.**
- 747 allocations in the tree pass a literal size; each whose object holds a pointer is short natively. The canary
  allocator finds them one at a time as the start-up reaches them; records with `sizeof` (or gen's class where its
  32-bit size is the XBE's) are the fix.
- Shader classes gen has incomplete (refl, projected texture, point sprite, spheremap): interim `HULK_X2_SHADER`.
- The iso TUs' sound strings (0x0035de40 / 0x0035e600) still construct their own copies natively (data_gen to type
  the 12-byte item 0x004e2184 as a string record first).

**Batch 2: the physics environment, CollisionObject's base and the volumes' clone.** On batch 1's image the canary
allocator's next find was the physics environment; after it the start-up stopped where dg1's run did, at
CollisionObject's base constructor:

| where | change | gate |
|---|---|---|
| 0x002ed020 (match) | the physics environment allocated as its constructor's (0x002ecf60) class plus the block's last word: 0x38 on 32-bit; natively Entity's words end at 0x18, so the 0x38-byte block was 8 short (the ninth find) | MATCH, relocations ok |
| 0x00304ed0 CollisionObject constructor (equivalent) | pure3d::Entity named by its constructor's address (`FUN_0027b070`; was `Entity_304ed0`, unbound natively) and CollisionObject's vftable stored by address (DAT_00431b08) | re-proved: equiv.py 3,000 inputs and `--wine` 600 (the vftable relocation now names the address); hash recorded |
| 0x00306c60 CollisionVolume clone (equivalent) | the wall allocated as `HulkCollisionWall` (0x60 was 4 short natively); the AABB, cylinder, OBB and sphere as `HULK_X2_VOLUME(n)` (twice the XBE's size on 64-bit, interim until their records exist; docs/tech-debt.md) | same code (hash unchanged) |

Gates: the four TUs' matches MATCH with relocations ok, equivalents' code hashes ok. Proof 72243 (studio, HEAD 37edd2997
+ the batch, seed:72233) vs 72233 (the sources of 37edd2997): GATE ok (0 of 2,001 common frames differ). Native:
arm64 macOS / x86-64 Linux unbound **19,022 / 19,002** (before: 19,024 / 19,004).

**Where macOS stops now.** CollisionObject::vfunc_5 (0x00305400, the physics world's set-up clones a CollisionObject)
reads the shape through its own view of the object, a flat 32-bit layout, while the constructor's view puts Entity's
words in a 0x18-byte base natively: every view of CollisionObject (the constructors 0x00304ed0 / 0x00304f50, the
destructor 0x00304ff0, vfunc_2 / 5 / 6 / 7, Set 0x00304b40, the link and state copies 0x00304da0 / 0x00305210 /
0x00304e80, and the views in CollisionSphere, WorldCollisionObject, CollisionObjectLoader, ImpulseBasedCollisionSolver,
PhysicsInstance, StateProp and CWorldStreamManager) needs one record (Entity's words, two names, owner, flags, the
shape pointer, the link array, the state with its group / state pointers, the flags and words after them).

**Batch 3: physics::CollisionObject as one record, and the physics vftables stored by address.**
include/decls/physics_world.h now has CollisionObject's words: `HULK_ENTITY_WORDS` (pure3d::Entity's three words after
the vftable, a union with a pointer so that natively they end at 0x18, Entity's own size), an 8-byte name, then
`HULK_COLLISION_OBJECT_WORDS`: the owner (a SimState pointer: 0x002efa90 stores it), flags, the shape (a
CollisionVolume pointer), a word, the link array as an anonymous struct (count, capacity, the 20-byte entries, two
flags: the layout 0x00304930 / 0x00304da0 use), the state (a count, the 16-byte groups, then a byte array with its count,
capacity and flags: 0x00305210 / 0x00304e80's layout) and the flags and words after them; `HulkCollisionObject` is
the whole record (0x80 bytes on 32-bit). Each view keeps its member names (anonymous structs and the macro give them
the record's offsets on both builds).

| where | change | gate |
|---|---|---|
| src/engine/physics/CollisionObject.cpp: 0x00304ed0, 0x00304f50, 0x00304ff0, 0x00305070, 0x00305320, 0x00305400, 0x00304b40, 0x00305030, 0x00305190 | the views on the record (they disagreed natively: the constructor put the name at 0x18, vfunc_5's flat view read the shape at 0x28 where the constructor's had nothing; the destructors' raw `this + 0x10 / 0x38` offsets by member) | matches MATCH, relocations ok; equivalents' code hashes ok |
| 0x00305400 CollisionObject::vfunc_5 (equivalent) | its owner argument and member a pointer (was `int`: natively cut to 32 bits); the clone allocated as `sizeof(HulkCollisionObject)`; Entity's words padded natively (`HULK_PTR64`; the record's union made clang's 32-bit code differ here) | code hashes unchanged; new pin |
| 0x00305210 (equivalent) | the groups allocated by `sizeof` (16 on 32-bit; each holds a pointer) | code hashes unchanged |
| 0x00305170 (match), include/gen/physics.h CollisionObject | gen's owner (`f_18`) and shape (`f_20`) pointers; the node walk's argument a pointer | MATCH, relocations ok; 32-bit layout identical apart from the new field in the pad (`-fdump-record-layouts`) |
| CollisionSphere, WorldCollisionObject, ImpulseBasedCollisionSolver (matches / equivalents) | each CollisionObject allocated as `sizeof(HulkCollisionObject)` (0x80 was short natively) | MATCH / hashes ok |
| CollisionObjectLoader 0x00308410 (equivalent) | its view on the record; the shape it attaches (0x003080a0's result, 0x00304b40's argument) a pointer (was `int`) | code hashes unchanged |
| SimState 0x002efa90 (equivalent), CollisionVolume 0x00306490 (match) | their CollisionObject views (owner, shape, flags) on the record | hashes ok / MATCH |
| 0x002ef7f0 SimState constructor, 0x003060a0 CollisionVolume constructor, CollisionAnalyser's base (matches) | the vftable stored by address (`DAT_00431214`, `DAT_00431b74`, `DAT_00431fe0`): common.h's shared placeholder `vA` is a 64-byte zero stub natively, so the SimState's slot 14 was a null call (the crash the user saw in nat-j5: `pc=0`, lr FUN_002efa90+0x138) | MATCH, relocations ok |

Not done: other TUs' `vA` / `g_vA` placeholder vftable stores (about 20 sites in src/game/hulkfight, src/engine/fight,
d3dPointSpriteShader, ...) are the same zero stub natively; a tree-wide rename to the address names would fix them all.
gen's physics::CollisionObject past `f_24` is still flat (its link / state words do not have the record's native
offsets; nothing reads them through gen).

Gates: the ten TUs' matches MATCH with relocations ok, equivalents' MSVC and clang code hashes unchanged (0x00305400 re-pinned);
gen/physics.h: 32-bit layout identical but for the named field (build/x64t5/lay/co-*). Proof 72247 (studio, HEAD 8205c9508 +
the batch, seed:72243) vs 72243: GATE ok (0 of 2,021 common frames differ). Native (every TU compiles): arm64 macOS /
x86-64 Linux unbound **19,016 / 18,996** (before: 19,022 / 19,002). macOS (canary on, a private map with the batch's two
new names) now runs the physics world's construction through the collision solver's clone of its wall
(0x002f7ee0 -> 0x002efa90 -> CollisionObject::vfunc_5) and stops in the volume's update (0x00306490 ->
owners::Mat_22c2b0::FUN_0022c2b0): its second argument is the volume's matrix passed through an `int`
(`(float*)(hulk_uintptr)(int)GetKind()`), cut to 32 bits natively.

## Placeholder vftables, the shader setters and the collision volumes on records (x64t6, 2026-11-12)

x64t5's follow-up (its image stopped in the volume update 0x00306490). Control 72260 (studio, HEAD a8e79827c, data TUs
generated privately), native iteration on x64t5's proof snapshot (72247) and map with the working tree's files.

**The volume's position through an `int`.** 0x00306490 (match) passed the volume's position (slot 4, which the
subclasses return as a pointer: Box_306650 / Shape_306790 `GetPos`) to 0x0022c2b0 through
`(float *)(hulk_uintptr)(int)GetKind()`: natively cut to 32 bits. Slot 4 is declared `float* GetPos()` and passed as
it is (MATCH, relocations ok).

**Placeholder vftables, tree-wide.** common.h's shared stand-ins `vA`, `g_vA`, `vB`, `g_vB`, `g_base_vftable`,
`refcount_vftable`, `CTrack_vftable`, `g_s`, `g_vt2`, `v0`, `vD`, `vIRef` are declared in each TU's namespace and
defined nowhere: the Wine link binds each store by its relocation position, the native link leaves a zero stub, so an
object whose constructor or destructor stored one has a null vftable (the SimState crash x64t5 fixed for three sites).
Every store of one (`x = NAME;`) in src/ was located (build/x64t6/scripts/phscan.py), its block's `verify_relocs` map
gives the game address the relocation reaches, and the store now names that address: `(void**)DAT_<addr>` (the
placeholder's own type), the name declared `extern "C" char DAT_<addr>[]` inside the TU's namespace (the scope the
headers' TREE_TU_BEGIN declarations use: MSVC 7.1 calls one extern "C" name declared in two namespaces ambiguous).

| what | sites | gate |
|---|---|---|
| 240 stores in 142 TUs (`refcount_vftable` 143, `CTrack_vftable` 37, `g_vA` 18, `g_base_vftable` 13, `g_s` 7, `vIRef` 5, `g_vB` / `vB` / `g_vt2` 4 each, `v0` / `vD` 3 each, `vA` 1), all in matches; CFEManager's script closure (`H0_c43a0`, 0x000c43a0: `vptr(v0)` in a constructor) by hand (DAT_00409070) | 75 distinct game vftables | every block MATCH with relocations ok (`tree_tu.py check --relocs` on all 144 TUs) |

Five hits of the scan were locals of the same names (no relocation; left alone). Native unbound fell by 190 with this
alone (19,016 -> 18,826 in the iteration).

**The shader tables' setters.** pddiBaseShader's parameter dispatch (vfunc_6, 0x00327a40) called the setters the
dynamic initializers store in the shader tables (src/game/init/dynamic_initializers.cpp, dg1's ShaderParamEntry
tables), and natively each was a stub: the initializers declared all 81 setters `void FUN_x()`, the definitions are
member functions (`Obj::Set(int)`, `(void*)`, `(float)`, `(Ref*)`, `(const Vec3*)`, one `char Fn(int*)`), and the
address binding refuses a reference whose IR signature differs. Each is now declared with its definition's
signature, the member's `this` first (`void FUN_003333f0(void* self, int)`; class pointers as `void*`), and the
stores cast to the entry's `void (*)()`. The initializer blocks' code hashes are unchanged (the relocations name
the same addresses). Native unbound -85.

Not done (follow-up): several setters' own parameter types are guesses that disagree with the dispatcher's
(`Set(void* p) { flag = p != 0; }` in an int table: natively the callee tests 64 bits of a 32-bit argument), and the
float tables' setters receive their value through vfunc_5..8's integer argument (a float in an integer register
natively). The four dispatchers need their parameter kinds (texture, int, float, colour / vector) from the tables they
read, and the setters the same types.

pddiBaseShader vfunc_6 (0x00327a40, match) stepped through its table by a literal 24 (the 32-bit entry): now
`sizeof` the entry; vfunc_5..8's entry views are checked at compile time against records.h's ShaderParamEntry (same
size, the `this` adjustment at the same offset, on every build). dg1's open item (vfunc_5..8 reading the tables through
32-bit views) is otherwise moot: each view's member-function pointer already has ShaderParamEntry's native layout.

**physics::CollisionVolume and its subclasses on records** (include/decls/physics_world.h):
- `HULK_COLLISION_VOLUME_WORDS`: the base's words after the vftable; the word at 4 (pure3d::NonCopyable's, gen's
  `hulk_intptr f_04`) is pointer-sized, so natively every view puts the id at 0x10, the owner at 0x18, the children
  at 0x20, c19 at 0x29 and the base ends at 0x48 (`HULK_CV(k)`: the native offset of the 32-bit offset k, for views
  that pad). Before, the record's views put the id at 0x0c and gen's at 0x10.
- Records for the subclasses CollisionVolume's clone 0x00306c60 allocates: `HulkCollisionAABB` (0x44 on 32-bit),
  `HulkCollisionCylinder` (0x8c), `HulkCollisionOBB` (0xbc), `HulkCollisionSphere` (0x48), sizes checked on the
  32-bit build; the clone allocates `sizeof` (the interim `HULK_X2_VOLUME` is gone, and its docs/tech-debt.md entry).
- gen/physics.h: physics::CollisionVolume declares the base's words to its end (`f_14` the children pointer, was a
  pad; `f_1c`..`f_34` moved up from the subclasses, which natively started their own fields at the base's size and
  so 4 bytes late: CollisionWall's `f_38` was at 0x44, the record's at 0x48). Every subclass field keeps its 32-bit
  offset (clang `-fdump-record-layouts`, i686-pc-windows-msvc, build/x64t6/lay/cv-*: no field moved; the abstract
  base's own size grows from 0x1c to 0x38, which nothing takes).
- src/engine/physics/CollisionVolume.cpp: every helper view (0x00306450 / 0x00306560 / 0x003069d0 the children,
  0x00306490 NonCopyable's word, 0x00306510 the owner and the children count (pointer difference, was bytes >> 2),
  0x00306600 the id, 0x00306650 / 0x00306790 the extents, 0x003068a0 c19, 0x00306930 the owner and its item vector
  (allocated as three pointers and a word), 0x00306ac0 the children, the sphere constructor 0x00306c00's words) on
  the record's offsets; the cylinder and OBB constructors (0x00306b40, 0x00306ba0) store their vftables by address
  (DAT_004313cc / DAT_004317dc: the local classes' own were stubs natively) with pointer-sized base words. Matches
  MATCH with relocations ok; the two constructors re-proved (equiv.py 3,000 inputs and `--wine` 3,000 locally,
  `--x64` 3,000 through the queue: equivalent), hashes recorded.
- The volumes' vfunc_13 (CollisionWall 0x0030e870, CollisionOBB 0x002fb7a0, CollisionCylinder 0x002f2fc0) read the
  CollisionObject's owner through `char pad[0x18]`: now `HULK_CO_OWNER` (the record's f18: 0x20 natively); the
  cylinder's view on HULK_CV (its id an `int`: it was a `void*`, 8 bytes over the id and the next word).

**Names the address binding refused** (each a declaration whose signature differed from the definition):

| where | change | gate |
|---|---|---|
| 0x0027b040 (pure3d::Entity, match) | the name to hash passed as `const char*` to 0x002672f0 (was a 32-bit integer) | MATCH, relocations ok |
| 0x00265240 (LoadStream, match) | the same for 0x00267340 | MATCH, relocations ok |
| 0x002f7a40 (ImpulseBasedCollisionSolver, match) | 0x003046f0 declared with its `char` argument (was `int`) | MATCH, relocations ok |
| 0x002c29b0 GeometryLoader constructor (match) | the two loaders it creates named by their constructors' addresses (`FUN_002df7f0` PrimGroupLoader, `FUN_002df850` OldPrimGroupLoader; the local class names had no definition) and declared with those classes' words (a base of the vftable and a word, then their own): natively `new` was 8 bytes short for the old loader | MATCH, relocations ok; 32-bit sizes checked (0x2c / 0x24) |

**The binding rule for `??0FUN_x` (task from the coordinator).** native_unbound.plan_link already binds a constructor
or destructor of a class named by address (`??0FUN_x`, `??1FUN_x`: name_address's "class named fun") like a `FUN_`
name: verified against the Wine binding map (where the Wine link bound that name), then the IR signatures. On p5's
image 249 such references bind; the 5 left are signature mismatches the user's rule keeps unbound (a declared `int`
where the definition takes a pointer: 0x000fc760, 0x0022a980, 0x00234590, 0x0028b420, 0x002ef7f0, fixable in source).
x64t5's misses (`??0FUN_0027b070`, `??0FUN_003060a0`) came from private iteration maps older than the sources that
introduced the names: the proof's map binds them. Constructors of classes named by the suffix convention
(`??0PrimGroupLoader_2c29b0`) stay unbound on purpose (the suffix names the function the class was recovered from, not
the constructor); the sources name such a base by its constructor's address instead (as 0x002c29b0 now does). No
tooling change: native_mac.ADDR_NAME (the CRT and XDK tables) does not see `??0FUN_x`, which is right for those tables
(a constructor named by the address of a CRT row would not be that row).

Gates: every edited TU `tree_tu.py check --relocs` (matches MATCH with relocations ok; equivalents' code hashes
unchanged but for the two re-proved constructors; the 40 blocks whose hashes are pending compared with HEAD's by
`tree_tu.py hash --compute`: identical); gen/physics.h and the records: 32-bit layouts identical (`-fdump-record-layouts`,
build/x64t6/lay). Proof 72264 (studio, HEAD a8e79827c + the batch, seed:72260) vs control 72260 (HEAD a8e79827c,
fresh): GATE ok (0 of 2,032 common frames differ). Native on 72264's snapshot and map (every TU compiles): arm64
macOS / x86-64 Linux / arm64 Android unbound **18,736 / 18,716 / 18,727** (before: 19,016 / 18,996 / 19,007).

**Android counts again.** build/elf1/ndk-fe (NDK clang 21, recreated) works: the queue job's android-arm64 compile
builds all 2,675 tree TUs and 1,097 data TUs with it (x64t5's p5 sources: 19,007, Linux + 11 as in earlier batches).
In the queue jobs both ELF links stop at the host glue (`host glue failed`: the job ships no sysroot, so errno.h /
string.h are missing): the unbound counts come from the link plan before lld, as before; an Android image needs the
NDK sysroot on the host.

**Batch 2: physics::SimState as one record.** On batch 1's image the start-up ran past the volumes into the solver's
wall (0x002f7a40 -> 0x003046f0, `this` = 4): the SimState's CollisionObject pointer read through a 32-bit pad.
SimState's views disagreed natively in the same two ways as the volume's: pure3d::NonCopyable's word at 4 is
pointer-sized in gen (`f_04`) and a plain `int` in the constructor's view, and the simulated object / CollisionObject
words at 0x70 / 0x74 were `int`s in the constructor and pointers elsewhere.

| where | change | gate |
|---|---|---|
| include/decls/physics_world.h | `HulkSimState` (the constructor 0x002ef7f0's words: NonCopyable's word and the two pointers pointer-sized; 0x88 bytes on 32-bit, 0x98 natively, both checked), `HULK_SS(k)` (the native offset of 32-bit offset k: gen's physics::SimState agrees), `HULK_CO_AT(m)` (a CollisionObject word's offset) | 32-bit sizes checked |
| src/engine/physics/SimState.cpp: the constructor 0x002ef7f0, vfunc_2 0x002ef850 (the CollisionObject's owner cleared as a pointer at `HULK_CO_OWNER`, was an `int` at 0x18), vfunc_6 0x002ef900's view (NonCopyable's word), 0x002ef420 / 0x002ef440 / 0x002ef4a0 / 0x002ef5b0's views (the state's words at HULK_SS, the CollisionObject's at HULK_CO_AT, the volume's at HULK_CV) | on the record's offsets; the constructor's class checked against HulkSimState's size on every build | matches MATCH, relocations ok; equivalents' code hashes unchanged |
| 0x002f7a40 (solver, match), CollisionSphere 0x002efca0's state (equivalent: `sizeof(HulkSimState)`, was 136), 0x003046f0 (CollisionObject, match: the shape, the active flag and the two flags after it on the record, was a flat 32-bit view) | the same offsets | MATCH, relocations ok / hash unchanged |

Gates: the five TUs `tree_tu.py check --relocs` (matches MATCH with relocations ok, equivalents' code hashes
unchanged). Proof 72268 (studio, f006b2886's sources + the batch, seed:72264) vs control 72264: GATE ok (0 of 2,029
common frames differ). Native unbound unchanged (18,736 / 18,716 / 18,727: a layout batch).

**Where macOS stops now** (72268's snapshot and binding map). The physics world is built and the start-up reaches the content loaders: the registry
run 0x00265240 (src/engine/content/LoadStream.cpp) calls slot 0 of the file handlers P3DFileHandler / PNGHandler /
BMPHandler, which their source (fn_f19264ac, 0x00291dc0) constructs with local classes whose virtuals are declared
only: natively each slot is a stub (the "unbound: vftable" class, 463 names on macOS). The same in the texture and
geometry loaders' bases (`RenderObjectLoader_2df7f0`, `RenderObjectLoader_2df850`, `A_2c25b0`,
`ImageConverter_2c25b0`: base constructors declared, never defined). Next batch: these constructors store the
game's vftables by address (the address their relocations reach) and name their bases by their constructors'
addresses, as batch 1 did for the placeholders.

## Correction to dg1's section: `data_gen.py --merge-records` is gone (data2, 2026-11-12)

dg1's section above says `data_gen.py --merge-records` makes config/data.json's item at a records.h array span the
whole array by editing config/data.json's lines. drift1 (a510dd4c7) removed that option: config/data.json is
generated again, and `tools/data_inventory.py` places every records.h declaration as one item of its 32-bit size
(libclang) itself. To type a record now: declare it in include/decls/data/records.h, run `tools/data_inventory.py`
(then `--check`), then `tools/data_gen.py` (docs/data.md "Reproducing", "How to change data items").

## NonCopyable's reference count, the content handlers and loaders, placeholder vftables (x64t7, 2026-11-12)

x64t6's follow-up (its image stopped at the content handlers' local vftables, `?slot0@P3DFileHandler@content@fn_f19264ac`).

**pure3d::NonCopyable's word at 4 is an int reference count.** The game's code: NonCopyable's vftable 0x003f6308
holds AddRef 0x00018b30 (`inc dword [ecx+4]; ret`), Release 0x00018b40 (`mov eax,[ecx+4]; dec eax; cmp eax,1;
mov [ecx+4],eax; jge`, else the deleting destructor through slot 2 with 1) and the destructor 0x00045800; the
descendants' constructors store 0 there (SimState 0x002ef7f0 `mov [esi+4],eax` with eax 0; the base constructor
pure3d::RenderObjectLoader 0x002a3e80 `mov dword [eax+4],0`). Nothing stores a pointer there: the one "pointer pun"
behind gen's `hulk_intptr f_04` (include/gen/evidence-rn.json, x64-4's ptr_fields scan) was CSPListener's constructor
0x001db1c0, where NonCopyable is the *second* base (at 4) and the store is its vftable pointer (0x003f6308), not the
count. content::LoadObject (0x00038290 / 0x000382a0) is the same pattern for the loaders' family (687 classes).

What that means natively: the native front end lays classes out with the MS ABI (aarch64/x86_64-pc-windows-msvc),
which never reuses a base's tail padding, so a `{vftable; int count}` base is 16 bytes and every descendant's first
word sits at 0x10 whether f_04 is an int or a pointer, while the hand-written flat views (`void* vftable; int refs;
int next;`: 871 of the descendants' this-views, build/x64t7/ncscan2.json) put it at 0x0c. Making f_04 an int alone
moves nothing. The rule applied tree-wide is the original's layout: **the count is an int and a descendant's own
words follow it directly**, so pure3d::NonCopyable (and the sources' local stand-ins for it) pack to 4 natively
(`HULK_REFCOUNT_PACK` / `_END`, include/compat/ptr.h: `__pragma(pack(push, 4))` on 64-bit, nothing on 32-bit),
12 bytes with the vftable pointer still at 0. Pointers after it keep their 8-byte alignment (an int at 8 then a
pointer at 0x10, as the flat views have it).

| where | change | gate |
|---|---|---|
| include/gen/pure3d.h | NonCopyable: `int f_04` (was hulk_intptr), packed natively; evidence-rn.json drops the false pointer pun | 32-bit layouts identical |
| include/decls/physics_world.h | `HULK_COLLISION_VOLUME_WORDS` / `HulkSimState`: `int m4`; `HULK_CV(k)` / `HULK_SS(k)` with the words from 8 at k+4 (owner, children, the two SimState pointers where they were) | sizes checked (0x48 / 0x98 natively as before) |
| src/engine/physics CollisionVolume.cpp (5 views, incl. the cylinder / OBB constructors), SimState.cpp (2 views) | the count an int again | matches MATCH, relocations ok; equivalents' code hashes unchanged |
| CGameController_af110, CAvoidBehaviour_109ba0, CollisionSolverAgent (ImpulseBasedCollisionSolver.cpp) | the word at 4 an int (was a pointer type) | MATCH / hash unchanged |
| 8 local NonCopyable stand-ins `{vftable; 4-byte word}` that descendants derive from (PrintTrack's Track_238a00, DefaultChannelHandler's NonCopyable_28e9b0, ParticlePlaneGenerator's NonCopyable_2d2570, CFightParamsCollision's Parent, GameStateCondition's Track_12ed70, WorldConeDamageAction's Track_143a20, PrimGroupStreamed's two RenderObjectLoader bases) | packed natively | 32-bit layouts identical; MATCH / hashes |

Checks: clang `-fdump-record-layouts` (i686-pc-windows-msvc) of every edited TU against HEAD's: every record's offsets
and sizes identical (scripts/lay32.sh), but for the four TUs whose local classes this batch rewrites as explicit
records (below), which MATCH / were re-proved. Left as found: CSPListener 0x001db1c0 stores both vftable pointers
through a 32-bit `volatile unsigned*` (natively truncated; NonCopyable is its second base, at 4); the LoadObject family
(`content::LoadObject` has the same `{vftable; int count}` shape; gen keeps it unpacked, so its descendants' gen
views and flat views still differ by 4 natively, the decision below).

**The content handlers and loaders** (the stop x64t6 left). The registry's set-up 0x00291dc0 (equivalent) built
P3DFileHandler / PNGHandler / BMPHandler / IgnoreLoader as local polymorphic classes whose virtuals were declared
only: natively the vftables MSVC emits for them pointed at stubs. They are now the words their inline constructors
write with the game's vftable stored by address (DAT_0042ce00, DAT_0042cd74, DAT_0042cdbc, DAT_0042ce14), allocated
natively at `sizeof` (P3DFileHandler: 0xc bytes on 32-bit, 16 natively: 4 short before) or, for the objects another
TU's constructor lays out (the two image handlers and the 25 chunk loaders), at `HULK_X2` (twice the 32-bit size
natively; include/compat/ptr.h, logged in docs/tech-debt.md). The same in:

| where | change | gate |
|---|---|---|
| 0x002af2d0 (BMPHandler.cpp, the image registry, equivalent) | the five image handlers (PNG, BMP, Targa, raw, DXTN) as records with ImageHandler's vftable then the handler's stored by address; AddRef through the stored vftable; allocated at `sizeof` (0x18 on 32-bit, 0x20 natively: 8 short before) | re-proved |
| 0x002c25b0 TextureLoader (match) | the image registry and the image converter named by their constructors' addresses (`FUN_002af2d0`, `FUN_002de230`; were local classes whose constructors were declared only), HULK_X2 sizes; the loader's vftable stored by address | MATCH, relocations ok |
| 0x002df7f0 / 0x002df850 PrimGroupLoader / OldPrimGroupLoader (PrimGroupStreamed.cpp, match) | the base named by its constructor's address (`FUN_002a3e80`, pure3d::RenderObjectLoader) and the loaders' vftables stored by address (DAT_0042fb84 / DAT_0042fb94) | MATCH, relocations ok |
| 0x002c0c40 ImageLoader (match) | the allocator by its address (FUN_0008d690; was a placeholder `alloc`), the image registry at HULK_X2 | MATCH, relocations ok |
| 0x00265210 (LoadStream.cpp, the registry's add, match) | its second parameter is the chunk id (`unsigned int`, 0x00231590's key; was `void*`) | MATCH, relocations ok, re-pinned |

**The `??0FUN` signature mismatches** (declarations that the address binding refused): each fixed on the side the
game's code proves wrong.

| address | evidence | change | gate |
|---|---|---|---|
| 0x000fc760 CCharacterAgent(AgentOwner*) | the owner pointer | CControllerAgent.cpp's base declaration and its constructor 0x000fcd30 take `void*` (were int / hulk_intptr) | 0x000fcd30 re-proved |
| 0x0022a980 LocomotionDriver::Init | passes its argument to 0x002223f0, which stores it at +0x10 and calls through it (`mov ecx,[esp+8]; mov [esi+0x10],ecx; call [eax]`) | the definition takes `void*` (was `int`), and LocomotionSteerDriver 0x00229760's base declaration and constructor | 0x0022a980 MATCH, relocations ok, re-pinned; 0x00229760 re-proved |
| 0x00234590 fight::Condition(void*) | stores it at +8 | the five declarations take `void*` and return `this` (unk_11b800, unk_048440, unk_048680 (2), CMotionStateCondition) | matches MATCH; 0x0011c220 re-proved |
| 0x0028b420 SimpleChannel(int, Owner*) | the parent channel | IntChannel's base declaration and its constructor 0x0028b9c0 take `void*` (callers pass the parent) | MATCH, relocations ok, re-pinned |
| 0x002ef7f0 SimState(int) | the word at 0x6c, compared with 1 (`f_6c != 1`); every caller passes 0 or a mode | SimStateArticulated 0x002fdc90's base declaration and constructor take `int` (were `void*`) | re-proved |

**Placeholder vftables, the rest.** The native link's 312 "unbound: vftable" names were per-TU placeholders
(`g_vftable2`, `vftableA`, `CEffectStopTrack_vftable`, `loc_vftable`, ...) declared and defined nowhere: natively
each store wrote the address of a zero stub. All 319 uses (in 150 TUs, all matches) now name the game address their
block's relocation reaches (verify_relocs), typed as the use was (`((T*)DAT_x)`), the names declared in the TU's
namespace (build/x64t7/scripts/vtscan.py, vtfix.py, vtdecl.py). Every block of the 150 TUs MATCHes with
relocations ok and the equivalents' code hashes are unchanged (`tree_tu.py verify --relocs`). PathFormationAction.cpp's
one site is left (another agent's uncommitted edits in that TU).

**A static object 16 bytes short natively.** With the handlers fixed, the start-up crashed in 0x00292560 (Pure3D's
owner was null): 0x00292410 creates it only while DAT_0052c2c4 is 0, and the static initializer 0x00363ad0 had
already written 0x8000 there: it builds the Bink callbacks' arena (0x00337d20: the vftable, the 0x8000-byte buffer
0x0055dfc0, its size, the position) in the .bss item 0x00565fc0, a 16-byte `unsigned char[16]` natively, and the size
word landed in the next item. records.h types it (`BufferArena DAT_00565fc0`, 16 bytes on 32-bit, 32 natively);
data_gen then defines the item with that type (decls/data/engine/movie.h regenerated: the item is records.h's).
config/data.json is regenerated with it (`tools/data_inventory.py` on the batch's sources: only the records count
changes; `--check` passes) and the data TUs for the control / proof were generated privately from it.

**A records.h declaration moves two MSVC functions.** Adding any `extern` declaration to records.h (tried: the
record's item, an `int` of the same name, an `int` of another name, at the top or the end) swaps two independent
stack loads in MSVC 7.1's code for 0x001a9b10 (EffectAction.new_throw.cpp) and 0x000b86b0 (unk_0b4cf0.GS.cpp),
both TUs that include records.h through decls/data/game/global.h: register order only, no semantic change. Both
re-proved on MSVC (3,000 inputs, promotable) and their MSVC hashes recorded; their clang (`--wine`) objects are
unchanged, so their `@w` hashes stand. (0x001a9b10's `--wine` run fails today on that unchanged object, input 1: an
uninitialised local passed to 0x001a54a0; a pre-existing finding, not this batch's.)

`--x64` on the re-proved blocks: 0x000fcd30 and 0x0011c220 equivalent; 0x00291dc0 differs where intended (the
allocation sizes: 12 vs 16); 0x002af2d0 unsupported (no input completes on the 32-bit side); 0x002fdc90 (a pointer
kept in the entries' `int` words) and 0x00229760 (a call argument) differ in code this batch didn't touch.

Gates: every edited TU `tree_tu.py verify --relocs` (matches MATCH with relocations ok; equivalents' hashes unchanged
but for the eight re-proved blocks above); 32-bit record layouts of the edited TUs identical to HEAD's (clang
i686-pc-windows-msvc `-fdump-record-layouts`; the four TUs whose local classes became explicit records MATCH or were
re-proved). Proof 72320 (studio, 6edc110c2 + the batch, data TUs generated privately with the batch's records.h,
seed:72318) vs control 72318 (6edc110c2, fresh, private data TUs): **GATE ok** (0 of 2,005 common frames differ).

**Batch 2: the chunk loaders the registry creates.** On batch 1's image the start-up ran through the registry's
handlers into the chunk loaders 0x00291dc0 creates; each stop was a local class whose vftable or base constructor
had no native definition, fixed the batch-1 way (the game's vftable stored by address, a base named by its
constructor's address, allocations at `sizeof` or HULK_X2):

| where | change | gate |
|---|---|---|
| 0x002bc3d0 BillboardObjectLoader (BillboardQuad.new_plain.cpp, equivalent) | the loader's vftable (DAT_0042e7d4) and its group loader's (RenderObjectLoader's constructor 0x002a3e80, then DAT_0042e7b4) stored by address; the group loader allocated at `sizeof` (12 bytes natively; was 8) | re-proved |
| 0x002b7d30 PolySkinLoader (PolySkin.cpp, match) | its two PrimGroup loaders named by their constructors' addresses (`FUN_002df7f0`, `FUN_002df850`; were suffix-named local classes with no definition) with the loaders' words, as GeometryLoader 0x002c29b0 has them | MATCH, relocations ok |
| 0x002c29b0 GeometryLoader (match) | the loaders' base (`{vftable; count}`) packed natively (HULK_REFCOUNT_PACK) | MATCH, relocations ok |
| 0x00289e00 AnimationLoader (match) | the channel loader named by its constructor's address (`FUN_0028e9b0`) with its words (0x4c bytes on 32-bit, 0x90 natively); the loader's vftable stored by address; its chunk id an `int` (was `void*`) | MATCH, relocations ok |
| 0x002beca0 SpriteLoader (equivalent) | the vftable by address (DAT_0042e974); the image converter, image loader and image registry at HULK_X2 | re-proved |
| 0x00286520 FrameControllerLoader (DefaultFrameControllerHandler.cpp, equivalent) | the loader's and its default handler's vftables by address (DAT_0042c7b0 / DAT_0042c798); the handler packed (NonCopyable's words) | re-proved |
| 0x002acc60 ParticleSystemLoader (equivalent) | the loader's and the default emitter handler's vftables by address (DAT_0042e08c / DAT_0042e074, the handler built by RenderObjectLoader's constructor); the allocator and emitter loader at HULK_X2; the handler list moved by its element size (was `count * 4`) | re-proved |
| 0x002b68c0 ShadowMeshBufferLoader (ShadowSkinLoader.cpp, match) | the allocator and PrimGroupLoader's constructor declared with pointers (were `int`: the address binding refused them; the loader pointer was kept in an `int`); the loader at HULK_X2 | MATCH, relocations ok |
| 0x0028e9b0 ChannelLoader (DefaultChannelHandler.cpp, match) | the loader's and its default handler's vftables by address (DAT_0042c95c / DAT_0042ca8c), both NonCopyable's words (packed); the table cleared and moved by its element size (were 64 bytes / `count << 2`) | MATCH, relocations ok |
| 0x00265210 / 0x002659a0 (LoadStream.cpp, the content registry's add and lookup) | the registry's words as its constructor 0x002656b0 lays them out: the first table at 0xc is a pointer, so the second is at 0x18 natively (the views padded 0x10 bytes and read the first table) | MATCH, relocations ok / hash unchanged |

**The allocators' size parameter.** 166 declarations in 148 TUs of the allocators by address (0x0008d690, 0x0008d6d0,
the thunk 0x00263ea0: `Alloc_0008d690`, `alloc_00263ea0`, `FUN_0008d6d0`, ...) took `hulk_uintptr` / `size_t`, 8 bytes
natively, where the definitions take `unsigned int`: the address binding refused every C++-named one (79 unbound
names on macOS; the C-named ones linked by name and passed a 64-bit register). Each now takes `unsigned int` (the same
type, and so the same mangled name and code, on the 32-bit builds). All 153 TUs of the batch: every block MATCHes
with relocations ok and the equivalents' hashes hold but for the four re-proved constructors (`tree_tu.py verify
--relocs`). config/data.json and the data TUs: unchanged by this batch (`data_inventory.py`, `data_gen.py --gen-only`).

Gates: the batch's 153 TUs `tree_tu.py verify --relocs` (as above). Proof 72321 (studio, 6d0429829 + the batch, seed
and control 72320: batch 1's proof, the same private data TUs) **GATE ok** (0 of 2,005 common frames differ). Native on
72321's snapshot and binding map (every TU compiles): arm64 macOS / x86-64 Linux / arm64 Android unbound **18,254 /
18,234 / 18,245** (x64t6: 18,736 / 18,716 / 18,727); both ELF links now complete (lld rc 0).

**Where macOS stops now.** The registry's chunk loaders run until ParticleSystemLoader's allocator template
0x002ac4a0 (src/engine/pure3d/ParticleSystemLoader.cpp, equivalent): its base pure3d::ParticleAllocator is a local
class whose constructor (0x002d3d90) is declared only, its vftable the local class's (stub slots), and its free list
(`IndexVec`, resized by 0x002ab880) holds particle pointers in `unsigned int` words: natively they are truncated
(and 0x002ab880 / 0x002aba80's element sizes are the 32-bit ones). Next: the allocator as a record (base by its
constructor's address, vftable by address, the free list a pointer vector) shared with 0x002ab880 / 0x002aba80.
Also open: the content registry (DAT_00527c58, 111 views tree-wide) has no shared record; the two views fixed here
follow its constructor 0x002656b0.

## hash2: the code-hash pending list filled and removed (2026-11-12)

| commit | what | proof |
|---|---|---|
| 14e8903d2 | the last 12 pending TUs (physics CollisionMesh, CollisionMesh.iso_002f47b0, ExportInfoLoader, PhysicsPropertiesLoader, SimLength, unk_2e6780, unk_2fa6b0; pure3d LightsChooser_2, pddiBaseContext; unknown unk_29e7f0, unk_2ed240, unk_302fa0): 127 equivalent blocks hashed by `hash --compute` (job 72329) + `--init`, pin lines only | 122 re-proved on 96cba7a7c (tree-TU equiv.py, 3,000 promotable + --wine 600, jobs 72473-72536); 5 with code unchanged since 6a71f9a03 (below) |
| 147939b6f | config/code-hash-pending.txt, `pending` and `hash --init` removed from tools/tree_tu.py; `unhashed` fails everywhere | verify . --relocs (job 73555): 5,099 equivalents ok/ok, 22,339 matches, 0 unhashed |

Open, not caused by recent edits (same MSVC and clang hashes as at 6a71f9a03): `--wine` fails for 0x002e84e0,
0x002e9c60, 0x002ea010 (libpng in unk_2e6780), 0x002ee9a0 (unk_2ed240; the frozen equivalent/ source fails the same
way) and 0x002f4eb0 (ExportInfoLoader::vfunc_5: a vtable call reaches 0x002669f0; its MSVC run is equivalent but at
branch coverage 22/30, not promotable). `--x64` at 3,000 over the 127: 81 equivalent, 33 fail, 12 unsupported (no
32-bit input completes), 1 inconclusive; the failures are 64-bit layout / truncation issues for the x64 lanes (list in
the hash2 hand-back).

## data3: base-register operands in the data inventory, the type spelling (2026-11-12)

tools/data_inventory.py reads memory operands with a base register (`[eax + 0x426830]`), drops the D3D library's
PGRAPH register writes, takes nearby displacements of one function as fields, and keeps the sources' types where only
base-register accesses index an item; `canon_type` ends the `unsigned int char` spelling. config/data.json and 12
headers of include/decls/data/ regenerated (docs/data.md "Reproducing", data3). For the native builds: 33 eight-byte
.bss keys are declared `unsigned __int64` (8-aligned; every address is a multiple of 8), 0x004de9b0 `unsigned short[2856]`,
0x004dd8e4 / 0x0052a228 `unsigned char` scalars; the TblEntry, Lookup_d3f10 and ModeEntry tables are one item each
(their sources index them through casts, `((T*)&DAT_x)[i]`); 0x0043529c, 0x004352ac and 0x004399a0..0x00439de8 are
Bink's now and no longer emitted (no source names them).

## The loaders' records, content::LoadObject packed, the particle allocator (x64t8, 2026-11-12)

x64t7's follow-up (macOS stopped in ParticleSystemLoader's allocator template 0x002ac4a0) and the user's decisions of
2026-11-12: pack content::LoadObject as pure3d::NonCopyable is, and replace the "twice the 32-bit size" stopgaps with
records.

**content::LoadObject packs natively** (include/gen/content.h, `HULK_REFCOUNT_PACK`): its word at 4 is the reference
count (AddRef 0x00038290 / Release 0x000382a0), so natively it is 12 bytes and a descendant's words follow the count,
as in the original and in the flat views. clang `-fdump-record-layouts-complete` over gen/all.h: the i686 layouts are
identical (the only difference in the whole dump is a member type renamed, below); natively 214 of 4,219 gen records
change, 171 in their own members or size, all of them LoadObject's descendants (pure3d::Entity is now 0x14 bytes
natively, its descendants' first words at 0x14). The records that followed the unpacked layout move with it:
`HULK_ENTITY_WORDS` (include/decls/physics_world.h) is Entity's three words as `int entity[3]` (was a union padded to
pointer alignment, so natively CollisionObject's name sat at 0x18), CollisionObject.cpp's `FUN_0027b070` base packs, and
the two `HULK_PTR64` pads after Entity's words (CollisionObject::vfunc_5 0x00305400, CollisionObjectLoader 0x00308410)
are gone. The owner and the shape stay at 0x20 / 0x30 natively; only the second name moves (0x18 -> 0x14), now where
gen's packed Entity and every flat `{vftable; int; int; int}` view of Entity (the environment's, the om views) put it.

**The records** (new header include/decls/loaders.h): each is the words its constructor writes, shared by that
constructor's source and the sources that allocate it (`sizeof`); `HULK_LOADER_SIZE32(T, n)` asserts the XBE's size on
the 32-bit builds. A record whose constructor another source calls by address is named by the address
(`FUN_002d3d90`, `FUN_002ac4a0`, `FUN_002af2d0`, `FUN_002de230`, `FUN_00231160`).

| record | constructor (source) | users |
|---|---|---|
| `HulkChunkHandler` (content::SimpleChunkHandler's words, 0x14) | the 16 simple loaders: 0x0028f280 ShaderLoader, 0x002c1b30, 0x002c1480, 0x002c1930, 0x002c14c0, 0x002955c0, 0x002bfa30, 0x00299410, 0x002b6150, 0x002b6870, 0x002b23a0, 0x00297150, 0x002aff60, 0x002b0f40, 0x002aff20 ExpressionLoader (its vftable was stored through an `int` view, cut natively), 0x00290740 | each constructor's class derives from it (matches MATCH); 0x00291dc0 |
| `HulkSkeletonLoader`, `HulkBillboardObjectLoader`, `HulkShadowMeshBufferLoader`, `HulkFrameControllerLoader`, `HulkParticleSystemLoader`, `HulkImageLoader`, `HulkTextureLoader`, `HulkSpriteLoader` | 0x0027b980, 0x002bc3d0, 0x002b68c0, 0x00286520, 0x002acc60, 0x002c0c40, 0x002c25b0, 0x002beca0 | the constructors' classes derive from them; 0x00291dc0, 0x002beca0 |
| `HulkGeometryLoader`, `HulkAnimationLoader`, `HulkPrimGroupLoader` | 0x002c29b0 / 0x002b7d30, 0x00289e00, 0x002df7f0 | the constructors' views keep their member types (smart pointers with methods) and check `sizeof(view) == sizeof(record)` on every build; 0x00291dc0, 0x002b68c0 |
| `HulkImageHandler`, `FUN_002af2d0` (`HulkImageRegistry`), `FUN_002de230` (`HulkImageConverter`) | 0x002af0c0 (its vftable was stored through a 32-bit view whose next word, the count, overlapped it natively), 0x002af2d0, 0x002de230 (its vftable stored by address: the local class's own was a stub natively) | 0x00291dc0's PNG / BMP handlers, 0x002af2d0's five handlers, TextureLoader, ImageLoader, SpriteLoader |
| `FUN_002ac4a0` (pure3d::ParticleAllocatorTemplate<SpriteParticle>, 0x24), its base `FUN_002d3d90` (ParticleAllocator: IRefCount's words, packed), `HulkParticleList`, `HulkParticlePool` | 0x002ac4a0 | 0x002acc60 (allocation), the destructor 0x002ac570 (free list / pool were 32-bit pads) |
| `HulkHandlerList`, `HulkParticleEmitterLoader`, `HulkRenderObjectLoader` | 0x002ab6a0 (the emitter loader, its generator loader, the default generator handler) | 0x002acc60 |
| `HulkContentRegistry` (DAT_00527c58, 0x38), `HulkLoadEntry` | 0x002656b0 (src/engine/content/LoadStream.cpp) | 0x00265b70 (allocation), 0x00265810's request ring (was a 0x13-byte pad: natively 8 bytes off the constructor's), gen owners' Obj_265310 / Thing_265340 (the tables are pointers) |
| `FUN_00231160` (a hash-table probe, 0x18) | 0x00231160 / 0x00231180 (src/engine/fight/unk_2310a0.cpp) | 0x00265310 / 0x00265340 (were `Fnf_` / `First_` names, unbound, on 0x18-byte locals), 0x002659a0 / 0x00265a20's probe locals (0x18 / 0x14-byte pads, short natively) |

**The particle allocator** (task of x64t7's hand-back). 0x002ac4a0 is now the record's constructor: the base by its
constructor's address (0x002d3d90; the local class's constructor was declared only), the template's vftable stored by
address (DAT_0042e0c4), the free list a list of particle pointers (were `unsigned int` words) filled with a
pointer-sized zero. Its resizer 0x002ab880 (shared, by COMDAT folding, with the emitter's live-particle list that
0x002ac610 sizes: SpriteParticleEmitter::vfunc_15 0x002d5cb0 hands those pointers back to the allocator's free list)
allocates `count * sizeof(void*)` and calls this file's copier 0x002ab530 by name (it called `Init`, one name the five
resizers 0x002ab880...0x002aba00 bound to five addresses: unbound natively); the copier copies pointer-sized words.
The pool's resizer 0x002aba80 takes its fill as a pointer (was an `int`). gen owners' Buffer_2ab880 holds `void**`.

**The other stopgaps.** `HULK_X2` is gone from include/compat/ptr.h (no uses left). `HULK_X2_SHADER`
(pddiBaseShader.cpp): gen's d3dReflShader, d3dProjectedTextureShader, d3dPointSpriteShader and d3dSpheremapVertexShader
are completed with the words their constructors 0x0032c490 / 0x0032cbc0 / 0x0032d320 / 0x00331c30 write past gen's
end (0x88 / 0x88 / 0xa0 / 0x8c -> the XBE's 0x8c / 0xc8 / 0xa4 / 0x98), so the four factories allocate `sizeof` as the
others do; 0x0032cbc0 initializes gen's `f_88` matrix (was `this + 0x88`). Both entries leave docs/tech-debt.md.
Left: `HULK_X2_88020` (CGame's 18 managers: 18 constructors' records, not started) and `HULK_PW` (the physics world:
its TUs are being re-hashed by another agent this session).

**The hash table's remove** 0x00231770 (src/engine/fight/unk_2310a0.cpp, match; gen owners' Obj_231770): the table's
slots are pointers (0x002310a0 allocates them by `sizeof(void*)`), but the view compared them as 32-bit words and
wrote the deleted-slot sentinel as `this + 0x20` (natively the sentinel is at 0x28): the count it returned was wrong
natively, so 0x002659a0 released the StatePropDataLoader once too often (the native crash at pc 0x19001, a freed
loader's chunk id). Now the slots are `void**` and the sentinel a member.

**CSPListener 0x001db1c0**: its words as the original lays them out (its first base's vftable, pure3d::NonCopyable's
vftable and count, packed, then the parameter), stored as pointers (were a 32-bit `volatile unsigned*` view); the
adjustor thunk 0x001db1f0 and 0x001db200 step over the first vftable pointer by `sizeof(void*)`.

| gate | result |
|---|---|
| `tree_tu.py verify --relocs` over the 55 edited / affected TUs (every TU including decls/physics_world.h, the four d3d shader TUs) | every match MATCHes with relocations ok; equivalents' code hashes unchanged but for three |
| re-proved (equiv.py 3,000 inputs + `--wine`, hashes recorded with `tree_tu.py hash --proven`) | 0x002ab6a0, 0x002ac4a0, 0x002acc60; MSVC only: 0x001a9b10 (EffectAction.new_throw.cpp: gen/pure3d.h's four completed shader classes swap two of its stack loads in MSVC 7.1's code, the sensitivity x64t7 saw with records.h; its clang object is unchanged, so its `@w` hash stands; data3's f22370845 recorded the same MSVC hash for its own decls change meanwhile); `--x64`: 0x002ac4a0 equivalent; 0x002ab6a0 / 0x002acc60 unsupported (no input completes on the 32-bit side) |
| i686 record layouts (clang `-fdump-record-layouts`, every edited TU against HEAD, flattened per record) | identical offsets and sizes but for the views that became the full record (Manager_265810, ParticleAllocatorTemplate, the gen owners stubs: pads split into words) and the completed shader |
| gen/all.h i686 layouts | identical (Buffer_2ab880's members renamed `int*` -> `void**`) |

Not done: PathAction 0x0011e4a0's interior names (task 4): the rewrite is ready (build/x64t8/pathaction.diff) but its
`--wine` run fails at input 474 (`call #12 to 0x001fc8c0: this is 0x400309ac, expected 0x2d`), and so does HEAD's
unchanged source (job x64t8 head-w): a pre-existing `--wine` failure, so its clang hash cannot be re-recorded.

**Where macOS stops now** (a private binding map with the batch's new address names): the registry's set-up 0x00291dc0,
its chunk loaders, the particle allocator and CGame's platform manager run through 0x0008dec0 (the registry's lookups,
the StatePropDataLoader's release) to physics' ExportInfoLoader registration 0x002f5130 (src/engine/physics/
PhysicsObject.cpp, equivalent): a local `__declspec(novtable)` SimpleChunkHandler whose virtual slot 0 has no native
definition (`?slot0@ExportInfoLoader@physics@fn_002f5130`); in continue mode next `thunk_FUN_00271530` (CPlatformManager
0x0008e880) is unbound and a word read as a pointer crashes (addr 0x3000000000). PhysicsObject.cpp carries another
agent's uncommitted edits this session, so it is left for the next batch (the fix: HulkChunkHandler's words with
ExportInfoLoader's vftable stored by address, as x64t7 / this batch did for the other loaders).

Gates: as above; native start-up as described. Proof 73908 (studio, 717b73606 + the batch, private data TUs, seed:73903)
vs control 73903 (717b73606, fresh): **GATE ok** (0 of 2,004 common frames differ). An earlier proof (73552 on
96cba7a7c) stopped at the tree build's check on 0x001a9b10 (above), which this batch then re-proved.

## The arm64 Android image runs: SDL3, FFmpeg, the APK (and1, 2026-11-12)

The arm64 Android build now runs in the emulator, both as a plain process (`libmain.so` dlopened under adb) and as a
debug APK started by SDL3's activity. The shim configuration is macOS's: SDL3 backends, replay layer, hook plan
applied, and FFmpeg's shared libraries loaded with the image. The runs used x64t7's proof 72321 snapshot (HEAD
96cba7a7c), compiled on the queue (72408 / 72409, 2,675 / 2,675 tree TUs) and linked locally (lld rc 0 for Android
and for Linux).

On the same snapshot, both Android forms stop where macOS does:
- `missing ??0ParticleAllocator@pure3d@fn_002ac4a0@@QEAA@XZ` in main;
- 457 initializers run, 56 imports called;
- the survey mode gives the same four missing names, then the same crash in 0x00265210's `run`.

The traces equal macOS's line for line, except for the second thread's timing. No Android-specific failure is left.
The next stop is x64t8's (ParticleSystemLoader's allocator).

New:
- `tools/native_android_sdl.py` (static SDL3, headless and app configurations);
- `tools/wine_ffmpeg.py build --target android-arm64`;
- `tools/android_apk.py` (javac / d8 / aapt2 / zipalign / apksigner; no Gradle);
- `src/platform/sdl/android/` (HulkActivity, manifest);
- `tests/android/libmain_run.sh` and `apk_run.sh`.

Changed:
- `native_elf.elf_sdl` links SDL3 and FFmpeg on Android;
- `entry_posix.cpp` reports ELF names in MS spelling;
- `libmain_loader.c` marks SDL's main ready.

Run procedure, findings and Linux status: [native-android.md](native-android.md) section 16. The x86-64 Linux image
links with SDL3 but is not run: there is no x86-64 Linux host, VM or container here. Native code only; not a Wine
build input, so no proof pair.

## The tree-wide 64-bit equivalence sweep (x64eq, 2026-11-13)

`equiv.py --x64` (the x86-64 object of a block against its own 32-bit clang object, [equivalence.md](equivalence.md)
"64-bit check") over every block of the tree, so the 64-bit differences show up at once instead of one start-up
crash at a time. No earlier sweep covered the tree since the merge-once flip (eq64's pilot, ptr1's 4,406 sources
and unb3's batches ran on matches/ and equivalent/ before 11-10); hash2's 127 physics/pddi blocks (build/hash2/x64.jsonl,
96cba7a7c) are part of this sweep.

**Method.** 27,438 blocks (22,339 matches, 5,099 equivalent) at 96cba7a7c (a `git archive` snapshot of src/; the
hosts check that commit out, nothing dirty shipped), 200 inputs and a 60 s budget each, as 2-slot queue jobs of 12
blocks at prio -1 (build/x64eq/scripts/sweep.py over tools/jobq_equiv.run_items). Every block that was not equivalent
was re-run with the final checker (8787beb06's equiv64.py); batch 2's 202 blocks count with their state after the batch.
Raw results: build/x64eq/ (sweep*.jsonl, rerun.jsonl, final.jsonl; differs.txt is the list of remaining differs).

**Counts.**

| class | blocks | matches | equivalent | what it is |
|---|---|---|---|---|
| equivalent | 23,240 | 19,325 (86.5%) | 3,915 (76.8%) | |
| unsupported: no 32-bit input completes | 1,609 | 1,286 | 323 | the checker's limit: fuzzed objects' null vftable slots (618 crash), reads past stub classes (813 oob), loops a stub keeps going (80) |
| unsupported: other | 56 | 37 | 19 | `tool` (constructs the checker doesn't model) |
| inconclusive (< 8 inputs complete) | 132 | 40 | 92 | |
| differs: layout | 788 | 648 | 140 | real: an access at the 32-bit layout's place; 337 carry `(char*)P + N` byte offsets, 39 allocation sizes |
| differs: untyped | 441 | 326 | 115 | mostly checker gaps (raw memory, pads, fuzzed indexes into `int[16]` views); 92 with byte offsets |
| differs: int | 351 | 210 | 141 | 119 pass a `sizeof`/`__alignof` (type registrations, allocators: different by design); the rest mixed |
| differs: crash64 | 216 | 152 | 64 | 192 "a pointer read from 32-bit data": `void*` parameters read by byte offsets, pointers kept in `int`s; some fuzzed sizes (`input + blocks * bytes` wrapping on i386) |
| differs: intwidth | 173 | 50 | 123 | equal modulo 2^32: mostly fuzzed counts (an artifact), sometimes real |
| differs: ptrtrunc | 162 | 107 | 55 | real: a pointer kept in 32 bits |
| differs: float | 94 | 44 | 50 | mostly a float read from another field (layout); in the samples read, not x87-vs-SSE rounding |
| differs: wild64 | 75 | 57 | 18 | pointer arithmetic wrapping at 2^32 on i386 only (fuzzed indexes; unsigned negative steps would be real) |
| differs: tool | 44 | 34 | 10 | 31 dynamic initializers' `_atexit` (the two objects name it differently: a checker gap) |
| differs: call | 37 | 12 | 25 | a different callee sequence (follows from an earlier layout read) |
| differs: hang64 | 12 | 5 | 7 | |
| no result | 8 | 6 | 2 | the checker ran past its own 60 s budget (twice, 18+ minutes per block; a checker bug to find), cancelled: (0x000c6d30, 0x000c6d90, 0x000c6df0, 0x000f6cb0, 0x000f6d10, 0x000f6d70, 0x0026f330, 0x0033caa0) |

2,393 blocks differ (1,909 matches, 484 equivalent blocks); build/x64eq/differs.txt lists them with class, sub-tag
and first difference.

**Checker fixes** (equivalence.md "x64eq's checker changes"; regress cases for each): adjustor thunks paired (15
were "not found"); i386 `_chkstk` (6); a deleting destructor the 64-bit object defines itself (a native-only explicit
instantiation; ~10% of the pilot were compile errors); sized operator delete; `rawint` (0x002fdc90 was a false
ptrtrunc); `wild64` reported apart. In equiv.py, `argpop`: 0x001a9b10's `--wine` failure was an uninitialised
out-parameter whose original frame slot held a dead temporary; with it fixed the run reached a real one, the span
the original rounds to float (fixed, re-proved: 717b73606).

**Batch 2 (44cb331c3): byte offsets of the 32-bit layout.** The largest family of real failures is `(char*)P + N`
with N a 32-bit offset (337 of the 788 layout failures still carry one). Where N is the start of a named field of P's record,
the site is now `(char*)&P->field` (build/x64eq/scripts/offfix.py, libclang + equiv64.Types): 297 sites in 202
blocks, all matches still MATCH, equivalents' code unchanged; --x64 9 -> 138 equivalent of 202, none newly failing;
Wine proof control 74176 / proof 74391 GATE ok. The other 1,528 byte-offset sites tree-wide fall in a pad (`_pad_xx`,
`char pad[n]`) or past the end of a stub class: they need the real records (which field, which type), not a rewrite.

**Not done / for the next batches.**
- The byte-offset sites in pads and past stub ends (above): per class, the real record in include/gen or the stub.
- `int` with a `sizeof` argument (type registrations `FUN_002605e0(.., sizeof(T), __alignof(T))`, allocator sizes):
  differ by design (the native size); listed, not counted as bugs.
- `crash64` "not an address (a pointer read from 32-bit data?)": mostly `void*` parameters reached by byte offsets
  (`*(char**)((char*)data + 0x3c)`): the parameter's real type.
- unsupported (no 32-bit input completes: null vftable slots of fuzzed objects, loops kept going by stubs): the
  checker's limit; the Wine replay covers those.
- lstrlib job 73976 (0x0033c6e0..0x0033d1c0, 12 blocks) ran past 30 minutes and was cancelled: re-run singly.
- Pre-existing `--wine` failures hash2 listed, not 64-bit and not fixed here: 0x002e84e0 (png_handle_PLTE: call #4
  differs on an input with a null png_ptr), 0x002e9c60, 0x002ea010, 0x002ee9a0; 0x002f4eb0 is on x64t8's start-up
  path (ExportInfoLoader) and left to it.
- `_atexit` (31 dynamic initializers, `fail:tool`): the 32-bit object calls `atexit` (`_atexit` decorated) and the
  64-bit one `_atexit`; a checker gap, the initializers' 64-bit code is otherwise equivalent where it runs.
- x64t8's start-up path (physics loaders, CPlatformManager 0x0008e880, C_265210::run) was left to x64t8: the
  differs there are in differs.txt (src/engine/physics/, src/engine/content/).

## The local-data gate, header-less TUs' HULK_PTR64, this-less definitions, common.h's shared stubs, address-only setters (unb4, 2026-11-13)

docs/native-unbound-plan.md's classes after x64t7, classified on x64t7's proof 72321 (snapshot and binding map of the
tree at 96cba7a7c; build/unb4/s2/classify2.py, ren2's): arm64 macOS **18,254** unbound (x86-64 Linux 18,234, arm64
Android 18,245).

| class (macOS, before) | names |
|---|---|
| address name, IR signature differs: types / widths (pointer / int 2,195, float / int 595, byte widths ~1,240, ...) | 5,169 |
| invented: virtual member of a stub class (no Wine binding: override chains, slot aliases) | 4,428 |
| address name, IR signature differs: argument count | 4,292 |
| - of which the declaration is `void f()` and the name only taken by address (setters, callbacks) | ~2,170 |
| - of which the caller passes `this` and the definition takes nothing | 1,172 |
| invented: constructor / destructor of a stub class | 1,155 |
| invented: member of a stub class (common.h's InitHelper::init 342, ...) | 915 |
| invented: free / C function (the `jmp` thunks to free: thunk_delete, SweepTrack_DeleteThis 536; CRT 52) | 865 |
| invented: data (variables, vftables, RTTI) | 666 |
| address name, data larger than the item | 432 |
| the rest (non-unique 64-bit definitions 166, data inside items 69, unverified 56, ...) | 332 |
| **total** | **18,254** |

ren1's rewriter run again on this classification (build/unb4/s2/rename2.py, 772 of 1,042 TUs before it was stopped)
renamed 25 names: the B2 renames are done. What it skips is the rest: names declared in a header (944, mostly
common.h's), new names already declared (241), operators.

**1. The local-data gate (dg1's open item) and its first finding.** tools/native_local_data.py `gate()` runs in
native_mac.py / native_elf.py `link`: a `local_data` stand-in of the Wine binding map that the native objects still
define under its 32-bit name refuses the link (exit 2; `--allow-local-data` links anyway), unless it is `const` (a
copy holds the same value) or one of `KNOWN` (open items with their reason: 0x0035de40's `sound` and 0x0035e600's
`gSound`, whose 16- / 12-byte items are too small for the string's 64-bit record until the data inventory types
them). The link report lists both kinds. Test: tests/native_host/native_local_data_test.py.

Its first run refused x64t5's two fixed stand-ins, `globalThing` (0x0035fb20) and `gThing` (0x00360870): their TUs
include no tree header, so `HULK_PTR64` (compat/ptr.h) was undefined there and the native build compiled the 32-bit
branch. x64t5's 64-bit branch was dead (and did not compile: the items undeclared, placement new without `<new>`).
compat/native.h, force-included by every clang build, now includes compat/ptr.h. The branches declare their item
(`extern "C" char DAT_004e65b8[]`) and call the constructor's body on it. A scan of the 343 TUs that test HULK_PTR64
found no other TU whose native preprocessor output changes when ptr.h comes first
(build/unb4/scripts/ptr64scan.py).

**2. Definitions that ignore `this` (B6, "argument count", 1,172 names).** A `matches` definition with no parameters
whose callers call it as a member (IR `void(ptr)` against `void()`) takes the `this` it ignores as an unnamed
`void*`. 0x0027af50, an empty `ret` that 409 callers reach with their `this`, is one of them. cdecl, so MSVC emits
the same code. The definition's mangled name and FPO record (`.debug$F`, the parameter bytes) change, and the sym pin
follows. Only definitions that no address-bound reference calls without `this`, and only cdecl ones: 401 definitions
in 149 TUs (build/unb4/scripts/thisfix.py). Left: 3 TUs where a member pointer names the function, 6 definitions their
own TU calls without `this`, and the definitions with parameters (`i8(ptr)` called as `i1(ptr, ptr)`: about 140
names), which need their callers' types.

**3. common.h's shared stubs (944 header-declared names ren1 skipped).** common.h has three stub names that stand for
several game functions. Each is renamed per TU to the address its calls reach, declared in the TU's namespace
(build/unb4/scripts/hdrfix.py, 496 TUs):
- `((InitHelper*)mem)->init()` becomes `((FactoryCtor*)mem)->init_002343b0()`, fight::ConditionFactory's constructor
  (in ConditionFactoryCasterTemplate::vfunc_1), or `init_00236a90()`, fight::TrackFactory's (in
  TrackFactoryCasterTemplate::vfunc_1). The iso TUs' own InitHelper takes the members.
- `thunk_delete` and `SweepTrack_DeleteThis` become `<name>_00263f30`, `_0008d330` or `_00267090`: the `jmp` thunk to
  free (or free itself) that the Wine binding map has the TU's symbol reach.
- BillboardQuad.cpp is left: its calls reach two thunks.

The first version added the declarations to common.h. Its proof build failed the tree's MSVC verification: two
equivalents of src/engine/physics/unk_2e6780.cpp (0x002e9c60, 0x002ea3c0) compiled to other code. MSVC 7.1's
scheduling moves when common.h declares more names, as x64t7 saw for records.h. Bisected: the thunk declarations
move 0x002e9c60, and all of them together move 0x002ea3c0. TU-local declarations keep every TU outside the batch
byte-identical.

**4. Address-only setters (B5, about 2,170 names).** A setter or callback that a TU declares `void f()` and only takes
by address (parameter tables, enum callbacks), whose definition takes arguments. One example is
`char owners::Obj_47ab0::FUN_00047ab0(int)` stored through `&CButtonValueCondition_528d0::FUN_00047ab0`. The fix:
- the declaration takes the definition's IR signature in C types (`char FUN_00047ab0(int);`);
- a free declaration of a member definition takes the `this` as `void*`;
- each address-of is cast back to the type the source used, `(void (C::*)())&C::f` or `(void (*)())f`.

That is the same constant on MSVC (sh2's member-function-pointer rule: complete single-inheritance classes) and the
definition's signature at the native link: 1,624 names in 86 TUs (build/unb4/scripts/b5fix.py). Left:
- 54 TUs whose equivalent blocks' code hashes key the callee by its old name (a re-proof each, `build/unb4/b5-bad.txt`);
- 931 names whose definition takes no `this` (`void(ptr)` against `i8(i32)`: static or free definitions called
  through a member declaration);
- 147 names the TU also calls.

**The 32-bit gate (every edited TU, queue jobs; build/unb4/scripts/objcmp.py, ren2's, extended).**
- The TU's MSVC object before and after must have identical sections. Exception: `.debug$F`, FPO frame data, which
  records a function's parameter bytes.
- Relocations must pair as renames. One stub name may split into one name per address.
- A definition may change its mangled name, at the same value and section.
- Every block keeps its tree_tu check status: matches MATCH with relocations ok, and equivalents' MSVC and clang code
  hashes are unchanged.
- All edited TUs compile natively.

**Commits, proofs, counts.** Two controls were used. The first, 73969 (studio, f22370845, fresh, private data TUs,
image 41a12913), serves commits 1 to 3; each of their proofs is the control's tree plus the commits so far. Commits 2
and 3 were rebased onto x64eq's batch 2 (44cb331c3, which touched 20 of their TUs): git merge-file, then the MSVC gate
rerun on the merged TUs. The second control, 75396 (8c472ddc9, image a9a30ec0), serves commits 4 to 6. Native counts
come from each proof's snapshot and binding map (compile on the queue, link locally).

| commit | TUs / names | proof (image) | native unbound macOS / Linux / Android |
|---|---|---|---|
| (before: x64t7's 72321) | | | 18,254 / 18,234 / 18,245 |
| 1/6 27767b5aa local-data gate, native.h, two iso TUs | 2 + tools | 74381, GATE ok (41a12913, the control's) | 18,254 / 18,234 / - (no name moves) |
| 2/6 46ef94512 this-less definitions, src/engine + global | 90 / 128 defs | 74596, GATE ok (89654b11) | |
| 3/6 85397d74e the same, hulkfight + rest | 59 / 273 defs | 74799, GATE ok (870dd861) | 17,355 / 17,335 / - |
| 4/6 d9cbcb9af common.h's stubs, src/engine + global + rest | 241 | 75897, GATE ok (983be53f) | 16,934 / 16,914 / - |
| 5/6 bb2707bfa the same, src/game/hulkfight | 255 | 76098, GATE ok (00ea770a) | |
| 6/6 e40efb2ef address-only setters | 86 / 1,624 | 76145, GATE ok (00ea770a: names and casts only) | **14,880 / 14,860 / 14,871** |

All ok against their control (0 of 2,008 to 2,019 common frames differ). A proof's image differs from its control's
only where a definition's or relocation target's name changed, which moves code in the link.

**After (macOS, 14,880; the same classifier).**

| class | before | after |
|---|---|---|
| address name, IR differs: argument count, `void`-declared (this-less definitions, address-only setters) | 3,373 | 866 |
| address name, IR differs: argument count, called | 919 | 888 |
| address name, IR differs: types / widths | 5,169 | 5,174 |
| invented: free / C function (common.h's thunk names) | 865 | 379 |
| invented: member of a stub class (InitHelper::init) | 915 | 563 |
| invented: virtual member of a stub class | 4,428 | 4,426 |
| invented: constructor / destructor of a stub class | 1,155 | 1,154 |
| invented: data | 666 | 666 |
| address name, data larger than the item | 432 | 432 |
| address name, other | 332 | 332 |

**Next classes, and what they need.**
- Types and widths at called names (5,174). They concentrate on a few callees:
  - fight::Condition's base 0x00234590 (`BaseInit(int)`, 151 names): the callers pass the owner as an `int`;
  - Track.cpp's factory lookup 0x00236ac0 (119 names): the definition takes the name string as `int` and returns
    `int`, while the callers pass and expect pointers;
  - 0x002672f0's `int` callers (90 names);
  - `Check_0022d2b0` (85 names), 0x002669f0's `bool` / `unsigned` (64 names), 0x0008d340 (58 names).

  Each is one definition or one family of declarations, retyped and re-proven (unb2's method), at about 50 to 150
  names apiece.
- Virtual members of stub classes (4,426). These are override chains: a stub base's `virtual void v0()` overridden in
  each derived stub, slots the Wine map never names. They need the stubs derived from include/gen's classes, or the base
  and every override named by one slot address where the game slots agree (ren2's open item).
- Constructors and destructors of stub classes (1,154). They are mostly Track (220), fight::Action (198), Function
  (179), Condition (53) and pure3d::Entity: a local class whose constructor is declared only. The rule that binds them
  needs the class named `FUN_<ctor>`. Renaming a stub class changes the RTTI names in MSVC objects, so a decision is
  needed; with the real classes from include/gen as bases instead, these resolve with the virtuals.
- The rest of the `void`-declared names (866): definitions with no `this` called through a member declaration
  (static or free definitions), and the 54 TUs whose equivalents' hashes key a setter's old name (a re-proof each).

Totals: **18,254 / 18,234 / 18,245 -> 14,880 / 14,860 / 14,871** (-3,374 / -3,374 / -3,374). Every TU compiles
natively (the compile gate), and no local data stand-in is refused (the new gate; the two KNOWN ones are allowed).
Scripts: build/unb4/scripts (thisfix.py, hdrfix.py, b5fix.py, objcmp.py, ptr64scan.py, cat.py, gatesub*.sh,
commitg.sh); the classifications cls-base.json / cls-q6.json.

## The x86-64 Linux image runs in a local VM (linux1, 2026-11-13)

`hulk-linux` (linux-x64, the SteamOS target) now runs on this Mac: Lima (Homebrew, vz backend) with an arm64 Debian 12
guest that runs x86-64 processes through Rosetta for Linux, Debian's amd64 multiarch glibc / libstdc++, headless,
two read-only mounts (the image, the player's extracted disc) and no port forwarding. `tests/linux/vm_run.sh`
(setup / start / stop / delete / run / host-tests / gdb); procedure, the distro choice and the details in
[native-linux.md](native-linux.md).

On and1's snapshot (x64t7's proof 72321; queue compiles 72409 and 77425, local links):
- the host layer's tests (tests/linux/host_link.sh's executables), linked but never run before: all pass in the VM;
- the image's start-up: 457 initializers, then a Linux-only stop, `missing ?FUN_002674f0` from FUN_002771b0 (the
  drive-name check given `"D:X"`). Root cause: FUN_00277190 (src/engine/core/CementLibrary.cpp, match) read the
  default drive name's terminator as `DAT_0042b50c + 2`, past a 2-byte item; the XBE's byte there is the next item,
  `s_empty_0042b50e`, which the original's relocation names. Natively the byte after the item depends on the link
  (0 on Android / macOS, `'X'` here). The source reads `DAT_0042b50e` now (MATCH, relocations ok);
- with that fix the trace equals Android's (and so macOS's) line for line but for the thread timing, the FP control
  line (`mxcsr` / `fpcr`) and `low-4gb reserved 4095 MB`: the stop is `missing ??0ParticleAllocator` (x64t8 fixed it
  on main since), survey mode the same four names and the same crash in `?run@C_265210`.

`tools/native_elf.py`: the linux-x64 front end gets `-fno-omit-frame-pointer` (the x86-64 Windows front end omits
frame pointers, so every Linux crash and missing report stopped at frame 0; arm64 already kept them). Debugging in
the guest goes through qemu-user's gdb stub (`vm_run.sh gdb`): Rosetta's debug server crashes there.
Not a Wine build input (native flags, one matched block), so no proof pair. VM: `~/.lima/hulk-linux` (1.6 GB) plus
Lima's image cache (1.6 GB); `vm_run.sh delete` and `limactl prune` remove them.

## The 64-bit equivalence gate (gate1, 2026-11-13)

x64eq's sweep ([above](#the-tree-wide-64-bit-equivalence-sweep-x64eq-2026-11-13)) made `equiv.py --x64` a work list;
gate1 makes it a regression gate (equivalence.md "64-bit gate"): `tools/x64_gate.py check --changed-since REF` (or
`tree_tu.py verify . --changed-since origin/main --x64`) runs `--x64` (200 inputs, 60 s) on the blocks whose 32-bit
clang or x86-64 code changed and fails when one is newly **layout**, **ptrtrunc** or **crash64**. The other classes are
reported, never failing (wild64 listed apart as `triage`). config/x64-baseline.json holds the known ones (address ->
class only): x64eq's 1,166 at 96cba7a7c (788 layout, 162 ptrtrunc, 204 crash64/ptr32, 12 crash64), brought to HEAD
below. It shrinks with `--update-baseline` (a block now `equivalent`, or gone); entries are added only by `accept ADDR
--why TEXT`.

**Change detection.** Per block a code key over code_hash's hash of its function in both clang objects (i686 and
x86-64, the text equiv64 compiles), REF's side from a `git archive` snapshot; candidate TUs are those whose text
changed (every TU on a header change). 27,427 of 27,438 blocks get a key; the 11 without one (seven dynamic-initializer
blocks, MSVC `$L` funclets and `_$E` initializers that clang's object doesn't have; four XboxDrive / CementLibrary /
XboxSaveDrive blocks whose 64-bit names the pairing doesn't find) run whenever their TU is a candidate. Precision on
real commits: data3's header commit f22370845 keyed all 2,675 TUs on both sides and found no keyed block changed
(only the unkeyed ran); unb4 1/6 (a header) likewise.

**Validation: the gate over every commit since 96cba7a7c** (`check --changed-since C^ --head C --jobq`, the current
checker shipped onto each commit; a block's last verdict is its state):

| commit | TUs keyed | blocks changed / run | verdicts |
|---|---|---|---|
| 14e8903d2 (hash2) | 12 | 1 / 1 | ok 1 |
| 717b73606 (x64eq) | 1 | 1 / 0 | ok 1 |
| f22370845 (data3) | 2,675 | 12 / 12 | other 11, ok 1 |
| d6321f64d (x64t8 batch 1) | 2,675 | 229 / 229 | **FAIL** (ok 165, other 36, known 18, improved 8, new 2) |
| 27767b5aa (unb4 1/6) | 2,675 | 11 / 11 | other 11 |
| 44cb331c3 (x64eq batch 2) | 124 | 240 / 240 | ok 164, other 42, known 32, known-unclear 1, triage 1 |
| 46ef94512 (unb4 2/6) | 90 | 156 / 156 | ok 148, other 6, known 2 |
| 85397d74e (unb4 3/6) | 59 | 290 / 279 | ok 287, other 3 |
| 8c472ddc9 (and1) | 0 | 0 / 0 | - |
| d9cbcb9af (unb4 4/6) | 241 | 585 / 585 | ok 353, other 232 |
| bb2707bfa (unb4 5/6) | 255 | 683 / 683 | ok 566, other 117 |
| e40efb2ef (unb4 6/6) | 86 | 13 / 13 | ok 13 |
| 1911275b6 (unb5 1) | 54 | 65 / 65 | ok 65 |
| 1fe761b48 (unb5 2) | 2,675 | 99 / 99 | ok 83, other 14, triage 2 |
| 8025b0aae (linux1) | 1 | 2 / 2 | ok 1, other 1 |
| ea6ce3693 (typ1 1) | 2,675 | 64 / 64 | improved 35, ok 14, other 14, known-unclear 1 |

(`tus` 2,675: a header changed, every TU keyed; the 12-15 blocks run there are mostly the unkeyed ones.) What it would
have said: one failing commit, x64t8's d6321f64d, with two new `layout` blocks:

- 0x002656b0 (content registry constructor, LoadStream.cpp): `bufferEnd` is the 256-byte buffer's +256 on i386, +128
  in 32-bit units on x86-64. The two `FUN_0008d6d0` allocations (the request ring of `HulkLoadEntry`, 16 bytes
  natively, and the 256-byte `char` buffer) look typed alike by the checker (an allocator's result typed by a cast at
  another call site), which would make this a checker false positive; not settled. Accepted into the baseline with
  that note, to be looked at with the 64-bit work list.
- 0x0023a550 (ScriptReader, a header-only change for it): `this` of a call read as a wild pointer on x86-64; later
  commits changed its code again and it is equivalent at HEAD, so it is not in the baseline.

39 baseline blocks became equivalent and were dropped: four through x64t8's d6321f64d (0x001db1c0 CSPListener,
0x00231770 the hash table remove, 0x002965a0, 0x00308410) and 35 through typ1's ea6ce3693 (the audio records); none
vanished. Of the 1,166, 91 had their code changed by these commits: 39 equivalent, 47 still in a gating class, 5 now another
class (float 2, wild64, untyped, int), kept. (The table's verdicts are the gate's at the time; d6321f64d's
"improved 8" counted float/wild64 too, before `improved` was narrowed to `equivalent`.) Baseline at HEAD: 1,128 blocks (752 layout, 161 ptrtrunc, 203 crash64/ptr32, 12 crash64; 1 accepted).

**Cost.** Keys: ~0.2 s per TU per target; the whole tree (a header commit) took ~12 minutes for both sides from cold
on the laptop at load ~100 with 2 processes, ~6 minutes with one side cached, seconds when cached. Runs: 200-700
changed blocks finished in 3-30 minutes of wall time on the queue (unb4 5/6's 683 blocks in ~4 minutes on an idle
queue); x64eq's full sweep (27,438 blocks) took ~2-3 hours. Results and keys are cached (build/tree-cache/x64gate/).

**Checker follow-ups from rev1's review** (fc8cd5f8f): `argbound` (a `ret N` callee that addresses a slot past its
N argument bytes is unknown to callee_reads, which argpop's rule assumes), the `0x001a9b10_outparam_wrong_uninit`
regress case, and the rawint heap-span / sized-delete assumptions guarded or stated. regress.py --jobq: every case
ok across reruns; the failures seen were host-dependent (0x000ffef0_compare_chain on mac2, 0x002cb2b0_loop_exit_order's
coverage on a loaded host).

## The 54 setter TUs re-proven; Track's stub classes derived from include/gen's classes (unb5, 2026-11-13)

**Combined HEAD.** No single proof covered x64t8's d6321f64d, x64eq's 44cb331c3 and unb4's six batches together. Proof
76493 (studio, d92decf4e, private data TUs, seeded from unb4's control 75396): GATE ok, 0 of 2,019 common frames differ,
image 00ea770a (q6's). It is the control of the batches below. Native unbound names at d92decf4e (its snapshot and binding
map): macOS **14,880**, Linux 14,860, Android 14,871, classified as unb4's "after" table.

**1. The 54 setter TUs unb4 left (1911275b6).** b5fix's rewrite (`build/unb5/scripts/b5only.py`, 215 names) on the TUs of
`build/unb4/b5-bad.txt`. Their MSVC objects are unchanged but for the renames. The 62 equivalent blocks whose code hash
keyed the old declaration are re-proven: equiv.py at 3,000 inputs (promotable) and `--wine` at 3,000 inputs (all
equivalent), hashes recorded with `tree_tu.py hash --proven`; `--x64`: all 62 equivalent. Proof 76527 (seeded from 76493):
GATE ok, image 00ea770a (names and casts only).

**2. Stub classes derived from include/gen's classes: fight::Track (1fe761b48).** The user's decision of 11-13: a TU's
stub class derives from the include/gen class it stands for, so its vftable's slots are the real class's (the tree's
definitions) and its constructors call the real base constructor by its own name.
- include/gen/fight.h: `fight::Track` declares `Track();`; src/engine/fight/Track.cpp defines 0x00236d40 as
  `fight::Track::Track()` (pin `??0Track@fight@@QAE@XZ`). The +8 word it zeroes goes through a TU-local view
  (`Track_words`): include/gen declares it in the derived classes (88 `int f_08`, 66 `_pad_08`), and moving it into
  Track would change every derived class's 64-bit layout (MS ABI does not reuse a base's tail padding).
- For each stub X that derived from a stub base S whose declared-only constructor the Wine map binds to 0x00236d40, the
  map's game vftable for X names (RTTI) the include/gen class C X stands for. X now derives from `::C`: it keeps its
  constructors and non-virtual members, drops its placeholder virtuals, keeps its own fields past C's 32-bit size
  (explicit pads) and uses C's fields below it (same offset, size and kind; an int stub field over a float one only for
  `= 0` stores). Field mem-initializers of C's fields become assignments in member order. sizeof(X) is unchanged.
  MSVC 7.1 drops the dead vptr stores of C's implicit constructor, so X's constructor still stores one vptr.
  Tool: `build/unb5/scripts/stubderive.py` (libclang on the 32-bit target, layouts by offset; checks the result parses
  on i686 and arm64).
- Of 220 invented Track constructor names, 173 have one derived class with one bound vftable of a known class; the
  tool rewrote 99 of them (84 TUs). The MSVC check (every block's status, equivalents' MSVC and clang hashes) kept 68 TUs;
  17 changed code and are left (`build/unb5/t-bad.txt`): an EH frame where X has member objects with destructors (C's
  virtual destructor must now run if a member's constructor throws), code moves, three equivalents whose hash keys
  the old constructor name. The tool skipped: X declares a destructor or defines a virtual, a field at an offset C
  types differently (pointer vs int, a struct), value-initialized members, a renamed field used in X's own body.
- The proof's whole-tree MSVC verification passes with the header change. `--x64` on the 142 equivalent blocks of the
  69 TUs: unchanged (135 equivalent, 7 fail as before). Native compile 2,675 / 2,675.
- Proof 76629 (control 76527): GATE ok, 0 of 2,006 common frames differ, image bdf8b4bf.

**3. 0x002674f0 returns bool (90ef0d423).** linux1 found the wildcard match unbound natively: its callers
(CementLibrary.cpp) declare `bool`, its definition `char`. The game's code returns `sete al` / `xor al, al`, so the
definition takes bool; `c ? false : true` keeps MSVC's `sete al` (`c == 0` adds an `xor eax, eax`). One checked block
(MATCH, relocations ok): no proof. Not in the counts below.

**Native counts.** Snapshot and map of proof 76629: macOS **14,613** (-267), Linux 14,593 (-267), Android 14,604 (-267). Names gone
357: 215 setters (batch 1), 79 Track constructors, 52 placeholder virtuals, 11 others. New 90: 78 include/gen
destructors (`hulkfight::ai::AIHistoryCountTrack::~AIHistoryCountTrack()`, ...) and 12 shared slot names
(`fight::Track::vfunc_3`, `fight::Param::vfunc_2` / `vfunc_4`, ...). Both are real slots the stub vftables never
named: the game inlines each class's destructor into its scalar deleting destructor (the tree defines that as a stub
`vfunc_5`), and Track.cpp / Param.cpp define the shared slots under stub names. Those definitions taking their
include/gen names (an `equivalent` re-proof for 0x00236c50) binds the shared ones for every Track class at once; the
destructors are B4's (clang emits `??_G` from `~C`).

| class (macOS) | d92decf4e | 1fe761b48 |
|---|---|---|
| address name, IR differs: argument count, `void`-declared | 866 | 651 |
| address name, IR differs: argument count, called | 888 | 888 |
| address name, IR differs: types / widths | 5,174 | 5,174 |
| invented: constructor / destructor of a stub class | 1,154 | 1,075 |
| invented: virtual member of a stub class | 4,426 | 4,464 |
| invented: member of a stub class | 563 | 563 |
| invented: free / C function | 379 | 379 |
| invented: data | 666 | 666 |
| address name, data larger than the item | 432 | 432 |
| address name, other | 332 | 321 |
| **total** | **14,880** | **14,613** |

**What the other families need (measured with the same census, `build/unb5/scripts/census.py`).**
- fight::Action (0x00232660, 198 names; 158 with one bound vftable): the tool rewrote none. Their stubs use the fields
  over include/gen's `void*` words as typed pointers (`mTarget->...`), and adding `gen/hulkfight.h` to some TUs
  collides with their own hulkfight declarations. The definition side is ready (fight::Action::Action() with an
  Action_words view MATCHES, not committed). Needs include/gen's Action-derived classes' fields typed first.
- fight::Condition (0x00234590, 53): the base constructor takes the owner, so X's constructor passes an argument C's
  implicit constructor cannot; needs include/gen constructors with the parameter on each derived class.
- Function (0x001d0480, 179): 143 of 179 have no single bound vftable (several derived classes per TU).
- pure3d::Entity (0x0027b070, 32): gen/pure3d.h and the loaders are x64t9's area now.
- Types / widths: 0x00236ac0 (Track's factory lookup, 109 `ptr(ptr, ptr)` callers vs `i32(i32, ptr)`) needs its
  callees retyped with it (0x002367f0's result, the visitor's slots, 0x002672f0's string, whose 84 callers pass
  `int`), not one definition; left for a per-chain batch.

## Byte offsets on records: audio, core, the unlockables, FE actions (typ1, 2026-11-13)

x64eq's sweep left 1,528 `(char*)P + N` sites whose offset lands in a pad or past the end of a stub class. Each one
is a field read at its 32-bit place, wrong natively wherever a pointer comes before it.

**Grouped by class** (build/typ1/scripts/offcls.py, x64eq's offfix.py with the class of P recorded; cls.jsonl,
group.py): 1,529 sites in 422 TUs, 616 of them in blocks that differ. They fall in 389 classes once the per-function
namespaces are stripped. No class dominates: the largest are CUnlockableMove (17), PhysicsObject (11) and
SeqEventCrossFade (10). By area:

| area | sites | in differing blocks |
|---|---|---|
| fight Track / Action / Condition / Function families (unb5) | 558 | 299 |
| game, other | 599 | 146 |
| engine, other (choreo2, fight nodes, pure3d) | 137 | 58 |
| engine audio / core / om / movie | 110 | 44 |
| physics (x64t9) | 85 | 52 |
| platform/xbox | 40 | 17 |

So the work goes family by family, and it is fastest where a record already exists: records.h (reg5, reg6) has the
audio, core and om instance records.

**Method.** In this tree a field read through a local stub class is checked by the checker against that stub's own
layout. A cast to the record at the site (`(char*)&((Rec*)this)->f`) is right natively but still differs under
`--x64`. So the stub has to carry the fields itself:
- a polymorphic stub takes the record's words past the vftable as its members, or derives from a non-polymorphic
  "words" struct, which MSVC and clang place right after the vftable on both targets;
- a stub with an explicit `void* vftable` embeds the record or derives from it;
- the sites then name the fields.

Two MSVC rules shape this:
1. A polymorphic class with an 8-aligned member moves its first member to +8 after the vftable. AudioSeqStreamFile's
   words are therefore restated 4-aligned in the two stubs that embed it.
2. `static_cast` to a second base tests `this` for null. The base's offset is written as a constant instead
   (`HULK_BASE_OFFSET`, `sizeof` of the first base).

**Batch.**
- **audio (25 TUs).** 22 local SeqEvent/Mix/OmHalStream/HalBuffer/SeqTrack stubs carry their records.h words. In
  gen/audio.h these classes are completed from records.h: SeqEventContainer, Condition, LogicOr, VarTempo, Stream,
  ChannelVolumes, OmHalStream, HalRsdFileStream and HalRadicalAdpcmDecodeStream (the event link and the queue
  pointers become `void*`, the strings are anonymous `{char*; 3 shorts}` structs).
- **core.**
  - Local stubs: ConsoleClient, DriveThread (two views, CoreDriveThread) and InstanceDrive (its second base).
  - CementLibrary: the SafeRefCount base.
  - gen/core.h: DriveRequest's queue link becomes a pointer, and the result word at +0x0c is named in three requests.
- **unlockables.** New include/decls/unlockables.h: the words of CUnlockable and of its Move, Cheat, BlonskyFile and
  Gallery subclasses. 32-bit sizes are asserted. The data pointer at +0x18 moves every later field natively. 7 TUs,
  13 stubs.
- **FE actions.** gen FEDoAction's name is `char f_14[0x20]`, so the class is the XBE's 0x34 bytes on 32-bit. The
  derived classes lose their `_pad_18[0x1c]`. FEDoMenu, FEDoScreen and FEDoSound get their name at +0x34. Two local
  views follow (FEDoScreen, FEDoBackScreen); FEDoBackScreen's target pointer had been stored as an `int`.
- **choreo2 JointDriver.** Its part at +0x18 now sits after pure3d::Entity's packed words (0x14 natively).

**Gates.**
- MSVC: every edited TU checked with `tree_tu.py check --relocs`. The gen header changes (audio.h, global.h, core.h)
  were verified over the 1,850 TUs that reach them (queue jobs 77237-77242, all the batch's files overlaid): 19,019
  matches MATCH with relocations ok, and 3,464 equivalents keep their MSVC and clang code hashes. No block moved and
  nothing needed a re-proof.
- `--x64`: see below.

**--x64 before / after** (x64eq's final.jsonl, then this batch). These are every block of the 25 audio TUs and
the 4 core TUs, plus the 28 edited blocks of the third commit, 654 blocks in all (build/typ1/all-after.jsonl):

| class | before | after |
|---|---|---|
| equivalent | 503 | 563 |
| fail: layout | 57 | 6 |
| fail: untyped | 13 | 7 |
| fail: crash64 | 6 | 4 |
| fail: call | 3 | 2 |
| inconclusive | 2 | 1 |
| fail: int / ptrtrunc / intwidth / wild64 | 27 / 5 / 2 / 1 | 28 / 5 / 2 / 1 |
| unsupported (no32 / tool) | 30 / 5 | 30 / 5 |

60 blocks became equivalent (50 of them layout), and no block newly fails. One changed class, layout -> int:
0x0025d300's other site, the audio device's buffer list at `DAT_004e5ce0 + 0x14`, which has no record. The gate
(tools/x64_gate.py) passes every commit. The baseline drops 35 blocks (gate1, after typ1 1) and 17 more (179769352).

The six layout failures left in these TUs:
- 0x0024e600, 0x0026e240: an int read as a pointer;
- 0x00253060: SeqActionVarPosDist's event pointer through gen's `_pad_04`; the SeqAction gen classes are not
  completed;
- 0x00253780: a SeqEvent view's constructor;
- 0x0025c2b0: fixed in typ1 4, still reported only for fuzzed indexes past the header;
- 0x0026e140: the console queue's `next`.

**Commits.**

| commit | content | control / proof | gate |
|---|---|---|---|
| ea6ce3693 typ1 1 | audio (25 TUs + gen/audio.h) | 76747 / 76965 | GATE ok |
| 11be7d3b0 typ1 2 | core local stubs (4 TUs) | 77944 / 77954 | GATE ok |
| 4a8f38f07 typ1 3 | unlockables.h, FE actions (gen/global.h), JointDriver | 77944 / 77955 | GATE ok |
| 179769352 | x64 baseline ratchet (17 blocks) | | x64 gate ok |
| d713a09a7 typ1 4 | OmHalStream::vfunc_9 (one block) | | |

The controls and proofs ran on studio with private data TUs, each proof seeded from its control.

**0x001a9b10 and gen/core.h (held back).** A gen/core.h change typed DriveRequest's queue link as a pointer and named
the result word at +0x0c in three requests. It passes `tree_tu verify --relocs` over the whole tree as queue jobs
(27,438 blocks; EffectAction.new_throw.cpp's 0x001a9b10 keeps its MSVC hash edf80f70a210). Yet the Wine build's tree
check (materialize) on studio compiles that block to 76aee2ab8faa, twice: proofs 77916 and 77945, on two bases. The
two checks disagree on one TU with the same inputs. The change is parked in build/typ1/parked/, so the three
DriveRequest blocks keep their byte offsets. To find out: compile EffectAction.new_throw.cpp the way materialize does
and the way verify does, and diff the preprocessed text and the flags. 0x001a9b10 is the block whose MSVC scheduling
follows its headers (x64t8).

**Not done, and what it needs.**
- The fight Track / Action / Condition / Function stubs (558 sites): unb5's derivation from gen classes covers them.
- physics (85): x64t9.
- gen/pure3d.h: pure3d::Camera's two matrices at 0x4c / 0x8c (5 blocks). The file had another agent's uncommitted
  edits.
- The rest of the game side needs records first, found from constructors and accessors as this batch did. Big FE
  classes come first: FEContainer (0x978 bytes), FEScreenBase / FEMenuBase (0xb40), TextWindow, VScroll,
  ImageSelector. Then:
  - HUDOverlay;
  - the fight nodes (fight::Branch / Node / Reference: Entity words, a type, a list at +0x18, a pointer at +0x1c;
    Reference's {0, 0, -1} triple at +0x28);
  - fight::ParamValue (its word at +4 is unknown);
  - CSPManager, CCameraManager, CAmbientsManager.
- platform/xbox ControllerXBox: the system's update 0x00269170 is a replay pin. Left alone.
- Blocks the sweep calls equivalent can still read past a 1-byte stub (`E_250fe0`, `Item_337040`): the checker cannot
  see a read beyond a stub's end. Equivalent blocks with byte offsets (0x00092e50, 0x00250fe0 ...) need a re-proof
  when edited, so they were left.

## include/gen/ becomes hand-maintained source (gen1, 2026-11-13)

User decision 2026-11-13: no more generated headers. include/gen/ is source, edited by hand like src/ since
merge-once; `tools/gen_headers.py` keeps only the layout probe. Commit 800a615f7; [headers.md](headers.md) has the
model, merge-once.md a note.

**Loss check.** HEAD 9bbef387f exported with `git archive` into build/gen1/, the generator run there on the committed
inputs (build/rtti.json, functions.csv, the XBE, include/gen/evidence*.json, CURATED_*), the result diffed with the
committed headers: 219 lines in 7 headers differ (audio 23/14, content 5/0, fight 1/0, global 5/7, owners 42/25,
physics 15/32, pure3d 32/18; committed/generated). Each one is a hand edit the generator lacked:

| header | the committed side (hand edit) | the generator's side |
|---|---|---|
| audio.h | typ1's record views: HalRadicalAdpcmDecodeStream / RsdFileStream / OmHalStream words, SeqEvent* list links, string records, SeqEventContainer's f_0c / f_10 moved up from Condition / LogicOr | pads and `int` |
| content.h, pure3d.h | x64t7 / x64t8 `HULK_REFCOUNT_PACK` on LoadObject / NonCopyable; x64t2-x64t8 pointer fields, d3d shader classes completed to the XBE's allocation sizes, `vfunc_8(float)` / `vfunc_10(int)` (x64t4), comments | pads, `int`, `void*` parameters |
| fight.h | unb5's `Track();` (0x00236d40, out of line) | no constructor |
| global.h | typ1's FE action names (`char f_14[0x20]`, `f_34[0x20]`) | `char f_14`, pads |
| owners.h | x64t3 / x64t5 / x64t8 records (Obj_28fad0 derived from X_28f9a0, d3dDisplay's leading words, the hash table's slots) | flat pads, `int*` |
| physics.h | x64t5 / x64t6: CollisionVolume's words 0x1c-0x34 moved into the base, CollisionObject's owner / shape pointers | the same words in each subclass |

Nothing in the generator's inputs was missing from the committed headers, so nothing was ported. The generator's 19
dropped evidence items (signature arity contradicting `ret N`) stay dropped. Function names are not header content, but
seven of evidence-fnames.json's 278 were never applied (by decision, consolidation-plan.md section 13); recorded here
since the file is gone: 0x00047b00 `SetAxis_00047b00`, 0x00047b10 `SetCompareTime_00047b10`, 0x00047b20
`SetTime_00047b20` (definitions in owners.h), 0x0012e4d0 `SetGameState_0012e4d0`, 0x0012edf0 `SetText_0012edf0` (a
rename changes which sources merge), 0x0023cb40 `SetPS2_0023cb40`, 0x0023cb70 `SetWin32_0023cb70` (fight::PlatformCondition's
"pS2" / "win32" setters, registered by 0x0023cce0).

**The flip.**
- Banners: "GENERATED ... DO NOT EDIT" -> "source, edited by hand ... `--probe` checks the layouts" (same line counts).
- Deleted: include/gen/evidence.json, evidence-fnames.json, evidence-names.json, evidence-owners.json, evidence-rn.json
  (101k lines; no check reads them; `git show 9bbef387f:include/gen/<file>` restores one).
- `tools/gen_headers.py --probe`: its model now comes from RTTI and the XBE only (bases, vftables, slot implementers,
  destructor slots), not from the generator's layout. The size check compares with config/gen-sizes.json, a ratchet of
  the 4,039 concrete classes' 32-bit sizeof recorded from 9bbef387f's headers (`--probe --update-sizes` records an
  intended change); out-of-line constructors are read from the headers. It exits 1 on any problem (it used to pass when
  only layouts failed). The old probe failed on the committed headers (15 sizes against the generator's layout,
  fight::Track's vftable not emitted); the new one passes: 18/18 headers, 4,238/4,238 classes, 4,266 vftables,
  27,439/27,439 slots, 4,238 base descriptors, 4,039 sizes. ~10 s locally.
- tests/test_gen_headers.py: "include/gen is current" dropped; the constructor scan, the model and two probe tests
  (the headers check; a size change is reported) added.
- Retired (they exit with a message): migrate_gen, rn_members, rn_sigs, rn_ptrfields, rn_fields, ptr_slots,
  param_fields, rename_fields, fn_names, owner_classes. rn_transform's clang helpers (CLANG, SwapFail, the AST range
  helpers, the record-layout dump) moved into it from gen_headers.py, so name_unify / rn_plan still import.
- Nothing in the build or proof pipeline regenerated include/gen/ (no build, materialize, Wine or native tool called
  the generator); now nothing can.

**Gates.** Comments only, same line counts, so no compiled code changes:

| check | result |
|---|---|
| `tree_tu.py verify . --relocs`, the whole tree on 9bbef387f + the new headers (job 78138, mac2) | 22,339 matches MATCH, 5,099 equivalents' code hashes ok (msvc, wine), 0 errors |
| x64 gate (`x64_gate.py check --changed-since 800a615f7~1 --head 800a615f7 --jobq`) | x64 gate: ok. 27,438 blocks keyed in 2,675 TUs on both sides, no keyed block changed; the 11 unkeyed ones (four XboxDrive / CementLibrary / XboxSaveDrive blocks, seven dynamic initializers) ran: unsupported:tool, as on every header commit |
| `gen_headers.py --probe` on 800a615f7's headers | all ok (above) |

No Wine proof: no object changes.

**The ratchet in use.** Minutes after the flip, unb6's 81e985467 (fight::Track declares f_08) recorded its one 32-bit
size change with it (`CScrubberTrack` 8 -> 12). The shared checkout's uncommitted headers also show
`pure3d::SpriteParticleEmitter` 460 -> 480 (another agent's work in progress): to be recorded with `--update-sizes` by
whoever commits it, if meant.

**Proposal: the probe in a regular check.** `tree_tu.py verify` could run `gen_headers.py --probe` when a file under
include/gen/ changed since `--changed-since` (or always in the whole-tree verify; 10 s on a host with wibo), failing
like a block. Not wired in yet.

## hash3 (2026-11-13): the 0x001a9b10 hash disagreement

**Root cause.** typ1's whole-tree "pass" of its gen/core.h change (27,438 blocks) and the Wine build's `code_changed`
on 0x001a9b10 (proofs 77916, 77945) were checks of different files. The verify jobs (76770-76773, 77213-77216,
77237-77242, 77938-77953) overlaid only `job/tus.txt`; a queue job is `git archive HEAD` plus its overlay, so they
checked HEAD (the parked DriveRequest sources use `&this->f_0c`, which HEAD's gen/core.h lacks: they could not have
compiled against the change). Materialize and verify are one function (`verify()`, one `compile_tu`, one cache); the
same files give the same object in both layouts, on every host and path.

**MSVC 7.1.** 0x001a9b10's two loads (`mov ebp, [esp+1c]` / `mov esi, [esp+30]` before a jmp) swap with the number of
symbols declared before the function in the TU, nothing else (tested: name and length, macros, comments, paths, env,
declarations after it). Six equivalent blocks behave so (sweep of every TU, build/hash3/sweep): 0x001a9b10
(EffectAction.new_throw.cpp), 0x000b86b0 (unk_0b4cf0.GS.cpp), 0x000ba040 (unk_0b4cf0.iso_000ba040.cpp), 0x00027930
(unk_0240b0.iso_00027930.cpp), 0x002e9c60 and 0x002ea3c0 (unk_2e6780.cpp); no matches block. Any header that adds or
removes declarations reaching them re-proves them on MSVC (one 3,000-input run; their clang code doesn't move).

| | result |
|---|---|
| whole tree at 9bbef387f with the new tree_tu.py, `verify --relocs` (78079-78086) | 2,674 TUs, 27,438 blocks: all MATCH with relocations ok, all hashes ok |
| the same with typ1's parked gen/core.h + 3 DriveRequest TUs shipped (78111-78118) | one failure: 0x001a9b10 msvc code changed (76aee2ab8faa), `@w` unchanged |

**Fix (1b4e76aef).** `verify` prints `inputs` {tus, headers}: content digests of the TUs and every reachable header,
independent of the tree's location; `tree_tu.py inputs ROOT --tus LIST` prints them locally. A job's pass now names
the files it checked. tests/test_tree_tu_inputs.py.

**typ1's parked change** is consistent under both checks: it needs 0x001a9b10 re-proved on MSVC at 76aee2ab8faa
(`equiv.py` 3,000 inputs, `hash --proven`), nothing else; then its Wine proof.

## Accesses past the end of a data item (scan1, 2026-11-13)

linux1's FUN_00277190 read the byte after the 2-byte "D:" item as `DAT_0042b50c + 2`: right on the 32-bit builds
(the items sit at the XBE's distances), a stray byte natively. `tools/data_overreach.py` finds that class in the
compiler's output: per DIR32 relocation of a tree TU's MSVC object that names a data item, the addend is the constant
offset and the instruction the access width; the access must end inside the item config/data.json gives
(docs/data.md "Accesses past an item"). tests/test_data_overreach.py.

| | |
| --- | --- |
| first run (HEAD ffb68ff69, job 77960, 2,675 TUs) | 25 reported, 15 informational |
| (a) a read of another item | 1: FUN_00262930 read the IMA step table 0x0042ac58 as `DAT_0042ac18 + 64 + 4i` (9bbef387f, match) |
| (b) a mis-sized item | 5 items, 24 hits: the audio formats 0x004cc248 (records.h `AudioFormatEntry[6]`), the word 0x004cdca8, the voice count arrays 0x004e3768, Perlin's noise tables 0x0056b7c0.., the joint-name pointers 0x0048f6d0 |
| (c) benign | 15: loop bounds at a field of one past the end (dynamic initializers, d3dPrimBuffer, the drive registry, controller ports, SeqEvent types), negative index constants (Lua's `token2string[token - 257]`, `DAT_0042720c[op - 6]`, a `[esi - 4]` walk) |
| after the fixes (job 78132) | 0 reported, 16 informational |

What each (b) did natively before: FUN_0024c1c0 / 0024c200 walked six 24-byte format entries from a 1-byte item; the
noise initializer wrote 14 KB through a struct overlaid on a 1 KB item and the noise functions indexed a 4-byte
permutation item; FUN_001f5c20 cleared and counted 48 bytes past a 28-byte item; FUN_000464c0 walked three
"pointers" whose item was a 4-byte string (the words' bytes read as text); FUN_002722b0 read a word from a 2-byte item.

## The last size stopgaps on records, start-up past the physics loaders and the drive open, PathAction's evaluation order (x64t9, 2026-11-13)

x64t8's follow-up. Three parts went to sub-agents (x64t9-pw, x64t9-mgr, x64t9-spe) whose edits were gated and proven
together with this agent's.

**The stopgaps are gone** (user rule 11-12; docs/tech-debt.md keeps only the views that still lie at 32-bit offsets).
- `HULK_X2_88020` -> include/decls/managers.h: one record per manager CGame's set-up 0x00088020 allocates (18), the words
  each constructor writes, pointer words as pointers (evidence per record in the header: the constructors' stores, the
  set-up calls 0x00088020 makes on each, the managers' other views, gen classes). Each constructor's view checks
  `HULK_MGR_SAME(view, record)` on every build; `HULK_MGR_SIZE32` pins the XBE's sizes. CUnlockablesManager's clear is
  `sizeof(items)` (natively it cleared half of its 0x2fe pointers).
- `HULK_PW` -> include/decls/physics_world.h: `HulkBodyPool` (0x6c), `HulkCollisionDetector` (0x40), `HulkCollisionSolver`
  (0x100, with `HulkSolverState`, `HulkContact`, `HulkSymMatrix`), `HulkContactBuffer` (0x10; the world's word at 0x1c0 is
  its own: 0x00300c90's detector follows the buffer at +0x10) and `HulkPhysicsWorld` (0x1c4; natively 0x298). Views take
  `HULK_WORLD_AT` / `HULK_SOLVER_AT` or derive from the records; 0x002ef0b0 allocates `sizeof(HulkPhysicsWorld)`.
  0x002f8d70's contact (11 `unsigned` words) and 0x00304350's clear (`int` begin / end) kept pointers whole only now.
- SpriteParticleEmitter (x64t8's open item): include/decls/particle_emitter.h, `HulkSpriteParticleEmitter` (0x1e0,
  natively 0x240) and `HulkEmitterState` (0x114 at 0xa8), `HULK_SPE(k)` / `HULK_EST(k)`; every view in the emitter, renderer,
  updater and particle-loader TUs at the record's native offsets; gen's class completed to 0x1e0 (gen-sizes 460 -> 480).
  Two native heap overruns went with it: 0x002ab8e0 sized the blend-state list `count * 4` for 8-byte pointers, and
  0x002ac610's live-list fill read 8 bytes from a 4-byte local.

**Start-up** (macOS, each iteration a snapshot of the tree plus the batch, compiled on the queue, linked locally):
- 0x002f5130 (physics' loader registration): ExportInfoLoader as `HulkChunkHandler`'s words with the game's vftable stored
  by address (its local `novtable` class had no native slot 0); the five loaders allocated at the record's size (were
  0x14: 4 bytes short natively).
- 0x00271530 / 0x00271410 (CPlatformManager 0x0008e880's `thunk_FUN_00271530`): one declaration of 0x00271410 with the four
  words the original passes, the name a `const char*`, the third word the drive's priority (an `int`: the callers pass 1).
- 0x00277110 (InstanceDrive's constructor) and 0x002756c0 (DriveOpenRequest's): the constructor's second argument is that
  priority (was a `Context*` whose `FUN_002705f0` member was really the free 0x002705f0, which returns a global's
  address); 0x00272b60 is called as it is defined (request, priority, flag; returns int); DriveOpenRequest takes the
  InstanceDrive it opens and calls the base constructor 0x00275600 as the constructor it is (returns `this`).
- **Where it stops now**: 0x00275600 (DriveRequest's constructor) +0x58, reading the InstanceDrive through 32-bit byte
  offsets (`(char*)p8 + 4` for the IMutable base, `+ 0x14` for the pending count). InstanceDrive needs a record (its
  words as 0x00277110 writes them: two vftables, the count, the source, the priority, the state, a flag) shared by
  CementLibrary.cpp and DriveRequest_2.cpp (and the other Drive*Request TUs that call 0x00275600 with an `int`).

**PathAction 0x0011e4a0** (user: investigate first). x64t8's rewrite (six ids' high words named as interior to their
8-byte items) failed `--wine` at input 474, and so did HEAD's source: `call #12 to 0x001fc8c0: this is 0x400309ac,
expected 0x2d`. Root cause: a source bug, not the checker. `e0->FUN_001fc8c0(FUN_0027b020(pt))`: MSVC 7.1 evaluates the
argument first and loads `this->e0` after the call (`call FUN_0027b020; mov ecx, [esi+0xe0]`); clang follows C++17
sequencing and loads `e0` before the call. The checker treats the opaque callee as able to change `e0` (the directed
input does), so the two passed different `this`. x64eq's `argpop` (717b73606) is not involved. The four sites compute the
id first. Re-proved: MSVC 3,337, `--wine` 3,256 promotable, `--x64` equivalent (before: equivalent).

**ExportInfoLoader::vfunc_5 0x002f4eb0** (`--wine` failure): a checker gap. MSVC 7.1 inlines `memcmp` (`repe cmpsb`); clang
calls it, and `_memcmp` was no intrinsic, so the call paired by position with Reader::FUN_002669f0 (`free_decl_of_thiscall`).
equiv.py now runs it semantically (ca7333dac). Its branch coverage stays 22/30 on both sides: the unit-name compares need
the stub-filled name to hold the literal and the length byte to put the terminator after it, two fills directed inputs
do not combine. Not promotable; its hash is unchanged.

**0x002656b0's gate entry** (the lead's question): a checker issue. equiv64 typed every allocation of one callee by the
body's first cast of it, so the registry's 256-byte `char*` buffer was read as the request ring's `HulkLoadEntry` array.
Each call site now keeps its own cast (a703544e0, `sitecasts`); the baseline entry is gone (what is left is `fail:int`, a
fuzzed count's wrap).

| gate | result |
|---|---|
| tree_tu check --relocs, every edited TU and the new headers' includers (sub-agents: gen/pure3d.h's 1,727 includers on the queue with the edits shipped) | every match MATCH relocs ok; equivalents code ok/ok or re-proven (`hash --proven`): 0x002f5130, 0x0011e4a0, 0x00271410, 0x002d4200; 0x00088020 re-run, hash unchanged |
| x64 gate, batch 1 (39 TUs, 110 changed blocks) / batch 2 (3 TUs, 5) | ok / ok; 4 improved dropped from the baseline (0x002ac610, 0x002d4610, 0x002d63f0, 0x002ef050) |
| `--x64` before / after (touched blocks) | 0x002f5130 fail (registry `this` wildptr) / fail (the allocation `sizeof`, by design); 0x0011e4a0 equivalent / equivalent; 0x00271410 crash64/ptr32 / the same (the drive registry's 32-bit entries); 0x00277110, 0x002756c0, 0x00271530 equivalent / equivalent; sub-agents' lists in their hand-backs (no block newly in a gating class) |
| Wine proof, batch 1 (4eacc053c) | control 77249 (1fe761b48), proof 77252 seed:77249: GATE ok, 0 of 2,017 frames differ |
| Wine proof, batch 2 | control 78224 (a703544e0), proof 78352 seed:78224: GATE ok, 0 of 2,010 frames differ |

Native unbound (each side's own snapshot and binding map, compiled and linked on the queue): control 77249
**14,613 / 14,593 / 14,604** (macOS / Linux / Android) -> proof 77252 **14,602 / 14,582 / 14,593**.

Follow-ups: InstanceDrive's record (above); the views listed in docs/tech-debt.md; the contact array (0x00304300,
`DAT_004d2f80 * 0x44` for a 0x58-byte native contact); typing `DAT_00554c14` as `HulkPhysicsWorld*` would let `--x64` map
the eleven physics `layout` blocks that reach the world through it; gen's `owners::State_1eb220` still holds CGame as
`unsigned int` (unused now); 0x002d5cb0 (vfunc_15) fails `--x64` since gen's `f_84` (the allocator) is a raw
`hulk_uintptr` to the checker.

## Track's +8 word, the implicit destructors, Condition's owner word (unb6, 2026-11-13)

The user's decisions of 11-13 for unb5's leftovers: Track's derived classes' new `~C` names, the +8 word in
`fight::Track`, and the gen work for the Action / Condition / Function stubs. include/gen is hand-maintained since
gen1 (800a615f7): every edit below is a direct header edit (no generator inputs), checked with
`gen_headers.py --probe` (run in a private export of HEAD + the edit; the run in the shared checkout was refused).

**1. fight::Track's +8 word (81e985467).** `fight::Track()` (0x00236d40) zeroes +8; 228 classes below Track
(directly or through CTrack) declared it themselves. Track now declares `int f_08` inside HULK_REFCOUNT_PACK /
_END: natively it is 20 bytes, so a derived class's words follow f_08 exactly where they were when each class
declared it. Track.cpp's `Track_words` view is gone.
- 32-bit (clang -fdump-record-layouts on all 249 Track classes): every field at its offset; sizeof changes only for
  the field-less fight::Track, CTrack and CScrubberTrack (8 -> 12; config/gen-sizes.json).
- Native: no field moves except CGrappleInvulnerableTrack::f_14 (32 -> 28: now right after CInvulnerableTrack's
  f_10, as on 32-bit); 132 classes lose 4 bytes of tail padding.
- One source used the old pad (WorldConeDamageAction.cpp, MotionBlurTrack's constructor): `f_08 = 1`.

**2. The `~C` names: implicit destructors (8e982dfec).** unb5's 78 new names were destructors include/gen
declared (`virtual ~C();`) for classes whose destructor no source defines. The game has no `??1C` for them: it
inlines the destructor into each `??_G`.
- Tried first: the tree's stub `??_G` blocks (`C::vfunc_5(flags)` on TU-local classes, 76 of the 78) rewritten as
  `::C::~C() {}` on the gen class (build/unb6/scripts/gdtor.py, relocal.py for the TUs' colliding local classes),
  with a clang-only function constructing C so clang emits `??_G` beside the vftable. MSVC 7.1 then drops the
  derived vftable store that the game's 36-byte `??_G` blocks have (`mov [esi], vft; call ~Track`), for an
  out-of-line, inline, implicit or non-empty destructor alike (build/unb6/exp/g1.cpp, g2.cpp), so none matched.
  How the game's compiler kept that store is open; the stub blocks stay.
- Done instead: the 461 classes below fight::Param whose destructor the tree does not define (no `// sym: ??1C`
  or `??_GC` pin) lose the declaration; their destructor is the implicit one (scripts/dropdtor.py). The 16 the
  tree defines keep it (GrappleAnimationTrack, CTrack, CFightNodeCondition, ...). Natively clang inlines `~C` and
  emits `??_G` with each vftable it emits, so the names are gone rather than bound. The game vftables' `??_G`
  slots keep the tree's verified stub blocks.
- `fight::Track::~Track() throw()` is defined at 0x00236d60 (Track.cpp; was the local Track_236d60). `throw()`:
  without it MSVC wraps the body in an EH frame for the implicit base call; the game's code has none.
- Caveat: a class whose real destructor destroys members (HulkActionTrack's object at +0x18, ...) gets a gen
  implicit destructor that does not. Only clang-emitted local `??_G` (stub vftables) use it; the game's own slots
  run the verified blocks. Typing those members in gen fixes it class by class.

**3. fight::Condition's owner word, constructor and destructor (d2591fc45).** Condition's constructor
(0x00234590) stores 0 at +4 and its argument at +8; its destructor (0x002345b0) releases +4.
- gen: `Condition(void* owner = 0)` (the default keeps every class default-constructible: the header probe
  constructs them), `~Condition() throw()`, `void* f_08`. 194 derived classes drop their +8 pad. Natively the
  derived classes' words after +8 move 4 bytes (the pointer's own size).
- Condition.cpp: 0x00234590 is `fight::Condition::Condition(void*)`, 0x002345b0 `fight::Condition::~Condition()`.
- 32-bit sizes: 15 field-less Condition classes 8 -> 12 (--probe --update-sizes).
- 0x001a9b10 (the declaration-count block) changed its MSVC hash with an intermediate version of these headers
  (re-proven: equiv.py 3,000 inputs promotable, --wine 600 equivalent); with the committed headers it keeps
  HEAD's hash, so the commit carries no hash change.

**4. fight::Param::~Param at 0x00234210 (af4ab7a92).** Param.cpp's `FUN_00234210` (only that TU named it) is
`fight::Param::~Param() {}`; Track's and Condition's destructors call it by that name. MATCH, relocations ok.

**Gates.** Every batch: whole tree on the queue with the edited files shipped (2,675 TUs, 27,438 blocks, 0
failures; the overlays were in effect: the first run caught WorldConeDamageAction's pad, the dropped `??_G`
experiment showed its diffs), the x64 gate with `--head` a temporary commit of the change (ok each time), a Wine
proof seeded from the previous one on studio with private data TUs.

| commit | content | control / proof | gate | image |
|---|---|---|---|---|
| 81e985467 unb6 1 | Track's f_08, packed | 77961 / 77986 | GATE ok | 237278c4 (= control) |
| 8e982dfec unb6 2 | implicit destructors, ~Track | 77986 / 78194 | GATE ok | a9870b01 |
| d2591fc45 unb6 3 | Condition's f_08, constructor, destructor | 78194 / 78344 | GATE ok | 18b5b5cb |
| af4ab7a92 unb6 4 | ~Param | 78645 / 78649 (fresh control: scan1 changed the data inputs) | GATE ok | 1264ae52 |

**Native unbound names** (compile + link of each proof's clang-probe snapshot with its own binding map;
macOS / Linux / Android):

| state | macOS | Linux | Android |
|---|---|---|---|
| control 77961 (ffb68ff69) | 14,612 | 14,592 | 14,603 |
| unb6 1, proof 77986 | 14,612 | 14,592 | 14,603 |
| unb6 2, proof 78194 | 14,526 | 14,506 | 14,517 |
| unb6 3, proof 78344 | 14,515 | 14,495 | 14,506 |
| unb6 4, proof 78649 (HEAD also has x64t9's and scan1's commits) | 14,511 | 14,491 | 14,502 |

Control -> unb6 3 on macOS: 102 names gone (88 destructors: the 78 Track `~C` and Condition / CTrack ones, 14
others), 5 new: `fight::Param::~Param` (gone in unb6 4), `fight::Condition::vfunc_3` (Condition's shared slot, the
same rename as Track's vfunc_3), and three fn_f0cbe20f names from another agent's batch.

**Not done (decision 3), and what it needs.**
- Condition stubs (31 with one bound vftable): build/unb6/scripts/stubderive2.py passes the base constructor's
  argument on (`X() : C(0)`), with owner constructors on the gen classes (scripts/condctor.py). 11 TUs rewrote;
  9 of them stopped matching: MSVC no longer inlines X's constructor into the factory (it emits C's and X's
  constructors out of line and tail-calls X's), with `throw()` on both or not. Not committed.
- Action (198) and Function (179): not started; unb5's census and blockers stand (typed fields first).
- ParamValue's 12 destructor names: dropping their declarations as in 2 (with `virtual ~ParamValue() {}` inline, as
  ParamValue introduces the slot) changes 970 blocks' MSVC code (vftable comdats / order). Reverted.
- Track leftovers: t-bad's 17 TUs, the shared slot renames (Param::vfunc_2 / vfunc_4 can take their gen names
  in Param.cpp like ~Param; Track::vfunc_3 at 0x00236c50 and Param::vfunc_3 have other signatures and need
  re-proofs).

## The header probe, the submit guard and data overreach in verify (tool2, 2026-11-13)

User decisions D9, D10, D12 of 2026-11-13 (gen1's and hash3's proposals, scan1's scan as a gate). Tools, tests and
docs only (db0318f58); docs/merge-once.md "Checks beyond the blocks" has the reference, docs/compute.md "Workspaces"
the queue side.

**D9: the probe in verify.** `tree_tu.py verify` runs `gen_headers.py --probe` in process when a header under
include/gen/ changed (since `--changed-since`, else uncommitted; in a queue job, shipped) and fails when it fails;
`check TU` runs it when the TU can `#include` such a header; `--gen-probe` forces it. 7 s on mac2, 11 s on the laptop.
- Why unb6's run in the checkout was refused: the auto-mode permission classifier blocked `gen_headers.py --probe`
  as a destructive action. The agent had read the tool at 17:34, when it still regenerated include/gen/ (its emit
  step deleted every header it did not write); gen1's flip to a checker landed at 18:02 and the run came at 18:03.
  The probe itself wrote only to `$TMPDIR`. Its work files now go to a fresh directory under build/tmp/, removed
  afterwards (`--keep` refused inside the checkout outside build/). The docstring says what it writes. Running the
  probe through verify / check also avoids the tool's old name.
- In a job the probe needs nothing shipped beyond the edits: include/gen/ and config/gen-sizes.json are in the base
  tree; rtti.json, functions.csv, the XBE and wibo come through the workspace's links. Job 78819 (mac2) ran it on a
  shipped include/gen/fight.h: ok, 6.5 s.
- The probe now fails `check` / `verify` in the shared checkout while another agent's include/gen edit has an
  unrecorded size change (today: core::DriveCreateDirectoryRequest 12 -> 16, uncommitted). That is the check
  working: the edit's author records it with `--probe --update-sizes`.

**D10: the submit guard.** `jobq.make_job` (every submitter) passes a job whose command runs
`tree_tu.py verify|check` or `x64_gate.py check` (also inside `sh -c`) to `tree_tu.submit_guard`. The guard refuses
the job when one of these has an uncommitted edit or is untracked in the checkout and is not shipped:
- a listed TU (`--tus`, the whole tree, or `check`'s TU);
- a file those TUs can `#include` (include_keys.closure: 86 files for the whole tree);
- a config file the check reads: data.json; x64-baseline.json for the gate; gen-sizes.json when the probe will run.

The command can say `--head-only` to check the commit on purpose. The refusal names the files and says what to pass.
`--dirty` skips files over 8 MB, and config/data.json (8.75 MB) is one of them: the refusal says to name it with
`--files`. The check takes 3 s at submit for the whole tree. The job gets `.jobq/local-inputs.json` and prints
`inputs_vs_local`. `inputs` has a third digest, `reach` (the reachable files only); `headers` still covers every
header, so it differs whenever any header in the checkout is dirty, reachable or not.
- No git in a job: `verify --changed-since REF` found no TUs and passed. It now takes only the base commit, with the
  shipped TUs as the changed ones, and fails if git fails. The x64 gate also runs in a job: the REF side is the
  workspace with the shipped files back at the commit's copies (`.jobq/ref/`), and its equiv runs stay in the job.
  Before this, `verify --x64` could not run as a queue job.
- Not covered: wrapper scripts (`sh job/chkrun.sh`) and x64_gate's own equiv jobs. The equiv jobs ship the dirty
  set, or the `--head` commit's files.

**D12: overreach in check / verify.** `check_tu` scans the MSVC object it already has (data_overreach.object_hits). A
reported class (`over`, `pad`, `addr`, `before`, `indexed`) fails the block it lies in, or the TU's first record for a
hit outside any block. The informational classes (`end`, `negidx`) are listed only. `materialize` counts them too.
config/data.json and the scanner are part of the verify cache's key. A test compiles the FUN_00277190 shape
(`DAT_0042b50c[2]`) with MSVC and gets `over`.

| check | result |
| --- | --- |
| whole tree, HEAD 1c5f08c59 + these tools (job 78937, mac2, `--relocs --x64 --gen-probe --head-only`) | 2,674 TUs: 22,339 MATCH, 5,099 equivalent hashes ok/ok, 0 errors; overreach 0 reported, 16 info (13 end, 3 negidx; scan1's 78132 had the same); probe ok (18/18, 4,238 classes, 4,039 sizes); x64 gate ok (27,438 keyed, the 11 usual unkeyed blocks unsupported:tool) |
| whole tree on db0318f58, committed tools (job 79045) | the same, 2,674 TUs, 0 errors, 0 overreach (16 info), x64 gate ok; `inputs_vs_local` names the 14 unshipped local edits (`--head-only`) |
| tests (studio, job 78938, HEAD + the tools) | 67 OK: test_tree_tu_checks (new, 18), _inputs, _hash, test_x64_gate (+4 in-job), test_gen_headers (+2: work dir, --keep), test_data_overreach |
| refusal in the shared checkout (db0318f58, no `--head-only`) | refused: 14 unshipped files (others' include/gen, decls, data.json, DriveRequest TUs) |

## merge-once (d): matches/ and equivalent/ removed, farm/ archived (del1, 2026-11-13)

User decisions D1 and D2. f98940cf5 retargets every reader of the per-function sources to the tree
(tools/tree_index.py; reader table in [merge-once.md](merge-once.md) "Step (d)") and moves the ten gen1-retired
tools to tools/legacy/; ac307cc62 deletes matches/ and equivalent/ (f98940cf5 is the last commit with them);
the next commit archives farm/ (recipes in [msvc71-pitfalls.md](msvc71-pitfalls.md); ac307cc62 is the last
commit with farm/). For the native builds nothing changes: they already compiled the tree. The Wine build's binding
map now checks each equivalent function on its unit text (TU shared part + block) in equiv.py's standalone mode:
5,099 / 5,099 maps identical to the per-function sources'; control 79153 / proof 79235 (studio): image
byte-identical, GATE ok. Note for later controls: `wine_build_job.py submit` ships the checkout's
wine_build_run.py, so a control of a commit before (d) has to be submitted with that commit's build tools.

## The game was built without C++ exceptions; real destructors and Condition's stubs (dtor1, 2026-11-13)

The user's decisions of 11-13 (D14-D16) on unb6's leftovers: real destructors for the classes whose game destructor
frees members, the source form that keeps MSVC inlining Condition's stub constructors, and ParamValue's destructor
names.

**The root cause of all three: /GX.** The tree compiles every TU with `/O2 /GR /GX /Gy`. The game's code has no C++
exception frame at all: of 18,768 game functions (below 0x00208b9c), none has `mov eax, fs:[0]` / `mov fs:[0], esp`;
the six in the XBE are in LIBCMT (0x00346ab0..0x0035add4). The game was built with /GX- (MSVC 7.1's default).
- MSVC 7.1 /GX does not inline a destructor that calls a base destructor into its scalar deleting destructor (`??_G`
  calls `??1C`), with or without `throw()` on every destructor (build/dtor1/exp/t3.cpp, t5.cpp). With /GX- it does, and
  `C::~C() { delete[] f_10; }` on a class below fight::Condition compiles to the game's 50-byte `??_G` byte for byte:
  vftable store, the frees, `call ~Condition`, the delete (t6.cpp). This is the form the game's 36- to 95-byte `??_G`s
  came from; unb6's "MSVC drops the derived vftable store" was /GX not inlining.
- /GX also explains Condition's stubs (D15): a stub `X() : C(0) {...}` on a base with a virtual destructor needs an EH
  state for the base subobject, and MSVC 7.1 neither inlines it into the factory nor drops the frame. With /GX- the
  9 TUs unb6's rewrite broke match again (no other source change).
- Whole tree with /GX- instead of /GX (queue jobs 78664-78675, tools/compare.py and gen_tree.py overlaid): 27,438
  blocks, 1,886 differ: 1,873 scalar deleting destructors written for /GX (1,016 of the game's are the fight
  parameter templates' `ParamX<T>`, whose tree form is `template <> ParamX<T>::~ParamX() {}`: under /GX- that empty
  user destructor is inlined with its vftable store; the game's are implicit destructors), 10 equivalents whose MSVC
  hash changes, 3 blocks of dynamic_initializers. Everything else is the same code with either flag.
- `// cl-flags: /GX-` (an existing per-TU flag, honoured by compare.py, verify_relocs, equiv.py and tree_tu) is set on
  the TUs below, whose every block matches with it. The default stays /GX until the scalar deleting destructors are
  migrated (decision for the user).

**D15: fight::Condition's stub classes derive from include/gen.** unb6's `stubderive2.py` (build/unb6/scripts) on
the 31 stubs with one bound vftable: 11 rewrite (the others: a stub field over a gen field of another kind or size,
a renamed field used in the stub's body, the base referenced elsewhere; unchanged since unb6). include/gen: every
class below fight::Condition gets `C(void* owner = 0) : Base(owner) {}` (235 classes, build/dtor1/scripts/condctor.py;
the default keeps them default-constructible). 10 TUs take the rewrite with /GX-: CStageCondition_4, CSmartPropAngleCondition_2,
CSmartPropCSMableCondition_3, CSmartPropNameCondition, unk_17f2b0, PrintTrack.iso_00239270, HulkActionLargestCondition_2,
RandomKeyWordWaitCondition_4.iso_00114660, CollisionSourceForceMagnitudeCondition_factory, EffectAction.iso_001aa580.
FightNodeTimeCondition (the 11th) keeps its stub: its constructor 0x00235a30 differs with either flag after the rewrite,
and its six parameter-template `??_G`s need the migration for /GX-.

**D14: real destructors.** The game's `??_G` of the 485 classes below fight::Param (build/dtor1/scripts/gclass.py):
305 only call the base destructor, 79 also call 0x0027af50 (an 8-byte member's empty out-of-line destructor: nothing
to free), 47 call another base's destructor that include/gen declares (CTrack, the fight node conditions, ...; Track's
and Condition's own), and 54 free members: `operator delete[]` of a string pointer (30 classes, 0x00267090),
0x00234150 (a member that releases a reference and frees a buffer, 21) and 0x00236fd0 (a reference member's
release, 10). Natively a missing free leaks
only where a clang-emitted vftable is used, i.e. a stub derived from include/gen (unb5's Track stubs, D15's
Condition stubs); the game vftables' slots are the tree's verified `??_G` blocks, which free as the game does. That
is four classes:
- hulkfight::ai::HulkActionLargestCondition (D15's stub in HulkActionLargestCondition_2.cpp): done. include/gen
  declares `virtual ~HulkActionLargestCondition();` and its words `int f_0c; char* f_10;` (the factory 0x00114030
  allocates 0x14 and zeroes both; 32-bit sizeof 12 -> 20, config/gen-sizes.json); InActiveCondition.cpp (/GX-)
  defines `~HulkActionLargestCondition() { delete[] f_10; }` in place of the stub `f5` at 0x0010e7c0, pinned
  `??_GHulkActionLargestCondition@ai@hulkfight@@UAEPAXI@Z`: MATCH, relocations ok. The stub's constructor sets
  f_0c / f_10. Natively the stub's `??_G` now runs the real destructor.
- fight::PrintCondition (D15's stub in PrintTrack.iso_00239270.cpp), fight::PrintTrack and hulkfight::StatTrack
  (unb5's stubs): their `??_G` (0x00238ca0, 0x00238ce0, 0x0012fea0) are in PrintTrack.cpp and GameStateCondition.cpp,
  whose parameter-template `??_G`s (3 and 26) need the /GX- migration first. Until then their stubs' implicit
  destructors leak their strings natively (before D15 PrintCondition's stub vftable named an unbindable placeholder).
- The other 50 are constructed natively through the game vftables (stub constructors store them), so their verified
  `??_G` blocks free what the stubs' setters wrote. Moving them onto include/gen means moving their constructors and
  setters there too (native layout), class by class with the stubs (stubderive).

**D16: ParamValue's destructor names.** The 970 blocks unb6 saw change (reproduced: jobs 78913-78924, gen/fight.h with
the 15 `~ParamValueX` declarations removed and `virtual ~ParamValue() {}`) are 840 `??1`/`??_G` of the parameter
templates ParamFloatConstRange, ParamEnumConstList, ParamBool, ... and 127 others of the same family: their tree form,
`template <> ParamX<T>::~ParamX() {}` under /GX, matches only while `~ParamValueX` is an out-of-line call. In the game
they are implicit destructors built without EH (0x00234780, the only out-of-line one, is ParamValue's destructor:
vftable store and its +8 member's destructor, shared by every ParamValueX through identical-code folding). So the
declarations go with the same migration: /GX- tree-wide, the parameter templates' destructors implicit, and their
`??_G` emitted by the code that constructs them (the classes' parameter registration functions, which `new` each
ParamX<T>; today stubs). Measured with /GX- and the declarations removed (jobs 78925-78936): 1,846 blocks differ, the
same family.

**Gates.** Whole tree on the queue with the batch overlaid (jobs 79025-79036): 27,438 blocks, 22,339 MATCH with
relocations ok, every equivalent keeps its hashes but 0x001a9b10 (the declaration-count block): re-proven, equiv.py
3,000 inputs promotable (job 79055), `--wine` 3,000 equivalent (79056), `--x64` equivalent (79057), recorded with
`tree_tu.py hash --proven`. gen_headers.py --probe: 4,238 classes ok, one intended size change.
x64 gate (temporary commit of the batch): ok (23 changed blocks: 11 equivalent, 12 unsupported:tool). Wine proof on
studio with private data TUs: control 79238 (HEAD ac307cc62), proof 79240 seeded from it: GATE ok, 0 of 2,008 common
frames differ (prng too), image ef903091. The proof build's own tree verification: 22,339 matches, 5,099 equivalents
with both hashes, no errors.
- Two earlier controls (79146, 79234) stopped at frame 0: the checkout's wine_build_job.py (del1's work in progress) no longer
  shipped matches/ while HEAD's wine_link still read it (three MessageOverlay stub slots unbound, image a884cf28); del1's f98940cf5 fixed that.

**Native unbound names** (each build's clang-probe snapshot and binding map; macOS / Linux / Android): control 79238
14,511 / 14,491 / 14,502; proof 79240 **14,495 / 14,475 / 14,486** (-16). macOS: 21 gone (the stubs' invented
base constructors `??0CCondition_49480`, ... and placeholder virtuals), 5 new: the real slots `vfunc_6` / `vfunc_7` of
CCondition, HulkActionLargestCondition, PropMissileCountCondition, CSmartPropAngleCondition and
CSmartPropCSMableCondition, which the tree defines under stub names; the derived stubs' vftables now name them (renaming
those blocks binds them, as for Track's shared slots).

## InstanceDrive's record, start-up past the drive layer, the physics world typed, typ1's parked change (x64t10, 2026-11-13)

x64t9's follow-up and the user's D7 / D13 (2026-11-13). Control 78653 (1c5f08c59) and 79241 (832b9a28a), studio,
private data TUs; native iteration on 78653's clang-probe snapshot and binding map with the working tree's files.

**1. typ1's parked gen/core.h change (acc91c115).** Applied as a patch (DriveRequest's queue link a pointer; the
word at +0xc of three requests named). At this HEAD it leaves 0x001a9b10's MSVC hash as recorded (edf80f70a210;
re-run anyway: 3,000 inputs promotable, --wine equivalent), so no hash moved. Proof 79242 seeded from 79241: GATE ok.
Proofs and an unchanged control rerun at the older base 1c5f08c59 all hung at frame 0 on studio (79145, 79236,
79239): infrastructure, not the change. Batch 2 then corrected those +0xc words: they are the requests' names
(0x00275880 / 0x00275930 copy 16 characters, ended at 0x1c; DriveFindFirstRequest's 0x104-byte search path), so
`char f_0c[...]`, and DriveCreateDirectoryRequest is 0x20 bytes (0x00276860 allocates 32; gen-sizes 16 -> 32).

**2. InstanceDrive on a record (fe26020e9)** (include/decls/instance_drive.h `HulkInstanceDrive`, 0x24 bytes / 0x38 natively):
the IDrive and IMutable vftables, refs, the drive (`source`), the priority, the requests in flight (`pending`), the
status (FUN_00272880's word), the find handle and the find flag; gen's core::InstanceDrive declares the same words
(its +0x18 was a `void*`, the status is an int).
- 0x00275600 (DriveRequest's constructor) and every drive request's destructor (19 blocks in 18 TUs: the `+ 0x14`
  decrements, the views with a 0x10 / 0xc pad before the count) take the record: the lock through
  `&drive->mutableVftable`, the count as `pending`. The two callers that passed the drive as an `int`
  (0x00275880, 0x00275c80) take `HulkInstanceDrive*`.
- 0x00277110 (the constructor, CementLibrary.cpp): its local polymorphic view emitted its own vftables natively,
  whose IMutable slot was a stub (`?m@InstanceDrive@...` missing right after the record fix). It now stores the
  game's vftables by address (DAT_0042bddc, DAT_0042bdd0) after the IMutable member's own store; MATCH.
- Member objects as locks: MSVC 7.1 calls `p->sub.A()` through the vftable, clang calls the member's declared class
  directly (an undefined stub natively). The drive request TUs' lock calls (build/x64t10/scripts/devirt.py) and InstanceDrive's F0 /
  vfunc_23 / DriveOpenRequest's vfunc_1 now hold the word as `void*` and call `((T*)&p->sub)->A()`.
- InstanceDrive's own views: vfunc_21 (0x00276cc0) read the count at +0x1c natively (the drive pointer's upper
  half), so vfunc_22's wait never ended (the hang after the record fix); vfunc_18, vfunc_23 (the status an int,
  0x00272880 returns int), FindClose's 0x00274940 / 0x002748a0 (find flag, handle, status by name).
- IDrive's slots 24, 26, 27, 28, 31, 32 take the drive thread's methods' types (callback pointer, signal pointer,
  `unsigned char` result / argument, the find pair `bool (unsigned*, unsigned*)`): the thunks 0x00276d60.. forwarded
  them as `int`, which the native link refuses to bind (gen probe ok; MATCH).
- Every block MATCH with relocations ok or code ok/ok (no equivalent block's code changed).
- **Where start-up stops now**: past the drive open, the drive thread wait and the drive thunks, in CPlatformManager
  0x0008e880's controller set-up: 0x00269640 is called with (callback, 0, 0) under a C++ name whose signature the
  definition (`extern "C"`, two `u32`) does not have, so it is unbound; behind it the definition stores the
  controller system pointer through a 4-byte `char[4]` item (DAT_00528398) and the constructor 0x00269030 takes the
  callback as an `int` over a 32-bit view (records.h CoreControllerSystemXBox exists). That needs the item typed
  (records.h), 0x00269030 on the record (an equivalent block: re-proof) and the callers' declarations.

**3. The physics world typed** (records.h `HulkPhysicsWorld* DAT_00554c14[1]`, forward-declared; data_inventory
--check reproducible, only the record count moves; the CTargetAction data TU verified). 0x002ef0b0 allocates
`(HulkPhysicsWorld*)` and builds its parts by member (MATCH). `--x64` of the 26 blocks that read the global:
layout -> equivalent 0x002eccd0, 0x002ece90, 0x002ef0b0, 0x002ef150, 0x002f4df0; layout -> int (non-gating:
a pointer-derived argument or a wild 32-bit `this`) 0x002f36c0, 0x002fa7c0, 0x002fa8c0, 0x002faa30; 0x00304530
layout -> intwidth; the rest unchanged (0x00201f20, 0x0027e4c0 layout for other reasons).

**4. The contact buffer** (0x00304300): `DAT_004d2f80 * sizeof(HulkContact)` and the allocation typed
`(HulkContact*)`: MSVC and clang 32-bit code unchanged (code ok/ok), `--x64` equivalent (with only the size changed
it was `layout`: the checker saw `begin + bytes` untyped). Its readers (0x00304370's 68-byte sort, 0x00304500's
`/ 0x44`) still stride 32-bit contacts natively (docs/tech-debt.md).

**5.** gen owners `State_1eb220::owner` is a `void*` (CGame; managers.h HulkSoundRealTimeManager).

**6. 0x002f4eb0** (sub-agent x64t10-eq, ec01c3faa): equiv.py's `strterm` plants a literal and sets the index
its terminator store uses; `smasharg` classifies an indexed store into the incoming argument words as a smash (the
input becomes inconclusive only when the sides differ). 0x002f4eb0 30/30 on MSVC and --wine, --x64 equivalent;
regress 477 / 478 (the known flaky 0x001fe380_tiny_counts).

| gate | result |
|---|---|
| whole tree, batch 2 shipped (79243-79250) | 27,438 blocks: 22,339 MATCH relocs ok, 5,099 code ok |
| x64 gate (--head a temporary commit) | ok; 4 improved (0x002746c0, 0x00274770, 0x00274840, 0x002ef0b0); 34 drive blocks `unsupported:no32` (the 32-bit run calls through the untyped vftable word: the checker's limit) |
| Wine proof, task 1 | control 79241, proof 79242: GATE ok |
| Wine proof, batch 2 (fe26020e9) | control 79242, proof 79267 seeded from it (private data TUs with the records.h change): GATE ok, 0 of 2,002 frames differ; re-checked on dtor1's 7c8b9c9bb: whole tree and the declaration-count TUs ok |

Native unbound (macOS / Linux / Android): control 78653 **14,511 / 14,491 / 14,502**; proof 79267 **14,446 / 14,426 / 14,437** (65 fewer on each; each side's own snapshot and binding map).

## The tree without C++ exceptions: /GX- by default, native -fno-exceptions; Condition's shared slots (gx1, 2026-11-13)

User decisions D17 (exceptions off tree-wide) and D19 (Condition's shared slots, stubs, leaks) on dtor1's finding: the
game has no EH frame, it was built /GX-.

**Tooling (gx1 1).**
- MSVC: `tools/compare.py` `DEFAULT_FLAGS` is `/nologo /c /O2 /GR /GX- /Gy`. Every MSVC compile of a tree TU goes
  through `compare.compile_obj` (tree_tu check / verify / materialize, build_tree, verify_relocs, equiv.py, data_gen);
  `tools/gen_tree.py` keeps the same default; `tools/gen_headers.py --probe` compiles the headers with /GX- (ok: 18/18
  headers, 4,238 classes, job 80030); `tools/permute.py`'s flag set tries `/GX` instead of `/GX-`.
- `// cl-flags: /GX` marks a TU whose source is still written for exceptions; dtor1's eleven `// cl-flags: /GX-`
  lines are gone (the default).
- clang, native: `clang_probe.common_native()` (COMMON without `-fexceptions -fcxx-exceptions`, plus
  `-fno-exceptions`) is what native_mac.py and native_elf.py compile with; `tools/equiv64.py`'s front end (`--x64`, the
  x64 gate) adds `-fno-exceptions` too (clang++ for a `*-windows-msvc` target enables exceptions by default, so it had
  matched COMMON's). The platform layer (SDL, pddi/bgfx, host CRT) was already `-fno-exceptions`.
- clang, Wine build: COMMON keeps `-fexceptions` for now. Measured with `-fno-exceptions` there (whole tree, jobs
  79845-79856): 72 equivalent blocks change clang code (their cleanup landing pads: locals with destructors). 62 re-prove
  at 3,000 inputs (`--wine`, jobs 79888-79899), but nine fail `--wine` and one is inconclusive: 0x000396a0,
  0x0001fe60 (passes at 600), 0x0026e650, 0x00322990, 0x00224540, 0x00297ba0, 0x00148f40, 0x001c82c0, 0x00094fb0,
  0x0029a630. They fail the same way on HEAD with exceptions on (control jobs 79910-79914): chk1's tightened masks
  (f4a5e5df8), not this change. The Wine flip waits for those blocks.

**Which TUs keep /GX, and why.** Whole tree with /GX- and no other change (jobs 79833-79844): 1,886 blocks differ,
as dtor1 measured: 1,873 scalar deleting destructors in 454 TUs, 10 equivalents, 3 dynamic_initializers blocks.
- The 1,873 `??_G` blocks are written as `template <> ParamX<T>::~ParamX() {}` / `Method2<...>::~Method2() {}` /
  `C::~C() {}`. In the game these destructors are implicit, and the `??_G` (base destructor call, delete; no vftable
  store) is emitted beside the vftable by the code that constructs the class: the parameter registration functions
  (`new ParamX<T>(...)`; in the tree 435 blocks, 402 of them equivalent, in 185 TUs, 105 of those `.iso_` TUs, all
  storing the vftable by hand), the script binding constructors (0x0002e4f0 `Closure2<CActorManager,...>::Closure2`,
  an out-of-line template constructor that also stores `Method2<...>`'s vftable; a stub in the tree) and, for the
  193 non-template classes, their constructors. MSVC 7.1 emits no vftable (so no `??_G`) for an explicit
  instantiation or for a constructor used only in an unused function (build/gx1/exp/e1.cpp, e2.cpp), so a `??_G`
  block has no source form of its own under /GX-: its true form is an empty block whose function the constructing
  code emits. That is D18 (and its Method/Closure counterpart). Until then the 454 TUs say `// cl-flags: /GX`; every
  other block in them matches with either flag.
- 0x0035be90, 0x0035c3e0, 0x0035c4c0 are unwind funclets (`.text$x`) of library code past the game's .text that was
  built with exceptions: dynamic_initializers.cpp and dynamic_initializers.Oy-.cpp are `/GX` for good. The .Oy- TU's
  `try { work(); } catch (...) { throw; }` is under `#if defined(_CPPUNWIND)` (a native build compiles the call alone).
- The 10 equivalents: 4 are in /GX TUs (0x00254760, 0x00285f50, 0x00040550, 0x00147db0); 5 re-prove with /GX-
  (0x001f8670, 0x0028bcd0, 0x0028c040, 0x001fa8b0, 0x002631f0: equiv.py 3,000 inputs promotable, jobs 79886 / 79887;
  `--wine` 3,000 equivalent; `tree_tu.py hash --proven`, job 80016); 0x00148f40 re-proves on MSVC (promotable) but
  its `--wine` fails as on HEAD (above), so GrappleThrowAction.iso_00148f40.cpp is `/GX` until it re-proves.

**Not done: the `throw()` / `__declspec(nothrow)` workarounds.** Removing them (build/gx1/scripts/nothrow.py: 571
`__declspec(nothrow)`, 1,109 `throw()` on anything but `operator new` / `delete`, in 281 of the /GX- TUs) changes no
MSVC code with /GX- (whole tree, jobs 79865-79876), but with the Wine build's `-fexceptions` it changes clang code (the
x64 gate's keys: 208 blocks), so it goes with the Wine flip. The headers keep theirs while /GX TUs include them.

**Gates (gx1 1).** Whole tree with the batch shipped (jobs 80017-80028): 27,438 blocks in 2,674 TUs (the 2,675th has
none), 22,339 MATCH with relocations ok, 5,099 equivalents with both hashes ok. x64 gate (temporary commit
47d086f33): ok, 3 changed blocks (the funclets, unkeyed); its keys are computed with the checkout's tools, so it sees
the text changes, not the native flag. Wine proof on studio (private data TUs):
control 79863 (f4a5e5df8), proof 80029 seeded from it: GATE ok, 0 of 2,019 common frames differ (prng too).
Commit 8d23563ee.

**D19: the five shared slots (gx1 2).** dtor1's derived Condition stubs name the real slots in their vftables; the
tree defined them on TU-local classes. Each block now defines the include/gen class's slot: 0x000482d0
`bool CCondition::vfunc_6(void*, void*, void*)` (MATCH, relocations ok), 0x0004c7c0 CSmartPropAngleCondition::vfunc_7,
0x0004cbe0 CSmartPropCSMableCondition::vfunc_7, 0x0010f0f0 HulkActionLargestCondition::vfunc_6, 0x00181bd0
PropMissileCountCondition::vfunc_6 (the four equivalents keep their helper types in the block's namespace; MSVC code
unchanged, clang code re-proven: `--wine` 3,000 equivalent, jobs 80038 / 80039, `--x64` equivalent, job 80040,
recorded with `hash --proven`, job 80044). The five TUs (job 80045): 184 MATCH with relocations ok, 11 equivalents ok;
x64 gate ok; Wine proof 80050 seeded from 80029: GATE ok, 0 of 2,019 frames differ. Commit 27d8bb82d.

**Native unbound names** (each proof's clang-probe snapshot linked with its own binding map; macOS / Linux / Android):

| state | macOS | Linux | Android |
|---|---|---|---|
| control 79863 (f4a5e5df8) | 14,430 | 14,410 | 14,421 |
| gx1 1, proof 80029 | 14,428 | 14,408 | 14,419 |
| gx1 2, proof 80050 | 14,422 | 14,402 | 14,413 |

gx1 1 on macOS: `terminate` (137 references: clang's handler for a throw out of a `throw()` function),
`_CxxThrowException` (the CRT table's) and a dynamic initializer's `Part::~Part` (its unwind path) are gone with
`-fno-exceptions`; `operator delete(void*, size_t)` references 461 -> 456. gx1 2: the five slots bind.

**Left (D19).** The 20 Condition stubs stubderive2.py skipped (typed gen fields first), and PrintCondition /
PrintTrack / StatTrack's real destructors: their `??_G` (0x00238ca0, 0x00238ce0, 0x0012fea0) are in PrintTrack.cpp
and GameStateCondition.cpp, which are `/GX` TUs (3 and 26 parameter-template `??_G`); with D18 there.

## The controller system on records, start-up past the platform set-up, the language file (x64t11, 2026-11-13)

x64t10's follow-up (user 11-13: start-up first). Control 79287 (88da290a1, studio, private data TUs); native iteration on
its clang-probe snapshot and binding map (plus the relocation names of the edited blocks, local only) with the batch's
files. Control native start-up stopped earlier than x64t10's log said: in 0x00292560's pddi device (below).

**Where start-up gets now** (macOS, i7): through CPlatformManager 0x0008e880 (pddi device, rcfs.txt archives, the
controller system, the Bink callback), CGame's set-up, the language probe 0x000b51c0, to the drive pump: the language
file's open fails (CreateFileA x3, GetLastError) and core::Drive::vfunc_3 0x00272df0 calls the drive error callback's
slot 0 through `CallbackTable::run`, which is 0 natively (pc 0). Next: why the open fails (the name now formats whole)
and what object the drive's `callback` word holds (MyDriveErrorCallback's vftable natively).

Crash by crash (each fixed by its root cause):
- **The projectile pool overran into the pddi device slot.** CStaticAllocator's constructor 0x0008fde0 (start-up
  initializer 0x0035e6b0) builds DAT_004e2210, a 28-byte `char[]` item; natively the class is 0x30 bytes and the
  linker had put DAT_005554a4 (the pddi device slot) after it, so the device came back a zeroed block (0x002c3230's
  slot call at 0x68). records.h `GameStaticAllocator DAT_004e2210[1]`. Its views (owners::BitPool_8fe90, 0x0008ff00)
  still read the data pointer as an int: docs/tech-debt.md.
- **The controller system** (the task): records.h `CoreControllerSystemXBox* DAT_00528398[1]` (was `char[4]`; the
  getter 0x002684b0 returned its low half). The pads' records move to include/decls/controller_xbox.h, which gen/core.h
  includes: gen's core::ControllerXBox / ControllerSystemXBox / ControllerInputPointXBox / ControllerOutputPointXBox hold
  the records' words (the pads `CoreControllerXBox f_20[4]`, the inputs `f_18[20]`, the motors `f_428[2]`, the names,
  callbacks and handles as pointers), CoreControllerSystemXBox's Object part is `CoreObjectBase` (the 64-bit base
  rounding, as gen's f_0c). `HULK_CTL_SAME` / `HULK_CTL_SIZE` check gen's classes and every local view against the
  records on every build; views size their pads with `HULK_CTL_AT` (the record's offset natively, the literal on
  32-bit). gen slot types as the definitions use them: IControllerInputPoint 3 / 4 `const char*`, 7 `(void*,
  hulk_uintptr)`, 8 `void*`, 10 / 11 floats, IControllerInputPointXBox 12 / 14 the pad state `unsigned int*`,
  IControllerOutputPoint 3 `const char*`, IControllerSystem 10 / 11 `void*`, IControllerXBox 21 `hulk_intptr`.
  - 0x00269640: `(void* callback, int heap, int)` (0x0008e880 pushes a third word), extern "C" on both sides; calls
    the constructor by its address name; MATCH.
  - 0x00269030 (re-proved: MSVC 3,000 promotable, --wine): on the record, the game's vftables by address (its local
    class's own vftables had stub slots natively), the pads built by 0x00268fa0, slots through gen's interfaces.
  - 0x00268fa0 (re-proved), 0x002692c0 (re-proved; the buffer a pointer, the state table's entries typed), 0x00268d30
    (re-proved; on the input record: type and field), 0x00268390 (gen member now, MATCH), 0x00269590 / 0x002691f0 /
    0x002685a0 / 0x002686d0 / 0x00268970 (views on the records; code ok/ok), the pad and input methods' 32-bit
    strides (`+ 0x18 + i * 0x34`, `+ 0x428 + i * 16`, `p += 0x4a0`) as the records' arrays (MATCH).
  - The pin 0x00269170 is untouched; its view `Pad_269170` (a shared declaration) sizes its pad with the record
    (32-bit code identical; x64 gate: layout -> equivalent).
  - The state table DAT_004cd6a8: records.h `CoreControllerStateEntry[20]` (240 bytes: the item absorbed 0x4cd790 /
    0x4cd794; ten name words in config/data-pointers.json); its start-up initializer 0x00361760 on the record;
    DAT_004cd69c is a pointer (data-pointers.json).
- **The controller buffer** (0x00270940 / 0x002708e0, unk_2708e0.cpp): one class (the 0x2c-byte view's constructor
  was unbound natively), the words as gen's core::ControllerBuffer (Object part rounded, pointers), size checked
  against gen's; its slot table `f_14 * sizeof(void*)` and read as pointers (0x002706a0 / 0x00270740 / 0x002707d0;
  gen f_24 `char**`).
- **The millisecond clock** 0x00267f80 calls MulDiv64 0x00267e20 with three 64-bit words (six ints were unbindable).
- **The Bink callback** 0x003351a0: `Allocate` / `Init` by their C names (FUN_00266e00 / FUN_002705f0; the native link
  has no address for the others) and `sizeof` the callback (0x10 bytes, natively 0x20).
- **The archive slot** 0x00271560: the output is `void**` (its miss stored 4 of 8 bytes; 0x0008e880 then called through
  0x100000000).
- **The language file** 0x000b51c0: 0x00271230 takes `(File**, const char*, ...)` and 0x002710d0's declaration its
  own parameters; FUN_000964a0 returns nothing (the caller read an int); `__vsnprintf` has C linkage in
  include/game/global.h (the CRT table binds the C name); the languages' table DAT_0040cc74 is records.h
  `const GameLanguageName[6]` (0x000f7120 read the names as ints; 0x001be060's caller too). tools/data_gen.py takes a
  `const` records.h declaration for an .rdata record array.

Declaration-count flips: with the final headers 0x00027930 takes a new MSVC hash (re-proved, 3,000 promotable);
0x001a9b10, 0x002e9c60, 0x002ea3c0, 0x000b86b0 keep HEAD's (they flipped with intermediate header states).

| gate | result |
|---|---|
| tree_tu check, whole tree with the batch shipped (80002-80009) | 22,339 MATCH relocs ok, 5,099 equivalent code ok (three only by comment-line hashes then reverted to HEAD's) |
| rebased onto gx1 (22bc18fe1: /GX- by default; ControllerXBox.cpp, FEThingsBase_3.cpp, dynamic_initializers.cpp carry its `// cl-flags: /GX`) | whole tree re-checked with the batch shipped (80080-80087): 22,339 MATCH relocs ok, 5,099 equivalent code ok on both sides |
| re-proofs | 0x00269030, 0x00268fa0, 0x002692c0, 0x00268d30: MSVC 3,000 promotable + --wine; 0x00027930 MSVC 3,000 |
| --x64 of the re-proved | 0x00268fa0, 0x00268d30 equivalent; 0x002692c0 intwidth (the handle's width); 0x00269030 unsupported (no 32-bit run completes: the checker) |
| x64 gate (--head a temporary commit) | 6 improved (0x00268520, 0x002688e0, 0x00268b00, 0x00268b50, the pin 0x00269170: layout -> equivalent; 0x002691f0 ptrtrunc -> equivalent); one `new` from the gate's cache: 0x00270740 was layout before gen's `f_24` became `char**`, which left its code key unchanged; a fresh `--x64` run of the final source is equivalent |
| Wine proof (studio, play3 to 60000, private data TUs with the records.h changes) | control 79287 (88da290a1; HEAD f4a5e5df8 adds only tools/equiv.py and tests), proof 80049 seeded from it: GATE ok, 0 of 2,025 frames differ |

Native unbound (macOS / Linux / Android; each side's own snapshot and binding map): control 79287 **14,430 / 14,410 / 14,421**; proof 80049 **14,404 / 14,384 / 14,395**. The proof's macOS image stops where i7 did (the drive error callback, pc 0).


## The Wine build without exceptions; the parameter templates constructed for real (gx2, 2026-11-14)

User decisions of 11-14 on gx1's hand-back: D22 (the Wine build takes -fno-exceptions together with the removal of the
`throw()` / `__declspec(nothrow)` workarounds), D23 (the `/GX` marker TUs accepted as the interim state, logged in
docs/tech-debt.md), D18 + D24 (the parameter registration functions construct the real `ParamX<T>`, the Method/Closure
family likewise, TU by TU; each TU loses its `/GX` marker as it becomes /GX--clean).

**gx2 1: D22 + D23.**
- tools/clang_probe.py: COMMON ends in `-fno-exceptions` (no `-fexceptions -fcxx-exceptions`); `common_native()` is
  COMMON (the native list is unchanged, so the native caches stay valid). The Wine build (`msvc` configuration) and
  `equiv.py --wine` (`compile_native`) compile every game TU without exceptions.
- build/gx1/scripts/nothrow.py on HEAD: 585 `__declspec(nothrow)` and 1,091 `throw()` (any function but `operator new`
  / `delete`, whose `throw()` means "may return null") removed in 280 /GX- TUs. No MSVC code changes (whole tree).
  The headers keep their 19 while /GX TUs include them.
- Clang code: 72 equivalent blocks changed (their cleanup landing pads), as gx1 measured. `--wine` 3,000 inputs:
  60 promotable (recorded with `tree_tu.py hash --proven`, 56 of them; the other 4 are in TUs below and keep their
  code); 12 not: 0x00224540, 0x0026e650, 0x00297ba0, 0x001c82c0, 0x000396a0, 0x0001fe60, 0x00094fb0, 0x00322990
  (chk1's list; 0x0029a630 of that list now passes, 0x00148f40's clang code doesn't change), and 0x00102cd0,
  0x00117480, 0x001b65f0, 0x001e7470, which chk1's later commits (bba347f96, 8e8c9f921) made fail since gx1's runs:
  the first three fail identically on HEAD with exceptions on (control jobs 81005-81007), 0x001e7470 passes there
  (102/102 edges) and falls one edge short with the change at the time budget.
- Those 12 blocks would fail `materialize` (`code_changed`), so the Wine build could not run. Their TUs say
  `// clang-flags: -fexceptions -fcxx-exceptions` instead (new: clang_probe.tu_flags, read by the `msvc`
  configuration, its x87 scan and equiv.compile_native; the native builds ignore it) and keep their throw() /
  nothrow: their clang code is the code their recorded hashes prove, so no hash is recorded for a block that doesn't
  pass (D22). Like gx1's `/GX` for GrappleThrowAction.iso_00148f40, a TU loses the line when its block re-proves.
- The regress cases 0x0002cbf0_native_ddtor / _ddtor_off ("stack pointer after return differs by -4") are a /GX
  source (an empty user destructor); since 8d23563ee's /GX- default the MSVC object inlines it into the `??_G`, so
  equiv.py's ddtor rule (the MSVC `??_G` calls exactly the destructor and `operator delete`) no longer applied. The
  two case sources say `// cl-flags: /GX`, as the tree TUs they come from do.
- docs/tech-debt.md: the 457 `/GX` TUs (454 for the `??_G`s, the two dynamic_initializers TUs for good,
  GrappleThrowAction.iso_00148f40) and the 12 `clang-flags` TUs.

- Gates (gx2 1, 83b8912d5): whole tree with the batch shipped (jobs 81066-81077): 27,438 blocks, 22,339 MATCH with
  relocations ok, 5,099 equivalents with both hashes ok. regress.py with the batch's tools (HEAD's 481 cases; jobs
  81310-81369): 481/481 ok; the two ddtor cases fail on HEAD without the change (job 81370). x64 gate (temporary
  commit e0fd34ae8): ok (194 changed blocks, 162 equivalent, 6 known, 26 not gating). Wine proof on studio (private
  data TUs): control 80666 (db514e145), proof 81078 seeded from it: GATE ok, 0 of 2,021 common frames differ (prng
  too).

**gx2 2: D18 in src/engine/fight (nine TU groups).** The form, measured on MSVC 7.1 /GX- first (build/gx2/exp/):
`params[i] = new ParamString<PrintCondition>("channel", &Setter)` with the global `operator new` (0x0008d690,
`HULK_NEW_THROW`), an out-of-line `ParamValueString(const char*)` (0x002349e0) and an inline template constructor that
stores the setter word compiles to the game's registration byte for byte, and emits the class's vftable and its scalar
deleting destructor (`call ~ParamValue` (0x00234780), the delete: 30 bytes) as the game's.
- include/gen/fight.h (build/gx2/scripts/gen18hdr.py), under `HULK_FIGHT_PARAM_IMPLICIT` (a migrated TU defines it
  before its includes): ParamValue's inline constructor (the 8-byte name id at +0x08, 0x0027b0e0); for ParamValueString,
  -Float, -Bool, -Int, -Branch, -ConditionGroup and -Vector a `ParamValueX(const char*)` in place of the user-declared
  destructor (implicit now); for ParamString, ParamFloatConstRange, ParamFloat, ParamBool, ParamIntConstRange,
  ParamBranch, ParamConditionGroup and ParamVector a `template <class S> X(const char* name, S setter)` in place of
  theirs. Unconditionally: those templates' `hulk_intptr f_10` (the setter) and `int f_14` (every registration in the
  game allocates 0x18 for them; 0x20 for ParamEnumConstList): config/gen-sizes.json, 725 instantiations 20 or 16 -> 24.
  The setter word stays a word: typed as `bool (T0::*)(int)` it changed the MSVC code of 164 `vfunc_2`s whose T0 is
  incomplete in their TU (the general member-pointer representation); `hulk_setter_word` stores the member function
  pointer's code address (the setters are now the blocks' own definitions, e.g. `&owners::Object_238910::FUN_00238910`,
  where the registrations named free functions nothing defines).
- The seven constructors 0x00234860, 0x002348e0, 0x00234960, 0x002349e0, 0x00234e50, 0x00235170, 0x00235220 are the
  real `::fight::ParamValueX::ParamValueX(const char*) : ParamValue(name) {}` (MATCH, relocations ok; before: gen
  methods returning `this` or TU-local classes storing both vftables by hand).
- build/gx2/scripts/gen18.py writes a registration from the game's code (its counter, list, names and setters) into
  the TU of its classes' `??_G` blocks: 12 registrations in PrintTrack, WaitTrack, MaybeCondition, CommentTrack,
  SubConditionGroupCondition, StopTrack, SpawnTrack, BreakPointTrack and PlatformCondition. 10 of them were
  equivalent and now MATCH (`matches` blocks); 8 `.new_throw` / `.iso_` TUs that held only them are gone
  (src/link-order.txt). Their 17 `??_G` blocks have no text of their own: the registration emits them (pinned, MATCH),
  and their `(ren2)` native-only explicit instantiations are gone (the constructor emits the vftable natively too).
  The nine TUs are /GX- (no `// cl-flags: /GX`; their throw() / nothrow removed as in gx2 1): 457 -> 448 `/GX` TUs.
- Left in src/engine/fight: OpportunityTrack, ExecuteAction and SequenceTrack also hold a non-template class's `??_G`
  (`OpportunityAction::~OpportunityAction() {}`, ...) whose constructor is still a stub, and with /GX their
  registrations do not match (the `new` gets an unwind frame): they move with the non-template constructors.
  DebugCondition's registration constructs ParamEnumConstList (0x20 bytes: name, enum table, count, setter), and
  unk_2361a0's three construct FightNodeTimeCondition's parameters from another object (below).

- Gates (gx2 2, a75dde828): whole tree with the batch shipped (jobs 81833-81844): 27,438 blocks, 22,349 MATCH with
  relocations ok, 5,089 equivalents with both hashes ok. gen_headers.py --probe (job 81644): 18/18 headers, 4,238
  classes ok (the probe's constructor list now skips `#if defined(X)` regions). x64 gate (temporary commit 133e8ad8a
  on e0fd34ae8): ok, 61 changed blocks: 33 equivalent (0x00234860, 0x00234960, 0x00235170 improved: their baseline
  layout failures are gone with ParamValue's name id at its native place, `ParamValueWords`), 28 unsupported:tool;
  config/x64-baseline.json ratcheted. Wine proof on studio: control 81078 (gx2 1's proof), proof 81848 seeded from
  it: GATE ok, 0 of 2,021 common frames differ (prng too).

**What D18 needs next (measured over the game's 434 registrations, build/gx2/scripts/regscan.py, d18map.py).**
65 sit in the TU of their classes' `??_G` blocks, 128 in a `.iso_` / `.new_*` sibling of it (merge back, as here), and
241 in another object: their classes' `??_G` blocks are in `_params` / `_reg` TUs of low-confidence splits (e.g.
CButtonCondition_params.cpp, 0x000514f0.., holds the `??_G`s of CNameFlagConditionBase's parameters, whose
registrations are in CNameFlagConditionBase_reg.cpp), so those objects' boundaries (config/splits.json) come first.
Families still without a constructor: ParamEnumConstList (226 sites; 0x20 bytes: the enum table and count at +0x10 /
+0x14, the setter at +0x18), ParamName / ParamNameConstList / ParamNameList (ParamValueName and ParamValueNameList
derive from ParamValueString / -StringList, and their constructors store only ParamValue's and their own vftable:
the intermediate constructor must be inline there), ParamFloatPtrConstRange / ParamBoolPtr / ParamScript /
ParamStringConstList (an `int` +0x10 word). The Method/Closure family and the non-template classes' `??_G`
(OpportunityAction, ...) need their constructors real; none of that is in this batch.
The setter word natively: `vfunc_6` calls it through `*(bool (ParamX::**)(int))&f_10`, a member function pointer of
16 bytes on the Itanium targets (Linux, Android), so it also reads `f_14` and the padding as the `this` adjustment,
which nothing stores (the 8-byte MS-ABI pointer on macOS reads `f_10` alone). Pre-existing (the stand-ins stored a
word too); the fix is a native-only member function pointer type for the word (the 32-bit layout keeps one word).

**Native unbound names** (each proof's clang-probe snapshot linked with its own binding map; macOS / Linux / Android):

| state | macOS | Linux | Android |
|---|---|---|---|
| control 80666 (db514e145) | 14,396 | 14,376 | 14,387 |
| gx2 1, proof 81078 | 14,396 | 14,376 | 14,387 |
| gx2 2, proof 81848 | **14,342** | **14,322** | **14,333** |

gx2 1 changes no native code (the native builds were already -fno-exceptions; throw() is no code there). gx2 2 on macOS:
68 names gone (the TU-local stand-ins' invented constructors and placeholder slots, the ~ParamValueX declarations,
the registrations' free-function setter names nothing defined), 14 new: the base classes' real slots
(`ParamValueFloat::vfunc_5`, `ParamValueBool::vfunc_1`, ..., `ParamValue::~ParamValue`) that clang's own vftables of
the constructed templates now name and the tree defines on TU-local or wrapped classes (0x00234780 is a free
function); renaming those blocks onto include/gen's classes binds them (as for Condition's shared slots, gx1 2).

## The archives mount, the drive's paths and cement libraries on records, the projectile pool's views, the x64 gate's type key (x64t12, 2026-11-14)

x64t11's follow-up (user D25: macOS start-up first). Control 82120 (4732b7da8, studio, private data TUs); native
iteration on the controls' clang-probe snapshots and binding maps (80601 at db514e145, then 82120) with the batch's files.

**Why the language file did not open.** The IO trace (`HULK_TRACE_IO=1`) showed `D:\args.txt`, `D:\rcfs.txt` and
then `D:\frontend\lang\str_en.txt` (error 3): none of rcfs.txt's twelve `.rcf` archives was ever opened, so the
language file (inside one) fell through to the loose-file drive. Root causes, in the order the start-up met them:
- **0x00271560** (the archive mount, unk_2708e0.cpp): FUN_002697c0 writes the path's remainder and suffix *pointers*
  into its caller's words; the work area held them as ints, so natively the 8-byte stores ran into the drive name
  ("d:" overwritten) and FUN_00270c10 found no drive. The work area is `{const char* remainder; char* suffix; char
  drive[20]; char path[0x100]}` (the 0x120-byte frame of the original), the selected name a `const char*`
  (re-proved: MSVC 3,000 promotable, `--wine` 3,010, `--x64` equivalent). 0x00277b70 takes the drive and the name
  as pointers (`PAXPBD`, re-pinned; code ok/ok); InstanceDrive's slots 6, 7, 10, 33, 35 (0x00276860, 0x002768f0,
  0x00276a70, 0x00276df0, 0x00276f00) the same parser results (0x00276a70 / 0x00276df0 re-proved, `--x64`
  equivalent; the others code ok/ok, 0x00276860 / 0x00276df0 re-pinned).
- **core::CementLibrary on records.h CoreCementLibrary** (CementLibrary.cpp): its constructor 0x00277a70 built a local
  polymorphic class whose vftables had stub slots natively (`slot0@CementLibrary@...fn_00277a70` missing); it now
  stores the game's vftables by address (0x0042bf44 / bf6c / afa8 / b85c, then bfac / bf98 / bf90 / bf80), the
  fields by name, and re-reads the drive and file before their slot calls (re-proved). The file-completion slot
  0x00277810, the lookup 0x002779b0 (the header's entry count and layout flag, the table; its search 0x00277310 by
  the definition's declaration), 0x00277460, 0x00277410, the library list (0x00277540 / 0x00277570 / 0x002775b0 /
  0x00277600 / 0x002775f0, records.h CoreDriveLibraryList and the libraries' link words), the shared buffer
  (0x00277630 / 0x00277670), the adj-10 slots 0x00277380 / 0x00277390 and 0x002773a0 take the record (all matches
  MATCH, equivalents re-proved where the code changed: 0x00277810, 0x002779b0, 0x00277a70). gen's
  core::CementLibrary holds the record's words (f_1c the file, f_5c the entry count, f_60 the table, the link pair
  pointer-sized, f_70 pointer-sized). 0x00272ba0 / 0x00272bb0 pass the library as `void*` (re-pinned).
- **The game vftable's adjustor slots** 0x002777c0 / 0x002777d0 / 0x002777e0 / 0x002777f0 / 0x00277800: compiler
  thunks of invented classes whose natively undefined local targets made the slots `hulk_x_` stubs. As 0x002786f0
  did, each has a `HULK_PTR64` branch with an explicit thunk named by its own address that steps back by the
  record's base offset and calls the target by its own name (core::CementLibrary::vfunc_0 / vfunc_1, the deleting
  destructor 0x00277b10); the 32-bit source is unchanged (MATCH). (0x002786f0's own `FUN_00278a80` target is
  unbound natively: the address binding needs the Wine map to verify the name, and a 64-bit-only name is never in
  it.)
- **The drive error callback's vftable word** (D25): DAT_0049ca0c, the static MyDriveErrorCallback, was written by
  data_gen as `(const char*)&vtbl_00400888 + 4` (the vftable record plus one 32-bit word: natively the middle of
  the locator pointer, and `vtbl_` has no native name: a zero stub, slot 0 null, the pc 0 crash). tools/data_gen.py
  writes a pointer into a vftable record as the slot's own name `DAT_<address>`, which the Wine link binds by
  address (same image word) and native_mac.code_owned64 defines at every game vftable slot. Ten items change
  (DAT_0049ca0c, 0x004cc0cc, 0x004cc200, 0x004cdb4c, 0x00438908, 0x004ce400, 0x004c7e3c, 0x004d3a0c, 0x004d3ed0,
  three 0x004d4fc8-style pointers into Closure0's vftable).
- **The entry readers** (XboxSaveDrive.cpp): records.h CoreFileView names its pointer word (`buffer`, +0x24: the
  drive's shared buffer 0x00277c40 stores) and the handle word (`tail[1]`, +0x30: was `words[11]` past the array);
  0x00278010 calls the stored / compressed readers 0x00277d00 / 0x00277d60 by their own names (it called `A` / `B`,
  unbound natively) with the device, name, buffer and result as pointers (were truncated to ints); their name and
  buffer parameters are pointers (re-pinned, code ok/ok); 0x00277c00 / 0x00277c40 / 0x00277b40 (the lookup by its own
  name, the view a pointer, `bool`) on the record. owners::Obj_278010 / X_2775f0 / Obj_277630 carry pointer words.
- **The file requests** (FileRequest, FileOpenRequest, FileOpenByKeyRequest, FileCloseRequest, FileReadRequest,
  FileWriteRequest, SaveGameOpenRequest, unk_274100): the requests' destructors and 0x00274140 / 0x00273e60 read the
  file through records.h CoreFile and call its IMutable lock through a cast (a member object's virtual call was the
  declared class's natively: a stub); 0x00273920 / FileCloseRequest / FileReadRequest use `view.tail[1]` (0x00273920
  `--wine` re-proved; the rest MATCH / code ok).
- **The string converters** 0x0026b380 .. 0x0026b740 (unk_2699f0.cpp) took the source and destination as ints and
  passed `(int)` casts on: they are `void*` now (code ok/ok, re-pinned), the copy helpers declared as defined.
- 0x0008e880 allocates `sizeof(MyControllerCallback)` (12 bytes on 32-bit, 16 natively: it wrote 14).

**Where start-up gets now** (macOS, i9 on 82120's snapshot): all twelve archives mount (each header and entry table
read), the language probe 0x000b51c0 finds frontend/lang/str_en.txt in an archive, CGame's set-up 0x00088020 goes on
and stops at its next call: `FUN_001bc0c0` is declared there as a C++ function (`?FUN_001bc0c0@fn_00088020@@YAXPEADHH@Z`)
while the definition (CExtraRenderingCallback.GS.cpp) is `extern "C"`, so the native link has no binding (missing).
Continued past it, CControllerManager's constructor (0x000aef10) calls `DeviceManager_aef10`'s constructor (a local
name, unbound) and then reads through the null result. The drive error path (only reached when a file is missing)
still ends in the string converter 0x00269b10 with the callback's three extra arguments (vfunc_3 passes two; the
callee 0x0008e1f0 reads five).

**2. The projectile pool's views** (unk_08ed50.cpp, gen/owners.h, the fight TUs): owners::BitPool_8fe90 and
owners::Thing_8ff00 hold records.h GameStaticAllocator's words (`HULK_POOL_SAME` checks every view against the record
on every build); 0x0008fe90 re-proved (MSVC unchanged; `--wine` 2,996; `--x64` int: the returned block is a
pointer-derived integer); 0x0008ff00 and 0x0008ff50 (on the record) MATCH; the five callers (FireProjectileAction
x3, FireMissileAction, ProjectileMissile) call the definitions' own classes (their views' signatures differed:
`void*` / `unsigned`), MATCH / code ok. The tech-debt note keeps ControllerBuffer's destructor and BinkCallback's
declaration.

**3. x64_gate's cache** (89e0079f2): a result carries the fingerprints of the layouts its run built; a cached one
whose types the current source lays out differently runs again.

| gate | result |
|---|---|
| tree_tu check, whole tree with the batch shipped (82161-82168) | 2,667 TUs: 22,349 MATCH relocs ok, 5,089 equivalent code ok |
| declaration-count blocks | 0x002ea3c0 flipped when owners.h lost two unused declarations (Obj_278010's `A` / `B`): kept, code ok/ok; 0x001a9b10, 0x000b86b0, 0x000ba040, 0x00027930, 0x002e9c60 code ok/ok |
| re-proofs (MSVC 3,000 promotable + `--wine`, recorded with `hash --proven`) | 0x0008fe90 (wine), 0x00271560, 0x00276a70, 0x00276df0, 0x00277810, 0x002779b0, 0x00277a70, 0x00273920 (wine) |
| header probe | gen_probe ok (18/18 headers, 4,238 classes) on every check |
| x64 gate (--head the batch as a temporary commit) | ok after `accept` of two entries with reasons: 0x0008ff00 layout (a pointer passed as an integer against the pool's data pointer), 0x002775b0 crash64 (a fuzzed bucket past the two lists); 0x00271560, 0x00276a70, 0x00276df0 `--x64` equivalent |
| Wine proof (studio, play3 to 60000, private data TUs with data_gen's change) | control 82120 (4732b7da8), proof 82160 seeded from it: GATE ok, 0 of 2,020 common frames differ |

Native unbound (macOS / Linux / Android; each side's own snapshot and binding map): control 82120 **14,342 / 14,322 / 14,333**; proof 82160 **14,242 / 14,222 / 14,233** (100 fewer on each).


## tri2 (2026-11-14): the 226 `--wine` blocks that failed with the pre-chk1 checker too; D31's exception TUs

chk1's audit found 226 equivalent blocks whose `--wine` run fails (or is not promotable) at 3,000 inputs with the
pre-chk1 checker as well, although their `@w` hashes said "proven". Workspace build/tri2 (t226.json: per block the TU,
the MSVC verdict, the commit its `@w` came from, the standalone source's last change; res.*.json per run).

**When they started failing: as tree TUs, never passed.**

| run (`--wine`, 3,000 inputs) | promotable |
|---|---|
| tree TUs at 6a71f9a03 with that commit's checker (the code hash1 computed the `@w` hashes from) | 11 of 226 |
| frozen standalone sources (equivalent/ at F) with HEAD's checker | 31 of 226 |
| the same sources at F (e68debc9d) with F's checker (the 205 not passing above) | 28 of 205; of the 168 failures 115 fail within the first 600 inputs |
| tree TUs at HEAD, pre-chk1 checker (chk1) | 0 of 226 |
| tree TUs at HEAD + tri2's checker rules + tri1's tree_tu fixes + 600 s budget + tri2's 13 source fixes (fix3, after gx2's -fno-exceptions) | 70 of 226 |

All 226 `@w` hashes came from the bulk recordings (d6b934876 108, 2a98ab92d 97, df628fc4a 15, 14e8903d2 5; 6edc110c2
1 pin rewrite), made from the code at 6a71f9a03 on the premise that "the flip's proofs cover it". For the clang side they
did not: the flip checked MSVC code identity for every block, but `--wine` only on a 200-block sample at 64 inputs, and a
tree TU's clang object is not the standalone's (neighbours in the same `.text`, wrapper namespaces in mangled names,
shared declarations). The standalone proofs did not hold either: the `--wine` gate exists since 10-23 (79336d1ea) at 600
inputs, and 115 of the standalone failures at F fail within those 600 (promoted before the gate or changed by a bulk
rewrite since without a `--wine` run); 53 only beyond 600.

**Clusters and causes.**

| cluster | blocks | class | fix |
|---|---|---|---|
| a `__fastcall` neighbour in clang's one `.text` taken for a local label | 10 (lapi.cpp) | checker | ec867cc4f (TREE_EXTERNAL) |
| queue-host sizeof probe reads a stale include/ (relative `/I` through the build/ symlink); unit_text unparseable after unb4's namespace groups | ~30 (with budget) | tool bug (tri1) | tri1's tools/tree_tu.py (uncommitted at hand-back) |
| 120 s budget too short on loaded hosts | ~15 | environment | 600 s budget for audits |
| `call [g]` through a fuzzed function pointer took the hit code's facts | 3 (DAT_004de948) | checker | ec867cc4f (ptrfacts) |
| block-scope `extern` in a wrapped block: MSVC global vs clang namespace name | 1 | checker | ec867cc4f (treeblk) |
| local-static guard: back-references differ inside tree namespaces | 1 | checker | ec867cc4f (lstaticbr) |
| double NaN high word quieted by cvtss2sd, not by the emulated x87 | 3 | checker / emulator | ec867cc4f (nanquiet64) |
| x87 values kept in st0, `fst; fmul` squares, hulk_freg locals the original stores, `_ftol` | 13 fixed (+ ~11 float-ulp open) | source | 07071bd58 |
| gen_tree bridge `FUN_00000000` bound by name to address 0 | 1 | source | 07071bd58 |
| still failing: memory writes 47, arguments 37, control flow/calls 25, float ULPs 11, ecx 9, other 27 | 156 (13 also fail MSVC) | mostly source (per-block analysis) | open |

Seen in the open set: the vptr loaded before a call that computes an argument, `this` reloaded after it
(0x000e14b0, 0x000e8790: hoisting breaks the MSVC side); frame overruns through a stub's pointer argument into clang's
parameter copies (0x00283110: a joint count above 6); NaN payload propagation (x87 vs SSE, 0x0022ca90/0x0022cc10/0x0022cdb0,
0x00308ba0); a destructor's second base vptr at this+4 (0x0026e650: dtorvptr covers this+0 only); `copy_overlap`
between fuzzed overlapping struct pointers (0x002233e0); 64 KB string intrinsics (`intrinsic_access`, 4).

**Code-hash coverage gap.** The hash scheme is sound for what it covers (the object's code); the gaps are around it:
(1) provenance: a recorded `@w` does not say a `--wine` run of that code passed (hash1's bulk recording did not run one);
(2) the checker's other inputs: the verdict also depends on the block's unit text (C signatures), the sizeof probe,
config/data.json, and the checker itself; tri1's unit_text bug flipped 43 blocks without changing a hash; (3) depth: the
gate runs `--wine` at 600 inputs, audits at 3,000. Proposal: a tracked proof ledger (address, both hashes, inputs,
checker digest, job, date; no game content) appended by `hash --proven`; `verify` reports a block whose current hashes
have no ledger entry as `unproven` (initially seeded from chk1's audit passes, so the open blocks above are named, not
silently proven); the `--wine` gate at 3,000 inputs; a periodic full audit (3,000, both modes) as the backstop for (2).

**D31 (exception TUs).** Of the 9 blocks tri2 took (tri1 keeps 0x00224540, 0x000396a0, 0x001c82c0), 4 pass `--wine` at
3,000 without exceptions once the checker's environment is fixed: 0x001b65f0, 0x00102cd0, 0x00094fb0, 0x001e7470; their
TUs (CCollisionManager.cpp, CMoveAgent.cpp, CUnlockablesManager.GS.cpp, om/Stream.cpp) lose the `clang-flags` line and
their throw()/nothrow (gx2's nothrow.py), hashes recorded with `hash --proven` (nx1 jobs 82121-82128). The other five
fail identically with and without exceptions (not the flag): 0x0026e650, 0x00297ba0, 0x0001fe60, 0x00117480, 0x00322990.

**Gates.** Batch 1 (07071bd58): whole tree verify 82060-82071 (22,339 MATCH, 5,099 equivalents both hashes ok), x64 gate
ok, Wine proof control 82015 / proof 82118 GATE ok (0 of 2,002 frames differ). Batch 2 (D31, cefff8a80): whole tree verify 82191-82200 + 82204-82205 (0 errors), x64 gate ok, Wine proof control 82188 / proof 82203 GATE ok (0 of 2,003 frames differ).

## tri1 (2026-11-14): chk1's 51 pre-existing MSVC failures, D27, D28

chk1's audit found 51 equivalent blocks whose MSVC-mode run fails, or isn't promotable, at 3,000 inputs even with the
pre-chk1 checker, although their code hashes say they are proven. Workspace build/tri1 (causes.md, RESUME.md,
bisect1.json). Each block was traced by: the tree TU at HEAD; the standalone source (equivalent/ at f98940cf5) with HEAD's
checker; the tree at 6a71f9a03 with its own checker (the code the hashes came from); and a first-parent bisect over whole
snapshots (tools/include/src of commit X with the standalone source).

| cause | blocks | resolution |
| --- | --- | --- |
| (a) checker input the hash doesn't cover: unit_text unparseable after unb4 | 8: 0x000f72e0 0x00142940 0x001947a0 0x001a5110 0x001b0470 0x002a5290 0x0031bc30 0x0031c180 | tree_tu strip_tu_ns (5b5f79476) |
| (c) host environment: sizeof probe read the host checkout's stale include/ | 4: 0x0003d350 0x0003dd70 0x001e6f10 0x00201e00 (+ chk1's 0x001759c0) | tree_tu msvc_include_flags (5b5f79476) |
| (c) audit settings: time budget or input count | 21: 0x00094fb0 0x000f7a80 0x001cbfe0 0x001dec10 0x001e4490 0x001f4f00 0x00217490 0x0021a0f0 0x00258530 0x0027d0f0 0x0027def0 0x002a23d0 0x002bfe10 0x002c00b0 0x002e11e0 0x002ee570 0x002f8020; coverage at 20,000 inputs (as proven): 0x00044cb0 0x000fd0f0 0x0012f670 0x001ae450 | none needed (code unchanged); open: 0x00088020 (8 inputs in 900 s; listed unsupported in equivalence.md since round 21), 0x002731d0 (8 inputs) |
| (d) never valid in the tree: merged declarations | 2: 0x00297680 (an int literal picks the TU's `extern "C"` thunk), 0x0021f800 (shared `extern "C"` of a varargs/register-convention function) | 0x0021f800: checker `cvarargs` (5e935aabf); 0x00297680: source patch build/tri1/scenegraph_0x297680.patch, MSVC proven, --wine still fails further on (not recorded) |
| (b) checker rule: xlocal per word | 3: 0x00233c50 0x00320540 0x000ba040 | xlbyte/xlfill (5e935aabf); 0x000ba040 still unsupported (arrays zeroed by name, written by index, read by name) |
| (b) checker round exposed a real difference nobody fixed | 7: round 17 exact floats 0x000d3170 (writes -0) 0x002d2c40 (1 ulp); round 19 0x000a4450; round 21 wglobals 0x000d50f0 0x00079990 0x001c0360 0x000c8850 | 0x000d50f0, 0x001c0360 fixed in source (read the writable globals, round as the original); others open |
| (b) checker rule misfires | 3: round 21 vptrkeep on 0x00106290 0x0007f690 0x001e3020 (`original ret but ours fault:too_many_pages`; no stubbed call to keep a vptr across; EQUIV_OFF=vptrkeep passes all three) | open: a vptrkeep fix |
| (d) below today's coverage bar | 1: 0x002142d0 (46/120 at 20,000 inputs) | open |

Checker changes (5e935aabf, regress cases for each): xlbyte, xlfill, cvarargs, codewdata (a store into our object's .bss
is no code write), boolafter (bool_after stops at a load into al). Tried and rejected: counting agreeing xlocal inputs (a
wrong mutant of 0x0022b370 then passed).

D27 (coverage lost to maskedges): MSVC 0x00025ff0 0x0008fca0 0x000a89c0 0x0012f400 0x00323130, --wine 0x0008fca0
0x0012f400 0x00323130 0x00234cf0 promotable again with xlbyte/xlfill/the probe fix (MSVC 0x00234cf0 too). Open: 0x0010b5b0
(the uncovered edges need three stub results at once; only `code_write` inputs reached them), 0x001e9960 and 0x0022b370
(xlocal cannot tell MSVC's slot sharing from an overrun), --wine 0x000396a0 0x001c82c0 0x001c4b50 (many `code_write`
inputs; re-check with codewdata), 0x001e5f10 (equivalent with codewdata + tri2's lstaticbr).

D28 (boolexpl kept strict): real source differences, fixed: 0x00224540 (a*b, the running sum and value-*result are st0
values: hulk_freg, the unrounded sum in a clang-only local). Real, handed to tri2 (its TU): 0x0030b8f0 (t, -t in st0).
Checker gaps, analysed but not fixed: 0x001bc0c0 (a bool return normalised on our side only, while the original stores
the raw al into a union; the fix would be to normalise both sides through a re-run that overrides the original's k-th return),
0x00237050 / 0x00239f10 (the counterfactual run diverges through an indirect call to a fuzzed target whose word count
differs between loop iterations: MSVC's esp-relative locals drift, clang's ebp frame doesn't), 0x000dd350 / 0x000dc230
(the counterfactual passes an uninitialised local: a bool site the detector doesn't see). Not analysed: 0x000e2c90
0x000e8cf0 0x000e9af0 0x000ea7c0 0x000ebf40 0x00175360 0x00245390 0x002a2200.
chk1's new differences: 0x0003a440 (`float length` of a hulk_freg result compared rounded) and 0x0024b550 (`(unsigned)`
of a float: the original takes __ftol2's low word) fixed in source; 0x0001c430 passes with the probe fix, 0x000a97e0
with boolafter up to a float difference at input 1950; 0x0010a040, 0x00107760 open.

Source fixes (0x00224540, 0x0024b550, 0x0003a440, 0x000d50f0, 0x001c0360): MSVC 3,000 + --wine 600 promotable, hashes
recorded with `hash --proven` (jobs 81938-81943, 82072-82073); x64 gate ok (7 blocks); whole-tree verify with them shipped
82081: 5,099 equivalent code ok in both modes, 22,339 matches, 0 errors; Wine proof: control 82077, proof 82291 (seed), studio, play3 to 60000, GATE ok. Commits 5b5f79476 (tree_tu), 5e935aabf (equiv.py + cases), b4d10d5fa (sources).

Hash gap (docs/merge-once.md "What the hash does not cover"): proposal `@v`, a hash of the checker's view (signature,
conventions, level-2 bindings, callee pointee sizes, return note) recomputed by check/verify. Process gap: hash1/hash2
recorded hashes over blocks that docs/equivalence.md already listed as failing (0x000d3170, 0x00088020) or whose tree TU
had never been run; a hash should come only from a passing run of the tree TU.

## The registration objects settled; the parameter registrations of 11 more objects construct the real templates (gx3, 2026-11-15)

User decisions: D32 (settle the object boundaries in config/splits.json before migrating the 241 registrations whose
`??_G` blocks sit in other objects), D18 / D24 continued from gx2.

**gx3 1 (D32): registration objects.** A fight parameter registration (a caller of the parameter list set-up
0x002347b0) constructs `fight::ParamX<T>` objects. A template vftable and its scalar deleting destructor (slot 0) are
COMDATs that only an object constructing the class emits, and the linker keeps the copies of the first object in link
order; when the registration is the only function in the image that stores the vftable (true of 985 of the 1,013
vftables the registrations store; the other 28 also have an out-of-line constructor copy, not used as evidence), the
`??_G` was emitted by the registration's own object. So every span from such a `??_G` to its registration is inside
one object, and the inferred objects those spans touch are one object.
- tools/infer_splits.py step 8 (`registration_spans`, `registration_objects`; `--registration-objects` applies it alone
  to the committed config/splits.json, without the rest of the inference's drift): 15 merges of 198 inferred objects
  (1,830 -> 1,647 objects). The large ones are whole files of conditions or tracks: 0x00051480..0x00056af0 (21 objects:
  the CStageCondition .. CSmartPropDistanceCondition parameters, 48 registrations), 0x0006e840..0x00075ce0 (50 objects,
  37 registrations), 0x00110e60 (13), 0x00127a00 (15), 0x00153f40 (19), 0x0016a050 (13), 0x00178d00 (26),
  0x00186680 (27); seven merge a class's object with an unattached `unknown/` run holding its registrations
  (CHapticTrack + unk_05d370, CExplosionTrack_2 + DataHandler/ObjectCreator, FightNodeTimeCondition + unk_2361a0, ...).
  The merged object keeps its first high-confidence member's name; the tree keeps the members' TUs as separate
  compile units of it (their `// object` lines name the pre-D32 piece).
- config/data.json regenerated: 8,936 item owners move into the merged objects (nothing else changes);
  include/decls/data regenerated: game/DataHandler.h has no items left (removed; ObjectCreator.cpp includes global.h),
  1,223 names leave game/unknown.h, 75 TUs include the header of their names' new owner (build/gx3/scripts/declfix.py).
- Three equivalent blocks' MSVC code changed with the headers alone (MSVC 7.1's stack slot assignment depends on the declarations seen:
  0x000b86b0, 0x00027930, 0x001a9b10 swap two spill slots); re-proved at 3,000 inputs (MSVC and `--wine`) and recorded.
- Gates (21d2cd23c): whole tree with the batch shipped, all blocks MATCH / equivalent with both hashes ok; x64 gate ok
  (15 changed blocks, unsupported:tool); Wine proof on studio: control 82305 (9f6ddd1df), proof 82489: GATE ok, 0 of
  2,011 common frames differ.

**gx3 2 (D18): the registrations of 11 objects.** build/gx3/scripts/gen19.py (gx2's gen18.py extended):
- `ParamEnumConstList<T>(name, table, count, setter)` (include/gen/fight.h, under `HULK_FIGHT_PARAM_IMPLICIT`): the
  enum's name table at +0x10, its count at +0x14 (an immediate or a `const int` the registration reads), the setter at
  +0x18; `int f_1c` added (the registrations allocate 0x20; config/gen-sizes.json: 168 instantiations 28 -> 32).
  0x00234cc0 is the real `fight::ParamValueEnum::ParamValueEnum(const char*)` (was a TU-local class's constructor).
- A `??_G` of a constructed class that sits in another TU of the (merged) object moves into the registration's TU as a
  header-only block (the registration emits it); the TU it leaves loses the block, and its `/GX` when no `??_G` is left.
- Setters are named as their blocks define them (the pin): a setter of another TU's local namespace gets a declaration
  of that namespace and class (`namespace fn_X { struct C { char F(int); }; }`, class-typed parameters forward-declared
  with their own class key), `owners::` ones include gen/owners.h, an `operator=` setter is cast to its member pointer
  type (the implicit copy assignment overloads it); the TU's own `FUN_002347b0` declarations with other parameter types
  go (clang rejects two `extern "C"` declarations that disagree). Counters and lists declared as byte arrays in the
  decls headers are read through `*(int*)&`.
- Groups (the registration TU and its `.iso_` / `.new_*` siblings): CNameFlagConditionBase_reg (41 registrations),
  InterruptPriorityTrack_reg (32), unk_070620 (25), AcquireTargetTrack_2 (21), unk_179c10 (19), FallTrack (9),
  unk_2361a0 (3), ObjectCreator (2), FaceTargetAction (2), unk_05d370 and DebugCondition (1): 156 registrations, all
  MATCH now (most were equivalent), 60 sibling TUs and `_params` TUs left without blocks are gone (src/link-order.txt),
  49 TUs lose `// cl-flags: /GX` (448 -> 399).
- Gates (4ded9f0e5, restored by 3d5e44c3c after bc332e523 reverted it from a stale shared index): every changed TU
  MATCH / equivalent ok, whole tree ok; gen_headers.py --probe 18/18 headers, 4,238 classes ok; x64 gate (temporary
  commit ee3624eab): no new gating failure (502 changed blocks: 195 equivalent, 300 unsupported:tool, 1 known), the 6
  `??_G` blocks the gate's run left without a result re-run through the queue with its settings (82842): equivalent;
  config/x64-baseline.json ratcheted (0x00053d80, 0x00234cc0 layout -> equivalent). Wine proof on studio: control
  82489 (gx3 1's proof), proof 82735: GATE ok, 0 of 2,009 common frames differ (prng too).

**Native unbound names** (each proof's clang-probe snapshot linked with its own binding map):

| state | macOS | Linux | Android |
|---|---|---|---|
| gx3 1, proof 82489 (21d2cd23c; no native code change: declarations only) | 14,242 | 14,222 | 14,233 |
| gx3 2, proof 82735 | **13,581** | **13,561** | **13,572** |

gx3 2: 661 names gone on each target, none new: the merged TUs' invented local classes (`ParamFloatConstRange<T>` /
`ParamRegistry` stand-ins and their constructors), the setters declared under names nothing defines (now the
definitions' own names), the explicit `(ren2)` instantiations' members, `??0ParamValueEnum@fn_fe7c326e@@...`.
The base ParamValueX slots (`ParamValueBool::vfunc_1`, `ParamValueEnum::vfunc_5`, `ParamValue::~ParamValue`, ...)
stay unbound (item 6 below: their blocks are defined on TU-local or wrapped classes).

**What is left of D18 / D24** (measured on the batch's tree): 266 of the game's 434 registrations. 399 `/GX` TUs:
102 with ParamX `??_G` blocks (714), 161 with Method/Closure family ones (664), 152 with non-template classes' (195),
the two dynamic_initializers TUs and GrappleThrowAction.iso_00148f40. The registrations still waiting need: the Name families (ParamName,
ParamNameConstList, ParamNameList: their ParamValueName constructors inline ParamValueString's), ParamFloatPtrConstRange
/ ParamBoolPtr / ParamScript / ParamStringConstList (the int +0x10 word), and the non-template classes' constructors in
15 groups (OpportunityAction, SequenceAction, ExecuteAction, CTrack, GrappleAnimationTrack, ...), whose `??_G` sit in
the registration's TU.

**Not done here (for the next agent):** item 6 (rename the base ParamValueX slot blocks onto include/gen's classes;
binds those names, 14 by gx2's count, D16), the Name and `int`-word families, the non-template classes' constructors, the
Method/Closure family (D24), the 20 skipped Condition stubs and the PrintCondition / PrintTrack / StatTrack
destructors. Item 8 (a native-only member pointer type for the ParamX setter word on Linux/Android) is a writable
member function pointer field, which D40 rules out; reported to the user instead.

## integ1 (2026-11-15): proof integrity (D43, D38, D42, D37, D39, D44, D45)

Workspace build/integ1 (RESUME.md, scripts/, audit/, meas/).

| decision | what | commit |
|---|---|---|
| D43 | vptrkeep's tracker read words with a page-mapping read (`_read_u32`), outside the 1000-page limit: in call-free loops over pointer arrays the original returned where ours hit `too_many_pages`. `vptrread` reads unmapped pages from the machine's page for the epoch. 0x00106290, 0x0007f690, 0x001e3020: MSVC 3,000 equivalent + promotable | 3d44040ee |
| D38 | `--wine` minimum 3,000 inputs (was 600): tree_tu `hash --proven`, wine_gate.py, promote_dispatch, clone_equivalent, wine_fix | a47153bc5 |
| D42 | `@v`: the checker's view (equiv.checker_view: signature, return kind, conventions, level-2 bindings, pointee sizes, callee declarations, narrowed words, issue kinds; non-default switches). check/verify compute it (build/tree-cache/view; ~1.5 s MSVC + 2.3 s --wine a block uncached) and fail `view changed` / `view error` | a47153bc5 |
| D37 | config/proof-ledger.jsonl, written only by `hash --proven` (one line per passing run: addr, mode, code, view, inputs, coverage, checker digest, job, date). check/verify: `unproven (mode)` fails (with --changed-since, untouched blocks are `unproven, unchanged since REF`); materialize ignores it; off until the file exists | a47153bc5, 3c3385942 |
| D39 | nanpayload, written and NOT adopted (EQUIV_ON only). rev3 rejected the first form (an int -1/-2 passed); restricted to whole 4-byte float stores on both sides, 10% promotion cap; switch-made runs now prove nothing (proves/judge). The restricted rule rescues none of its four motivating blocks | a07ba065a, 71ed04064 |
| D45 | measure only: level3.inputs_nan_eq (passing inputs on which _feq took two NaNs with different bits as equal) | 71ed04064 |

Re-audit (D44): see the counts below; the ledger is not committed until the audit finishes (once the file exists every
block without a line is `unproven`).

**Re-audit (D44), interim** (jobs 82752-83349 at prio -10, both modes, 3,000 inputs, 600 s, plain tree-TU runs from
a47153bc5; build/integ1/audit/all.jsonl, classes.json). 1,190 of 5,089 blocks done: MSVC 1,189 promotable, 1 not
promotable on coverage (0x002142d0, known); --wine 1,158 promotable, 31 fail (write 16, call 8, argument 2, this 2,
fault 2, return 1), 1 not promotable on coverage. 25 of the --wine failures are in tri2's still_failing.json; the others
are tri1's D28 boolexpl blocks (0x00237050, 0x00239f10, 0x00245390), 0x0030b8f0 (D28, handed to tri2) and three new ones:
0x0021a610, 0x00229360, 0x002ebef0. Seeding path checked end to end on the first 440 blocks (queue `hash --proven` into a
private ledger, 3 jobs 83524-83526): 431 blocks recorded (code + @v), 871 ledger lines, 9 unproven; host and laptop
views agree. The ledger lands only when the audit is complete (build/integ1/scripts/audit.py seed / apply).

**D45 (measure only), interim**: `level3.inputs_nan_eq` over a 509-block sample (every 10th block, both modes, 1,000
inputs, jobs 83695-83745): of the first 439 blocks (434 MSVC and 424 --wine equivalent), **none** has a passing input on
which _feq took two NaNs with different bits as equal. (The counter does fire on such pairs: qNaN payloads, sNaN vs
qNaN, sign.)

**Regress**: 82313-82397 (D43) 508/510, 82503-82588 (D42/D37/D38) 504/512, 82754-82840 (D39) 514/517: every failure is
other agents' uncommitted work shipped by `--dirty` (tools/equiv64.py WIP, an include/decls edit). 83540-83628 (rev3
fixes) interim 230 ok: the 4 coverage failures (0x003037f0_iterator_range, 0x002cb2b0_loop_exit_order,
0x002c96e0_loop_back_edge, 0x000ea7c0_dyncast_vcall_pop) fail the same with HEAD's equiv.py on a loaded host (time budget).

## tri3 (2026-11-15): the equivalent blocks whose proofs failed, fixed in source; strlazy and memub

Work list: tri2's 156 still-failing `--wine` blocks, tri1's open list, 0x0030b8f0, D31's five exception TUs, the D28
blocks and the 8 unanalysed boolexpl blocks (174 blocks; workspace build/tri3, RESUME.md, res.*.json). Baseline at
9f6ddd1df (3,000 inputs, 600 s budget, both modes): MSVC 153 promotable of 162 reported, `--wine` 3 of 156.

**Source causes fixed (each re-proved: MSVC 3,000 promotable, `--wine` 3,000 equivalent, `hash --proven`).**

| cause | blocks |
| --- | --- |
| x87 values the original keeps in st (a call's float return, a running sum, a quotient) declared `float` | 0x0030b8f0 0x00115fb0 0x0013d940 0x00175360 0x002b07d0 0x0022a0d0 0x00322990 0x00330ba0 0x0015ebc0 |
| a value the original stores (`fstp dword`) declared `hulk_freg` | 0x0013d410 |
| `_ftol`'s 64-bit result: the low word (byte) of an out-of-range conversion | 0x00182380 0x003265f0 0x002b2ea0 0x0029d2c0 0x002208e0 0x001c46a0 (+ in 0x00322990 0x0022a0d0 0x00330ba0 0x0015ebc0) |
| a test on the unrounded product (fst; fmul; fcom) | 0x002d50c0 |
| MSVC evaluates call arguments before the object expression: a call hoisted | 0x00117480 0x00297ba0 0x002d50c0 |
| `(obj->*m)(args)`: clang reads the member pointer and this before the arguments (clang-only spelling) | 0x00296160 |
| products kept in st for x/y, spilled for z (clang-only spelling, MSVC code unchanged) | 0x00016120 |
| `*p++` byte read: the original reads before it stores p + 1 | 0x0021b1c0 |
| struct copy / memcpy over overlapping fuzzed pointers: word by word as the original | 0x002ee9a0 0x00300080 0x00202c30 0x00195290 0x00304930 0x00304a10 |
| destructor with an empty body: clang skips the base vptr reset (`{ ; }`) | 0x0026e650 |
| a stored `float` local the original keeps in st (with promoted operands) | 0x0001fe60 0x000ec360 0x0015ebc0 |

D31: CDriftAction.cpp, MotionLocatorAction.cpp, DebugConsole.cpp lose their `// clang-flags: -fexceptions` line (every
equivalent block of the three re-proved). Scenegraph_2.cpp keeps it (0x00297680 cannot be proved `--wine`, below);
d3dExtFramebufferEffects.cpp keeps it (0x00321580, 0x00323ee0, 0x00324660 still fail there).

**Checker (tools/equiv.py).** `strlazy`: the strcmp family and memcmp compare byte by byte to the first difference, as
the C library and MSVC's inline loops read them (whole-string reads faulted ours on unterminated fuzzed strings):
0x000e1dd0 0x000e7620 0x000f0b90 0x00044cb0 0x0033caa0. `memub`: ours's memcpy over overlapping ranges is undefined
(C99 7.21.2.1), as intrub's strcpy; such inputs are `copy_overlap` when a difference follows: 0x002233e0 0x0021a3e0
0x00280be0 0x002699f0 0x00269e00 0x0026ab60 0x0026af70. Cases in tests/equiv/cases; full regress (474) ok.

**Observed:** in the Wine build a `float op float` expression is already evaluated at double (casting an operand to
`hulk_freg` leaves the clang object unchanged); what rounds is a `float` local or member that is stored. Fix the
declarations, not the expressions.

**Proofs and gates (batch 1).** 37 blocks in 29 TUs: MSVC 3,000 promotable and `--wine` 3,000 equivalent (jobs
P1 83494-83513, P2 83629-83634, P3 83683-83684), recorded with `tree_tu.py hash --proven` into a private
ledger (build/tri3/proof/ledger.jsonl, 74 lines, for the D44 audit's ledger; config/proof-ledger.jsonl is not committed
yet). verify of the 29 TUs with --relocs --x64 (83750): 983 matches, 327 equivalents code ok in both modes, 37 views ok,
0 errors; x64 gate ok (47 changed blocks: 40 equivalent, 2 known baseline, reported: 0x0013d940 hang64, 0x002208e0 int,
0x0022a0d0 float, 0x002d50c0 untyped, 0x0013a9e0 inconclusive). Wine proof on studio, play3 to 60000, private data
TUs from HEAD: control 83660 (5650f3378), proof 83749 seeded from it: GATE ok, prng 0 of 2,012 common frames differ.

**Passing now with the committed checker, code unchanged** (no source edit): 0x0001b3a0 0x00025590 0x0003acf0 0x00081690
0x000d4b60 (and 0x00079990 0x000a4450 0x002d2c40 `--wine`; their MSVC runs did not finish).

**Still unproven** (first difference with the final checker, `--wine` 3,000; build/tri3/remaining.txt):
- the vptr loaded before a stubbed call that computes an argument, `this` re-read after it (no C++ order clang
  follows; a checker model question for integ1): 0x00297680 (also has tri1's parked overload fix), 0x000e14b0,
  0x00264050, 0x000f6b50 (vptrkeep does not fire although FUN_002672f0 looks pure), and likely the `this (ecx)` group
  0x000bd1b0 0x000e8790 0x000e8cf0 0x000f0e60 0x00148f40 0x001b93a0.
- frame-layout dependent (fuzzed index or overrun reaches another local / the argument area): 0x000c5e60 (`buf[k*3]`),
  0x002d5a70 (writes into its own argument slots), 0x003088d0, 0x00334960 (stack address minus a stub return),
  0x002411b0 (`_alloca` buffer address; fails MSVC too).
- NaN payloads (x87 vs SSE through integer copies; integ1: no checker rule will cover them): 0x0022ca90 0x0022cc10
  0x0022cdb0 0x00308ba0.
- not yet analysed, by first difference: call arguments 30, memory writes 24, indirect call targets 14 (incl. D28's
  0x000dc230 0x000dd350 0x00237050 0x00239f10 and the boolexpl blocks 0x000e2c90 0x000e9af0 0x000ea7c0 0x000ebf40),
  call sequence 6, others 12 (wild_jump, hook_error, timeouts, register preservation, coverage 0x000fd0f0 0x002142d0).
- D31: Scenegraph_2.cpp (0x00297680) and d3dExtFramebufferEffects.cpp (0x00321580 0x00323ee0 0x00324660) keep the
  exception flag; CCharacter.cpp, Puppet.cpp, LevelLoader.cpp (tri1's) too.

## The Name and int-word parameter families constructed for real; 197 more registrations (gx4, 2026-11-15)

User decisions D18 / D24 continued from gx3 (its items 2-7; item 8 waits on D48).

**Order.** build/gx4/scripts/feas2.py checks the remaining registration groups jointly (a group's `??_G` blocks may be
emitted by another group's registrations, which gen20 moves them to): with the nine families gx3 supported no group
could move (29 needed a new family, 8 were blocked by a non-template class's `??_G`); with all 16 families 25 groups
(197 registrations) can, 12 groups (69) stay blocked by non-template classes (gx3's item 2). So item 3 went first.

**gx4 1 (D18 item 3).**
- The value classes' constructors: 0x00234a90 `ParamValueName::ParamValueName(const char*)` and 0x00234ba0
  `ParamValueNameList::ParamValueNameList(const char*)` store ParamValue's vftable, initialise the name and store
  their own: the intermediate constructor (ParamValueString's 0x002349e0, ParamValueStringList's 0x00234af0) is
  inlined, its vftable store dead. MSVC 7.1 /O2 does exactly that when the two constructors are in one TU (MATCH,
  relocations ok), and not across objects, so each derived constructor belongs to its base's object: config/splits.json
  moves the boundaries (0x002349e0..0x00234af0 ParamValueString_2, 0x00234af0..0x00234c00 ParamValueStringList_2,
  0x00234c00..0x00234cc0 ParamValueScript; the COMDAT strays 0x00234ac0 / 0x00234bd0 move with them;
  ParamValueScript.iso_00234ba0.cpp is gone). config/data.json regenerated (six zero / RTTI items change owner within
  engine/fight; include/decls/data/engine/fight.h reorders four declarations). 0x00234af0 and 0x00234c00 are the real
  `ParamValueStringList(const char*)` / `ParamValueScript(const char*)` (were TU-local classes' constructors).
- include/gen/fight.h (under `HULK_FIGHT_PARAM_IMPLICIT`): the four value classes' constructors (destructors implicit),
  template constructors `(name, setter)` for ParamName (the setter is ParamValueName's own +0x10 word, set in the body),
  ParamNameConstList, ParamNameList, ParamStringConstList, ParamScript, ParamBoolPtr, ParamFloatPtrConstRange (each
  `hulk_intptr f_10` + `int f_14`: the registrations allocate 0x18). config/gen-sizes.json: 123 instantiations
  16/20 -> 24. The `FUN_00234a90` / `FUN_00234ba0` member declarations stay for the registrations not rewritten yet.
- build/gx4/scripts/gen20.py (gx3's gen19 plus): the seven families; setters the tree pins as `extern "C"` fastcall
  getters (`@GetText_0010c630@4`) or stdcall functions (`_FUN_00068eb0@4`) named by their address, declared as defined;
  overloaded setter names (`Obj::Set(Src*)` / `Obj::Set(const Vec3*)`) cast to their member pointer type; an enum count
  held in a register (`xor edi, edi` ... `mov [esi+0x14], edi`) read from the register's constant; the Ptr families'
  word is a data member's offset (vfunc_6 stores through `p[f_10]`), written `&::CWeaponCollisionTrack::f_cc` (a pointer
  to the include/gen field at that offset; on the 64-bit builds the native offset). It reads HEAD (a `git archive`),
  never the shared working copy. fixgx.py drops `// cl-flags: /GX` from a TU once no `??_G` block of it has code left
  (after every group's moves).
- 25 groups: SemaphoreWaitTrack_3 (25 registrations), RayCastCondition_3 (27),
  PropAddToCollisionTrack_3 (21), CAlertStatusTrack_3 (12), CWeaponCollisionTrack (12), MotionClosestWaypointAction_2
  (12), PropSpawnTrack_reg (9), SnapToGroundTrack_2 (8), CSmartPropDistanceCondition_reg_055220, unk_161c10,
  Event_PathNameCondition (7 each), ThreatDistanceCondition, WorldConeDamageAction (6), CollisionThrownObjectCondition_reg,
  TimerCondition (5), WallJumpAction, unk_05c6b0, unk_19c050 (4), CCollisionTrack, unk_05fa10, TankLocomotionAction, ChargeCondition_3 (3),
  LuaCondition (2), PostEvent_StringTrack, TargetArcCondition_reg (1): 197 registrations, all MATCH with relocations ok;
  80 sibling / `_params` TUs left without blocks are gone (src/link-order.txt); `/GX` TUs 398 -> 309.
- Also: gx3's gen19 comments named `hulkfight::` classes without `fight::` (`<hulkai::X>`): fixed in its 5 TUs.

**Item 7 in the same batch (D19 / D14): four real destructors.** fight::PrintCondition, fight::PrintTrack,
hulkfight::DebugPrintCondition and hulkfight::StatTrack free their strings: their out-of-line destructors 0x002388e0,
0x00238a50, 0x0012e590, 0x0012f010 (were TU-local stand-ins: `dtorish`, `FUN_00238a50`, `CRawScript::run`) are now
`C::~C() { delete[] f_0c; delete[] f_10; }` (StatTrack: `f_10` only) on include/gen's classes (declared virtual there,
the string words `char*`), and their scalar deleting destructors 0x00238ca0, 0x00238ce0, 0x0012fc90, 0x0012fea0
(stand-ins too, StatTrack's was the one user-written `??_G` left in GameStateCondition.cpp) are header-only blocks:
MSVC 7.1 emits them beside the vftable the destructor stores, with the destructor inlined, as in the game. `delete[]`
needs `void operator delete[](void*);` declared (the game's 0x0008d340); without it MSVC 7.1 calls `operator delete`
(0x0008d330) and the relocation check reports the two targets of `??3` as inconsistent. With StatTrack's `??_G` gone,
GameStateCondition's 13 registrations (ParamStringConstList and the rest) migrate too (4 sibling TUs gone).
Natively the stubs' implicit destructors now run the real ones (no more leaked strings: dtor1's D14 list).

- Gates (a9badac5f): whole tree with the batch shipped, 22,687 MATCH with relocations ok, 4,751 equivalents with
  both hashes ok, 0 bad; gen_headers.py --probe 18/18 headers, 4,238 classes, sizes ok; x64 gate (temporary commit
  133ecc27b): no new gating failure (894 changed blocks: 294 equivalent, 596 unsupported:tool, 3 int, 1 known
  ptrtrunc), config/x64-baseline.json ratcheted (0x00234a90, 0x00234af0, 0x00234ba0, 0x001a1b00 layout ->
  equivalent). Wine proof on studio (private data TUs): control 84007 (7969b8777), proof 84076 seeded from it:
  GATE ok, 0 of 2,016 common frames differ (prng too). (The commit message says "4 known": 4 improved, 1 known.)
- gx4 2: SemaphoreWaitTrack_3.cpp's declaration of the setter 0x0010c8d0 returns `hulk_intptr` as its definition
  does (the 32-bit demangled `int` gave the 64-bit builds another name). MATCH unchanged, x64 gate equivalent.

**Native unbound names** (each Wine build's clang-probe snapshot linked with its own binding map):

| state | macOS | Linux | Android |
|---|---|---|---|
| control 84007 (7969b8777) | 13,582 | 13,562 | 13,573 |
| gx4 1, proof 84076 | **12,776** | **12,756** | **12,767** |

806 names gone on each target: the stand-in classes and setters of the 210 rewritten registrations, the value
classes' TU-local constructors, the four destructors' stand-ins (macOS by name: 808 gone, 2 new). The 2 new: the
setter 0x0010c8d0 (fixed in gx4 2) and `fn_ff0a839e::Obj_12960::Get`, a setter whose definition (unk_011000.cpp) is
virtual on its stand-in class while the registration needs its address (a non-virtual declaration; the stand-in
should not be virtual: left for the class's owner).

**What is left of D18 / D24 and the rest of gx3's list.**
- Item 2: 56 registrations in 11 groups wait for non-template classes' real destructors / constructors. The three in
  src/engine/fight (OpportunityAction, SequenceAction, ExecuteAction) call their own out-of-line destructors, which end
  in fight::Action's destructor 0x002326a0: making them real needs `Action::~Action` real first, and 121 TUs name it
  `FUN_002326a0`. The others need their classes' destructors the same way (CTrack, CMotionTrailTrack,
  GrappleAnimationTrack, GrappleHitReactionAction, FireBeamAction, ClimbLocomotion4Track / LocomotionStrafe4Track /
  LocomotionSteerTrack / ClimbLocomotion4Action, NISAnimationTrack / Action, RoutAction / PathFormationAction /
  PathAction): build/gx4/scripts/feas2.py lists them.
- Item 5 (D24, Method/Closure: 646 `??_G` in 158 TUs), item 6 (the base ParamValueX slot blocks: 13 of them are
  equivalent blocks on TU-local signatures; renaming means re-proving each), item 7's 20 Condition stubs: not started.
- `/GX`: 308 TUs: their user-written `??_G` are non-template classes' in 154, Method/Closure's in 158,
  parameter templates' in 12 (some TUs have two kinds); plus dynamic_initializers and GrappleThrowAction.iso_00148f40.

## macOS start-up into the loader fiber, D34's two gate entries gone, D35's thunks, names as pointers (x64t13, 2026-11-15)

x64t12's follow-up (macOS start-up first). Native iteration on control 82292's clang-probe snapshot and binding map
(9f6ddd1df) with the batch's files; the proof pair is on the commit's own HEAD (below).

**Start-up, crash by crash** (each fixed at its root cause in source):
- CGame's set-up 0x00088020 and the copyright splash 0x000879c0 declared `FUN_001bc0c0` with C++ linkage: now
  `extern "C"` with the definition's types (CExtraRenderingCallback.GS.cpp).
- CControllerManager 0x000aef10 constructed a local `DeviceManager_aef10` (0x174-byte pad, a constructor without an
  address): it now allocates `sizeof(HulkController)` (decls/managers.h, a real record of CController 0x000ae4b0: the
  device array a pointer, the 64-byte name at +0x134 that 0x000adc60 copies) and calls the constructor by its address
  name `FUN_000ae4b0`; CController.cpp's view is the record's size (`HULK_MGR_SAME`). Re-proved.
- `FUN_000964a0` (snprintf with the terminator) was a C++ `void` function that callers declared `int` and `extern "C"`:
  it is `extern "C" int` (eax is `_vsnprintf`'s on every path; MATCH) and seven declarations follow it.
- The content allocator 0x00263ed0 kept the game allocator's block in an `unsigned int` (natively its low half): `void*`.
- The load request: records.h `ContentLoadArgs` (the caller's path, context, callback, kind, wait flag, 0x110 bytes)
  and `ContentLoadRequest` (content::LoadRequest, 0x130 bytes, flat as gen/content.h lays it out over the packed
  LoadObject). FUN_001bc0c0's arguments, the loader's 0x00265810 (allocates `sizeof(ContentLoadRequest)`) and all
  of LoadRequest's methods 0x002666d0 .. 0x00266880 (unk_266690.cpp; their pads put the words at 32-bit offsets;
  0x00266700 / 0x00266880 returned the stream / context through an `int`) use them (MATCH). The constructor
  0x00266890 is a local polymorphic stand-in (its own one-slot vftable natively, a 16-byte base): its `HULK_PTR64`
  branch writes the record with the game's vftable by address and is named by its own address.
- tools/native_unbound.py `Defs` gains native_mac.TreeDefs's own-address rule (a 64-bit branch defining the function
  as `FUN_<addr>`), so the loader's call of 0x00266890 binds (IR signature and the Wine map's caller name still checked).
- The fiber start routine 0x0026dc20 and the loader's fiber entry 0x00265520 were passed through C declarations of
  another type (unbound names natively): taken by their definitions.
- The content registry (decls/loaders.h HulkContentRegistry): +0x08 is the request the loader fiber runs (a pointer;
  was `unsigned int unused`), the 256-byte buffer is a ring of `int` values; the loader fiber 0x00265390 reads the
  registry through the record (its view's pads), the handler probe with its table as a pointer and the key as its
  two words, the heap switch 0x00266da0 by its C name (re-proved).
- MyDriveErrorCallback::vfunc_0 0x0008e1f0 / the drive's vfunc_3 0x00272df0: the request's slots 5 / 6 and the drive's
  slot 4 are bare `ret`s (0x00274430, 0x00273e10, 0x0026f1c0) and the callback ends `ret 0x14`, so the five pushes
  are all the callback's: (error, the drive's slot 4 (a pointer), the request's kind, its file name, the argument).
  0x00272df0 passes them so (its slot read at the call, after the arguments) and 0x0008e1f0 takes the name as
  `const char*` for 0x0008d910 (both re-proved).

**Where macOS start-up stops now**: the loader fiber runs the copyright request and calls content::P3DFileHandler's
vfunc_3 (0x00265cd0), which reads the content::LoadStream it allocates (`FUN_00263ed0(0x48, 1)`) through pad views
(`Res_265cd0`: the 0x48-byte LoadStream's words at their 32-bit offsets; `FUN_00263fb0` declared `void*` where the
definition returns the stream's size) and calls through garbage. Next: a records.h record of content::LoadStream
(0x48 bytes, gen/content.h's words) for 0x002644d0 .. 0x00264xxx and P3DFileHandler, as LoadRequest's above.

**D34 (both gate entries fixed, not accepted)**: 0x0008ff00's value is a `void*` (owners.h, the three callers pass
`this`), and two input annotations (docs/equivalence.md "x64t13's input annotations") model the game's domain where
the fuzzer could not: `HULK_RANGE(0, 1)` on CoreCementLibrary::bucket (0x002775b0) and `HULK_INTO(base)` on
0x0008ff00's value. Both blocks are `--x64` equivalent and left config/x64-baseline.json by `--update-baseline`.

**D35**: the 64-bit-only adjustor thunks 0x0026f530 / 0x0026f540 (XboxDrive) and 0x002786f0 (XboxSaveDrive) call the
deleting destructors by their definitions' own names (a qualified, direct `f2` call), not by `FUN_` names only the
64-bit build has.

**Names as pointers** (the drive layer): IDrive / InstanceDrive slots 6 / 7 / 8 / 10 / 13 / 14 / 15 / 17 take the name
as `const char*` (gen/core.h); the find-first slot 0x00276980 parses the name into pointers; the request
constructors 0x00275930 / 0x00275b40 / 0x002757f0 / 0x00275750 / 0x00275aa0 / 0x00275bd0 take the drive as a pointer
(was `int` / `hulk_intptr`; 0x00275600's own type); the archive mount 0x00271560 takes its name as `const char*`;
XboxDrive's declaration of FUN_002697c0 is the definition's.

Four equivalent blocks whose MSVC code hash flips with shared declarations (0x00027930, 0x000b86b0, 0x001a9b10,
0x002ea3c0; x64t12 saw them too) were re-proved and recorded.

### integ1, continued (2026-11-15/16)

| item | what | commit |
|---|---|---|
| D50 | nanpayload removed; switch recording/refusal kept; its cases expect the plain checker's verdict | bd22ee1cb, 2b553f43f |
| rev4 | memfwd (overlapping memcpy as MSVC's forward copy, counted in `inputs_memfwd`), copy_overlap 10% cap, strcase (case-only string plants), chunked memcmp | 22f917abc, 2ed1ec7e6 |
| D38/D62 | a proof is 3,000 COMPARED inputs per mode: `run_shortfall` in proves()/judge(); proof runs draw until then (`proofcap`, `PROOF_DRAW_LIMIT` 10,000) | 2ed1ec7e6, 229481dc7 |
| D54 | preconditions (`// pre:`, HULK_PRE_NOTNAN / _N, include/compat/pre.h): --wine repair, per-word trap check, stderr message; rev5 signed off | 2ed1ec7e6, 229481dc7, 648155a80 |
| D47 | x64_gate: cache key = equiv.py closure equiv64 uses; a block without a result runs again; switched results unchecked | b0f226d54, 427d3f1ba |
| D61 | equiv64: HULK_RANGE / HULK_INTO checked, refused instead of dropped, reported; eq64_off recorded | ed5f54b18, 427d3f1ba |
| D52 | the other `_read_u32` side effect (_is_virtual_on_ecx) reads without mapping | a4a81138a |
| D53 | objkeep, NOT adopted (EQUIV_ON): fixes 0x00264050, 0x000e14b0, 0x000e8790 --wine | a4a81138a |
| whash | a failed clang compile is no longer cached as `no_object` | 2ed1ec7e6 |

Findings: D62's drawing exposed a difference in regress case 0x002155f0_diff_bound (input 497+small, `unexpected write to
0x00000000 before call #5`; it passed before with 56 compared). Of the 10 pins proven by short runs, 0x00027930, 0x00265390,
0x0026de40, 0x0030b8f0 now compare 3,000; 0x002b07d0, 0x002ee9a0, 0x00300080 cannot (timeouts, 10,000 drawn); 0x00330ba0
--wine fails with more inputs. Re-audit reruns (2,936 block-modes that compared < 3,000, jobs 84808-85395, prio -10):
running; the ledger (D51) lands when they and a HEAD-side pass over the TUs changed since a47153bc5 are seeded.

## tri4 (2026-11-16): the failing equivalent blocks, fixed in source (D55)

Work list: tri3's ~85 unanalysed failing blocks (build/tri3/remaining.txt), smallest first, plus the NaN-payload five
(D54 preconditions, once signed off) and the lead's additions. Workspace build/tri4 (RESUME.md, work.txt, parked/).
Every proof: MSVC and `--wine` at 3,000 **compared** inputs (D62; budget 3,600-7,200 s), recorded with
`tree_tu.py hash --proven` into a private ledger (build/tri4/proof/ledger.jsonl; config/proof-ledger.jsonl is not
landed yet).

**Source causes fixed (batch 1, tri4 1: 26 blocks in 23 TUs).**

| cause | blocks |
| --- | --- |
| a byte the original tests whole (`test al, al`) declared `bool`: `char` | 0x000e2c90 0x000ebf40 0x000e9af0 0x000ea7c0 0x00239f10 0x00245390 0x001bea80 |
| local order: the neighbour the original's frame puts above a local passed by pointer | 0x00310bc0 0x001e2ed0 0x002a8450 0x000ed990 0x002a9f60 |
| clang reads the array base / object before the call | 0x001ed0b0 0x000c1b50 |
| re-reads the original does not make (a member read once per iteration, before the generator writes) | 0x002828e0 0x00078d20 |
| x87 values kept in st / stored where the original stores | 0x00301650 0x002d31e0 0x00326330 0x00174940 0x00321580 0x00323ee0 0x00324660 0x0029d880 0x00330ba0 |
| helper's trailing callee-popped call before its epilogue (`__forceinline`) | 0x002801b0 |

D31: d3dExtFramebufferEffects.cpp loses its `// clang-flags: -fexceptions` line: all 22 equivalent blocks proven
again (0x00320540's clang code is unchanged without the flag). In 0x00323ee0 and 0x00324660 the clang spelling of the
st-kept values is under `#if defined(__clang__)`: MSVC 7.1's register allocation changed with the new temporaries
(1-ulp MSVC failures); its object stays as proven.

**Gates (batch 1, tri4 1).** tree_tu.py verify --relocs --x64 of the TUs with the batch shipped
(85847, 85848): every equivalent's code hash ok in both modes, every match MATCH with relocations ok, 0 errors; x64 gate
ok (2 known baseline crash64: 0x001ed0b0, 0x00310bc0; reported: 0x00078d20 inconclusive, 0x000ed990 untyped,
0x001e2ed0 tool, 0x00302a00 call). Wine proof on studio, play3 to 60000, private data TUs: control 85539
(ed5f54b18), proof 86189 seeded from it: GATE ok, 0 of 2,018 common frames differ (prng too). OpportunityTrack.cpp (0x00237050) waits for batch 2: gx5's
66ddd924b changed its base after the proof.

**The NaN preconditions trap in play3 (D65).** 0x0022ca90 0x0022cc10 0x0022cdb0 (contracts on the floats read) and
0x00308ba0 (periodScale, dampingScale) pass both modes with @msvc unchanged, but the batch's Wine proof with them
(85859, rerun 86188) stops at frame 37080 every time (rc 4): a contract is violated in the replay. They stay unproven
until the trap is traced (which function, which caller, and whether the control sees the NaN too).

**Still unproven** (build/tri4/still_unproven.txt has the full list):
- D53 vptr-before-argument-call (objkeep, D63): 0x000f6bd0 0x002de250 0x002bf4f0.
- checker model: 0x002b2040 (an early push of the next call's last argument is attributed to a 0-pop virtual; fixed
  source parked: IsFrozen() and FUN_002899e0's eighth argument), 0x0030a9d0 (32 bits compared for a recursive call's
  char argument), 0x00265cd0 and 0x002ea010 (a frame address stored into memory: clang -O0 cannot place the local
  where the original does), 0x002e84e0 and 0x00201e00 (a stub's write through a short / 3-byte local reaches the next
  local; the original's local is a 4-byte dead slot).
- frame layout (fuzzed index or count runs past a local, inalloca write extents): 0x00203bb0 0x00203a80 0x0021e5b0
  0x001fa3a0 0x001fa1c0 0x0028a630 0x00281e60 0x00283110 0x0035a2a0 0x000e98d0 0x00283e10 0x00280d90 0x002a0050.
- input model (D62, timeouts over fuzzed counts, fewer than 3,000 compared at 10,000 drawn; source fixes parked in
  build/tri4/parked): 0x0024a280 0x002155f0 0x002a2200 0x002b07d0 0x002ee9a0 0x00300080; coverage under 75%:
  0x002142d0 (88/120) 0x000fd0f0 0x001f9810.
- NaN not expressible as a contract LOC: 0x00229360.

## fight::Action constructed and destroyed for real; four more registration groups; the parameter values' base slots (gx5, 2026-11-15)

User decisions D56 (fight::Action's constructor and destructor real, its own batch with a full proof), D57 (the base
ParamValueX slot blocks renamed onto include/gen's classes), D48 (a native-only member function pointer for the ParamX
setter word, written only by the constructor), D58 (mechanical batches may share one Wine proof).

**gx5 1 (D56), c50988fe3.**
- include/gen/fight.h: `fight::Action()` (out of line, 0x00232660) and `~Action` (0x002326a0; both MATCH,
  relocations ok), the words the constructor zeroes (`f_08` a held reference, `f_0c`..`f_18`); the 228 classes derived
  from it (directly, or through fieldless CAction / StrafeCircleAction) lose their own `_pad_08` / `f_0c`..`f_18`
  (build/gx5/scripts/actderiv.py). config/gen-sizes.json: fight::Action, CAction, StrafeCircleAction 8 -> 28.
  0x00232700 (`??_GAction`) is header-only. The 121 TUs that call `FUN_002326a0` keep that declaration (as gx2 did for
  the old registration constructors); the binding maps resolve it by its address.
- include/gen/core.h: `core::ReleaseRef(p)` / `core::SetRef(p, v)`, the game's idiom for a held reference (release
  through slot 1 and clear when set; AddRef the new, Release the old, store). Written as the inline call, MSVC 7.1
  schedules the destructor's vftable store before the load of the word, as 0x002326a0 does; the same statements written
  in place load first (the stand-ins needed `_ReadWriteBarrier()` for it).
- core::IRefCount's and pure3d::NonCopyable's destructors are inline and empty (the game's: their vftable stores are
  dead or last), but only in a TU that defines `HULK_REFCOUNT_INLINE_DTOR` before its includes (the TUs with real
  destructors of such classes). Unconditionally they changed 20 blocks of the /GX TUs that write a class's scalar
  deleting destructor as an empty user destructor (`pure3d::View::~View() {}` must stay out of line there, or MSVC
  inlines it into the `??_G`: View, CAgent, CPhysicalController, the physics and vertex-animation classes, ...).
  docs/tech-debt.md.
- HeliLocomotionAction.cpp 0x0015d460 stored `*(int*)&f_20 = 0` into a pointer word (x64 gate wild64 once the layout
  moved): the whole word now. config/x64-baseline.json: 0x000147d0 (COpportunityBallAction::vfunc_6) accepted as
  crash64: it fails at 2472de24e too (class `untyped`: the TU's views `H3_147d0 { char p[0x64]; void* q; }` read
  pointers at 32-bit offsets); the fix is typing those views.
- Gates: whole tree with the batch shipped (jobs 84655-84670) 22,687 MATCH relocs ok, 4,751 equivalent ok, 0 bad;
  gen_headers.py --probe 18/18, 4,238 classes; x64 gate (temporary commit 3d587d3b3): ok (279 changed, 232 equivalent,
  10 known, 36 not gating); Wine proof on studio: control 84331 (2472de24e), proof 85468: GATE ok, 0 of 2,003 common
  frames differ (prng too).

**gx5 2 (D56 continued, D57 part; one Wine proof, D58).**
- fight::OpportunityAction (0x00237470 / 0x00237530), SequenceAction (0x00237c90 / 0x00237d30), ExecuteAction
  (0x002397c0 / 0x00239870) and hulkfight::motion::GrappleHitReactionAction (0x00148840 / 0x001488a0) are real
  constructors / destructors on include/gen's classes, their words typed (held references `::core::IRefCount*`,
  released with ReleaseRef in reverse order and set with SetRef; the track word cleared, not released); their `??_G`
  blocks are header-only (the constructor and destructor emit the vftable; the `??_G` calls the destructor, as the
  game's). SequenceAction is 0x3c bytes (its factory allocates 0x3c; config/gen-sizes.json 56 -> 60). Constructors
  that take arguments have default arguments and one-line declarations: the header probe defines a class's declared
  out-of-line constructors in its layout TU only from a one-line declaration, and default-constructs the class.
- fight::ActionList (include/gen/fight.h, no RTTI): the ten words of the action runner ExecuteAction (+0x38),
  GrappleHitReactionAction (+0x24), CCharacter and CEventManager embed; f_20 the list of running actions (Action's own
  f_08 is the next one). Its constructor 0x00231e50, Reset 0x00232240 and destructor 0x002325f0 (`{ Reset(); }`, a
  `jmp` the tree listed as a thunk "not yet verified") are real; the derived destructors' member destructor call goes
  to 0x002325f0 as the game's.
- build/gx5/scripts/gen20.py (gx4's, reading build/gx5/head, a `git archive` of the base) over the four groups:
  0x00237870, 0x00237f40, 0x00239a90 and GrappleThrowAction.cpp's 13 registrations (16) construct the real templates
  (MATCH); OpportunityTrack / ExecuteAction / GrappleThrowAction `.new_throw.cpp` are gone; OpportunityTrack,
  SequenceTrack, ExecuteAction and GrappleThrowAction lose `// cl-flags: /GX` (308 -> 304). 0x00147db0
  (CivilianAttachAction::vfunc_3)'s MSVC code changed with /GX-: re-proved (3,000 MSVC job 85480 and `--wine` 85482,
  `--x64` 85483 equivalent) and recorded with `hash --proven`.
- D57 (part): `fight::ParamValue::~ParamValue` (0x00234780, which the parameter classes' implicit destructors end in;
  it destroys the name id), `core::NameId` (include/gen/core.h, no RTTI: the 64-bit name id; its out-of-line empty
  destructor 0x0027af50 was `extern "C" FUN_0027af50`, 160 TUs still call it by that name),
  `ParamValueBool::vfunc_1` (0x0004ea60), `ParamValueScript::vfunc_1` (0x00177c10), `ParamValueBranch` /
  `ParamValueConditionGroup` `vfunc_3` / `vfunc_4` (0x002351a0, 0x002351c0, 0x00235250, 0x00235270): blocks on
  include/gen's classes (all MATCH). ParamValue's slots 3 / 4 take (owner, context) as pointers (they were `int`s;
  ParamValue's own empty 0x00234790 / 0x002347a0 re-pinned), the Branch / ConditionGroup `vfunc_6` (and the
  ParamBranch / ParamConditionGroup templates') return the owner's branch / group. Also fight::Action::vfunc_4
  (0x00232640, was a free function): Action's vftable is emitted natively since gx5 1 and named it.
- Not done of D57: the `vfunc_5` blocks (Bool, Int, Float, String, StringList, Script, Enum, Vector, Colour, Entity,
  Branch, ConditionGroup, Name, NameList; 8 of them equivalent) and Name / NameList `vfunc_6`. Their gen signature
  (`int vfunc_5(int, int, int)`) is not the game's: the call is `(owner, value, fight::Reader*)` from Param::vfunc_4,
  returning bool, and the reads go through fight::Reader slots 5..12 whose include/gen signatures are `int`s where
  the game passes out-pointers. Typing fight::Reader's slots first (its overriders BinReader / StringReader / ... and
  their blocks follow), then ParamValue::vfunc_5, then the 14 blocks (8 re-proofs) is the order.
- Gates (66ddd924b): whole tree with the batch shipped (jobs 85747-85762, Action.cpp 85765) 22,704 MATCH relocs ok,
  4,735 equivalent ok, 0 bad; gen_headers.py --probe 18/18, 4,238 classes; x64 gate (temporary commit 796ca5ed3): ok
  (97 changed, 39 equivalent, 1 known layout, 57 not gating); Wine proof on studio: control 85728 (c50988fe3), proof
  85816 (its first attempt was killed by a queue daemon restart): GATE ok, 0 of 2,008 common frames differ (prng too).
- `hash --proven` appends to config/proof-ledger.jsonl, which HEAD does not have yet (committing it would switch the
  ledger checks on for every block); 0x00147db0's two ledger lines are in build/gx5/ledger-lines.jsonl.

**Native unbound names** (each proof's clang-probe snapshot linked with its own binding map; macOS / Linux / Android):

| state | macOS | Linux | Android |
|---|---|---|---|
| control 84331 (2472de24e) | 12,736 | 12,716 | 12,727 |
| gx5 1, proof 85468 | 12,734 | 12,714 | 12,725 |
| control 85728 (c50988fe3) | 12,734 | 12,714 | 12,725 |
| gx5 2, proof 85816 | **12,677** | **12,657** | **12,668** |

gx5 1: `~Action` and `pure3d::NonCopyable::~NonCopyable` bound (the latter emitted by the TUs that define
HULK_REFCOUNT_INLINE_DTOR), `??1Action@fn_f7416411` (the stand-in) gone; new: `fight::Action::vfunc_4` (Action's vftable
is emitted natively now; gx5 2 names the block). gx5 2 on macOS: 99 names gone (the four classes' stand-in
constructors / destructors and placeholder slots, the rewritten registrations' local classes, `~ParamValue`, the six
base slots), 42 new: 32 are the ParamBranch / ParamConditionGroup `vfunc_6` under their new return type (unbound
before too: the template slots' blocks are on stand-ins), 2 renamed TU-local declarations, `FUN_0027af50` (gx5 3), and
7 slots the four classes' vftables name now that their constructors emit them natively (ExecuteAction vfunc_3 / 4 / 5,
OpportunityAction vfunc_5, SequenceAction vfunc_4, GrappleHitReactionAction vfunc_3 / 5: blocks on wrapped or TU-local
classes, 4 of them equivalent; the next renames).

**D48: not needed (measured).** Every native target compiles the tree with an MS-ABI front end
(tools/native_elf.py TARGETS: `x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc`, the IR retargeted to ELF), so a
member function pointer has the MS representation on Linux and Android too: 8 bytes for a complete single-inheritance
class (clang, `sizeof(bool (D::*)(int))`), 24 for an incomplete one. Every ParamX `vfunc_6` in the tree (1,374 blocks)
casts the word to `bool (ParamX<T>::**)(int)`, ParamX<T> complete and single-inheritance, so it reads `f_10` alone on
every target; gx2's 16-byte Itanium reading does not occur. Nothing was changed (no writable member pointer field).

**gx5 3.** 0x0027af50 became core::NameId's destructor in gx5 2; the 160 TUs that still call it as the free function
`FUN_0027af50(void*)` are bound by the Wine link's map, but the native links left the name unbound (proof 85816's
macOS link listed it as new: such a call reaches a stub). A 64-bit-only definition by that name (CLAUDE.md's rule for
64-bit branches) calls the destructor; no 32-bit code changes.

**gx5 4 (D46): the merged objects' TUs renamed.** The 15 objects gx3 merged (D32) kept their 239 TUs under the old
pieces' names. Each TU now carries its merged object's name (build/gx5/scripts/d46plan.py, d46apply.py): the TU named
as the object keeps its name, the other pieces (a TU with its `.iso_` / `.new_` / `.GS` siblings) become OBJ_2,
OBJ_3, ... in link order, in the object's directory (a number another object's TU already uses is skipped), with their
suffixes: 206 renames, 35 of them into the object's directory (`unknown/unk_05c6b0.cpp` ->
`global/CGrappleOpportunityTrack_2.cpp`, `fight/ParamValueStringList.cpp` -> `global/CStageCondition_params_factory_13.cpp`).
The `// object` line names the merged object; a `// piece` line keeps the TU's own range, dominant class and old name.
src/link-order.txt keeps every entry in place (renamed), so the link order is unchanged.
- MSVC objects before and after (build/gx5/scripts/objhash.py): all 239 identical in every non-debug section, the
  relocations (compared by symbol name) and the symbols; they differ in .debug$S / .debug$F (the source path, line
  numbers: one more comment line) and the .file record, whose longer names add symbol-table aux records and so shift
  the raw relocation indexes. Not byte-identical files, so a Wine proof was run anyway.
- The x64 gate keys a renamed TU's blocks as changed (1,630 blocks; 638 cached): ok, the 9 known ones only.
- Gates (87ee76580): whole tree with the batch shipped (jobs 85891-85906) 22,704 MATCH relocs ok, 4,735 equivalent
  ok, 0 bad; x64 gate (temporary commit ece101db6) ok; Wine proof on studio: control 86187 (b99af780f), proof 86221:
  GATE ok, 0 of 2,016 common frames differ (prng too).
- Others' histories (docs, config/splits.json's evidence strings) keep the old names; docs/native-unbound-plan.md's two
  paths follow the rename.

**What is left of D18 / D24 / D57 (for the next agent).**
- 40 registrations in 8 groups still wait for their non-template classes: CTrack + CGrappleLocoStrafe4Track
  (CGrappleOpportunityTrack), CMotionTrailTrack (CEffectTrack: core::NameId members, CTrack's destructor 0x00068c70),
  GrappleAnimationTrack, FireBeamAction (its destructor in FireBeamAction.cpp, its constructor 0x0019b500 allocates a
  helper object with its own vftable 0x0041b4a0), the locomotion tracks / ClimbLocomotion4Action and the TU-local
  LocomotionSteerTrack (HeliLocomotionAction), NISAnimationTrack / NISAnimationAction (EffectAction), RoutAction /
  PathFormationAction / PathAction (PathLocatorTestCondition: core::NameId members at +0x60). Same recipe: the class's
  words on include/gen, constructor / destructor real with ReleaseRef / SetRef, HULK_REFCOUNT_INLINE_DTOR in the TU,
  `??_G` header-only, then gen20 over the group.
- The seven slots of the four new real classes still on stand-ins (ExecuteAction vfunc_3 (equivalent, .GS) / 4 / 5,
  OpportunityAction vfunc_5 (equivalent), SequenceAction vfunc_4, GrappleHitReactionAction vfunc_3 / 5 (equivalent)).
- D57's vfunc_5 family and Name / NameList vfunc_6 (above); D24 Method/Closure (663 user-written `??_G` in 160 TUs by
  build/gx5/scripts/gxcount.py); the 20 skipped Condition stubs.
- `/GX` TUs: 304 (gxcount.py: 100 parameter-template `??_G` in 8 TUs, 663 Method/Closure in 160, 191 non-template in
  147; plus dynamic_initializers and GrappleThrowAction.iso_00148f40).

**tri4 2.** 10 more blocks in 9 TUs (FETextInput.GS, CollisionObjectLoader, HUDOverlay_2, FEMemCardControl.GS,
unk_2d6bb0, CCharacter.GS, OpportunityTrack, d3dRefractVertexShader, unk_301650): bool -> char (0x000dc230
0x000dd350 0x00237050), a char parameter and MSVC argument order (0x00042b40), _ftol low words (0x000cda90 0x002dc3e0),
st-kept values (0x003078a0 0x0032f3b0 0x00301790), a literal for a static array (0x000da930). Gates: verify 86250,
Wine proof 86253 against control 86249: GATE ok, 0 of 2,022 common frames differ (prng too). 0x00356fa0 is proven in both modes but held back by a new x64-gate
crash64 (fuzzed permutation-table words): accept into the baseline or not is the user's call.

**D65 evidence (the NaN preconditions).** The trap is FUN_0022ca90's `notnan(a->m[0][0..3])` at play3 frame 37080,
called from pddiBaseContext::vfunc_17 (MultMatrix) for slot 24 of FUN_0027f2a0's 100-slot render table (a live slot,
no bone). HEAD without any tri4 change traps there too (86240). The logged matrix (86247) is a real transform: valid
translation (-1921.5, 10.12, -961.3), w = 1, the whole 3x3 rotation the default NaN 0xffc00000 (an invalid operation:
0/0, a zero-length direction). x87 and SSE both produce that same default NaN, so the original computes the same NaN
rotation and only renders it.

## The content stream and chunk reader on records, the pddi device slot's overrun, FUN_000964a0's declarations (x64t14, 2026-11-15)

x64t13's follow-up (macOS start-up first). Native iteration on a control's materialized tree (2472de24e) as the
snapshot and its binding map, with the batch's files and data TUs generated with this records.h.

**Start-up, crash by crash** (each at its root cause in source):
- content::LoadStream (0x48 bytes) is records.h `ContentLoadStream`: the file (`ContentStreamFile`: the slots the
  stream calls, Release 1, Read 3, Seek 5, GetSize 15, GetGranularity 16, IsDone 20, Wait 21, IsOpen 23), the open /
  wait / buffered / byte-swap flags, size, position, file offset, the two 0x20000-byte banks of DAT_004e7c28 and the
  pump timing. Its methods 0x00263f50 .. 0x002647e0 (LoadStream.cpp) and owners.h's views of 0x00264140, 0x002642c0,
  0x00264510 and 0x002647e0 use it; `HULK_CONTENT_LOADSTREAM_WORDS` lays the words out after a polymorphic view's
  own vftable pointer. 0x00264190 (the memory stream) writes the game's vftable itself (was a local polymorphic
  stand-in); 0x00263fd0 is a thiscall method (0x00264590 calls it with the stream in ecx); 0x002647e0 calls its two
  readers by address (`FUN_00264270` / `FUN_00264590`, the destination a pointer; were `first` / `second` with `(int)`
  casts). Every allocation is `sizeof(ContentLoadStream)` (P3DFileHandler, ImageHandler_3 x4, CTokenString,
  0x00024400, FEThingsBase_3, 0x00232ae0).
- P3DFileHandler 0x00265cd0: the stream through the record (`FUN_00263fb0` returns the size; it was declared `void*`,
  so the call did not bind), the request's arguments as ContentLoadArgs, the chunk reader as records.h
  `ContentChunkReader` (0x288 bytes, 0x290 natively: its stream pointer at +0x284; the frame's 0x288-byte pad was 8
  bytes short), the heap switch 0x00266da0 pointer-sized (`hulk_intptr`) and 0x002669f0's result the definition's
  `unsigned int` on 64-bit only (`bool` stays on the 32-bit builds): the block's 32-bit objects are unchanged (its
  --wine proof fails at HEAD under D62 with HEAD's source too: tri4).
- The chunk reader's methods (unk_266950.cpp: 0x002669c0, 0x002669f0, which passed the stream to 0x00263fc0 as an
  `int`, 0x00266cb0) on the record.
- DAT_004e3748 is records.h `CountedStringRecord`: an event counter (0x001effc0) and the "sound/rsd" string
  (0x0035ee10 / 0x003640d0) at +4. As a 16-byte item the native string's length landed on the pddi device slot
  DAT_005554a4, so CPlatformManager's set-up crashed in 0x002c3230 on "device" 9.
- P3DFileHandler's listener (+8) is a pointer where unk_291dc0.cpp constructs the handler (an `int` at native +0xc;
  0x00265cd0 reads +0x10); decls/loaders.h HulkChunkHandler's +0x10 is the chunk reader P3DFileHandler lends a handler
  (a pointer; SimpleChunkHandler::vfunc_3 0x00265ff0 takes P3DFileHandler's pointers, were `int`s); the three flat
  views that mirror the record (AnimationLoader, GeometryLoader, PolySkin: their size asserts caught it) follow.
- decls/load_inventory.h's +0x10 is the inventory's parent (a pointer): 0x002660a0 sets it through the record (a
  0x10-byte pad put it natively over the pool); owners::X_266130's flag at its native offset, 0x00266130 takes the
  `int` its one caller passes.
- ImageHandler_3's request view is ContentLoadArgs (the stream in the context word, the heap flag at +0x108).

**FUN_000964a0**: 45 declarations in 26 files are now the definition's `extern "C" int __cdecl (char*, int, const
char*, ...)` (C++ / `void` / `unsigned` ones, and two with a fixed fourth argument, which arm64 Darwin passes
differently from a variadic one). (FETextInput.GS.cpp's two were applied on HEAD's text when x64t15 landed the batch.)

**Function pointers through a mismatched declaration** (build/x64t14/scripts/fpsweep.py over 240 address-taken
`FUN_` names): 76 C definitions taken through C++ declarations and 14 the other way; nearly all are `void()` atexit
handlers whose IR signatures agree, so they bind by address. The real mismatches are the fight parameters' setters
taken through `extern "C" void FUN_x()` (GrappleThrowAction.cpp 0x0014a3a0: they are `bool Set(int)` methods,
constructor-written function pointers, D48: gx5) and 0x00364150 (`int` vs `void`).

**Where macOS start-up stops now**: in the loader fiber, the copyright p3d's chunk reader reads the file's magic
(0x00266cb0 -> 0x002647e0 -> 0x00264590) and waits in core::File::vfunc_21 (0x00276240) for the first bank's read,
which never finishes (vfunc_20 polls the file's pending count; the drive thread idles in WaitForSingleObject; the
file was opened and read synchronously before). Next: the read request's path (0x00275eb0 -> the drive's queue
0x00272b60 -> the drive thread) natively.

**Not changed**: FUN_00266da0 has ~60 declarations as `int` / `unsigned` / `hulk_intptr` (it takes and returns the
heap pointer): natively the `extern "C" int` ones pass and keep a truncated pointer. A sweep like FUN_000964a0's
needs the callers' locals typed too (fight/ and CMotionTrail.cpp, both with other agents' work in flight).

## The start-up hang (a cement library entry's size) and the content loaders' calls into the chunk reader (x64t15, 2026-11-15)

x64t14's follow-up (macOS start-up first). Native iteration: a local incremental build (build/x64t15/scripts/inc.sh:
the changed TUs compiled with `native_mac.py compile --only`, their objects merged into a whole snapshot's report,
linked with a Wine map, run headless), lldb attached at the hang (scripts/hang.sh, lhang.py) and breakpoint
callbacks on the drive queue (lbp.py).

**The hang** was not in the drive: the drive thread ran every request (the queue's push 0x00272fc0 and pop
0x00273140 pair up), and core::File::vfunc_21 returned. The copyright p3d (art\copyright-en.p3d) is an entry of a
cement library, and FileOpenRequest 0x00273920 takes its size from the file's view (records.h CoreFileView) through
0x00277cd0, whose owners.h view had a 12-byte pad before the value: natively that is words[1] (0), so the file's
size was 0, content::LoadStream's size and fill chunk were 0, and 0x00264590 looped forever copying 0 bytes and
asking 0x00264050 (which returns at once when the offset is not below the size) for the next bank. owners::C_277cd0
is now CoreFileView's head (the value is words[2]).

**Then, crash by crash** (each a declaration that passes or returns differently from its definition, so the native
link left the call unbound, or a view at 32-bit offsets):
- FUN_0026fd50 (round up) through a C++ `int (hulk_intptr, int)` in LoadStream.cpp and BinkCallback.cpp: the
  definition's `extern "C" hulk_uintptr (hulk_uintptr, unsigned)`.
- The chunk reader's methods as the loaders declare them: 0x002669f0 (data left) returns `unsigned` on the 32-bit
  builds (its bytes) and `bool` natively (`Ret_2669f0`), and the 40 loader declarations that said `char` / `int`
  say `HULK_TYPE64(char, bool)` (compat/ptr.h: the 32-bit spelling, both MSVC's and the Wine build's objects
  unchanged, and the definition's type natively); 0x00266a30 (next chunk) is declared `int` (i32 like the
  definition's `unsigned`; `hulk_intptr` was an i64 result). A first spelling of these as plain `bool` /
  `unsigned` changed 44 equivalent blocks' Wine-build objects (clang tests a `bool` differently from a `char`), and
  `unsigned` for 0x00266a30 changed a 64-bit comparison's sign (MultiControllerLoader 0x002b2ea0 under `--x64`).
- The stream read 0x002647e0 is `bool (void* dst, int count, int size, int flag)`, as the two readers it forwards to
  take it and as the loaders declare it (it took pointer-sized integers: no loader's own declaration bound); the 519
  calls through owners::X_2647e0 pass the destination as a pointer.
  The audio stream's read callback 0x002469f0 (Clip_2.cpp) takes its count and flag as `int`s (they were `void*`,
  which the reader's `int` arguments truncated: the x64 gate's one new layout class).
- The content registry's lookup 0x00265310 returns the loader (`void*`) for an `unsigned` chunk type (was an
  integer for an integer).
- ImageHandler_3: the image factory's lookup 0x002ae9d0 takes a pointer-sized key (two callers passed an `int`).
- SpriteLoader: its two readers' views (0x002bdfc0, 0x002be1b0) had a 0x18-byte pad before the image factory
  (+0x1c): decls/loaders.h `HULK_CHUNKHANDLER_WORDS` / `HULK_SPRITELOADER_WORDS` (D67: the handler's words for a view
  that keeps its own vftable pointer) put it at gen's native offset.
- The heap switch 0x00266da0 sets and returns the current heap's id, an `int` (DAT_00527f60 is a 4-byte item;
  0x00266d90 returns it as an int and 0x00266e00 allocates from the heap it names; the callers pass 1, 0xb, 0xd):
  defined with `void*`, it wrote 8 bytes into the item natively. D66 (its ~60 declarations as `void*` / uintptr)
  rested on its being a heap pointer; the `int` declarations are the right ones, and the few `void*` /
  `hulk_intptr` ones (unk_232780.cpp, ParamValueBool_2.cpp, CCharacterGolem.iso_000febc0.cpp, HulkShaderCallback.cpp
  and the `extern "C" int (hulk_intptr)` spellings) are what is left to fix.
  The content loader keeps each side's heap id in DAT_00527c50 / DAT_00527c54 (0x00264d20 swaps them): records.h
  now types them `int` (were pointer-sized words).
- PNGHandler_2: the PNG reader's allocation callback 0x002ad7e0 returns the block (it returned nothing natively)
  and is passed through a declaration of its own type; the read callback 0x002ad790 takes pointer-sized words.

**Where macOS start-up stops now**: in the loader fiber, the copyright p3d's image (a PNG) is decoded by the
game's libpng 1.0.3: png_create_read_struct (0x002d6f10) gets its png_struct from the allocation callback, then
calls png_malloc (0x002e6c00) through a declaration that does not bind (the definition takes `void*` for the size).
Beyond the declaration, libpng's png_struct has no record: every function reads it through pads at 32-bit offsets
with its pointers (the io pointer +0x5c, the allocation callback +0x210, the zlib stream's buffers) as 32-bit words,
so natively they are truncated. Next: a records.h png_struct (and z_stream) on its 32-bit layout with real pointer
fields, and libpng's ~60 functions (unk_2d6bb0.cpp, unk_2e6780.cpp) on it.

**Landed** with x64t14's batch (both re-gated on 7de0e7baf): Wine control 86353 / proof 86377 GATE ok; native unbound on
the control's and the proof's own snapshots 12677 / 12657 / 12668 -> 12490 / 12470 / 12481 (macOS / Linux / Android).

## x64t16: the game's libpng / zlib on records, the heap id as a fixed-width integer (2026-11-16)

x64t15's follow-up (D72, D70, D71). Native iteration as x64t15's (build/x64t16/scripts/inc.sh on an APFS clone of its
kit), plus two things a batch that renames symbols needs locally: the kit's snapshot report (`cp/snap/report.json`
checks: TreeDefs binds a caller by the definition's 32-bit symbol at that address) refreshed from `tree_tu.py check`
(scripts/snaprep.py), and a private copy of the Wine binding map with the new names (scripts/augmap2.py: a name the
map lacks is "not verified" and stays unbound); scripts/why.py replays plan_link to print each unbound name's reason.

**libpng 1.0.3 / zlib 1.1.3 on records (D72).** include/decls/libpng.h: PngStruct (0x21c bytes on the 32-bit builds),
PngInfo (0xb8), PngRowInfo, PngText, the colour records, ZStream (0x38), ZInflateState, ZInflateBlocks, ZInflateCodes
and ZInflateHuft, laid out from the game's own call sites (every view's offsets; png_create_read_struct's
`_setjmp3` buffer is the 64-byte one the native CRT keeps). Every view of these structures in unk_2d6bb0.cpp,
unk_2e6780.cpp and PNGHandler_2.cpp (about 90 pad views, most of them wrapped blocks' own) is a typedef of the record
now, the fields by name; pointers the views kept in 32-bit words are pointers (the io pointer, the allocation and free
callbacks, the zlib buffers, the palette / trans / hist / text pointers the png_get_ / png_set_ functions pass), the
sizes are sizeof (0x002e6a50's allocations with HULK_SIZE32 checks, png_read_destroy's and png_info_init's clears,
the inflate states, the text and pCAL arrays, the gamma tables' pointer arrays). Both 32-bit builds' objects are
unchanged but for 0x002ea3c0 (two instructions MSVC schedules differently once the TU declares the records) and
0x002ec620 (a fifth, unused parameter, inflate_trees_fixed's stream, as its caller passes it: the Wine object
changes), both re-proved.

Not records.h: a header nearly every TU reaches. Growing it by the records perturbed MSVC 7.1's instruction order in
0x002ea3c0 although the TU used none of them (two loads swapped), so the records live in a header only the three TUs
include.

Two rules the conversion followed (both visible in the objects): a declaration that a TU uses to call a function
defined in the same TU must stay a different function (another parameter type, e.g. `void *` / `hulk_intptr` for the
png): once it is the same function MSVC inlines the call; and a block that took the png as `int` takes it as
`hulk_intptr` (`int` on the 32-bit builds: same object and mangled name; natively the pointer's width).

Native binding fixes on the start-up path: png_malloc / png_free / png_crc_read take (png, ...) as pointers;
inflateInit_ 0x002e6f50 takes the stream and version as pointers (they were u32: the C name bound but truncated them);
png_set_read_fn 0x002dd6f0 takes the io pointer as a pointer; png_zalloc 0x002d6c20 takes zlib's opaque as a pointer
(and png_create_read_struct declares it as zlib calls it, so the stored function pointer is the definition);
adler32 is passed to inflate_blocks_new under its own type; zcalloc 0x002eb120 returns calloc's block; the IHDR /
PLTE / sRGB / pCAL setters' byte and word arguments are declared with D71's HULK_TYPE64 (`HULK_TYPE64(int, unsigned
char)`), and three setters named `target` are named by their addresses (their `hulk_intptr` first parameter made the
demangled forms ambiguous to TreeDefs).

**Past the PNG decoder** (the same batch, each a stop of the macOS start-up):
- The chunk reader's stream as the image loaders pass it (SpriteLoader, Image32, Texture, the image factory
  0x002aeec0 / 0x002af010 and the handlers' slot 9): owners::Target_266c90 (0x00266c90) read a 32-bit word at +0x284,
  which natively is padding before the pointer at +0x288 (records.h ContentChunkReader); it returns the pointer now,
  and the callers keep it in a `hulk_intptr` (`int` on the 32-bit builds) down to PNGHandler::vfunc_9.
- pure3d::Texture: every allocation is 0x18 bytes (gen's class was 0x14: `f_14` added, config/gen-sizes.json 24), so
  the five allocations say sizeof; its constructor 0x002c1c30 zeroed f_10 as a 32-bit word at +0x14 natively (the
  pointer is at +0x18, after Entity's words) and Create 0x002c1c70 / 0x002c1cf0 stored the resource at +0x10: their
  views are pointer-typed after the vftable and Entity's three words now.
- The game's global operator delete / delete[] are 0x00267090 (the Wine map binds `??3@YAXPAX@Z` / `??_V@YAXPAX@Z`
  there); natively nothing defined the MS-mangled names (96 + 28 references), so every deleting destructor stopped:
  MemoryAllocatorMalloc.cpp defines them for the 64-bit builds only (`HULK_PTR64`).

**Where macOS start-up stops now**: PNGHandler_2's RGB reader 0x002ad9d0 calls the image sink through a slot past the
end of its vftable: the sink is 0x002aeec0's local TextureBuilder, whose vftable natively is clang's for the local
class (fewer slots than the game's pure3d::TextureBuilder). Next: TextureBuilder's views on gen's class (its vftable
by address) with pointer fields (its f_04 / f_0c / f_14 words hold the texture, the surface and the row pointer).

**D71: HULK_TYPE64(t32, t64)** (compat/ptr.h, x64t15) is the standard for a declaration that must bind natively to a
definition of another type while the 32-bit builds keep the caller's spelling (their objects were built and proved
with it). Not for a call whose result the caller reads from a void definition (the type of an expression, not of a
declaration: such callers stay unbound, below).

**D70: the heap id as int32_t.** include/compat/fixedint.h gives int32_t / uint32_t (MSVC 7.1 has no <stdint.h>: its
`__int32`, which is `int`; clang's __INT32_TYPE__ / __UINT32_TYPE__). The heap switch 0x00266da0's remaining
`void *` / `hulk_intptr` / `hulk_uintptr` declarations and the locals that held its result (15 TUs: unk_232780,
ParamValueBool_2, CCharacterGolem.iso_000febc0, HulkShaderCallback, CAmbientsManager.iso_0007f310, Action, Branch,
Track, QueuedNodeAction, CSPHulkPropLoader, CWorldStreamManager, CCharacter, CSPListener, CExtraRenderingCallback,
HUDOverlay_2.GS) say `int32_t` (signed: the definition, DAT_00527f60 and every caller's `int`; no object changed, so
no unsigned spelling was needed); 0x00238190 (the heap id table) and Branch's 0x00266e00 likewise.

Also: 0x00364150 (an atexit handler) is `void`, as _atexit takes it and as 0x002580e0 returns.

**Landed** (three commits on 5b619bfe7, proved together): Wine control 86407 / proof 86472 seeded from it, both on
studio, play3 60000: GATE ok; whole-tree check with --relocs 86417-86432 (+ 86481 after the re-proofs' hashes);
re-proved at 3,000 compared inputs, MSVC + --wine: 0x002ea3c0, 0x002ec620, 0x002dc3e0; x64 gate ok (4 improved,
dropped from the baseline); native unbound on the control's and the proof's own snapshots 12490 / 12470 / 12481 ->
12407 / 12387 / 12398 (macOS / Linux / Android).

## integ2 (2026-11-16): the proof ledger landed, `defnan`, proof draws past 10,000, `selfnarrow`

**The proof ledger (D51).** `config/proof-ledger.jsonl` landed in 238edce66 with 8,611 lines and `@v` on 4,097 blocks.
Seeded at eb6ff7e53 by `tree_tu.py hash --proven` in 87 queue jobs (86482-86568) from 23,496 equiv.py reports harvested
from the queue's outputs (jobs >= 82000) and the agents' workspaces, offered only when their checker digest is that of
a committed tools/equiv.py (a47153bc5 .. a4a81138a) and they carry no switch (887 reports of private or unrecorded
checkers left out). hash --proven decided each: code hash and checker view current, >= 3,000 compared. The other
agents' ledger files (tri3, tri4, x64t13-16, gx5) needed no folding by hand: their lines came from reports in those
jobs, which the harvest offered to the tool like any other. `.gitattributes`: `merge=union` for the ledger.
Whole-tree verify on the result (86644): 22,704 matches, 4,735 equivalents' code hashes ok, 0 errors; proven msvc
4,362 / wine 4,249; **unproven msvc 373 / wine 486 (509 blocks)**: by the harvested reports at the current code and view,
165 block-modes fail, 409 compared fewer than 3,000, 279 had no run at that code and view (rerun at HEAD with the
committed D69 checker: build/integ2/rerun), 6 ran short of the --wine gate.
HEAD-side pass (959ece324): the short and unrun block-modes rerun at HEAD with 6662b5e3a's checker, then `hash
--proven` at 4a5522012: 384 more ledger lines, @v on 226 more blocks. About 470 block-modes (313 blocks) of 86644's list
are still unproven (build/integ2/unproven_after_s2.json); ~35 rerun jobs were still running then.

**`defnan` (D65, user option b).** See docs/equivalence.md "Preconditions". 9c82fb4cc (checker, pre.h, cases);
the four matrix blocks proven at 3,000 both modes and --x64 equivalent (86741-86748, 86941-86944; ~750 inputs of 3,000
planted the default NaN, every contract word trap-checked both ways), @msvc unchanged, hashed (86945). Wine proof:
control 86978 (studio, 238edce66) and proof 86981 (+ the two TUs, seed:86978): play3 to 60870 past frame 37080, where
notnan trapped; `ckpt_gate` GATE ok (only the known transients 5880, 5910, 34260). The TUs wait for the review.

**Proof draws past 10,000 (D69).** Stages sized by the previous stage's compare rate, cap 30,000. Later draws compare
far less often than the first 10,000 (one stage of drawn*needed/compared left 0x002ee9a0 at 2,973): 0x002ee9a0 and
0x00300080 now compare 3,000 (14,373 / 13,641 drawn); 0x002b07d0 2,506 at the cap; 0x002a2200 (631), 0x002155f0 (698)
and 0x0024a280 (430) compare almost nothing past 10,000: an input model, not more draws.

**`selfnarrow`.** A recursive call's char/bool/short parameters are compared at their declared width, as natnarrow
does for any callee our source declares (0x0030a9d0: MSVC pushes the incoming char slot whole). Changes the --wine
view of four recursive blocks with narrow parameters (0x0030a9d0, 0x00306190, 0x00093600, 0x001adeb0).

**tri4's checker list (not done but `selfnarrow`; findings for the next one).**
- *0x002b2040* (0-pop virtual with an early-pushed word): with tri4's parked fix (IsFrozen() without arguments,
  FUN_002899e0 with `int mode` last, read before the virtual call) --wine compares call #1's "argument 1": in native
  mode the k-th indirect call takes as many words as the original's k-th call had pending (`arity_by_call` /
  `nargs_by_call`), and the original pushed `mode` before `call [vt+0x4c]`. vstatic's feasible pops ({0}) say the callee
  pops nothing, but not that it reads nothing: a cdecl member with deferred cleanup looks the same. A precise model needs
  the possible targets: every slot-19 entry of the vtables of MultiController's descendants (RTTI) ends `ret` and reads no
  stack word above its return address -> the call takes 0 words. Not written. (The parked patch also needs
  FUN_002899e0's definition to take the 8th parameter, or the link breaks.)
- *0x00201e00 / 0x002e84e0* (stub write width through narrow locals): the out-parameter fill writes the first word whole
  (`put(v, ...)`), then up to ARRAY_WINDOW over free words. A trial (`narrowfill`: for a pointer our declaration types
  as char/short, fill the first word only up to the next byte of ours' data, like natfill) did not fix 0x00201e00
  (still `missing call #3 to 0x002f8e10` at input 4; the clobbered word is not the first word's tail), so it was
  dropped (build/integ2/narrowfill_attempt.py.txt). 0x002e84e0's `png_bytep buf` (3 bytes read, declared pointee 1)
  needs our frame's local sizes (clang debug info), not the declaration.
- *0x00265cd0 / 0x002ea010* (a frame address stored into memory): the stored word is the original's frame address
  (0x002ea010: its own argument slot 0x7eff0004 reused as a local) against ours'. A precise model: pair addresses that
  the same call received in the same argument position (`out_ptrs`), and compare a stored frame address as (paired
  local, offset) when both sides store an address inside a paired local; otherwise as now. 0x00265cd0's &f.reader
  is ecx of the reader calls before the store, so it is paired; 0x002ea010's `&extra` is not passed before it is
  stored (needs the pairing at the use instead). Not written.

**integ2, 2026-11-17 (after rev5's re-review).** 3e8df8a85: the last reruns into the ledger (75 lines). 960768c89 and
3b4cfd029: defnan of either sign with bad-NaN sampling (D85-D87, rev5's F1/F2), PROOF_DRAW_CAP 40,000 (D81),
proofsmall (D82, compared counts reported apart), memwrap (D78), argfill (D78), and D91 (no xbsymbols.txt binding;
rev5 rejected it as done, it stays pending the user's D101). ff8c2fd2a: the four matrix blocks with defnan, tri4's
0x002a2200 / 0x002155f0, and 0x002b07d0, 0x00277d60, 0x0027e920, 0x000c9720 proven (Wine control 87844 / proof 87845,
GATE ok). No 0x7fc00000 reaches the matrix blocks in play3 (diagnostic build 87710). Still open: 0x0024a280 (a tree
walk: small counts don't reach it, D100), 0x001fe380 (new crash64 under tri5's patch, D99), 0x000a4450 (stub return vs
sret: not small).

## tri5 (2026-11-16): tri4's last three blocks landed; twelve float blocks proven

Workspace build/tri5 (RESUME.md, scripts/, still_unproven.txt). Every proof: MSVC and `--wine` at 3,000 **compared**
inputs (D62), recorded with `tree_tu.py hash --proven` against config/proof-ledger.jsonl (integ2 landed it in 238edce66:
the hash jobs run on HEAD's ledger and the commit appends the lines they added).

**From tri4.** 0x002a8bb0 (LightAnimationController, `_ftol`'s low word; proofs 86219/86220) and 0x00356fa0 (Perlin, fz1
stored; proofs 85874/85875; its new crash64 accepted into the x64 baseline per D68: fuzzed permutation-table words
index past the 256-entry table, the game's data holds 0-255). 0x002d6790 (SpriteParticleRenderer) failed tri4's
`--wine` proof (86252) and tri5's first (86587): the original copies `cols[0]` and `cols[1]` into the vertex as words
(`mov`, or `fld`/`fst` in the emulated x87), keeping a fuzzed signalling NaN, where `hulk_freg u0/u1` quieted it
(cvtss2sd). Both are `float` now (loaded and stored, never computed); proofs 86586/86961.

**Source causes fixed (tri5).** All in the Wine build's code; the MSVC 7.1 objects are unchanged unless noted.

| cause | blocks |
| --- | --- |
| `fst`: a value stored rounded and then compared / used unrounded | 0x00318910 (`sq > 0`, under `#if defined(__clang__)`: MSVC 7.1 would spill the local), 0x0019e910 (`fuel`, `age`, `f98`), 0x00317700 (`d`, `d0`, `pB.z`), 0x0003dd70 (the callee's `len`) |
| values the listing keeps in st across stores (`hulk_freg` locals) | 0x0019e910 (hx, hy), 0x002d2c40 (dx, dy, ax, ay), 0x000c8850 (hx, ky, tx, ty, ux, uy, inv), 0x000d3170 (x * -0.5, y * 0.5, 0.5 * x of the HUD constants), 0x002a5a20 (t, x, falloff, s, dx..dz, du, dv, w2), 0x00317700 (s, ac, root, inv, p, q, r, px..pz, da, za, zb, c, sa, sb), 0x0003dd70 (a) |
| a float product rounded before a sum under SSE: `(hulk_freg)a * b` | 0x002d2c40, 0x000d3170, 0x00317700 (every product feeding a sum), 0x0019e910 (`dt * speed`) |
| `(float)atan2(..) + c` rounded twice | 0x000c8850 |
| `1.0f / (float)count`: the original divides by the exact count (`fild`) | 0x002d2c40 |
| a bool-returning virtual tested whole (`test al, al`): `char` | 0x002d2c40 |
| values the original stores and reloads that MSVC 7.1 kept in st (MSVC-only failure): `volatile float` | 0x00079990 (p, x1, x2) |
| a `mov` copy declared `hulk_freg` (quiets an sNaN) | 0x002d6790 |

**Gates.** tree_tu.py verify --relocs --x64 of the 11 TUs with the batch and its ledger lines shipped (87079): every changed
block's code hash ok in both modes and proven in both modes, every match MATCH with relocations ok, 0 errors (the job's
exit status counts 14 untouched blocks of these TUs that HEAD's ledger already lists as unproven, all in
build/integ2/unproven.json); x64 gate ok (known: 0x0003dd70 and 0x002a8bb0 layout, 0x00356fa0 crash64 as accepted;
0x000d3170 unsupported:no32). Wine proof on studio, play3 to 60000, private data TUs: control 86952 (238edce66), proof
87080 seeded from it: GATE ok, 0 of 2,008 common frames differ (prng too).

**Still unproven** (build/tri5/still_unproven.txt has the causes):
- checker (integ2): 0x000c9720 (a callee's out pointer is the function's own parameter slot: the stub fill writes word 0
  only, "never into the caller's argument slots", while clang's copy of the expanded struct gets every word);
  0x00277d60 and 0x0027e920 (`memfwd` misses an overlap that wraps around address 0: `memcpy(dst=0, src=0xffffffe6,
  n=0x66)`, the original's `rep movsd` reads what it wrote); 0x000a4450 (a stub's return: the original uses eax as a
  pointer only after a store and a jump to the shared copy tail, so its stub returns a scalar, 0x42, while ours, which
  dereferences eax right after the call, gets the sret pointer); 0x0011ce20 (this+0x28 differs with no hooked write;
  unresolved).
- frame layout / uninitialised frame words: 0x00318de0 0x000de9a0 0x00279630 0x0007bf80 0x00314f50 0x00203bb0 and tri4's
  list.
- NaN payloads (two NaN operands: x87 keeps the larger significand, SSE the first; D50): 0x001005c0 0x00229360.
- coverage under 75%: 0x002142d0 0x000fd0f0 0x001f9810; input model (fill_readback on half the inputs): 0x0015f6b0.
- 0x001fe380 (the inlined distance kept in st) is fixed in the working tree, its proof (timeouts over fuzzed list
  counts) still running.

## x64t17: pure3d::TextureBuilder and pure3d::d3dTexture as records, their game vftables by address (2026-11-16)

D76 (x64t16's stop) and the next stop it led to. Kit: build/x64t17/nat-b = a full mac compile of HEAD's clang-probe
snapshot on the queue (scripts/nmfull.sh: the whole native_mac dir comes back, 99 s on studio's warm cache) plus
x64t16's inc.sh / snaprep.py / augmap2.py; augmap3.py adds, for a declaration whose parameter types changed, the
address the Wine map gives the old spelling (same qualified name), so a local relink binds it before the proof's map
exists.

**pure3d::TextureBuilder (D76).** include/decls/texture_builder.h HulkTextureBuilder (0x34 bytes on the 32-bit builds:
the vftable, the texture, the palette, the locked level, the stride, the row pointer, rows, the mip level and the
creation parameters alpha depth / mips / pddi format / usage / bit depth). The image factories 0x002aea70, 0x002aedd0,
0x002aeec0, 0x002aef60 and 0x002af010 constructed five different local polymorphic stand-ins (natively each got
clang's own vftable: the PNG reader's slot 10 call ran past its end); they construct the record now with `init()`,
which stores the game's vftable 0x0042e154 by address, so the readers call the game's slots (the link's emitted game
vftable, bound to the tree's definitions). Every view in TextureBuilder.cpp is the record: slot 0 0x002ae2b0 and slot 2
0x002ae6c0 are members of record-derived structs (non-virtual: they are only reached through the game vftable), slot 4
0x002ae880 returns the row pointer as a pointer, slot 5 0x002ae890 the word after the lock, slot 10 0x002ae820 is gen's
member. gen/pure3d.h's TextureBuilder fields are typed as the record's (natively the same layout). Two native bugs the
views hid: slot 1 0x002ae5a0 added the stride (negative for a bottom-up lock) to the row pointer as an `unsigned int`
(natively 4 GB past the row), and slot 10 passed the mip level as a pointer from a field natively 8 bytes off.

**The texture's lock and pure3d::d3dTexture.** include/decls/pddi_texture.h: HulkPixelLock (what slot 13 returns,
0x54 bytes on the 32-bit builds, the bits pointer at +0x50 on both builds, as the SDL backend's bgfxTexture::LockInfo)
and HulkD3dTexture (0xf8 bytes: pddiObject's three words, the context, the wrapped resource, the D3D texture / volume
texture, D3DLOCKED_RECT / D3DLOCKED_BOX with pointer bits, the two level descriptions, the palette, the lock, and the
getters' words). Every view in d3dTexture.cpp is the record: the constructors 0x00326110 / 0x00326b40 were local
classes deriving from stand-ins whose constructors had no definition natively (`??0d3dBase@...`: the start-up's next
stop); they are record members named by their addresses (they return this), call pddiObject's constructor by its
address name (FUN_0031bac0) and store the game's vftable 0x004333ac by address. Create 0x00326330 / 0x003265f0 call
slot 18 through a slots-only view; lock 0x00326900 / unlock 0x00326a10 / the palette slots 0x003268a0 / 0x003268d0 /
the stage bind 0x00326b00 / the release 0x00326290 / 0x00326300 / the getters read pointer fields (the palette and the
D3D handles were read through 32-bit words). gen's d3dTexture fields follow the record (an anonymous struct keeps the
lock pointer-aligned natively; its 32-bit size is 248, as every allocation: config/gen-sizes.json). pddiBaseContext's
level-description fillers 0x0031c570 / 0x0031c600 write the lock record (the bits a pointer, from a D3DLOCKED_RECT /
BOX with pointer bits); 0x0031e1f0 / 0x0031e210 take the texture as hulk_intptr. The seven allocations of a texture
(d3dDevice slot 9, d3dExtFramebufferEffects 0x003226d0 / 0x00322990 / 0x00323be0, d3dRefractVertexShader 0x0032f2e0,
d3dToon2VertexShader 0x00330350 / 0x003303e0, d3dToonVertexShader 0x00330de0) say sizeof(HulkD3dTexture);
0x003226d0 / 0x00322990 construct it through 0x00326110 (their local class's constructor and operator new had no
definition natively).

**Where macOS start-up stops now**: d3dTexture's Create 0x00326330 calls 0x003821c0, the function the game's sources
call Get2DSurfaceDesc (XDK D3DTexture_GetLevelDesc; native_bind.NAME_RULE_EXCEPT keeps the name off row 0x0038abf0):
the XDK shim has no row at that address (missing at run time). Next: a shim row for 0x003821c0 (and with it the
D3D shim's textures: D3DDevice_CreateTexture2 returns 0 natively, so every texture's level is empty).

**Landed** (two commits, proved together): Wine control 87246 / proof 87382 seeded from it (studio, play3 60000):
GATE ok; whole-tree check --relocs 87358-87373; 17 blocks re-proved at 3,000 MSVC + --wine; x64 gate ok (0x003268d0
improved, dropped from the baseline); native unbound 12407 / 12387 / 12398 -> 12395 / 12375 / 12386 (macOS / Linux /
Android). A checker finding on the way: 0x00320d30's checker view depends on the host (its D3D callees bind `xdk` on
the laptop and `paired` on mac2), so its `@v` reads "changed" on one host and ok on another with the same code.

## x64t18: the D3D shim's textures, pure3d::ImageBuilder as a record, start-up into the sprite loader (2026-11-17)

D89 (x64t17's stop) and D90, then the start-up's next stops. Kit as x64t17's (build/x64t18/scripts: a full mac
compile of HEAD's clang-probe snapshot on the queue, local incremental compile + link + headless run, lldb for a
backtrace in the loader fiber).

**XDK shim: real textures (D89).** src/platform/sdl/xdk/graphics_d3d8.cpp makes the D3D objects the game's pddi D3D
layer asks for, in host memory, written from Direct3D 8's public interface and the game's call sites (never the
library's code): D3DDevice_CreateTexture2 makes a 2D, volume or cube texture with its levels (0: the full chain), the
level sizes from the game's own format tables (FUN_0031c180's bits a pixel, the DXT codes of FUN_00325fd0 /
FUN_0031c290); D3DTexture_GetLevelDesc (new row 0x003821c0) and the volume textures' description (row 0x0038acb0, as
0x003265f0 / 0x00326900 call it) fill D3DSURFACE_DESC / D3DVOLUME_DESC; D3DTexture_LockRect / D3DVolumeTexture_LockBox
/ D3DSurface_LockRect return the level's pitch and bits (D3DLOCKED_RECT / BOX with the pointer at its natural
alignment, as include/decls/pddi_texture.h lays them out); D3DTexture_GetSurfaceLevel2, D3DSurface_GetDesc,
D3DResource_AddRef / Release (counts; a surface holds its texture), D3DDevice_CreatePalette2 / D3DPalette_Lock2. The
device keeps a back buffer and a depth buffer the size and formats of the game's present parameters
(Direct3D_CreateDevice / Reset), so GetRenderTarget2 / GetBackBuffer2 / GetDepthStencilSurface2 / SetRenderTarget
return real surfaces: d3dDisplay 0x0031ae70 sizes the display from the render target's description, which the stand-in
left uninitialised. Every level is linear; XGSwizzleRect / XGSwizzleBox (graphics_xgraphics.cpp) copy. Each texture
carries a dirty mask set by its locks, for a renderer: nothing draws yet (the native image has no graphics device; the
Wine build replaces pure3d's d3d layer with the pddi/bgfx backend and never calls these). tests/native_host/
d3d_texture_test.cpp checks them (ASan + UBSan). hulk_sdl.lib does not contain src/platform/sdl/xdk (platform_libs.py:
audio, input, replay): the Wine build compiles the shim from its workspace, so no generated input went stale.

The game calls 0x003821c0 by its own name, Get2DSurfaceDesc, which is also the name of the row at 0x0038abf0
(NAME_RULE_EXCEPT). tools/native_bind.py GAME_NAME_ROWS binds such a game name to the row at the address the Wine
build's map gives it (`Get2DSurfaceDesc` -> 0x003821c0); xdk_bind_test.py tests it (`map_check` against the Wine map
binds it there; the test's link currently fails on snapshot.cpp's hulk_host_memcmp / hulk_io_post_count /
hulk_native_frame_no, as shim_test.py's does, before this change).

**pure3d::ImageBuilder (D90).** include/decls/image_builder.h HulkImageBuilder (0x1c bytes on the 32-bit builds: the
vftable, the image, the palette, the row pointer, rows, the stride, the bit depth asked for), as x64t17's
HulkTextureBuilder: the image factory's modes 0 and 2 (0x002aea70) and the registry's loaders 0x002aecb0 and 0x002aed60
construct it with the game's vftable 0x0042e184 by address (0x002aed60 stores it last, as the original); slot 0
0x002adf20 and slot 1 0x002ae020 are members of record-derived structs (`Q`, pinned), slot 2 0x002ae060 (gen's member)
reads through the record. The image's words are gen's Image8 / Image32 fields (f_10 width, f_18 bits, f_20 format,
f_24 pixels, f_28 flag: the same offsets in both). Native bugs the views hid: slot 1 read the width 4 bytes short and
added the stride as an unsigned word (4 GB past the row for a bottom-up image), slot 2 read the width and bits 4 bytes
short.

**The image registry's words.** loaders.h HulkImageRegistry (0x002af2d0's) has the bit depth at +0x8c and the texture
parameters at +0x94 .. +0xa0 behind 32 handler pointers; seven views reached them through a 0x8c / 0x94-byte pad,
which natively is inside the pointers (the factories 0x002aedd0 / 0x002aeec0 created textures with halves of handler
pointers as their mip count and format; 0x002ae950 wrote the DXT parameters over the handlers). They derive from the
record now: Owner_2aecb0, Owner_2aedd0, ImageRegistry_2aeec0, SpriteLoader's SpriteData_2be1b0, and 0x002ae950 /
0x002aed60 as TU-local `Registry_2ae950` / `Registry_2aed60` (owners:: views sized the x64 checker's `this` by the pad:
two new layout classes; on the record they pass).

**Past the textures, crash by crash:**
- d3dTexture's Create 0x00326330 and lock 0x00326900 declared FUN_0031c570 / FUN_0031c600 with `int` for the
  surface pointer and the flipped flag (the definition: a pointer and `char`): HULK_TYPE64 (D71) gives the natively
  bound spelling.
- pure3d::DrawablePrimitive's constructor 0x002a5060 (match) derived from a local stand-in whose constructor had no
  definition natively: a record whose base constructor is pure3d::Entity's by its address name (FUN_0027b070).
- SpriteLoader's sprite chunk 0x002bed90 placement-constructed the shader caster
  (content::LoadInventory::DynamicCaster<pure3d::Shader>) in a 4-byte word of its frame: natively the 8-byte vftable
  overwrote the image array's pointer, and the local stand-in's vftable slot had no definition. It constructs gen's
  class (the game's vftable 0x003f3e88; Shader.cpp defines the slot) in a word that is pointer-sized natively.
- Views of pure3d::Entity-derived objects with a pad where Entity's words are (natively 0x14 bytes, not 0x10):
  pure3d::Texture's pddi texture and pure3d::Shader's pddi shader (`int words[3]` after the vftable: +0x18 natively),
  Image8 / Image32's words in 0x002beb20, the texture's name in 0x002be1b0 / 0x002aedd0 (+0xc natively). 0x002aecb0's
  Result view keeps its pad (D93).

**Where macOS start-up stops now**: in the copyright p3d's sprite: pure3d::Sprite's own functions in SpriteLoader.cpp
(QuadBatch 0x002bdaf0 crashes; Frame9 0x002bd790, Mosaic 0x002bd570, Loader_2be720 0x002be720, the draw 0x002bdd40 and
the constructors) each read the sprite through another 32-bit pad view (`char pad0[0x40]; int count; ...`), several
allocate its pointer arrays as `count * 4`. Next: a pure3d::Sprite record (0xa8 bytes on the 32-bit builds) for the TU's
sprite views (D94).

**Landed** (two commits, proved together):
Wine control 87387 (HEAD 192a6524e) / proof 87421 seeded from it, both on studio, play3 to 60510 / 60630:
`ckpt_gate.py` GATE ok (only the known transients diverge on both); whole-tree check --relocs 87397-87412 with the
edits shipped (only the three re-proved blocks flagged, before their hashes) and the five changed TUs again with the
ledger lines shipped (87420: 86 blocks clean); re-proved at 3,000 compared inputs, MSVC + `--wine`: 0x002aea70,
0x002adf20, 0x002bed90 (`--x64`: int / unsupported / call, not gating); x64 gate ok on the changed TUs (no new entry,
nothing accepted); native unbound on the control's and the proof's own snapshots 12395 / 12375 / 12386 -> 12382 /
12362 / 12373 (macOS / Linux / Android).

## x64t19: pure3d::Sprite and the drawable container on records, the content loader's rings and request state, the native host tests (2026-11-17)

D94 (x64t18's stop), D96, then the start-up's next stops. Kit as x64t18's (build/x64t19/scripts: a full mac compile
of HEAD's clang-probe snapshot on the queue, then local incremental compile + link + headless run; lldb for a
backtrace, attached for a hang).

**pure3d::Sprite (D94).** include/decls/sprite.h HulkSprite (0xa8 bytes on the 32-bit builds, HULK_SIZE32): Entity's
words, DrawablePrimitive's, then the tile count, the quads (HulkSpriteQuad: four 0x18-byte corners), the textures, the
shader, the colour, the image's height / width, the border, the scale, the largest / smallest tile, the bounding box
and sphere, the no-border flag. gen/pure3d.h's Sprite has the same words natively; its size there (0xa4) is its last
field's end. Every SpriteLoader.cpp view of the sprite is the record: the tile layout 0x002bd570, the tile copy
0x002bd790, the quad 0x002bdaf0 (start-up's crash), the colour 0x002bdd00 (was gen owners::Thing_2bdd00, pinned to a
TU-local struct), the loader 0x002be720, the destructor body 0x002bd430, slot 7 0x002bdce0 (returns the shader
pointer-sized), slots 8 / 9 / 11 read the shader's and the box's words through gen / the record. The constructors
0x002be440 / 0x002beb20 derived from local polymorphic stand-ins (natively clang's vftable, whose slots had no
definition): non-polymorphic now, DrawablePrimitive's constructor by its address name, the game's vftable 0x0042e8d8
by address. The pointer arrays are allocated by sizeof (`count * 4` was half natively), the quads by
sizeof(HulkSpriteQuad), the sprite (0x002bed90 twice, 0x002aea70) by sizeof(HulkSprite). Also in the TU: the image
views of 0x002be720 (Image8 / Image32: their pixels pointer before the flags, the images allocated by the views' sizes,
0x30 / 0x438 on the 32-bit builds), the draw 0x002bdd40's texture / shader / primitive-stream views (Entity's words;
the stream's pointers from +0x10 natively), the image chunk 0x002bdfc0's result (an Image8 / Image32: the name and
the flag at their native offsets; the mixed `Sprite` view also served the loader's destructor 0x002beac0, now on
HulkSpriteLoader), the loader's destructor 0x002bed30 on HulkSpriteLoader.

**pure3d::DrawableContainer and SpriteObject.** include/decls/drawable_container.h: HulkDrawableGroup (a drawable and
its children's vector, 0x10 bytes on the 32-bit builds, 0x20 natively), HulkDrawableHierarchy (0x3c: Entity's words,
a reference-counted pointer, the bounding box and sphere), HulkDrawableContainer (0x50: a word, 0.5, the owner, the
groups) and HulkSpriteObject (0x58, every allocation). DrawableContainer.cpp's views (but the group array's allocation 0x002a4cb0, below) count groups and children by
element (byte counts `>> 4` / `>> 2` and `* 16` allocations were the 32-bit sizes), the group pointers are pointers
(an int drawable, an int* children vector), and the callees with no native definition are called by their address
names (Base / Second / Alloc / Init / Destroy / ReleaseBlock / Free / Copy). The constructor 0x002a4e10 and
the copy 0x002a4e40 are on the record (the copy non-polymorphic, the game's vftable 0x0042d90c by address);
DrawableHierarchy's constructor 0x002a3480 (unk_2a30a0.cpp) calls Entity's by its address name and stores the
game's vftable 0x0042d82c (its local `Drawable()` had no native definition). SpriteLoader's SpriteObject
constructors (0x002bdee0, and the inline one in 0x002bed90) are the record with the game's vftable 0x0042e914; the
sprite chunk calls setSprite through a slots-only view of the game's vftable. gen's SpriteObject slots 21 / 22 pass
the sprite as hulk_intptr (an int truncated it natively); 0x002bdf80 calls the group setter as defined (int, pointer).
A finding left as is: the container's bounds 0x002a4570 read a group drawable's box at +0x14 (32-bit); natively
DrawablePrimitive's box is at +0x18 (after an int) and DrawableHierarchy's at +0x20 (after a pointer) (D103).

**The content loader.** The registry's request ring (decls/loaders.h HulkLoadEntry) carries a task to notify as its
value (0x00265190 queues one, 0x002655b0 calls it): the value and the finished ring are pointer-sized now. The yield
0x00264d20, the work test 0x00264c70 (gen owners:: pad views, moved to a TU-local record class, pinned), the ring push
0x00264e10, the notify queue 0x00265190 and the task queue 0x002655b0 read the registry through the record (their pads
put the ring 4 to 0x20 bytes off natively: the copyright p3d's load crashed in 0x002655b0, then hung: the yield never
saw the queued request). The request's state setter 0x00266950 (unk_266950.cpp) wrote the state 4 bytes short
natively (records.h ContentLoadRequest: it is at +0x18), so a waited-for load never finished. LoadInventory's insert
0x00266510 takes the key halves as words (gen/content.h's slot 4 declared them `void*`: the x64 gate read the
truncation as `ptrtrunc`; pinned) and calls the table's 0x00231590 by its address name; its lookup's probe frame (and 0x0029f4d0's) is
the probe's words (a 0x18-byte pad was 8 bytes short natively: the probe overwrote the caller's matcher). The
table iterator 0x002314c0 reads pointer slots, and 0x00231640 declares it as defined (unk_2310a0.cpp).

**Native host tests (D96).** shim_test.py / xdk_bind_test.py linked the shim's xdk/snapshot.cpp, whose
hulk_host_memcmp, hulk_io_post_count and hulk_native_frame_no had no native provider (the native image linked them as
null stubs). host_crt_posix.cpp defines hulk_host_memcmp (host_crt.h declares it); shim_posix.cpp, the native side of
replay_hooks.cpp's syncio interface, defines the frame number and the drive-post count (0: the native builds have no
drive-post hook yet); replay_native.cpp's GameClock::Update hook advances the frame number, as replay_hooks.cpp does.
shim_test mac (run), linux-x64 / android-arm64 (built and linked) and xdk_bind_test mac pass. xdk_bind_test --map
with the Wine map still reports the XInitDevices thunk (`thunk_FUN_003eac33`: the rule binds the row 0x003eac33 by the
address in the name, the Wine map the game's jmp thunk 0x003eba7c to it: both reach the same function; D102).

**Where macOS start-up stops now** (this commit): DrawableContainer's group array 0x002a4cb0 calls the allocator by a
name with no native definition (`alloc`): `missing alloc` while the copyright p3d's SpriteObject is built. The fix
(the allocator by its C name, the groups by sizeof(HulkDrawableGroup)) MATCHes and runs natively, but the x64 gate
reads it as a new `layout` difference (a 64-bit write past the end of the array the checker allocated; the original's
version is `hang64` there): not landed, it waits for D105 (build/x64t19/pending/DrawableContainer-full.patch).
With it (local run), start-up passes the copyright load's wait; the copyright's lookup 0x001bc0c0 then calls the
inventory through a local DynamicCaster stand-in (clang's vftable natively, 8 bytes in a 4-byte frame word): fixed
locally with the game's vftable 0x003f6330 by address, but the block has never been proven with `--wine` (it fails
there on float rounding with HEAD's code too), so it is not landed either (D106, pending/1bc0c0-caster.patch). Past
both, the next stop is the content tables' cursor: 0x002314c0 crashes because the cursor 0x002314a0 stores the table
pointer in an unsigned word, and the ~10 TUs that iterate the tables (LoadInventory, LoadStream, fight Context,
ParamValueInventoryEntity, EffectAction, CSoundRealTimeManager, ...) declare the cursor as an 8-byte pad and its
initialiser with an unsigned parameter (D104).

**Landed** (two commits, proved together): Wine control 88710 (studio, b52b8c7bc) / proof 88721 seeded from it
(studio; its workspace HEAD 58df141e2, which differs from b52b8c7bc in tools, tests and four pin lines only), play3 to
60570 / 60810: `ckpt_gate.py` GATE ok (only the known transients 5880 / 5910 / 34260 diverge, on both). Re-proved at
3,000 compared inputs, MSVC + `--wine` (hash --proven, 22 ledger lines): 0x00264590, 0x00265190, 0x00265390,
0x002655b0, 0x002a41e0, 0x002a4e40, 0x002bdfc0, 0x002be440, 0x002be720, 0x002beb20, 0x002bed90 (`--x64`: equivalent,
or call / float / int / view_trusted, not gating; 0x00264590's `layout` is in the baseline). Whole-tree check --relocs
with the edits shipped (16 jobs, 88567-88582): only those blocks flagged before their hashes; my nine TUs again with
the ledger lines shipped (88711-88713): every block proven but seven unchanged ones that HEAD has unrecorded too
(0x002a4440, 0x002a4570, 0x00264050, 0x00265280, 0x002310a0, 0x00231590, 0x00231690). x64 gate ok, nothing accepted;
0x002a4060, 0x002a44b0, 0x002a4890 and 0x002be3d0 improved (layout -> equivalent) and left the baseline.
`gen_headers.py --probe` ok. Native unbound on the control's and the proof's own snapshots 12382 / 12362 / 12373 ->
12355 / 12335 / 12346 (macOS / Linux / Android). Native host tests: shim_test mac / linux-x64 / android-arm64,
xdk_bind_test mac.

## x64t20: the content tables' cursor (D106), DrawablePrimitive's word (D105), the copyright's release (2026-11-18)

Kit as x64t19's (build/x64t20/scripts; a full mac compile of a clang-probe snapshot on the queue, then local
incremental compile + link + headless run). For a local run after a symbol change, refresh the snapshot's
report.json (scripts/snaprep.py: TreeDefs binds vftable slots and callers by the address -> 32-bit symbol table there)
and add the new address names to a private copy of the binding map (scripts/augmap2.py).

**The table cursor (D106).** include/decls/table_cursor.h HulkTableCursor {table, index} (8 bytes on the 32-bit
builds, 0x10 natively), included only by the TUs that walk fight's hash table. 0x002314a0 (the initialiser, now
`A_2314a0(void* table)`, pin `??0A_2314a0@fn_f6bca062@@QAE@PAX@Z`), 0x002314c0, 0x00231640 and 0x00231530 on it
(unk_2310a0.cpp). Every caller's cursor derives from it and passes the table as a pointer: LoadInventory 0x00266220
(8-aligned as the original's frame) / 0x00266440, LoadStream 0x00264ff0 / 0x002650e0, fight::Context 0x002366e0 /
0x00236720, ParamValueInventoryEntity 0x00235650 / 0x002356f0 / 0x00235760 (DAT_004e5bb8 is a content::LoadInventory:
its views are decls/load_inventory.h's record; 0x00235650's items are hulk_intptr and its cursor is initialised by
0x002314a0's address name, not a constructor with no definition), unk_28fbc0 0x0028fd70, CSoundRealTimeManager
0x001eab10 and EffectAction 0x001aa150 / 0x001aa2a0 (their inventories' pool, `unsigned f0c` behind a 0xc pad, is
HulkLoadInventory's pointer).

**DrawablePrimitive's word (D105).** decls/drawable_container.h HulkDrawablePrimitive: Entity's words, the word
(hulk_intptr: pointer-sized natively), the box, the sphere, a last word; the constructor 0x002a5060 is on it. The
box is at +0x20 natively for primitives and hierarchies, so the container's bounds 0x002a4570 read a group drawable
through one view (Entity's words and the hulk_intptr word). Followers: decls/sprite.h HulkSprite's word, gen/pure3d.h's
f_10 of the seven DrawablePrimitive descendants (TextString's pad split), decls/particle_emitter.h's f10 and HULK_SPE
(every word from 0x14 on 8 bytes later natively; SpriteParticleEmitter 0x240 -> 0x248 bytes), and 0x002d4610's view
(a `transform` field instead of `(char*)this + HULK_SPE(0x40)` inside a pad, which the x64 gate read as `layout`).

**The copyright's release.** With D106, the copyright request's release walks its inventory (0x00266440) and
releases each object; the stops behind it, fixed: DrawableContainer's destructor 0x002a4ff0 (on the record, the
game's vftable 0x0042d90c by address, the group destructor 0x002a4890, the free and DrawableHierarchy's destructor
0x002a35f0 by address names; pin `QAE`), DrawableHierarchy's destructor views 0x002a35f0 / 0x002a3620 (the
reference-counted pointer at +0x18 natively), pure3d::Sprite's scalar deleting destructor 0x002be420 and
d3dTexture's 0x00326c40 (explicit functions: gen's `~X() {}` defines no native function for the slot:
`hulk_x_<addr>`), d3dSimpleShader's 0x0032aa30 (its object at gen's f_80, +0x88 natively, not a pad's +0x80; the base
body 0x00327930 by its address name), d3dTexture's destructor body 0x00326290 (the XDK's D3DResource_Release and
0x0031bae0 as defined), the frees in SpriteLoader.cpp (`Free`, `SweepTrack_DeleteThis` -> thunk_FUN_00267090).

**Where macOS start-up stops now** (this commit, with D107's held alloc patch applied locally; D108 landed in
07bea3579): the copyright request is released and its sprite, shader and texture destroyed; then fight's hash table's
destructor 0x00231050 (unk_230800.cpp, gen owners::C_231050) frees its slots and entries through `thunk(int)` (the
engine headers' unaddressed `thunk`, no native definition; gen's view also keeps the two pointers as ints at
+0x18 / +0x1c, where natively the entries are at +0x20). Behind it (HULK_NATIVE_MISSING=continue survey):
CPhysicalController's constructor (fn_000b23c0) calls the allocator 0x0008d750 by a C++ spelling `FUN_0008d750(int,
int)` that does not bind to its extern "C" definition, then crashes on the null result.

**Landed** (one commit): Wine control 89071 (studio, HEAD 07bea3579) / proof 89103 seeded from it (studio), play3 to
60630 / 60720: `ckpt_gate.py` GATE ok (only the known transients 5880 / 5910 / 34260 diverge, on both; prng 0 of
2022). Re-proved at 3,000 compared inputs, MSVC + `--wine` (hash --proven, 8 ledger lines): 0x001eab10, 0x001aa150,
0x001aa2a0 (views changed) and 0x002a4570 (unrecorded before; its view changed) (`--x64`: int / untyped, not gating).
Every other changed block MATCHes with relocations ok. Whole-tree check --relocs with the edits shipped (16 jobs):
nothing flagged; my TUs again with the ledger lines shipped: every changed block proven (ten unchanged blocks are
unrecorded at HEAD too). x64 gate ok on the 1,697 TUs that reach the changed headers (122 changed blocks; nothing new,
nothing accepted). `gen_headers.py --probe` ok. Native unbound on the control's and the proof's own snapshots 12354 /
12334 / 12345 -> 12339 / 12319 / 12330 (macOS / Linux / Android).


## x64t21: the game's operator delete by its name (D115 design B), the scalar deleting destructors as functions (D114) (2026-11-18)

**The free calls (D115).** Design: build/x64t21/d115-design.md (three designs against the user's two concerns, binding
by address and one shared header; B chosen). The calls are written as the original makes them: `operator delete(p)`
where it calls 0x0008d330 (or 0x00263f30, content::LoadObject's `jmp` to it), `operator delete[](p)` for 0x0008d340.
The two forwarders are tree source now, `matches` blocks in src/game/unknown/unk_08ceb0.cpp (`??3@YAXPAX@Z`,
`??_V@YAXPAX@Z`: the 5-byte `jmp` to 0x00267090) for every build, replacing MemoryAllocatorMalloc.cpp's HULK_PTR64
copies: no header declares anything (MSVC 7.1 predeclares the scalar form; a TU that calls the array form declares it
at global scope), and nothing binds by an address. Converted:
- by hand: fight's hash table destructor 0x00231050 (gen owners::C_231050's two words are `void*`: natively +0x18 /
  +0x20, the table's slots and entries), and the integer-typed frees whose view could take a pointer without moving
  any field: the conditions' `d` (0x0023d860, 0x0023d950, 0x001a1330, 0x0011c270, 0x00166210, 0x0010e8e0's m10),
  pddiStack's storage 0x0031e330, the begin/end arrays of 0x00299ba0 / 0x002b13c0 / 0x002e6210 (now calling their
  element releases 0x00299ac0 / 0x002b1390 / 0x002e61c0 by their defined names), the inline array frees of
  ExpressionGroupLoader.cpp and VertexAnimObject.cpp;
- by generator (scripts/gen_sites.py on a snapshot, keyed on each call's original target from the MSVC object's
  relocations, re-checked in the same job): every call through a name that carries no address and takes a pointer,
  C++ (`thunk`, `SweepTrack_DeleteThis`, `Free`, `release`, `FreeMem`, ...) and extern "C" (`opdel`,
  `operator_delete`, `Free`, `ai_free`, ...).
Deferred (build/x64t21/deferred.txt): the ~1,500 calls through names that carry an address (they bind natively
today), every free call in an equivalent block (141 blocks: the code hash keys a callee without an address by its
name, so each would need a re-proof), and eleven integer-typed frees in views whose field offsets would move
natively (fight tracks' `mArg` / `value` behind a pad; 0x00170dc0, 0x00170460, 0x00181640, 0x0010c8b0, 0x0008f140,
0x001b7590, 0x0022ec20, 0x0029c640, 0x0031a800, 0x000e8a10, 0x000e8980): they need the objects' records.

**The scalar deleting destructors (D114).** scripts/gen_gdtor.py rewrites a `??_G` block written as an empty user
destructor (`ns::X::~X() {}`) into x64t20's explicit form: namespace fn_<addr>, `void* X_<addr>::vfunc_N(unsigned int
flags)` (the `??_G` signature, as other views call the slot), the destructor's body by its address name, then
`if (flags & 1) operator delete(this)`, `return this`. The empty destructor `X::~X() {}` stays in the TU, unpinned,
because other objects' code references it. A block is rewritten when the original is the 30-byte shape and every
block pinning the same `??_G` symbol is rewritable. 546 blocks in 155 TUs (497 freeing through 0x0008d330, 49
through 0x00263f30); skipped: 245 whose block also instantiates the template natively (ren2: clang already emits
the `??_G`), 144 sharing a pin with such a block, 16 isolated TUs' other shapes, 1 in DrawableContainer.cpp
(integ2's file). 126 TUs lose `// cl-flags: /GX` (304 -> 178 /GX TUs; user-written `??_G` blocks 954 -> 407;
tech-debt.md); DefaultFrameControllerHandler.cpp and SeqEventSilence.cpp keep it (an equivalent block's code changes
under /GX-). HULK_REFCOUNT_INLINE_DTOR is untouched: the rewritten blocks call the destructor's body by address, so
its inline-ness doesn't reach them.

## census1: how many crash stops lie between macOS start-up and the front end (survey, 2026-11-18, D121)

Survey only (private patches, nothing landed): HEAD 79ae3e301 + x64t19's held 0x002a4cb0 fix, run with
HULK_NATIVE_MISSING=continue and fixed privately stop by stop. 17 fatal stops and 2 clusters (B1 the U: save-drive
mount in core::Drive, B2 the audio om::Type registry's `init` slots, both skipped) from the fight hash table's
destructor 0x00231050 to CSoundResourceManager's initialisation 0x001ea8b0, all inside the game's main
initialisation 0x00088020, before the FE manager is constructed. Causes: C helpers declared with C++ spellings,
signatures that differ from the definition (pointer / int, int / char, i32 / i64, argument count, member vs free),
32-bit literal allocation sizes, 32-bit pad views (gen owners stubs, TU views of om::Type), pointers through int
returns / function-pointer tables / 4-byte struct fields, the script Method/Closure family, local polymorphic stand-ins.
Only B1's blocks are in the x64 baseline: the gate does not see cross-TU view / size / declaration disagreements.
A private coverage build (`-fsanitize-coverage=func,trace-pc`) shows 1,496 native functions run at B1, 197 of the 1,184
tr1 census blocks that run before the first gameplay frame. Estimate: ~150 more fatal stops to the front end (range
75-350); with a callee-declaration generator, a script-binding-family batch and the two cluster batches, ~60-80 hand
stops. Details, patches and scripts: build/census1/census.md (local, not committed).

## sweep-allocsize (2026-11-18)

Group "32-bit-literal allocation sizes and byte-count arithmetic" of the start-up crash census: allocation sizes written as
the 32-bit literal (`FUN_0008d690(0x24)`, `FUN_00263ec0(n*0x40+4)`, `0xa0` for 20 entries of a count and a pointer)
are too small natively wherever the object holds pointers. The sweep writes each size as `sizeof` of the record the code
constructs: gen's class where gen has it, a block-local `AllocWords_<addr>` (gen's record plus the allocation's last word
the constructor does not write) where gen is 4 short, and element records for arrays with a count word. Two fixers
(fix1 and fix2), one landing pass. About 375 blocks changed (matches stay MATCH with relocations ok; equivalent blocks
kept their code hashes, or were re-proven: 0x0030e0a0, 0x000b1c90 and 0x000b23c0). About 230 sites are left over (their
own allocator views, sizes that are not one record, or records still unknown).

- gen: 15 classes in gen/global.h and gen/hulkfight.h got their full 32-bit sizes (config/gen-sizes.json),
  CPhysicalController's 0x430 pad is spelled out, decls/managers.h holds the managers 0x00088670 allocates, and
  decls/shader.h is new (HulkShader).
- The landing pass found three sites that did not compile natively. Natively `size_t` matches neither
  `FUN_0008d690(unsigned int)` nor `FUN_0008d690(int)`, so where a TU declares both, `FUN_0008d690(sizeof(X))` is
  ambiguous (0x000605b0, 0x00156e30, 0x00188910). They are now written `(unsigned int)sizeof(...)`, which is the overload
  MSVC picks. verify --x64 does not catch this kind of error. Before landing, both patches went through a
  clang -fsyntax-only pass with the native front-end flags, for aarch64 and x86_64 (332 TUs, clean).
- Three "fixes" were no-ops natively. 0x001ff580's encounter groups are now gen's CEncounterGenerator (0xc70, natively
  0xc78). Its 64-byte trigger-volume element is still unidentified: the element's constructor is CLocator's, which
  is 0x24 B. 0x001aaa10 now uses gen's Event_StringCondition. 0x000afbf0's 48-byte haptic element holds a refcounted
  pointer at +0x2c (0x000afd00 releases it), so it is left unresolved.
- Proof: control 90511 (HEAD 21a1c9a02) / proof 90678 (seed:90511), both on studio and replaying play3 to 60000: GATE ok.
  The whole-tree verify --relocs --x64 (90510) had 0 errors and the gen probe was ok. Every changed block is MATCH with
  relocations ok, or proven. It exits 1 only because of blocks that are unproven tree-wide, none of which this change
  touched. The x64 gate re-run with HEAD 56cdc3090's x64_gate.py (90679, 388 blocks, no cache) was ok. Native mac:
  2520/2520 tree TUs compile, and the unbound count went from 12262 (control) to 12260 (proof).

## decl1 (2026-11-18): callers' declarations as the callee's definition

Generator: build/decl1/scripts/gen_decl.py (on a `git archive HEAD` snapshot; callee = the original's call target from
relmap.py, never the spelling). Pass 1 rewrites a caller's C++ (or other C) spelling of an extern "C" definition into
one canonical `extern "C"` declaration per TU and callee (same name, calling convention, parameter and result types:
the caller's own spelling where it is the same native class, else the definition's, `hulk_intptr` for an int the
definition passes as a pointer, `void*` for a pointer type the caller can't name), and renames the TU's uses.
Skipped and listed: definitions in the same TU (MSVC would inline), names an equivalent block references (re-proof),
members, operators, declarations in headers, TUs with other agents' uncommitted edits.

- Batch 1: 79 TUs, 95 callees (59 renamed to the definition's name). 29 more TUs were generated but other agents
  were editing them (src/engine/audio/, the script binding family) and are left for a later batch. Every matches block MATCH with relocations ok,
  equivalent blocks unchanged (code and view hashes). Three literal `0x14` allocations the binding exposed to the x64
  gate are now `sizeof` of their record.
- Native mac (control snapshot + the control's binding map): unbound 12260 -> 12244, no new names; "bound by the
  address in the name" 26629 -> 26576 (those references now name the definition exactly).

## script1: the script binding family on records (2026-11-18)

Start-up census group "script binding family": Function (vftable 0x004223a0) and the Method<N> / Closure<N> templates
that bind C++ to Lua. Function's constructor 0x001d0480 is called from 636 XBE sites in 397 tree blocks (49 TUs). The
tree wrote these objects as source-local polymorphic stand-ins (`MethodBase_xxx { virtual void m0(); }`, `CtorV_001d0480`,
placement-new of stand-in classes to store vftables), so natively they got clang's own vftables, whose slots name
members nothing defines, and the managers' constructors called `HeapObj::operator new`, which had no definition
(census S7).

- **include/game/script_bind.h** (namespace hulk_script; only the binding TUs include it): records, no virtuals.
  `FUN_001d0480` is an empty struct whose constructor is Function's 0x001d0480. `ScriptFunction` is that base plus the
  vftable word and ScriptFunctionFields, and its operator new is the game heap's 0x0008d690 (inline, throw(), as a class
  member: no global definition, D131). `ScriptMethod0..4<C, R, A...>` and `ScriptClosure<M, C>` take the instantiation's
  game vftables by address, store the member-function pointer and the type codes (`ScriptType<T>::tag()`, the
  type_info records 0x001d04d0 classifies), and for a Closure the object. `ScriptVftable` is the vftable word alone, for
  views that derive from ScriptFunctionFields. Natively the vftables are the ones native_mac emits from the XBE, whose
  slots are the tree's own definitions (the scalar deleting destructor, Function::vfunc_1, the instantiation's invoke).
- MSVC 7.1 compiles these records to the game's code: 0x000b0440 (a registration helper), which was equivalent, now
  byte-matches. The constructors are throw(): in a TU that keeps /GX for its `??_G` blocks (D24), a new-expression
  would otherwise get an unwind frame.
- Two generators work from the XBE listing and a HEAD snapshot (build/script1/scripts/ctorscan.py, genctor.py,
  genreg.py). They only touch wrapped blocks in TUs that no other agent had edited.
  - **genctor**: the out-of-line Method/Closure constructors (`Closure2<CActorManager,...>::Closure2`, 0x0002e4f0).
    Each is Function's constructor, the vftable stores, the member-function pointer, the type codes and the object,
    read from the listing. 91 blocks in 16 TUs, all MATCH with relocations ok.
  - **genreg**: the registration helpers (allocation + an inlined Closure + 0x001d3b70). 36 equivalent blocks now
    byte-match and are promoted to `matches`, so they need no re-proof.
- By hand, on the start-up path: the controller (0x000aef10), haptic (0x000b0500), stats (0x00091630), game-flow
  (0x0008bf80), sound real-time (0x001ee820), sound system (0x001f2730) and FE (0x000c0e40) managers' constructors.
  They are re-proven at 3,000 inputs (MSVC and --wine). --x64 differs only in class `int`: the allocation is the
  record's native size (0x38) where the 32-bit build asks for 0x24.
- Not changed here:
  - the invoke blocks (`ClosureN<...>::vfunc_2`). 78 of them read the member-function pointer through 32-bit pad views
    (`char padding[0x18]`, `padding[0x1c - sizeof(Function)]`), which are wrong natively.
  - the `??_G` blocks (D24). Records never make MSVC emit `??_G`, so their /GX stays.
  - the bound callbacks whose definitions are not members. The FE's `fe_SetupSM*` callbacks are stdcall free functions
    that take the Lua argument where the member call passes `this`. They bind by IR shape and are wrong at run time.
  - the remaining manager constructors (render, world stream, FMV, unlockables, camera, actor, SP, trigger volumes,
    HUD ...), and the TUs other agents had open (CFEManager.GS, CSPManager, CCameraManager, ...).
- Batch 1 checks: tree_tu check --relocs on the 30 TUs (queue jobs 90990-90993) and the x64 gate (146 blocks) are ok.
  The Wine control was 90828 (HEAD fd9b7c93a) and the proof 91104 (seed:90828, studio, play3 60000): GATE ok, with
  0 of 2,021 common frames differing. Native unbound on the control and proof maps: mac 12260 -> 11949, linux-x64
  12240 -> 11929, android-arm64 12251 -> 11940, with no new names. Of these, 1123 -> 838 are script-family names.

## drive1 (D139, blocker B1: the U: save drive, 2026-11-18)

- Root cause: XboxSaveDrive.cpp's 32-bit pad views of the drive. 0x00278b50's media query wrote the sector size 0x200
  and count 0 at +0x6c / +0x68, which is natively core::Drive's request list head, so it became 0x200_00000000.
  core::Drive::vfunc_3 then read its `next` at the wild 0x200_00000008. Fixed with records (no size stopgaps):
  CoreXboxSaveDrive / CoreDriveThread views, the block cache by fields, pointer-sized find handles, one C declaration
  of FUN_0026fd50. Also fixed: the memory-card manager's U: slot (decls/drive_media.h GameMemoryCardSlot instead of
  the 0xc8 literal and ten pad-stride views), core::Drive's media block (CoreDriveMedia, nested in CoreDrive) and its
  copy (DriveMediaRequest 0x00274520 / 0x00275750), and InstanceDrive's slots 4 and 11 (a pointer, not an int).
- Native mac, census1's private kit (patches 01-17 merged onto HEAD db0145469) without the mount skip: the U: mount
  completes (the XboxSaveDrive is built, registered and opened, and the InstanceDrive is queued), XGetDevices runs, and
  start-up continues to census1's S17 (0x001ea8b0 SoundConfig, outside this batch). Before the fix the same kit
  crashed in 0x00272df0. vfunc_5's FUN_0026fd50 is now bound (unbound 12791 -> 12790 in the kit's link with the p2 map).
- Not covered: the save read/write path. The drive thread runs the queued requests only after start-up, which stops at
  S17 first. That path still has 32-bit views and int pointers: vfunc_9 0x00279630 (the title name and the data are
  U32), SaveGameOpenRequest 0x00273cb0 (a pad view of core::File), 0x0027a370 / 0x0027a460 (destination as U32),
  0x002786a0 / 0x002786c0 (the same), 0x00278180 / 0x00278ef0 / 0x00279490 (C++ spellings of C helpers).
- Batch 2 (script1 2) converts five more manager constructors onto the same records: render (0x001bb990), world stream
  (0x00208210), FMV (0x001b84f0), actor (0x00031310, 12 instantiations) and sound voice (0x001f6990). The last one is
  find1's stop F3: map.lua calls snd_MapInstance while the manager registers its functions, and the stand-in's clang
  vftable had no invoke slot. Per-instantiation vftables come from a TU-local `VftOf<X>` trait, so the call sites stay
  as they were.
- Subtitles (0x001be170, find1's stop F5) allocate the default pure3d::Shader as decls/shader.h's HulkShader
  (0x00263ea0, sizeof(HulkShader)) and build it with 0x0028edb0 by address. The block still MATCHes, with relocations ok.
- Batch 2 checks: control 91258 (HEAD a6720f3a3) / proof 91331: GATE ok. Native unbound mac 11933 -> 11901,
  linux-x64 11913 -> 11881, android-arm64 11924 -> 11892, with no new names.

## sweep-caster (2026-11-18)

Group "local polymorphic stand-ins" of the start-up crash census (census1, D121). A block that constructs one of the
game's casters (`content::LoadInventory::DynamicCaster<T>`, `fight::TrackFactoryCasterTemplate<T>`,
`fight::ConditionFactoryCasterTemplate<T>` and their local spellings) declared it as a local polymorphic class, so
clang emitted its own vftable for it natively: a slot with no definition (an unbound name, or a jump to nowhere when
the loader calls `cast`), and an 8-byte object where the frame or record keeps a 4-byte word. The fix, as in
07bea3579: the caster is a record whose constructor stores the game's vftable by address (`extern "C" char
DAT_<vftable>[]`, the vtable item's address + 4, from config/data.json); where a 32-bit frame keeps the caster in a
4-byte word, that word is a union with a `void *` so the 32-bit offsets and code stay. Two fixers (fix1: 52 TUs,
fix2: 51 TUs) and a landing pass.

- About 500 caster vftable declarations by address (fix1 and fix2: 455; the landing pass: 47), in 102 TUs. Each one is
  the vtable entry of the caster's class in config/data.json, and each constructing block is in that vtable's xrefs
  (landing review).
- The landing pass added 47 matches blocks that the census missed because their classes are not named `...Caster...`:
  26 track factories in JointTrackerTrack_3_26.cpp (0x0017ca00..0x0017ddc0) and 21 condition and track factories in
  unk_1133f0.cpp (0x001136e0..0x00113d20). All are still MATCH with relocations ok.
- Four of fix2's blocks became NEW layout failures under the x64 gate. They already failed this way at HEAD, but fix2
  changed their code: CHudMap's shader (0x000ca3a0, 0x20 bytes for a view that is 0x28 natively) and the prim group
  loaders 0x002e1960, 0x002e2a70 and 0x002e30f0. These now allocate by the record they construct: decls/shader.h's
  HulkShader, and block-local `AllocWords_<addr>` built from the view plus the allocation's last word. The palette
  allocations in 0x002e1960 and 0x002e30f0 are now `sizeof` of the view as well (0x68 on 32-bit, 0x80 natively). The
  32-bit code is unchanged, so no proof was needed: the MSVC and Wine code hashes and the views are the same. The
  x64 gate passes for all four.
- 0x000f8970 (FontSet_f8970, crash64/ptr32) is in config/x64-baseline.json with `x64_gate.py accept`. It fails the
  same way at HEAD (equiv --x64 jobs 91207 and 91208), and the caster fix doesn't touch the pointer read in
  FontSet's char-pad view.
- Left out: 0x001e7290 (om/Stream.cpp). Its code changed, and MSVC proof 90536 passed with 3,010 inputs, but Wine
  proof 90537 had not finished when this landed. Two of the working tree's hunks in SeqActionClip.cpp and
  CSoundResourceManager.cpp belong to audio1 and are also left out.
- Still open caster sites: 0x000835a0, 0x00295620, 0x000f6b50, 0x000f6bd0, 0x00081b20, 0x00283e10 (start-up path),
  0x000464c0 (start-up path) and 0x002bc790. 0x00290bf0's caster is fixed, but its raw byte frame (`W()`/`PT()`)
  still overlaps natively: the casters at f+0x0c and f+0x10 are each 8 bytes, so the second one overwrites the high
  half of the first. 0x002e3bd0's palette allocation (0x68, 0x80 natively) is still the literal (in the layout
  baseline).
- Checks: verify --relocs --x64 on HEAD aaa0a1573 plus the patch (job 91445, --head-only, the patch's files
  shipped): 0 errors and x64 gate ok. Every one of the 4,749 matches blocks is MATCH with relocations ok, and all
  109 equivalent blocks whose code changed have promotable MSVC and Wine ledger lines at 3,000 or more inputs. The job
  exits 1 only because of blocks that are unproven tree-wide (12 MSVC, 28 Wine), and this change touches none of them.
  A clang -fsyntax-only pass with native_mac's front-end flags, for aarch64 and x86_64, was clean (102 TUs).
- Wine control 91375 (HEAD a6720f3a3) and proof 91444 (seed:91375), both on studio, replaying play3 to 60,000:
  ckpt_gate GATE ok (2,009 common frames, the known transients only). Wine unbound went from 719 to 710.
- Native mac, from each lineage's own snapshot and binding map: 2520/2520 tree TUs compile. Unbound went from 11,933
  to 11,419: C++ names from 5,004 to 4,495, and FUN_ by address from 6,318 to 6,313. The callers' `Find_00236ac0` /
  `Find_002343e0` declarations now take the record types, so those names are unbound under their new spellings.

## find1: the find-ahead lane past census1's S17, and the title-screen census (D136, D137, 2026-11-18)

Survey only (private patches, nothing committed); the details and the patches are in build/find1/ (stops.md).
- macOS start-up, on HEAD db0145469 plus census1's rebased stack and 17 private patches, now gets past the sound
  real-time manager (census1's S17), the overlay, subtitle and FE managers' constructors. It stops in the FE init
  0x000c4ef0's first content load: the texture chunk handler 0x19000 is not found in the content registry (B4,
  time-boxed). The stops: 17 plus blocker B3 (FEThingsBase's widget tables: one FEThings record is needed).
- Recurring causes:
  - C definitions that take a pointer as `int` (0x00240760, 0x00267070 and 0x00266f90, 0x000fc060, 0x000fc1c0,
    0x000dd940). The callers' pointer declarations bind to them by C name, so the value is truncated and nothing
    reports it.
  - member spellings of free or C definitions (818 unbound by-address names in the c2 link).
  - 32-bit pad views of one object: pure3d::View at four sites, the game object's 15 getters 0x00086270..0x00086380,
    FEThings, HulkWorld, ContentLoadArgs, the pure3d Shader.
  - C++-named data globals that bind nowhere and become private native variables (628 `@@3` names).
- Title-screen census: an xemu trace_gate census-only pass without skip-intro, with every function armed, up to the
  title screen. 5,784 distinct functions run. tr1's boot census set is 97% inside the title path. The native image
  has run 1,515 of the 5,784 (26%, private trace-pc build). Estimate to the title screen: ~170 stops (120-380)
  without sweeps, ~80-100 with them.
### drive1 follow-up (the 64-bit gate)

aaa0a1573's gate had three NEW blocks (0x002728d0 / 0x002783d0 layout: owners stubs as `this`; 0x00278de0 crash64: the
cache as untyped words). They are fixed with records (functions defined on CoreDrive / CoreXboxSaveDrive; records.h
CoreSaveBlockCache), and 0x002787c0 / 0x002788c0 are re-proven because their callee's binding changed. The Wine proof
and the native unbound counts are in the commit message.

### drive1: checks of aaa0a1573 + db5209d1d

- Wine: control 91377 (a6720f3a3, the last commit before drive1 that materializes; 545a9a89e cannot, the D74 break)
  and proof 91790 (db5209d1d, seed:91377, studio, play3 60000, limit 14400): GATE ok, 0 of 2,017 common frames
  differ. The images differ (hulk-strict.exe), so the change was built. The pair also spans script1 2 and sweep-caster,
  which had their own pairs.
- Native unbound (control a6720f3a3 against proof db5209d1d, lineage maps): mac 11933 -> 11385, linux-x64 11913 ->
  11365, android-arm64 11924 -> 11376. The control's linux and android counts are script1's for the same commit. In
  drive1's TUs, three still-unbound names changed spelling (0x002781c0's XCalculateSignature callees, XFindClose's
  ReleaseThing) and FUN_0026fd50's C++ spelling is gone. No new unbound name.
- x64 gate: aaa0a1573 had 3 NEW blocks, fixed in db5209d1d (gate of the fix: ok). 0x0008c470 stays a baseline block
  (now crash64 where it was layout): the stubbed thunk calls scribble the slot pointer they are handed.

## decl1 (2026-11-18): int parameters the definition passes as pointers (batch 2a)

build/decl1/scripts/gen_sig.py: a caller's declaration that passes or returns a 32-bit int where the definition at the
original call target passes a pointer or pointer-sized integer (native IR signatures from the compile's sidecars) is
retyped to `hulk_intptr` / `hulk_uintptr` / `hulk_longptr` (the same 32-bit type, so MSVC's code and names don't
change), when the whole signature then agrees.

- Batch 2a: 118 TUs, 163 references (140 parameters, 42 results). MSVC: all matches blocks MATCH with relocations ok,
  equivalent blocks unchanged. x64 gate ok. Wine: control 91814 / proof 91841 (studio): GATE ok.
- Native mac, on the proof's binding map: unbound 11385 -> 11227 (168 names gone; 10 "new" names are respellings of
  names without an address that were unbound before and after).
- Left: 224 references whose signatures differ in other ways (a definition taking an int where callers pass a
  pointer: the def-side class, defside.txt; bool / char results; float / int), 123 member / free or argument-count
  differences, 120 C names (gen_decl's).

## decl1 (2026-11-18): batches 2b and 3

- 2b: gen_sig (as 2a), 116 TUs, 164 references. 3: gen_decl (as batch 1) in 29 TUs other lanes had dirty earlier, 35
  callees. MSVC clean, x64 gate ok, Wine control 91873 / proof 91894 GATE ok.
- Native mac on the proof's map: unbound 11235 -> 11067 (178 names gone; the 10 "new" names are respellings of
  addressless names, `Fn`, `Init`, `vfunc_14` of local stand-ins, unbound before and after).
- Left out: SemaphoreWaitTrack_4, fight/WaitTrack, fight/StopTrack (the allocator binding exposes a 32-bit stand-in
  layout to the x64 gate), unk_0b4cf0.GS (HEAD's code-hash breakage at the time).

## audio1: the audio om::Type registry on records, census1's B2 and S12-S17 (D140, 2026-11-18)

Kit: decl1's c1 clang-probe snapshot and map (HEAD 56cdc3090) with git archive HEAD (db0145469) plus census1's
non-audio private fixes (S1-S11, B1's save-drive skip) under it, my files from a private workspace (HEAD + my hunks
only); a full mac compile on the queue, local links and headless runs (HULK_NATIVE_MISSING=continue). New and renamed
blocks go into the snapshot's tree report (scripts/snaprep_mine.py), which native_mac reads to bind game vftable slots.

**The type objects.** 0x002407a0 calls slot 0 (init) of 25 static audio om types. Their constructors stored local
stand-in vftables (clang's own natively), a 4-byte copy of one (0x00251b40: a null upper half), a memcpy of one
(0x00250290), or ran on `gObj` (0x00360600, 0x0035fca0: one namespace-scope name for six objects). Every constructor
of the chain is on the records.h record now and stores the game's vftable by address: om::Type 0x002584d0,
om::EntityType 0x00243310, om::MetaEntityType 0x0025e6c0, audio::SeqEventType 0x002605e0, 21 SeqEvent*Type,
SequenceType, ClipType, MixType, the five ListenerEffect*Type and om::Allocator 0x002475c0 (all MATCH; 0x00254760,
0x00250290 and 0x00251b40 are matches now). Slots 0/1 of the 22 SeqEvent*Type classes, 5-byte jumps to om::Type's
slots listed "not yet verified", are 44 matched blocks (natively `hulk_x_` stubs before). om::MetaEntityType's slots
0x0025e740 / 0x0025e720 call om::EntityType's by its definition's name (0x00244d70 is defined under gen's class name).

**Views at native offsets.** records.h OmEntityType: `reserved48[8]` is the two tree nodes (by key, by flags); the tree
code 0x00244230 / 0x00244430 / 0x00244610 / 0x002446d0 / 0x00244d70 read keys by container-of, not 32-bit distances.
0x002407a0 reads the flags on the record and allocates its String by sizeof(OmString). gen's om::Type, om::EntityType
and audio::SeqEventType carry the records' words (config/gen-sizes.json: 36 classes, om::Type 64 -> 72).

**Data.** The tree of om types 0x004cd1a8 (its words point at its own sentinel) was two items natively, so the first
insert never met `&tree->nil` (a hang in 0x00258530): records.h OmTypeTree, and tools/data_gen.py writes a pointer into
a typed record as the field (`&DAT_004cd1a8[0].nilLeft`) instead of a 32-bit byte offset. Also typed: om::Allocator
0x004cc200 / 0x004e36c8 (12 bytes, 24 natively: the 16-byte .bss item overran) and the "sound/rsd" Strings
0x004de738 / 0x004e0eb4. config/data.json and include/decls/data regenerated.

**S12-S17 and the rest of the set-up.** 0x001e8800 / 0x001e8830 (S12/S13) read the type's size / alignment from the
record and return the block; the om allocator 0x00247530 / 0x00247550 and its slots 0x002474c0 / 0x002474e0 (S14) pass
pointers; 0x00241390 (S15) calls om::Type's constructor with an int size; 0x002411b0 (S16) gives the effects image
description a pointer-sized word; 0x001ea8b0 (S17) calls the String constructor by its definition and 0x00240760 takes
the String as a pointer; the aligned free 0x00267070 / 0x00266f90 take the block as a pointer; 0x00240190 copies by
0x00240090's name; 0x001e91c0 calls the hash 0x002672f0 by its C spelling.

**Where macOS start-up stops now** (kit: db0145469 with census1's private S1-S11 / B1 fixes; script1 2 since put the
sound-voice registrations on records): past CSoundResourceManager's initialisation 0x001ea8b0 (the sound real-time
manager's init continues): CSoundVoiceManager 0x001f6990 runs a script through ScriptHandler 0x001d2810 and the Lua VM
0x001d22a0 calls a null C function (a script binding with no native definition: the script family). Still continued on
the way: om::AttribBase's constructor 0x0025fba0 from 0x0024df00 (the listener effects' meta-type attributes: their
records, 32-bit attribute offsets and the attribute tree 0x0025f450 are a cluster of their own).

**Checks.** Wine control 91792 (db5209d1d, studio) / proof 91862 (f3e1318bd + this change, seeded from it), play3 to
60000: ckpt_gate ok (transients 5880 / 5910 / 34260 only, prng 0 of 2003 frames differ). x64 gate ok (commit
74bfdcac4, 129 changed blocks: no new layout / ptrtrunc / crash64; 0x002407a0 from layout to int, 0x00240760 from
ptrtrunc to view_trusted: left in the baseline). Whole-tree verify --relocs (job 91935): no code or view change,
22,790 matches (44 new jump slots, 0x00254760 / 0x00250290 / 0x00251b40 now matches), gen probe ok. Re-proved at
3,000 MSVC + `--wine`: 0x002605e0, 0x00244d70, 0x00244230, 0x00244430, 0x00244610, 0x002407a0, 0x001e8800,
0x00241390, 0x001ea8b0, 0x00240190, 0x001e91c0 and the four declaration-count blocks. Native unbound (each side's own
snapshot and map): 11,385 / 11,365 / 11,376 -> 11,348 / 11,328 / 11,339 (macOS / Linux / Android), no new names; the
44 SeqEvent*Type jump slots are no longer `hulk_x_` stubs in the game's vftables.

## decl1 (2026-11-18): data globals by their C names (find1 F15)

- gen_data.py: 139 C++-named data globals in 80 TUs are now `DAT_<addr>` (from relmap's original targets), 144 uses
  rewritten. MSVC: every matches block MATCH with relocations ok, equivalent blocks unchanged.
- Native mac (proof map of the previous batch): unbound 11067 -> 10928, no new unbound names (5 new rows are XDK
  library data the link binds to the shim).

## script2: D24 retired, invoke pad views, bound callbacks, manager constructors on records (2026-11-19)

Continues script1 (build/script2/RESUME.md).

- **D24 (Method / Closure / Function `??_G`).** All 288 remaining script-binding scalar deleting destructors (146 TUs)
  are D114 explicit functions (`void* vfunc_N(unsigned int flags)`: 0x001d04a0, then `operator delete` when flags & 1),
  generated by build/script2/scripts/gen_mc.py from a HEAD snapshot, each MATCH with relocations ok under /GX-. The 146
  TUs dropped `// cl-flags: /GX` (178 -> 32 TUs). Natively, each block now defines a function under its own pin, which
  binds the game vftable's slot 0 by address. The `template class` lines and destructor specializations stay.
  0x00040550 (CCharacter.cpp): its MSVC code changed under /GX-. It is re-proven (3,061 inputs; --wine unchanged).
- **Invoke pad views (Q2).** 89 vfunc_2 blocks in 21 TUs now read the member-function pointer after
  `ScriptFunctionFields` instead of a 32-bit `char pad[0x18]` / `[0x1c]` (build/script2/scripts/padscan.py, genpad.py).
  The 32-bit code is unchanged. Natively the pointer now sits at +0x28, as the records that build these closures
  store it.
- **Bound callbacks (Q1), 29 definitions in 6 TUs** (CRenderManager, CWorldStreamManager, unk_2036c0, ScriptHandler,
  CSoundResourceManager, CEventManager). The stdcall / cdecl / fastcall-with-dummy free definitions that the closures
  call as members are `CB_<addr>::FUN_<addr>` members with the RTTI instantiation's parameter types, and their binding
  sites declare the same types. All are MATCH, except 0x001b9ab0, 0x001b9b40 and 0x00204200, which are re-proven
  (MSVC and --wine at 3,000), as are 0x001b8ee0, 0x001bb990 and 0x00208210, whose views changed with their callee
  declarations.
- **Manager constructors on records:** HUD 0x000d1720, scenario 0x001cfb20 / 0x001cf690 and trigger volumes
  0x00200c10. They use script_bind.h's ScriptClosure / ScriptMethodN with the game's vftables by address. ScriptMethod5
  is added to the header for the HUD's hud_AddObjectiveArrowDirect. The HUD's and the scenario manager's own vftable
  words are now stored by address (0x0040a498, 0x00421e74). All four are re-proven at 3,000 inputs, MSVC and --wine;
  --x64 reports class int only (HUD, trigger) or equivalent (scenario).
- **159 out-of-line constructors (find2's script-binding stops)** on records via build/script2/scripts/genctor2.py
  (MATCH, relocations ok), and 0x001f30e0 as a member.
- Checks: tree_tu check --relocs on every changed TU, through the queue. Changed blocks MATCH with relocations ok or
  are proven. The remaining reports are integ2's `view unrecorded`, as at HEAD. The 14 + 10 + 4 other TUs that
  include script_bind.h were re-checked with the new header. x64 gate ok on the commit (585 changed blocks;
  native-syntax pass 322/322 ok); its RTTI check counts 848 binding sites fixed.
- Wine: control 93502 (fa48a2e85; HEAD differs from it only in tools/tests/docs/config) and proof 94229 (seed:93502,
  studio, play3 to 60000): GATE ok. 0 of 2,010 common frames differ, prng included; the known transients are 5880,
  5910 and 34260.
- Native unbound, control 93502 -> proof 94229, each on its own Wine map: mac 10891 -> 10507, linux-x64 10871 ->
  10485, android-arm64 10882 -> 10498. That is 388 names fewer per target. 4 of the remaining names are new
  spellings of names that were already unbound under another spelling, because their callees' definitions disagree:
  - 0x00283a40, defined `(Key*, uint, uint, uint)`; two of its callers in CRenderManager pass `(…, float, float)`;
  - 0x001b8dc0, whose caller 0x001b8ee0 passes Vec3 floats where the definition takes int triples, which is an HFA
    difference on arm64;
  - Init_001c3c90 (the bool-returning callback 0x001b88f0's callee), defined to return `unsigned char`. Declaring it
    as defined still MATCHes. That fix was left out of this batch because the Wine proof had already run without it.

## recs1 (2026-11-19): records for find1's unowned start-up stops (View, CGame, ContentLoadArgs, D144)

- **pure3d::View (find1 F4 / F7 / F9).** include/decls/view.h `HulkView` (0x140 on the 32-bit builds: the viewport,
  the camera, ambient, clear colour / depth / stencil / mask, fog, 32 light slots, two matrices; 0x00294880 writes
  every word, 0x00293ef0 reads them all). gen/pure3d.h's pure3d::View carries the same words (192 -> 320,
  `--update-sizes`). The View's own functions (unk_293bd0.cpp, unk_2940f0.cpp, View.cpp) derive their views from the
  record; the constructor 0x00294880 is a record constructor storing the game's vftable 0x0042d0bc by address (was a
  local polymorphic stand-in; now a byte match). owners.h A_293e40 / Obj_293e60 / C_293e90 spell the View's words.
  The four allocating sites (COverlayManager 0x000d6a20 on decls/managers.h's HulkOverlayManager, CRenderManager
  0x001b8690 on HulkRenderManager, CFEManager 0x000c4ef0 on HulkFEManager, FEThings 0x000ddbf0, the HUD canvas
  0x001c1a40) allocate `sizeof(HulkView)` and write its words.
- **CGame (find1 F6 / F15).** decls/managers.h `HulkGame` (0x54): the vftable, the triple and the 18 managers
  0x00088020 stores, a flag. The getters 0x00086270 .. 0x00086380 read pointer-sized words on it (0x00086300 returns
  `hulk_uintptr`, was `unsigned int`); owners.h's getter stubs spell its words; 0x00088020's view checks
  HULK_MGR_SAME against it; 0x000861f0 / 0x00086240 / 0x000865d0 on the record. The yield 0x00087990 reads the World
  on HulkWorld by DAT_004dd700 (was `gObj_87990`, a C++ name) and calls 0x00086da0 / the loader thunk / 0x002656a0
  by their address names (were `fn86`, `thunk`, `fnTail`).
- **ContentLoadArgs (find1 F14).** Moved to include/decls/content_load.h (records.h includes it); the loader callers
  0x000bc3c0, 0x000befc0, 0x00203e90, 0x000c9550 fill it instead of 32-bit name/word views.
- **D144, the listener-effect meta-type attributes.** include/decls/listener_effect.h `AudioListenerEffectXBox`
  (records.h OmEntity + the twelve I3DL2 settings; 0x58). 0x0024df00 builds the twelve attributes on records.h's
  OmMetaTypeAttribScalarInt / Float with `HULK_LFX_AT(hal.x)` offsets and the game's vftables by address (still a
  byte match); 0x0025fba0 / 0x0025f450 / 0x0025f670 / 0x0025f8f0 / 0x0025fad0 / 0x0025fb00 read the attribute tree
  on OmMetaTypeAttribBase / OmMetaType (records.h: OmMetaType +0x30 is the base meta type, a pointer); the attribute
  slots 0x0024d720 / 0x0024d790 / 0x0024d7b0 read the member offset at the record's word; 0x0024d840 stores
  ListenerEffectXBox's vftable 0x004294a8 by address (was copied from a local stand-in); 0x0024d7d0 sizes instances by
  the record; gen om::MetaTypeAttribBase / MetaTypeAttribScalar carry the records' words (vfunc_4 / vfunc_5 return
  the label / limit pointer-sized).
- **find2's G1 / G2 / G5 / G14.** G1 is D144 above. G2: 0x002c2370 / 0x002c2620 view pure3d::TextureLoader on decls/loaders.h
  HulkTextureLoader (the registry at +0x20 natively, was a 32-bit pad), the registry itself on HulkImageRegistry. G5
  (decl1's, folded in): 0x000bc3c0 calls 0x00266700 as the free fastcall it is and passes 0x00266220 a pointer. G14:
  CGame's constructor 0x00087e80 and its allocation 0x0008ee30 on HulkGame (19 ints were 0x58 bytes natively, where
  0x00088020 stores managers up to +0x98). 0x000c4020 takes CGame's pointers as hulk_intptr (its callers 0x000861f0 /
  0x000865d0 passed the triple through an int: the gate's ptrtrunc).
- **integ2's notes.** 0x00240760 / 0x002407a0 read DAT_004e5ca0 through gen/owners.h's String records: 0x00240760 is
  equivalent under `--x64` (was view_trusted); 0x002407a0's `int` class is FUN_00265210's `this` read from
  DAT_00527c58, an incomplete DataLayout the checker models as raw bytes (nullrel / wildptr): typing DAT_00527c58 as
  records.h HulkContentRegistry (data5) clears it.
- **Checks.** Wine control 94790 (517c82262, mac2) / proof 94900 (faac4ce73 + this change; the four commits between
  touch no game code but two `@` hash lines; seeded from 94790, same host, data TUs regenerated from this records.h:
  identical to the control's), play3 to 60000: ckpt_gate ok (transients 5880 / 5910 / 34260 only, prng 0 of 2013
  frames differ). x64 gate ok (gate 3 on the whole change, 111 blocks: its four NEW blocks fixed and re-gated in gate 4,
  16 blocks, ok; 0x00240760 improved). Whole-tree verify --relocs (job 94789): no code or view change but the
  known movers 0x00027930 / 0x000b86b0 / 0x002e9c60, re-proved and hashed. Re-proved at 3,000 MSVC + `--wine`
  (hash --proven): 0x000d6a20, 0x000c4ef0, 0x00087990, 0x000bc3c0, 0x00203e90, 0x000c9550, 0x0025f450, 0x0025f8f0,
  0x0025fad0, 0x0025fb00, 0x0024d720, 0x0024d790, 0x0024d7b0, 0x0024d840, 0x002c2370 and the three movers. Newly
  byte-matched: the View constructor 0x00294880. Native unbound / a native start-up run: not measured in this batch
  (the queue's full mac compile did not fit the session); the stops' private patches in build/find1 / build/find2 are
  what this replaces.

## find3: macOS start-up from HEAD, stop by stop (2026-11-19)

Native mac from HEAD (509f9aa2e; snapshot and map of lineage sweep2-p1, fix126's 13 TUs overlaid), headless with
HULK_NATIVE_MISSING=continue. Unbound at HEAD: 10,406 (native_unbound classify: 6,217 address-in-name unverified,
1,851 virtual members of stub classes, 888 stub constructors/destructors, 541 stub members, 338 invented variables).

HEAD does not reach the World init: the stops past find2's B4 that start-up met in find1/find2's private kits are
mostly landed (recs1 ec0e69d62, sweep2 1f5b80223 / 517c82262, decl1), but these remain, in order:

1. **0x00321580 d3dContext::vfunc_12** (the render manager's first clear, 0x001bc0c0 from 0x00088020): the block's
   own 32-bit pad view read `source` at gen's f_160 and `hasTarget` from another field (null slot-12 call). Fixed
   (e1727e26b): the pads are the TU's HULK_D3DCTX_PAD; 32-bit code unchanged, x64 gate ok.
2. **0x000ae620 thunk_FUN_000b10d0** (controller set-up, from 0x00088020): a 5-byte jmp listed "not yet verified" with
   no definition; the caller's `extern "C" __fastcall thunk_FUN_000b10d0(void*)` bound nowhere, the controllers were
   never set up and 0x000af110 called a null device. Fixed (d75194c1b): the thunk is a C fastcall block calling
   0x000b10d0 (MATCH 5/5, relocs ok, x64 gate ok).
3. **0x00088020 → 0x001eb220** (sound real-time manager constructor): the caller declares `C9::FUN_001eb220(void*,
   void*, int)`, the definition takes `(hulk_uintptr, hulk_uintptr, unsigned char)`: unbound, f30 null. Patch sent to
   decl1 (CTimeManager.GS.cpp has another lane's open edit): declare and pass as defined.
4. **0x000c4ef0 → FEThings slot 46**: 0x000ddbf0 constructs FEThings as a block-local polymorphic class, so natively
   the object carries clang's short vftable (slot 46 null) instead of the game's 0x0040bd24 (find1 F9c, still open):
   recs1's FEThings record.
5. **World init 0x00088670 → 0x001f6c30 → 0x00283900 → CDecalQueue 0x00280690 → d3dDevice::vfunc_10 0x0031b960**
   (reached under lldb with private stand-ins for 3 and 4): `Alloc(hulk_uintptr)` is an invented C++ name for the
   heap 0x0008d690 (missing), `Impl_31b960::Setup(int x5, hulk_intptr)` vs 0x00327860's `(int, unsigned, int, int,
   int, const char*)` (missing), and the prim buffer 0x003277b0 keeps the context as `int` (m38) and reads it at the
   raw 32-bit offset +0x154: a d3dPrimBuffer record cluster (unowned; next stop to fix).
6. Headless (not under lldb) start-up instead dies in FUN_002672f0 via X::X (0x0027b0e0) with a sub-4 GB name pointer
   after stop 4's stand-in: the stops differ with memory layout, as the lead saw; not yet traced.

### find3, continued: the prim buffer / d3dContext cluster (stops 5 and 7; 2026-11-19)

- **Stop 5 (d3dPrimBuffer, d3dDevice::vfunc_10 0x0031b960):** gen pure3d::d3dPrimBuffer is a typed record (the D3D device
  f_0c, the prim type / kind / flags, the counts, the index and vertex buffers f_2c / f_30, the lock flags, the
  d3dContext f_38 and the shader f_3c; pointers where they were ints; 0x40 bytes on 32-bit as before). The
  constructor 0x003277b0 takes the context as hulk_intptr and reads the device through gen d3dContext::f_154 ->
  d3dDisplay::f_10 (was the raw `+0x154`, then `+0x10`), and calls pddiObject's constructor 0x0031bac0 by its address
  name (`InitBase` had no native definition). Its views (Skin_327860 0x00327860, BufferOwner 0x003270c0, owners.h
  Buffer_327130 0x00327130, MeshBatch 0x003272f0) are laid out on the record's words; 0x00327130 calls the index
  buffer 0x00382ce0 (D3DDevice_CreateIndexBuffer2) and 0x0031e210 / 0x0031c230 / 0x0031e1f0 by their own names (the
  invented CreateIndexBuffer / FreeOld / CheckError / InitIndex bound nowhere natively); vfunc_8 / vfunc_12 write
  fields instead of the 32-bit word 9 / byte 0x36. d3dDevice::vfunc_10 allocates with the game's operator new
  0x0008d690 (D131; was an invented `Alloc`) and builds and sets up the buffer by 0x003277b0 / 0x00327860 as defined.
  0x00321da0 reads the context's shader cache at HULK_D3DCTX_PAD(f_208) and calls 0x003290e0 by its address name
  (`go` had no native definition).
- **Stop 7 (the shader cache f_208 overwritten):** the d3dContext constructor 0x00324e00 does store the cache at gen's
  f_208 (native +0x278); an lldb watchpoint found the overwrite: d3dContext::vfunc_110 0x003212d0 copies a light
  matrix to the raw 32-bit `+0x20c + n*0x40` and sets flags at `+0x40c + n` / `+0x414`, natively on top of f_204 /
  f_208. It and the lighting view 0x00321310 (`char pad0[0x50]`, `pad1[0x20c - 0x54]`) now use HULK_D3DCTX_PAD.
- Checks: every matches block MATCH with relocations ok; 0x003270c0 and 0x003272f0 (views changed) re-proven at 3,000
  inputs, MSVC and --wine (jobs 97595-97598), recorded with hash --proven (re-run in a clean queue job: identical);
  the header edit flips the known mover 0x002ea3c0 (D139), re-pinned with hash --from-ledger. Whole-tree verify
  --relocs (98414): 0 errors, gen probe ok. x64 gate ok (0x00327220 improved, dropped from the baseline). Wine pair on
  studio, play3 to 60000: control 98423 (48eca56ee), proof 100010 (seed:98423): ckpt_gate GATE ok (0 of 2,002 common
  frames differ). Native mac: start-up gets through the prim buffer's construction, set-up and shader lookup.
- **Stop 8 (the shader cache's count):** ShaderCache_3290e0 (0x003290e0, d3dVertexProgram.cpp) began `int pad0; count`
  where the cache's record (include/platform/xbox/pure3d.h Registry_329430, built by 0x00329430) begins with the
  owner pointer: natively the count was read 4 bytes early. Fixed in a separate commit (32-bit unchanged; x64 gate ok).
  The entries' shader `handle` is still a 32-bit word (the XDK shim's shaders are pointers): next to check.
- **Stop 9 (next):** d3dDevice::vfunc_10 now returns null: the prim buffer's status slot 2 does not report 1 after
  Setup, and its delete path 0x00327800 calls an invented `cleanup` (missing); CDecalQueue 0x00280690 then calls the
  null instance. Also missing on this path: EffectQueue's `Entity_280120` constructor and `EffectQueue::v`.
- Stop 6 (the script argument buffer's 4-byte slots) went to script2.

## decl1 (2026-11-19): batch 4 + U

- 123 TUs (BillboardQuad.cpp held back: another lane's uncommitted edits conflict): gen_decl / gen_sig / gen_data over the TUs left out before (script, audio and previously dirty TUs), plus
  gen_u64.py's native-only key split in 18 inventory-find views (find2 G4 family). MSVC clean, x64 gate ok (with its
  native compile pass), Wine control 95064 / proof 95404 (HEAD 509f9aa2e) GATE ok.
- Native mac on the proof's map: unbound 10531 -> 10353, no new names.

### find3, continued: stop 9 (the prim buffer's status) and the controller / haptic / TextureFont owners views

- **Stop 9 (d3dDevice::vfunc_10 0x0031b960 returned null):** the buffer's status slot 2 is pddiObject::vfunc_2
  0x0031bb20, which returned the raw 32-bit `*(int*)(p + 8)`: natively the reference count f_04 (the vftable is 8
  bytes), never the status f_08 that 0x0031bac0 sets to 1, so every pddi object reported failure. It reads gen
  pddiObject::f_08 now. The buffer's deleting destructor 0x00327800 stores the game's vftables 0x004334b4 / 0x00433424
  by address and calls 0x0031e210, D3DResource_Release and pddiObject's destructor 0x0031bae0 by their own names
  (`vtd` / `vtp` were invented C++ variables, natively private storage; `helper` / `release` / `cleanup` invented
  functions), its view on the record's words. The EffectQueue 0x00280120 (CMotionTrail.cpp) is a record: pure3d::Entity's
  constructor 0x0027b070 by its address name, the game's vftable 0x0042c4dc by address (the block-local polymorphic
  `Entity_280120` / `EffectQueue` had no native constructor and a clang vftable whose slot `v` was missing).
- owners.h stubs on the start-up path, which earlier kits fixed privately: C_ae640 (0x000ae640, the controller manager's
  vftable and device: the device came from the vftable's high half natively; the game controller's constructor called
  it), Thing_afb80 / A_afdf0 (CHapticController / CHapticControllerManager's vftables), Search_294ed0 / C_295250
  (0x00294ed0 / 0x00295250: pure3d::TextureFont's words, find2 G11).
- Checks: every changed matches block MATCH, relocations ok; x64 gate (candidate) ok; whole-tree verify --relocs: 0
  errors; the mover 0x002e9c60 (D139) re-pinned from the ledger.
- **Stop 10 (next):** the prim buffer's lock 0x00327190 takes a stream record from the static table DAT_004d3ed0 (four
  d3dPrimBufferStream objects of 0x54 bytes: vftable, active flag, format, base, counts, element pointers), which
  config/data.json types as `void*[84]`: natively each 32-bit word became an 8-byte slot, so the record views (
  Record_327190, Layout_326e90 0x00326e90, the stream's slots 0x00327420..0x00327750) read the vftable from two half
  words (CDecalQueue then called through 0x...feedfacf). It needs DAT_004d3ed0 typed as four stream records (data_gen)
  and the stream views on gen's d3dPrimBufferStream; also Record_327190::FUN_00326e90 is declared `(int, int, int, int)`
  where 0x00326e90 takes `(char*, Format*, unsigned, unsigned)` (missing).

## script2 2: the invoke functions on records; camera, ambients and sound-resource constructors (2026-11-19)

- 611 of the 664 script-binding invoke blocks no longer define members of polymorphic classes.
  - 536 `template <> void Method<N><...>::vfunc_2` specializations of include/gen/global.h's templates (geninv.py) and
    75 block-local polymorphic stand-ins (genlv.py) are plain members of non-polymorphic records.
  - The base is `hulk_script::FunctionGenView` (script_bind.h): the vftable word, then gen Function's fields.
  - f_1c has gen's member-function-pointer type with the class written as `::C`.
  - The native-only `template class` lines are gone. Natively, gen's template vftables are still emitted by the
    D114 destructor specializations, which other TUs reference (`??1`: dropping them made 367 names unbound in a
    trial). So each converted block keeps a native-only `template <> void X<...>::vfunc_2` that forwards to its
    record's function. Without the forwarders the trial had 123 new unbound names.
  - 18 code-identical blocks that shared another instantiation's pin are typed by that pin's instantiation.
  - 53 blocks stay as they were:
    - 30 newly fail the x64 gate under the record form, so they are reverted (build/script2/reverted-final.json);
    - 11 local stand-ins call their base's invoke by name (`Method2::vfunc_2`), whose non-virtual name binds to
      nothing natively (build/script2/lv-revert.txt);
    - 12 are local templates and forms the generators don't parse.
  - All matches blocks still MATCH. 130 equivalent blocks are re-proven at 3,000 inputs, MSVC and --wine; their code
    was unchanged, but their views changed.
- Constructors on records with the game's vftables by address: camera 0x0009dd20 (62 registrations, genmgr.py),
  ambients 0x0007f950 (29) and sound resource 0x001ea8b0. All are re-proven, MSVC and --wine at 3,000. --x64
  reports class int.
- RTTI baseline: 3,949 -> 3,457 sites. The x64 baseline drops 0x0008a590 and 0x001cdde0, both improved.
- Checks: tree_tu check --relocs on the 61 TUs plus the 7 other TUs that include script_bind.h. The x64 gate is ok
  (native-syntax pass 122/122).
- Wine: control 100108 (1f243a81c) and proof 100170 (seed:100108, studio, play3 60000): GATE ok, 0 of 2,002 common
  frames differ.
- Native unbound, control 100108 vs proof 100170, each on its own map: mac 10343 -> 10272, linux-x64 10321 -> 10250,
  android-arm64 10334 -> 10263. No new names on any target.

## drive1 D141 (the save I/O path, 2026-11-19)

- Records and declarations as defined along the save path:
  - XboxSaveDrive.cpp: decls/save_xdk.h holds the XDK calls with HANDLEs and pointers; the name / buffer / state words
    of slots 12 and 13, 0x0027a370 / 0x0027a460, the block reader and writer, and vfunc_9 (decls/save_game.h
    GameSaveImage) are pointers; the drive's helpers 0x002787c0 / 0x002788c0 / 0x002789e0 / 0x00278a00 / 0x00278de0
    / 0x00278ef0 / 0x00279490 are declared as defined; 0x002781c0 is a C function; 0x00278740's vftables are given by
    address; 0x00278b50 declares XMUNameFromDriveLetter's error-code result (it passed the result on as a truncated
    `char*`, the x64 gate's ptrtrunc);
  - SaveGameOpenRequest 0x00273cb0 / 0x00275060 / 0x002750a0 on decls/save_game.h CoreSaveGameOpenRequest and CoreFile;
  - core::File's save constructor 0x002763a0 on CoreFile; InstanceDrive slots 35 and 36; gen IFile / File slots 3, 4,
    9 and 10 take the buffer as a pointer;
  - FileWriteRequest 0x00274060 on CoreFile; DriveThread 0x00273120 a member;
  - the UTF-8 / UTF-16 helpers 0x00271b70 / 0x00271dd0 have one declaration each (unk_2699f0.cpp);
  - CMemoryCardManager 0x0008cbe0 / 0x0008ca70 take pointer arguments and allocate the GameSaveImage.
- Round trip on macOS: tests/native_host/save_roundtrip_test.py --binary hulk-mac gives "save-selftest: ok" and
  udata/<title>/save.dat (3,072 bytes). HEAD's start-up does not reach the mount yet: it stops at CGame's script
  registrations (0x00087e80's Function4, script2's area). The run used a private kit with find1's start-up patches
  merged onto HEAD and one private skip (the unbound `hack_IsFieldGoal` registration).
- Not covered: the save enumeration that 0x0008ca70 starts with (DriveFindFirstRequest 0x002759e0 / 0x002747d0 are
  still 32-bit views, and InitMore is unbound); the self-test opens the save by name instead.

## script2 3: the Lua dispatcher's native argument cells, find3's stop 6 (2026-11-19)

- Natively, 0x001d22a0 (ScriptHandler.GS.cpp) writes pointer arguments to pointer-aligned 8-byte cells (`#if
  HULK_PTR64`; the 32-bit code is unchanged and needs no new proofs). The buffer is then the natural native layout of
  the argument list. The worst case is 56 of 0x40 bytes.
- Invokes: 22 offset readers use `(char*)p + sizeof(void*)` and still MATCH. 8 get native-only bodies that read the
  natural layout with the instantiation's types (journal). Hand-laid structs and all-pointer arrays already read
  this layout.
- x64 gate ok. 0x0002d8c0 is accepted as `layout`: its native body reads the native layout by design.
- Wine pair 100285 / 100438: GATE ok. Native unbound is unchanged (mac 10265, linux-x64 10243, android-arm64 10256):
  this fixes the run-time argument layout, not binding.

### find3, continued: stop 10 (the prim buffer's stream records), and the graphics blocker

- **Stop 10:** the prim buffer's lock 0x00327190 takes one of four d3dPrimBufferStream records from DAT_004d3ed0 and
  lays it out over the locked vertex buffer (0x00326e90); the stream's slots write through its element pointers.
  gen pure3d::d3dPrimBufferStream now spells the stream's words (in-use flag, format, base, index, stride, counts,
  twelve element pointers; were pads and ints; 0x54 on 32-bit as before), and the views (Layout_326e90, Obj_326f90
  0x00326f90, Record_327190, vfunc_1 / vfunc_11 via HULK_STREAM_PAD) lay out on it; 0x00326e90 is declared as defined
  (was `(int, int, int, int)`: missing) and D3DVertexBuffer_Lock2 returns the pointer. 0x00327190 re-proven (MSVC
  100281, --wine 100282); the mover 0x001a9b10 re-pinned from the ledger; x64 gate: 0x00327590 accepted (harness
  crash on a random index off a pointer from 32-bit input words). data5 types DAT_004d3ed0 as d3dPrimBufferStream[4]
  next (tested here with a private typed copy: the stream's vftable call and 0x00326e90 run).
- **Blocker, not a source bug:** the native link's D3D is the XDK shim (src/platform/sdl/xdk/graphics_d3d8.cpp), whose
  vertex buffer create / lock return 0, so the first locked prim buffer has no memory. The Wine build gets past it
  only with --gfx (the pddi/bgfx backend). Next: the native graphics backend (a C bridge over bgfx's C99 API for
  the MS-ABI pddi objects, native_mac.py --gfx; plan in build/find3/RESUME.md).

## script2 4: gen template destructors, explicit instantiations and forwarders removed (2026-11-19)

- Across 185 TUs this drops the 664 `template <> Closure/Method/Function<...>::~X() {}` specializations (D114 kept
  them for `??1` references), the 245 native-only `template class` lines and the 536 forwarders of a84e0c824. No
  `??1` reference remains, so docs/tech-debt.md's forwarder entry is removed.
- Checks: tree_tu check --relocs on the 185 TUs (every matches block MATCHes, equivalent code unchanged). x64 gate ok
  (native-syntax 370/370). The RTTI ratchet lowers the baseline from 3,273 to 3,015 sites.
- Wine: control 100607 (02f62f4cb) and proof 100926 (seed:100607, studio, play3 60000): GATE ok, 0 of 2,005 common frames
  differ. The commit is rebased onto 9297b1c06 (sweep2 piece 3 and others in 14 of these TUs). The 32-bit code is
  unchanged: only unpinned COMDATs and native-only lines go. The rebased TUs are re-checked.
- Native unbound (control 100607 vs proof 100926, each on its own map): mac 10211 -> 10097, linux-x64 10189 -> 10075,
  android-arm64 10202 -> 10088. No new names.

## sweep3 (2026-11-20): allocation sizes from completed gen records (xtu alloc rows, batch 2)

sweep2's allocsize work, continued from build/sweep2/xtu/report.jsonl. Where gen's 32-bit size was below the
allocation, the gen record is completed from its constructor: the words it writes (tUIDs as `unsigned int[2]`,
reference holders and vector ranges as pointers), else the allocation's last word with the usual "no constructor
writes it" note. Then the site's literal becomes `(unsigned int)sizeof(::Gen)`. 23 gen classes in gen/global.h,
gen/hulkfight.h and gen/pure3d.h (config/gen-sizes.json updated with `--update-sizes`). Two are layout fixes with no
32-bit change: CPathManager's 0x18..0x24 range as four pointers (0x001aec00 allocates it), and MatrixPaletteList's
range as two pointers. LightAnimationController's 0x114 word is a pointer (0x002a8aa0 stores an object there).
- Sites without a gen class take the decls records: HulkCollisionSphere/Cylinder/AABB (decls/physics_world.h) for the
  collision volumes CCharacter, CGrabAction, CCollisionAction_2, CAmbientsManager, ProjectileGroundShockwave and
  WorldCollisionObject allocate. gen's physics::CollisionSphere is 0x78 although 0x002efe50 builds a 0x48-byte
  object, so gen's tail is wrong there and the decls record is the one to use. The shader sites use HulkShader.
- sweep2's left-outs: CGrappleDrainHealthTrack_2, CGrappleInvincibleTrack, CGrappleSoundTrack and
  CGrappleAutoTargetTrack now include gen/global.h. Each had a global-namespace class standing for its ??_G-shaped
  `vfunc_5`; that is now a local record `fn_<addr>::<Class>_<addr5>`, re-pinned with `tree_tu.py pin --records` (pin's
  own name lookup picked an inline constructor). EffectAction.new_throw's 0x240 is now
  sizeof(choreo2::AnimationDriver), and 0x001a9b10 no longer moves. CCharacterGolem.iso_000febc0 uses gen's
  CAgent/CPathAgent (slots vfunc_0/vfunc_1). The CDropTrack (0x00069430) and CAutoTargetTrack (0x00069c50) views had
  fight::Track's pointer word as an 8-byte or 4-byte pad, so natively the views' fields sat 4 bytes before gen's. They
  now spell the pointer, and CDropTrack's view loses a 4-byte pad past the 0x3c allocation.
- Left out: ShadowSkinLoader.iso_002b6930 (its local pure3d::ShadowMeshBufferImpl / ShadowMeshBufferLoader collide
  with gen/pure3d.h). The VectorCamera constructor view 0x002939a0 pads the base as `char pad[0xd0 - 4]`: natively it
  is 256 bytes against gen's 252, but gen is the right record.
- 0x0005b1a0's checker view changed (its dynamic_cast<CFightParams*> sees CFightParams' new size). It was re-proven
  at 3,000 inputs for msvc, wine and x64 (101374-101376) and hashed in queue job 101381.

### sweep3, batch 3 of the allocsize work (2026-11-20): gen records settled from the original's code

This round fixes gen records that the RTTI merge got wrong, using only the original's constructors and methods. The
rule from journal "sweep3: gen records completed from their allocations" is followed: compare gen's 32-bit size with
the literal before writing `sizeof(::Gen)`.
- Gen too large: CEffectStopAction (its constructor 0x0001f780 writes 0x1c/0x20, every allocation asks for 0x24, and
  no method reads further) and physics::CollisionSphere (0x48: 0x002efe50, and no method touches 0x48..0x77).
- Words taken from the class's fight::Param registrations, each setter's store offset and Param kind:
  SyncToLocatorTrack (0x50: locatorName tUID, the copied init script and its length, rotationOverride,
  orientOffset, positionOffset, priority, blend times) and HeliLocomotionTrack (0xd8, 37 setters).
- Taken from the methods' views and the destructor: JointRelativeAction (0x64: start/end rotation and position, the
  elapsed time) and JointPivotTrackerAction (0x84: two vectors, a matrix, a held reference at 0x80).
- CLocator is 0x40. Its only constructor 0x001fbf40 is also the only code that writes its vftable, and it runs over
  arrays with a 0x40 stride; no code reads 0x24..0x3c.
- BranchNode is 0x28, with a last word nothing writes. VisibilityNode's and TransformNode's words start at 0x28, and
  TransformNode gets its two matrices (0x00297460) and a last word (0xb0). pure3d::Shader is 0x20; TextString is
  0x58 (0x0029b120 sets the byte at 0x50).
- CAvoidBehaviour's 0x2c and 0x30 are floats: 0x00109c00 and 0x0010a040 use them with fld/fstp. The constructor
  view 0x00109ba0 had them as pointers, so natively it wrote past gen's 96-byte allocation.
- The VectorCamera view 0x002939a0 now pads from gen's pure3d::Camera. Its fields already agreed natively; the
  4-byte difference was tail padding only.
- Held for nat2: GameStateCondition.cpp's six action allocations and CTriggerVolumeManager's CLocator element view
  (both TUs are in nat2's candidate).

## recs1 batches 2-4: FEThings, the FE callback tables, CEncounterGenerator, the FEThings views (2026-11-20)

- **Batch 2: FEThings, first stage (find1 B3/F9/F11, find2 G8/G12/G15).** gen FEThingsBase now declares its five
  widget tables as pointer tables (0x000e8310 releases them, 0x000e7260 searches them, 0x000f3000 clears them),
  f_1828 as the FE camera and f_2078 as the animation holder. Slot 44 returns the widget as void*.
  include/decls/fethings.h `HULK_FE_PAD(member, k, start)` pads a TU's view to gen's member natively and stays the
  32-bit literal on MSVC. The views on it: 0x000e7260, 0x000e70d0, 0x000e8310, the 0x000f3000 constructor view
  (its words are gen's types now), 0x000dddc0, 0x000dddf0 and 0x000dde50. 0x000e6280 / 0x000e62e0 read the byte
  flags from gen's f_2100.
- **find3's stop 4, 0x000ddbf0:** its FEThings was a TU-local polymorphic class. It is now a non-polymorphic record
  that stores vftable 0x0040bd24 by address. The VectorCamera allocation is sized from the record.
- **G13.** include/decls/fe_callbacks.h HulkFECallbacks: four tables of 64 {name, handler}.
  - unk_0df5e0's table functions take (const char*, void*) and the finds return void*, which are decl1's wrappers'
    signatures. All of them still match byte for byte.
  - 0x000f3000 allocates sizeof(HulkFECallbacks).
  - G9 (decl1's): natively 0x000f3000's inventory find passes the 64-bit key as two words.
- **G19.** 0x001b3c50, 0x000d40e0 and 0x000b4dc0 stop their table walks at their own table's extent. They were
  bounded by the next data item's address. data5 covered 0x001dbd50 in 13a22b75c.
- **G20.** In the tree map, the nil node is the member after the root: 0x00230800, 0x00230be0, 0x00230ea0 and
  0x00230f50 (was `this + 4`). G10 and G11 landed with find3 (identical).
- **Batch 3: CEncounterGenerator (find2 G20, Q2).** include/decls/encounter.h is the generator's record.
  - Layout: a pure3d::Entity head, 256 entries, 16 tracker slots of 0x28, 16 CEncounter of 0x58, and the count and
    encounter map. The map is a red-black tree of 0x28-byte nodes (include/decls/tree_map.h). 0xc70 bytes on the
    32-bit build.
  - The counts carry HULK_RANGE.
  - Code on the record: 0x001fa040 (the reset), 0x001fa500, the constructor 0x001fa630 and the encounter and slot
    views of unk_1f84d0 / unk_1f9530 / .GS. CTriggerVolumeManager's eight generators derive from the record, and
    their allocation is sizeof.
  - Re-proven: 0x001f87e0, 0x001f8890, 0x001fa040, 0x001fa500, 0x001fa630, 0x001fa7d0 (MSVC and --wine).
  - 0x001f9810, 0x001fa1c0 and 0x001fa3a0 stay unproven in wine as at HEAD (the same faults, job 100024). They are
    re-pinned with `hash --unproven-accepted`.
  - x64 gate: 0x001fa7d0 is accepted (layout). The checker's stub for 0x001f87e0 returns true with an unwritten
    out-index; integ3 has the case.
- **Batch 4: the FEThings pad views (Q3).** gen FEThingsBase types its remaining pointer words: f_1768 (hulk_intptr),
  f_182c, and the 0x1854 .. 0x1e74 resource block (pointer pairs and name buffers).
  - `HULK_FE_SPAN(start, end)` maps a pad between two 32-bit offsets of FEThings to the distance between their places
    in gen's layout. The pointer segments scale by `HULK_FE_P` = sizeof(void*) / 4, so the 32-bit clang build keeps
    the literal too.
  - 74 pads across FEThings.cpp, FEThingsBase.cpp, FEThingsBase_2.cpp (+ iso_000ef030) and FEThingsBase_3.cpp are
    on it (generated, plus hand fixes). X_e65b0 / Manager_ef6e0's slot 42 takes hulk_intptr, as gen
    declares it.
  - Both 32-bit builds' code is unchanged, so no block needed a re-proof. Natively the views reach gen's members.
  - 0x000e4a40 / 0x000e4fc0 stay wild64 as at HEAD: their FELayout view's `pad04[4]` puts `parent` at the wrong
    native offset. Typing FELayout is the follow-up.
- Checks: each TU tree_tu check --relocs, a whole-tree verify (no code_changed; gen_probe ok), and the x64 gate ok.
  Wine: control 101207 (a9d5a9aa7) and proof 102329 (seed:101207, mac2, play3 60000), with all three batches together:
  GATE ok, 0 of 2,002 common frames differ. The commits are rebased onto 9804d55a2 and re-checked there.
- Left as 32-bit pads (about 20 views): Target_f42c0 (a pointer at 0x1d98, inside gen's name buffers),
  Runner_f5fa0 (a word at 0x220c where gen has a pointer), Node, Context, Owner_e5330, the 0x160c views and the
  0x1d58 .. 0x1da8 views. Typing gen's 0x1c74 .. 0x2074 block from them comes next.

## decl1 (2026-11-20): start-up declaration stops (find1/2/3, S11, Q5)

- 17 TUs, 14 equivalent blocks re-proven (ledger lines in this commit). Details in docs/journal.md (2026-11-20 decl1).

## decl1 (2026-11-20): fight::Context record, 0x00203e90 callers, `target` renames

- 7 TUs plus include/decls/fight_context.h. Re-proven: 0x00236840, 0x00206320. MSVC clean, x64 gate ok. Wine pair and
  native count are in the commit message.

## decl1 (2026-11-20): FUN_<addr> renames of overloaded definitions; string-hash declarations

- 51 files (28 rename TUs, 23 hash files, include/game/global.h, CWorldStreamManager.cpp). Re-proven (MSVC + --wine):
  11 equivalent blocks whose view changed. The x64 gate is ok (whole tree, global.h). The Wine pair and the native
  count are in the commit message.

- decl1 (2026-11-20): the two no-prelude iso TUs now include compat/ptr.h and declare 0x002672f0 with hulk_intptr (code, --wine and view hashes unchanged).

## gfx1: the native graphics backend (2026-11-20)

- `native_mac.py link --ld --gfx` links the pddi backend natively (docs/native-mac.md section 12): the front end as an
  MS-ABI group (tools/native_pddi.py), the bgfx sink and the C bridge (src/platform/sdl/pddi/bgfx_bridge.{h,cpp}) on the
  host's bgfx (Metal + noop), d3dCreateDevice 0x0031ba60 bound to `hulk_pddi_create_device`. The pddi objects' operator
  new / delete take the host heap (GFX_CXX, as wine_link's): through the game's heap (0x00266e00) our bigger objects
  exhausted the heap the effect queues allocate from, and the out-of-memory callback DAT_00527f64 is a 4-byte item that
  holds a truncated function pointer natively (data typing: on the stop list).
- Wine image: unchanged (bgfx_bridge.cpp is not in its source list; every other edit is `#if HULK_PDDI_NATIVE` or keeps
  the 32-bit code). The 16 pddi-win32 objects built from this commit's sources are byte-identical to HEAD's, and the
  linked image is too: Wine builds 103655 (the slot-type commit) and 103656 (this one, `--pddi-src` of its own objects)
  give the same hulk-strict.exe (sha1 c5e3560d0452...), as does the slot-type commit's proof 103657.
- `wine_build_job.py submit --pddi-src DIR`: a private pddi-win32/obj (`HULK_TP_OUT=OUT tools/wine_gfx.py pddi --target
  win32` run in the job's workspace, stamped from its sources), as --sdl-src; input_guard names the flag.
- Slot types the stand-ins and the game disagreed on natively (a float and an int travel in different registers), now
  agreeing in gen, the tree and the backend: the prim buffer stream's Position / Normal / UV (slots 0, 1, 11: floats),
  the context's EndPrims stream (slot 31: a pointer), the framebuffer effects' overlay / colour-correction / bloom
  settings (slots 1, 4, 8: floats as 0x003225c0 / 0x003239e0 / 0x00322cd0 read them), the skinning bone matrix (slot 5)
  and the vertex program's buffer (slot 5): pointers; the context's slots 22 / 37 (a matrix, a light: pointers);
  float results as `pddi_freg` (double natively).
- Headless start-up (`HULK_GFX_RENDERER=noop`, HEAD + start-up fixes in a private kit): device, display, context and
  bgfx Noop come up; World init's effect queues (CDecalQueue's prim buffers, CLightQueue's shader, CMotionTrailQueue)
  pass. Stops found and fixed on the way: the shader factory's slot 11 view took the name as `int` (0x0028edf0), the
  Entity constructor it calls carried no address (`BaseInit`), CMotionTrailQueue's view padded the container record
  with 32-bit pads (its flags overwrote the groups pointer, 0x00283730). Next stop: MyFileStream::vfunc_1 / W_1fad00's
  copy constructor reads a truncated pointer (0x001fad00).
- Stop list (start-up lane): CB_001f30e0's Lua argument codes (0x001d04d0 compares typeid(char*) with the game's
  type descriptors: natively the strings arrive as 'b' cells, 0x100000001 = two `true` words); with ASLR off start-up
  takes another path and stops in the front end (Obj_dddc0 with a null `this`, 0x000fc060's FEThings constructor
  missing): an address-ordered container or an uninitialised read; DAT_00527f64's width.
- C3-C7 (11-20): the stand-ins' slot args (C3), data type descriptors as rtti_td + the runtime's `__ptr64`-blind type
  compare (C5), allocator / constructor declarations as defined, a fight node's words and FEThings' size (C6), the
  front end's string table as one record (HulkFEStringTable, C7). Headless start-up then runs through the front end.
- C8: 0x00025a90 constructs CCharacterTemplateManager through `struct FUN_00047890` + placement new (drive1's pattern;
  a member spelling bound nothing natively) and the definition takes the owner as `void*`. Fight's list nodes are
  fight::Context (decls/fight_context.h): 32-bit pads put `next` and the two tables early natively (unk_232780's
  Entry, Condition/Track's Node, Context's 0x00236760 / 0x00236790 / 0x002367c0 / 0x002367f0, which now probe through
  decls/loaders.h's FUN_00231160). The node lookups 0x00236790 / 0x002367f0 return the factory as hulk_intptr and
  take the key as two words, as defined; the visitors take and return pointers (the casters' slots 0 / 1);
  0x00236ac0 takes the name as `const char*` (an `int` parameter refused all ~100 callers natively); 0x00236940 has
  its callers' one parameter. The extern "C" `lookup` stood for seven functions (the map lists it as ambiguous): six
  sites now carry their target's address name. Checks: whole-tree verify 105738-105745 + 105753 clean (gen probe 0
  problems), x64 gate ok (105747), 0x00047890 / 0x00025a90 re-proven (105600/105601, 105608/105609, hash 105751),
  Wine control 105471 / proof 105752: GATE ok.
- Next stops: the ambiguous callee names (74 in the binding map: `postInit` in every fight caster's vfunc_1, `Find`,
  `Check`, `alloc`, ...): decl1 takes the family as a generator; 0x0023d420's `Find` is the current stop.

## gfx2: native start-up, continued (2026-11-21)

- C9 (gfx1's batch, landed by gfx2): ambiguous callee names take their targets' addresses (`postInit` in every fight
  caster's vfunc_1, the 0x002343e0 / 0x00236ac0 lookups' `Find` / `find` / `Lookup` / ...); ConditionFactory 0x002343b0
  on pure3d::Entity's words; the lookups' names and results pointer-sized. Headless start-up then runs through every
  engine and fight registration into hulkfight's tracks (next stop: JointTrackerTrack_3_26's 0x0017d610).
- C10: fight's registration adds 0x002367c0 / 0x00236760 are declared as defined, `bool FUN_<addr>(void*)`; their
  `void`/`int` prototypes bound nothing natively, so no track or condition reached fight's tables (generator
  build/gfx2/scripts/gen10.py). 0x00236ac0's prototypes return a pointer and take the name as one. The
  __RTDynamicCast stand-ins call the CRT by name, as in ren2's batches (gen11b.py; natively only the CRT names reach
  the runtime's cast). The casters' accept slots, and the casts declared with an int object, keep the pointer
  pointer-sized. Then three layout fixes: the encounter map's set-up 0x00230b60 on decls/tree_map.h, 0x00086ad0 on
  HulkGame, and the drive-error callback 0x0008e090 (vftable, then six flags). Headless start-up then runs through
  every fight registration, CEncounterGenerator and CTriggerVolumeManager into the game loop (0x00087630 /
  0x00086450). Next stop: 0x00090790 (CStatsManager's measure) reads DAT_004dd700's +0x20 manager and its +0x124 /
  +0x10 words through 32-bit pads. They need a CActorManager record, which is ckpt1's follow-up (A) too.
  0x00086630 (a replay pin) still has 32-bit pad views.

## nat2 (2026-11-20): free calls by name, operator new and LoadObject's operator delete defined

D131/D133/D134/D135 (see docs/journal.md 2026-11-20 nat2). Natively the game's `operator new` (`??2@YAPEAX_K@Z`) and
`operator delete` / `delete[]` and content::LoadObject's members are strong tree definitions; no free call binds by a
name that carries an address any more. Unbound counts: see the commit message (control and proof snapshots, own maps).

## gfx3: native start-up, continued (2026-11-21)

- C11: the World's and CGame's 32-bit pad views as pointer words. Every word of the World (decls/managers.h
  HulkWorld: vftable, 21 managers, f58; 32-bit 0x00..0x5c) and of CGame (HulkGame, 0x00..0x50) is a pointer, so a
  view's `char pad[N]` in that range is `void* pad[N/4]`: the same 32-bit layout (MSVC code, code hashes and checker
  views unchanged: verify reports no code_changed / view changed, so no re-proofs), the native word offsets. The
  generator build/gfx3/scripts/worldviews.py rewrote 252 pads in 124 TUs' `struct World` views (only TUs whose every
  other `World` reference is DAT_004dd700: 46 TUs where the name stands for another object, such as the physics world
  DAT_00554c10, or is passed as a parameter, are left for hand review). By hand: the game loop 0x00087630 (CGame,
  its World and CGame+0x18 views), CGame's frame update 0x00086980 (its stats update 0x00090db0 ran on HulkGame+0x24's
  manager, so 0x00090790 measured the player through garbage stats), CTimeManager's getters and loop helpers
  0x000863e0 .. 0x00086da0 / 0x00086790 / 0x00086cb0 / 0x000872a0, the GS TU's 0x000873a0 / 0x00088940 views, the
  World update 0x00088b80, 0x00090790's World view (parts[7], the actor manager), and CHapticControllerManager's
  views 0x000afe10 / 0x000afe80 (vftable, two flags, the controller: `char pad[5]` read the controller inside the
  flags' word natively).
- The actor manager (CActorManager, constructor 0x00025a90, 0xd40 bytes, World+0x20): its views (about 60 in
  unk_0240b0.cpp) disagree natively about its words: the constructor's Thing_25a90 has three pointers first, others
  `char pad4[8]`, the main actor at +0x124 is written by 0x00025e50 through `char pad[0x124]` (native 0x128) and
  zeroed by the constructor at native 0x130, the world pointer at +0x00 is stored by 0x000243f0 as an `int`
  (truncated natively), and raw offsets (`this + 0x228 + i * 8`, `+ 0x590`, `+ 0xc10`) index its tables. A record
  needs all of them converted at once (ckpt1's follow-up (A)); a record only some views use would make native worse.

### sweep3, allocsize batch 4 (2026-11-20)
- gen records from the original's code. VertexOffsetList is 0x30: the constructor 0x002c8460 and the copy 0x002c84a0
  hold a flag word, a count and eight array pointers, and gen had 0x58 from misattributed words.
  SpriteParticleEmitter::EmitterBlendState is 0x4c (17 channel pointers, 0x002d4040) and OverLifeAttributes 0x30 (a
  count, a word and eight table pointers, 0x002d5640). PrimGroup's words 0x44..0x50 (its constructor 0x002df4d0)
  move from PrimGroupOptimized, PrimGroupStreamed and VertexAnimPrimGroup into gen PrimGroup; the 32-bit and native
  sizes are unchanged.
- Allocation sites by these records: ParticleSystemLoader.new_throw, unk_2e1960.new_plain (its 0x60 allocation is a
  PrimGroupStreamed: 0x002e01d0 sets vftable 0x42fc04), DefaultFrameControllerHandler.new_plain's Expression/Light
  controllers, and CKeyPoseAction (gen choreo2::AnimationDriver). The PhysicsInstance view 0x002fc990 now takes gen's
  size. The two TUs held for nat2: GameStateCondition's six action allocations by gen size, and
  CTriggerVolumeManager's CLocator element view (sizeof(::CLocator), 0x40).
- Parked: CFightParamsCollision rebuilt to 0xb0. 0x000437a0 and 0x0001e870 allocate a literal 0xb0, which is 0xc0
  natively, so the x64 gate fails with a new `layout`; they need sizeof fixes and re-proofs first
  (build/sweep3/RESUME.md).
- Native env (gfx3): a fresh snapshot from Wine control 108326's lineage (clang probe + binding map of HEAD), compiled
  natively in 12 queue shards (build/gfx1/scripts/nmshard.sh) and linked locally (build/gfx3/nat/step.sh). The shard
  merge must merge report.json's `inits` too: only the first shard's list left three dynamic initializers out, and
  the audio om types they construct had null vftables (0x002407a0).
- C12a: 0x00087630's "is the game still running" call 0x0008db20 and its callee 0x0008ed50 (an ICF'd `bool X::f()`
  `return true`) are declared as defined (`extern "C" bool __stdcall FUN_0008db20(hulk_intptr)`, `extern "C" bool
  FUN_0008ed50(void*)`), as is 0x0008db80 (`unsigned char`). Their `int(int)` / member / `bool` spellings bound
  nothing natively, the missing stub returned 0, and the loop quit with mode 8 on its first frame. 0x00087630 was
  re-proven (108611 / 108612, hash 108614; --x64 108613 view_trusted). include/decls/actor_manager.h is the
  CActorManager record (no TU includes it yet).
- Native stop now: 0x00024800 (from 0x00086cb0) reads the actor manager's world through a pointer that 0x000243f0
  stored as an `int` (truncated). Converting the manager's ~70 views onto the record is the next batch
  (build/gfx3/actor-census.md). Other unbound callees of 0x00087630: 0x00086a40 (declared `(float)`, defined
  `A_86a40::Run(int)`: the frame time travels as int bits through its callees), 0x001d1160 / 0x001d15d0 (script
  handler; member spellings of a fastcall / an owners stub), 0x001eb2a0 (sound update), 0x000879c0 (the copyright
  wait, a member spelling of a free function).

## decl1 (2026-11-21): batch K, callee declarations in equivalent blocks

- 55 TUs, 52 equivalent blocks re-proven (MSVC + --wine), CSoundSystem 0x001f1c80's free as operator delete (free-name
  baseline 2 -> 1). The x64 gate is ok. The 29 allocation-size `layout` blocks this would have exposed are held out.
  The Wine pair is in the commit message.

## gfx4: native start-up, continued (2026-11-21)

- C12b: CActorManager's views on its pointer words (one batch, D172). The record is include/decls/actor_manager.h
  (HulkActorManager); the views keep their own names and split their 32-bit pads at the six pointer words (`void*
  hulk_am_XXX`), so the 32-bit layout, MSVC code and checker views stay as they were. Internal: gfx3's unk_0240b0*.cpp
  views and the owners.h manager stubs. External: build/gfx4/scripts/amloc.py finds each function's World view
  (DAT_004dd700's type, nearest before the block) and the manager view at its +0x20; wfix.py spells the World's
  `char` pads in 0x00..0x5c as pointer words (C11's rule, for the views C11 left: CCharacter, CWeaponCollisionTrack,
  EffectAction, CSPListener, ...), and gfx3's amfix.py splits the manager pads. 134 functions in 60 TUs; by hand:
  0x000145b0's Root_149b0, CWeaponCollisionTrack's Manager / Provider / Game_65b80 / Root_65c10 / Manager_65c50 (all
  bound to 0x004dd700), 0x000a1930, 0x001a8ee0, 0x001aa8e0 (its manager view was named `World`), 0x001ab1b0, 0x00036a20,
  0x000c8490 / 0x000c84e0, 0x000e6e90 (a second `Context`), 0x000e6f60 (raw `obj + 0x124`), 0x00043350 (read the
  manager through the character view Unit_43350), 0x001825f0.
- Callee types as defined: 0x00029b50 / 0x00029bb0 / 0x00029c00 take the key reference as a pointer and the value as a
  float, 0x00025590 two name pointers and a float, 0x00025240 a float; their callers 0x00151fd0, 0x00152210,
  0x00184940, 0x00184b00, 0x001da350, 0x001d8cd0, 0x001825f0, 0x00016680 / 0x001445d0, 0x00172220 pass them so. Int
  words that hold the main actor (0x0009d1b0, 0x00151fd0, 0x001afba0) are pointers.
- Native: past 0x00024800. Start-up now runs the game loop through 0x00086cb0 and stops in a hang (90 s, main thread
  in the loop; unbound callees from 0x00086cb0: 0x0023f720, 0x0023f760, 0x001b93a0).
- C13 (gfx4/gfx5): the frame time as a float from 0x00086a40 into its callees (0x000af3c0, 0x000b0080, 0x000d6c30,
  0x001eb2a0 (float, bool)); see the commit. 0x000c5180 stays unbound (its a3 needs Menu_c5180 records).

## gfx5: native start-up, continued (2026-11-21)

- C13 (with gfx4): the frame time as a float into 0x00086a40's callees (2332f2b08).
- C14: the game loop's frame callees: 0x00086a40's eight callees named by their addresses (plan_link binds no other
  name), 0x00086cb0 on CGame's pointer words calling 0x001b93a0 / 0x001b7d10 as defined, the debug object's
  0x0023f720 / 0x0023f760 as members (their missing stub had switched off the simulation, the frontend, physics,
  lighting and vsync natively), 0x001d1160 a member taking the frame time. Native env: build/gfx5/nat (the C13
  proof's snapshot compiled in 12 shards; build/gfx5/nat/step.sh links in build/gfx5/w5 and runs headless noop).

## gfx6: native start-up, continued (2026-11-21)

- C15: gen CPhysicalController typed from its constructor 0x000b23c0 and 0x000b0a50's two calls: `Names {count,
  data}` lists (f_58..f_2f8, f_478, f_480), the 4-point nodes `void** f_358[11]` / `f_3e4[13]`, `Axes {point[2][3],
  button[2][3]}` f_384 / f_418, the device f_10, the callbacks f_4a8 (32-bit size unchanged, 0x4b0). Every view in
  CPhysicalController.cpp and unk_0b0440.cpp derives from it; the constructor and destructor are explicit functions
  storing the game's vftables by address (0x00406088, 0x003f6098) and constructing / destroying the cells by their
  native size. 0x000b30c0 takes the Names list and the Axes rows (it read counts at a stride of two ints and a
  pointer/int union). 0x000b06e0's cell is {int, char*}. The native crash in 0x000b0cf0 (32-bit `this + 0x3e4`) is gone.
- Same stop: 0x000af170 (InputTracker) read CGameController's source at `pad0[8]` (natively the reference count): now
  gen ::CGameController's f_08. 0x000d6c30 read COverlayManager's view and its camera at 32-bit pads: now
  HulkOverlayManager / HulkView.
- Native stop now: 0x00207410 (CWorldStreamManager, Player_207410's `pad0[0x578]` / `pad588[...]` views) passes a
  32-bit-offset word to 0x00266710. Next (C16): the ~20 manager views of CWorldStreamManager.cpp onto
  decls/managers.h's HulkWorldStreamManager / HulkWorldMemoryPool (the constructor 0x00208210 already is).
- Local iteration after a symbol change: the snapshot's report.json carries the address -> 32-bit symbol table that
  binds callers (D117); rename the definition's old symbol there and in a private copy of the map
  (build/gfx5/nat/maps/bindings-c15.json), or the caller stays `missing` ("definition without a unique 64-bit symbol").

## gfx7: native start-up, continued (2026-11-21)

- C16: CWorldStreamManager.cpp's ~25 views of the manager and its 22 pools are sized by decls/managers.h's
  HulkWorldStreamManager / HulkWorldMemoryPool: TU macros HULK_WSM / HULK_WMP / HULK_WMPS (a pool word from the state
  byte, for the views that index the pools from +4) / HULK_WSM_POOL give the record's offsets (clang
  `__builtin_offsetof`, MSVC's `&((T*)0)->f` form, which rejects `pools[20]`), the views' pads are sized by them, and
  HULK_WSM_AT / HULK_WMP_AT / HULK_WMPS_AT check every word's offset on every build. A pad starts at the end of the
  view's previous word: natively `selected` -> `game` and `ids[20]` -> `faa0` have alignment gaps. Every block's MSVC
  and clang code and checker view are unchanged (no re-proofs; the Wine image of the TU is the same). 0x002042a0 and
  0x00208820 stay on gen ::CWorldStreamManager (natively 32-bit pads): casting their `this` to the record reads past
  gen's native size under `--x64` (fail:layout). The native crash in 0x00207410 is gone.
- Native stop now: 0x001e95c0 (CSoundSequence.GS.cpp, Target_1e95c0) reads the sound resource manager (RTTI
  CSoundResourceManager, 0x524 bytes, 0x001f1270 allocates it, DAT_004e3690) at 32-bit offsets: 100 sequences at 8,
  200 clips at 0x19c, 20 mixes at 0x4c0, the current mix 0x514, the inventory 0x518 are pointers.
- C17: the sound resource manager (RTTI CSoundResourceManager, 0x524 bytes, 0x001f1270 allocates it, DAT_004e3690)
  is the record include/decls/sound_resources.h HulkSoundResources (only the 7 sound TUs include it): 100 sequences,
  200 clip entries, 20 mixes, the current mix, the clip inventory (pointers), their counts. The views in unk_1e8710,
  CSoundSequence(.GS), CSoundResourceManager, CSoundSystem, CSoundRealTimeManager.GS and CSoundVoiceManager size
  their pads by it (HULK_SRM / HULK_SRM_AT, as C16); 0x001f1270 allocates sizeof(HulkSoundResources). No 32-bit
  code or view change. The native crash in 0x001e95c0 is gone and native start-up presents its first frame
  ("frame 0 presented (0 draws)", noop renderer).
- Native stop now: SIGSEGV at 0x20 in 0x00293ef0 (pure3d view set-up, `Target : HulkView`) called from 0x000bdd60
  (Menu_bdd60, unk_0bc1e0.cpp): most likely a view pointer the frontend reads at a 32-bit offset (null `this`).

### decl2 batch C1 (2026-11-21)
- Four of gfx1's six `missing-continue` constructors are fixed by records that store game vftables by address, with the base
  constructors called by address: the script_bind.h closure in 0x106e90 (0x94fb0/0x1e7470 held out); Bank, Camera and ZeroBlock.
  Allocation-size views are now gen sizeof for 0x56b30, 0x1328a0, 0x139710, 0x23ce70, 0x23d780 and 0x23de30.
  Native unbound (mac): 9571 -> 9558 (control 110325 / proof 110461 snapshots).

## gfx8: native start-up, continued (2026-11-21)

- Wine pair for gfx7's C16 + C17 (landed without one): control 110761 (64f92ee0b), proof 110858 (d3e787489,
  seed:110761), studio, play3 to 60000: ckpt_gate --require-ref GATE ok (ref: ok), 2010 common frames, 0 differ.
- C18: CFEManager's views in unk_0bc1e0.cpp (10 views of 0x000bc1e0..0x000bdd60) are sized by decls/managers.h's
  HulkFEManager (TU macros HULK_FEM / HULK_FEM_AT, as C16); the record's f30 / f38 / f3c / f54 are pointers (the XBE
  reads through them or calls methods on them; CFEManager.new_plain.cpp's constructor view follows). CSubtitleManager's
  views in unk_1bddc0.cpp (its stm_ script functions, 0x001bdf00 that the FE manager calls) on HulkSubtitleManager
  (HULK_SUB / HULK_SUB_AT); gen owners::Thing_1bde50 (0x001bde50, the same manager) spelled with the record's words.
  The pure3d context (DAT_0052c2b4, gen owners::X_28f9a0) views with 32-bit pads in 11 TUs spell its words
  (refs, helper, then f08 / d / context): 0x00293ef0 and 0x00294080 wrote the current view and 0 over the context's
  helper natively, and 0x0028fa40 then called through garbage. HulkSoundResourceManager is renamed HulkSoundSystem
  (0x001f1270's object is CSoundSystem, the singleton DAT_004e370c; the 0x524-byte manager it allocates is C17's
  record). 0x000bce10's local text object (`char storage[36]`, natively 0x28 bytes) is sized by gen
  owners::Obj_f79a0 and pointer-aligned: with the FE manager's words in place the --x64 harness reached it and the
  constructor overran the frame (crash64). No MSVC or clang code or checker view change.
- Native (noop renderer) after C18: start-up passes the front end's set-up and runs the main loop (Lua GC, controller
  polls) presenting frames with 0 draws (4.2 M presents in 60 s: nothing paces or draws yet). Unbound calls seen
  there: 0x0028faf0 through the Pipe / Stats_1b93a0 views (its definition is Target_28faf0::run), 0x0023f770,
  0x00293d40 / 0x00293da0 (View), 0x002bdf90 (a vftable stub). 0x0028faf0's callers declare `(int)`, its
  definition is `Target_28faf0::run(bool)`: declare as defined. unk_0b4cf0.cpp's Temp_b8860 has the same 36-byte
  text buffer.

## render1: native replay harness (2026-11-21, D187/D192)

- Native replay of play3 (noop renderer) reaches the replay start-up ("replay: flags 0x3ecd tweaks 0x3 seed 0x1234")
  and stops before frame 0 in game code (gfx9): Owner_f7850::Cleanup from Thing_1bde90::target reads 0xd0100000eb8 at
  the subtitle manager's +0x48 (two 32-bit words); owners::Thing_1bde50's Prepare / Finish are really 0x000f6fe0 /
  0x000f7110 on the FE overlay class and bind to missing stubs natively. The non-replay start-up (no skip-intro) does not
  take this path.
- Landed: the per-caller relocation retarget (tools/macho_retarget.py), hooks in vftable slots, the pad-poll and no-fmv
  hooks, the native HULK_CKREF writer, tools/native_replay.py (docs/native-mac.md section 13).
- Metal (shelved): the shared host SDL has no video; a private video SDL (HULK_MAC_SDL) gives a bgfx Metal window,
  600 frames presented, 0 draws (bgfxContext slots 106 / 107 are stubs), no crash. HULK_GFX_FRAMES's exit loops
  on hulk_host_ExitProcess (unbound from platformAfterFrame).

### render1 C2 (2026-11-21)
- render1 C2: the probe's HULK_PROBE_LAYOUT64 switch (off; World+0x58 natively 0x0cc7c620_0000000b), the link's
  probe-layout check, macho_retarget restricted to code/data. Side effect of C1 (f335dc2e4): the no-fmv entry hook
  binds QueueMovie's callers natively (before: missing stubs), so start-up may queue the intro movie and reach the
  subtitle stop (gfx9).

## gfx9: native start-up, continued (2026-11-21)

- C19 (gfx8's): 0x0028faf0's callers declare `(bool)` as defined.
- Draw path: 0x00293d40 / 0x00293da0 (translate / scale) and 0x0022be60 take floats; their callers declare floats
  (fields retyped where only passed on; `HULK_TYPE64(int, float)` + `HULK_FBITS(x)` (compat/ptr.h, new) where a local int
  copy keeps the word in a register, so MSVC's code is unchanged). 0x002bdf90 SpriteObject::vfunc_8 has its block (the
  5-byte jmp to 0x002a41e0: natively the slot was the hulk_x_ stub). 0x0022d180 is a member (Normal_22d180), as every
  caller calls it. pddiBaseShader::vfunc_5 (0x003279e0) and the SDL shader's slot 5 take the value pointer-sized (a
  texture: natively truncated, setTex faulted).
- Debug object 0x004dd6e8: 0x0023f770 / 0x0023f790 are its members (0x0023f790, the time dilation's default 16,
  returned 0 natively).
- Subtitles: CSubtitleOverlay (0x001be170) on decls/managers.h HulkSubtitleOverlay (was a TU-local polymorphic stand-in);
  the string tables and the overlay are allocated by their records' sizes (288 / 308 overran natively); CSubtitleManager's
  views in CSubtitleManager.cpp (0x001be0e0, 0x001bfc30, 0x001c06f0, 0x001c0360, 0x001c0650, 0x001c0a40) spell
  HulkSubtitleManager's words; Thing_1bde50's string-table calls carry their addresses (Prepare / Finish were unbound:
  plan_link binds only names with an address); gen C_f6fe0 spells the string table's words.
- Left unbound on purpose: the audio mixer (0x00243090 -> 0x00242f90 / 0x00242860) and voice lists (0x00257ec0 /
  0x00257ee0 from 0x00240f50): binding them runs 32-bit-shaped audio records (DAT_004e5cac is an `int` holding the
  mixer pointer; 0x00242bd0 builds the AudioMixer with int words; the pools are sized on 32-bit) and crashes. They need
  their own records pass.
- Frame pacing: sdl_platform.cpp platformFramePace already paces like the Xbox (HULK_FPS_CAP); off for noop / replays.
- CFEManager: FrontEnd_c1790 (0x000c1790) reads the subtitle manager and the language at HulkFEManager's offsets (its
  0x5c / 0x1bc9 pads put them in the record's pointer words natively: the replay path's crash in 0x000f6fe0).
  CFMVManager: Player_1b7d10 (0x001b7d10) spells HulkFMVManager's words; the record's f128 is a pointer (the status).
- Not yet bound (C21, D197): 0x00269170's GetTime / Poll (no address names): the plain start-up never polls the pads.

## recs2: records for the native replay (2026-11-21, D187/D196)

### recs2 C1: the scenario manager, the World's views, the probe's flow and mission tags
- gen CScenarioManager hid two pointers in `_pad_04[8]`: f_04 is the World (0x001cfb20 stored it through `int f4`,
  which truncated it natively) and f_08 a pointer 0x001cd3d0 stores and 0x001cd220 / 0x001cd410 call through. They are
  now `void* f_04; void* f_08;`, so the native layout is the 32-bit offset + 0xc from f_0c on (f_0c 0x18, f_1194 0x11a0).
  Every scenario-manager view in CScenarioManager.cpp / .GS.cpp and owners.h (C_1ccb80, Obj_1cd3d0, Thing_1cd650,
  Obj_1ce020) starts with the vftable, f_04 and f_08 words. Raw `this + 0x...` offsets go through the TU's HULK_SM(o).
  0x001ccc30's combo-timer word is `int`: a `void*` at 0x11a8 wrote 8 bytes over f_11ac natively.
- World / CGame views in those TUs (pads up to 0x54 in the all-pointer ranges) are `void*` words.
- owners::A_88e40 (0x00088e40, called every frame from 0x00087630): its flag at 32-bit +0x9c read a byte of a manager
  pointer natively (parts[18]'s high half), so the sim saw a "world name set" every frame. Now name / flag sit on
  HulkWorld's words. 0x00088e10 (the name setter) is a HulkWorld-based record (was X's 32-bit buf over parts[]).
- render1's World+0x58 garbage was not the World: the crash at hulk_probe_frame+0xd5c was the actors tag reading the
  actor manager's handle list at 32-bit offsets once LAYOUT64 gave it a native `am`. ckpt_probe.cpp's HP_ACT_AM keeps
  the actors walk off on 64-bit (the 32-bit preprocessed file is identical), and replay_native.cpp turns
  HULK_PROBE_LAYOUT64 on with {0x40, 0x58, 0x18, 0x11a0, 0x11a4, 0x11a8} (the link's probe-layout check: ok).
- Native play3 replay: flow and mission are now compared. The reference's flow hash solves to boot step 6 at frame 0
  and 0 from frame 1. Natively the boot step stays 6, because 0x000c4220's caller (CFESoundManager.GS.cpp
  Menu_c5180::FUN_000c4220(int)) does not bind to the definition (State_c4220::update(Player_c4220*)). Handed to
  gfx10 (C20/C21).

## gfx11: native start-up past the first Lua calls (2026-11-21, D187/D205)

### C23: the Lua globals crash at frame 1 and the binding fixes under it
- The crash in 0x001dbd50 -> Object::target -> lua_rawget was not the globals table (L->_gt is a sane table natively):
  "constants" was never created because Object::target's callee 0x001d1980 was declared (const char*, int) against
  its definition (hulk_uintptr, unsigned char) and stayed a stub, so the next rawget read a non-table. And none of
  init.lua / physics / damage / config had loaded: 0x001d3c50 called gen's unaddressed `Thing_1d3c50::Load`; it now
  calls 0x001d3600 by its own name on owners::Object_1d3600.
- The run's `missing-continue` lines are the worklist (153 before the crash). Fixed by class:
  - 81 block-scope `void FUN_x();` declarations in the fight factories' vfunc_1 (14 TUs): MSVC 7.1 gives them the
    global name, clang `fight::FUN_x`, which no binding map has. Now `::FUN_x()` with a global declaration.
  - CActorManager Register's 34 registration helpers return void (declared void*: "result read, none returned"); 7
    Closure classes whose constructors were unaddressed are named by the constructor's address
    (`namespace c_<a> { class FUN_<ctor> ... }` plus a typedef: MSVC code unchanged).
  - 0x00088020: 0x00264c70 returns int natively (HULK_TYPE64), 0x001ebaf0 is a __stdcall (const char*) free function,
    0x000bb670 returns the language's address (now &HulkFEManager::f1bc9, not +0x1bc9); 0x000befc0's callers pass its
    bool third argument (HULK_TYPE64).
  - `extern int __cdecl _sprintf(...)` inside a namespace (CTimeManager.GS.cpp, CTriggerVolume.GS.cpp) is a C++ name
    that never binds to the CRT: 0x000879c0 formatted an uninitialised buffer into a file name ("art/\xe0...p3d").
  - Script bindings: Function0<float> (0x00087a90) and Function1 (0x00087b40) on hulk_script::ScriptFunction with the
    game's vftables by address (the local stand-ins had one-slot clang vftables: Lua's call through slot 2 jumped to
    garbage); Closure2's invoke 0x0002e620 calls the bound member function as one (a __fastcall pointer stood for it)
    on Function's fields (`char reserved[0x18]` is 0x20 natively), as does 0x0002f300's view.
- Link rule (lead Q1, rev5 approved with conditions): native_unbound.plan_link binds a reference R(ptr) to a definition
  R() (same result, or a void caller), never with sret / inreg on either side; the bindings are reported as their own
  class and listed under "worklist: one extra leading pointer" in the link report's address bindings (the callers are
  still to be declared as calling the free function). tests/native_host/native_unbound_test.py covers it.
- Native play3 now loads the start-up scripts and runs them until the next local script-binding stand-in (0x00203490's
  Closure1, CWorldCollisionManager): config/rtti-baseline.json lists ~600 such Function/Method/Closure stand-ins.

## nat3: the last native pass (2026-11-22, D221, mode D187)

### Where native start-up stands
- At HEAD natively, play3 matches frame 0 and crashes during the start-up scripts: Lua calls slot 2 of a local
  polymorphic Function/Method/Closure stand-in (clang's one-slot vftable), gfx11's stop. 244 such local script
  vftables remain in 37 TUs (3,297 local vftables in 953 TUs overall).
- A private diagnostic (never landed: native_mac retarget() pointing only the script stand-ins' local vftables at the
  game's by the Wine map) shows what the script_bind sweep buys. With it and this batch, native play3 runs every
  start-up script, enters the front end and loads frontend/art/screens.p3d through the content fiber: textures
  (DXTN), shaders and animations load; it stops in the skeleton loader (0x0027c140, a 32-bit pad view into
  Copy_263fd0). Still at frame 0 of play3: the front end's first load happens inside frame 0.
- Link inventory at HEAD (nat3's link report): 25,650 names bound by address; ~5,400 callee names left unbound for
  IR mismatches (1,544 pointer / int argument, 1,068 argument count, 535 float / int, 429 data size, 346 i32 / i8,
  317 result i1 / i8 ...), 3,487 unaddressed C++ names, 1,038 game vftable slots without a definition; 8,241 code
  stubs. Redirecting every local vftable to the game's (the whole 2,914 the map pairs) crashes earlier (0x00292560):
  the stand-ins' object layouts are 32-bit views, so a sweep needs records, not just vftables.

### The batch (all matches / equivalent blocks keep MSVC and clang code; verify 111506: 36 TUs, 0 errors)
- Script invokes: 220 Closure/Method/FunctionN::vfunc_2 blocks whose 32-bit source calls the bound function with a
  propagated signature (`(const char*, int)` for a `(float, float)` instantiation ...) get a HULK_PTR64 branch with the
  instantiation's own types and the dispatcher's natural-layout cells (script2's form; build/nat3/scripts/invgen.py).
  The 32-bit text is unchanged. 58 were skipped (already typed, or Vector / enum results).
- 0x00201be0 (wcm string setter): `(int)value` truncated the string natively.
- LoadStream.cpp: `LoadStream::Init()` was bound by position to two addresses (0x002640f0 in 0x002641e0,
  0x00263f50 in 0x00264430), so natively it was unbound: both calls by address names.
- 0x00086da0 (the frame step): `x->a()` (0x0008db00, the scheduler step that pumps the content fiber) and `tail()`
  (0x00086ad0) had no address names and were stubs: the content streamer was pumped 4 times in 40 s and the first
  load never finished.
- 0x002de210 DXTNHandler::vfunc_9 truncated the stream and texture pointers through `unsigned int`.
- ShaderLoader 0x0028f2c0: the Texture view's `char pad0[0x10]` -> the Entity's words (pddi texture at native +0x18).
- AnimationLoader 0x00289500 / 0x00289070: the loader views' pads -> HulkAnimationLoader's words (the heap id
  0x00266da0 received was a pointer's half; the channel table read a name's bytes).

### What is left (estimate)
- The script_bind sweep (244 local vftables, 37 TUs): ~1-2 lane-days with a generator (demangled instantiation ->
  game vftable from the Wine map, a HULK_PTR64 store after each construction or in the stand-in constructors).
- Then the loaders: ~190 files in src/ keep `char pad[0x14]`-style 32-bit pads in views of objects with pointer
  words; each loader touched by the front end and the first level is a stop like the ones above (each ~25 min of
  compile + 12 min link + lldb). The 5,400 unbound IR-mismatch callees and 3,487 unaddressed C++ names are each a
  potential silent stub on the gameplay path. GS_GAME natively is weeks of lane time, not days.

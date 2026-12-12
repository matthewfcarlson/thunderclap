# CLAUDE.md

Decompilation of The Incredible Hulk: Ultimate Destruction (Xbox, 2005) aimed at a port to the supported targets (x86-64
SteamOS, arm64 macOS, arm64 Android handhelds, x86-64 Windows 10/11 (user, 2026-12-12; ROG Ally X)), shipped as the wasm32 module AOT-compiled through
wasm2c. Every game function has verified source in the merged tree: byte-matched or proven equivalent; 254 headers are
`not yet verified` (mostly 5-11 B jmp slots, thunks and EH funclets with no source; see the jmp-slot rule in "Source rules
for all builds"). Current work is the wasm32 port, its apps (macOS, Linux/SteamOS, Android; wasm2c) and the remaster
(D252); the 64-bit native builds are shelved (user, D221, 2026-11-22; build/lead/native-parked.md). Read `README.md` for
status and `docs/wasm-port.md` for the current plan (`docs/roadmap.md` predates the wasm port). Run everything from the
repo root with `build/venv/bin/python`.

## Layout

- `src/game/`, `src/engine/`, `src/platform/xbox/`: the merged source tree, the source of truth since the merge-once flip
  (F = e68debc9d, `docs/merge-once.md`). One TU per recovered object; every function is a block
  `// 0xADDR NAME (SIZE B): matches|equivalent[/0xADDR.cpp]|not yet verified` with its `// sym:` pin and notes. **Edit functions here.** A `matches`
  block compiles (MSVC 7.1, `cl` 13.10.3077, via wibo) to the original's bytes; an `equivalent` block is proven by
  `tools/equiv.py` (`docs/equivalence.md`). Tree headers: `include/common.h`, `include/tree_prelude.h`,
  `include/{game,engine,platform/xbox}/`; `src/link-order.txt` is the link order. MSVC `$L` labels are pinned as `$L#k@owner`.
- Retired tools were removed (2026-11-18, clean1; last commit with them 945b0e1ab: tools/legacy/, the farm-era tools,
  migrate_data/name_unify/rn_plan/rn_transform/rename_ids, experiments/; 2026-11-29, wclean1; last commit with them
  3d2db694d: clone_matches, clone_equivalent, fix_relocs, format_matches, rn_map and the tools/native_*.py aliases of the
  wine_* tools; 2026-11-29, wclean2; last commit with them 259ef1d11: the native link tools (native_mac/elf/unbound/bind/
  pddi/local_data/linux_sdl, native64, macho_retarget, linux_sysroot), tests/native_host (but native_float_test),
  tests/android (but wasm_apk_replay.sh), tests/linux, docs/native-{android,build,linux,mac,unbound-plan}.md and the Moved
  stubs; the Wine multiplayer prototypes (lockstep_test, rollback_test, netshim); the Lua/seam inventories (lua_inventory/
  bindings/regs, seam_inventory, reach, narrow_scan, lint_floats, docs/seams.md, docs/lua-bindings.csv)). Kept because live
  code uses them: native_replay.py (wasm replays), native_float.py (wasm float passes), native_android_sdl.py (the Android
  app's SDL3), the native_{ffmpeg,fs,gfx,host,link,sdl,shim}.py Wine aliases, layout64.py, and tools/front64.py (the x64
  gate's native front ends, moved out of native_mac/native_elf). The per-function sources `matches/` and `equivalent/`
  were removed at merge-once (d) (2026-11-13; last commit with them f98940cf5, `git show f98940cf5:matches/0x....cpp`).
- `include/gen/`: the RTTI class headers, hand-maintained source since gen1 (2026-11-13; no longer generated). Edit
  them like `src/`; `tools/gen_headers.py --probe` checks every class's vftables, slots, base descriptors and sizeof
  (`config/gen-sizes.json`; `--update-sizes` records an intended 32-bit size change; `docs/headers.md`). The probe
  defines an out-of-line constructor only from a one-line declaration (`X(P...);`), and a constructor taking arguments
  needs defaults for the probe's `new X`. `include/decls/` (addresses, data decls), `include/compat/`.
- `src/platform/sdl/`: the SDL3 platform layer for the Wine build (and the shelved native ones): shims for XDK/CRT,
  audio, input, files, movies, pddi/bgfx graphics backend.
- `src/platform/wasm/`: the wasm port's host code: `host/` (scheduler, ring, x87, replay), `gfx/` (module-side app code:
  settings, co-op, hooks), `run/` (the runner: `run/app/` the app and its renderer passes, `run/net/`, `run/disc.c`),
  `android/`. Later paths `gfx/...` and `run/app/...` are relative to it. `net/worker/`: the co-op lobby Worker.
- `tools/`: all scripts. `tools/equiv_gen/` generators for near-identical function families; `tools/ghidra_scripts/`.
- `config/`: `splits.json` (object ranges), `data.json` (data inventory, no game bytes). `tests/`: checker, backend, wasm,
  net and Android/Linux tests.
- `.gitignore` covers built artifacts and game-derived content outside build/ and isos/ (wclean1): add a pattern rather
  than relying on care.
- `docs/`: design notes (`docs/journal.md` is the findings log). `build/` and `isos/` are local and ignored (compilers, Ghidra,
  venv, extracted disc, generated data TUs).
- Retired: the model farm (archived 2026-11-13, last commit with `farm/` ac307cc62; its MSVC 7.1 pitfall recipes are
  `docs/msvc71-pitfalls.md`), `hybrid/` (now only hooks for recording sessions in xemu on the hook-only XBE,
  docs/tasks/record-replay.md "The recording build"; patching our functions into the XBE is retired); a recording's VM snapshots hold the hooks it was recorded with, so probe references come from replays
  from boot (`hybrid_test.py replay --syncio --ckref`, about 50 min for play3; docs/checkpoints.md), build_tree's
  generation of the tree from per-function sources (its compile/check code is still used), the per-function briefs
  (`docs/agents/`, removed 2026-11-18), most of `docs/tasks/` (historical: they describe the pre-flip
  `matches/`/`equivalent/` workflow) and the fine-tuning/dataset lane (D124; last state b365e7087).

## Commands

```sh
# python = build/venv/bin/python
python tools/packet.py show 0xADDR               # asm, Ghidra hint and referenced data for one function
python tools/compare.py src/.../TU.cpp 0xADDR    # the function in its TU's object vs the XBE: MATCH or aligned diff
python tools/verify_relocs.py src/.../TU.cpp --addr 0xADDR --json   # references must hit the right symbols (status ok)
python tools/equiv.py src/.../TU.cpp 0xADDR --json   # differential execution; (re-)prove at 3,000 inputs (--inputs 3000)
python tools/equiv.py TU.cpp 0xADDR --wine      # the clang object the Wine build runs; tools/x87_order.py checks float order
python tools/equiv.py TU.cpp 0xADDR --x64 --json   # 64-bit object vs the 32-bit clang object (batches: tools/equiv64.py batch LIST OUT)
python tools/tree_tu.py check src/.../TU.cpp --relocs   # every function of a TU
python tools/tree_tu.py verify . --tus LIST [--head-only]   # + header probe if include/gen changed, data overreach; as a queue job, ship your edits or say --head-only
python tools/tree_tu.py pin .                    # after an edit that changes a function's symbol
python tools/tree_tu.py hash TU.cpp --proven MSVC.json WINE.json   # record a re-proven equivalent block's code hashes
python tools/tree_tu.py materialize --out build/tree   # local Wine-build input
python tools/progress.py --readme                # regenerate the README status table and docs/progress-map.svg (from the tree)
python tools/gen_headers.py --probe              # include/gen layouts against RTTI and the XBE (after a header edit)
python tools/data_inventory.py --check           # config/data.json must be what its inputs give (docs/data.md "Reproducing")
python tests/equiv/regress.py                    # checker regression cases (run after any change to equiv.py)
python tools/x64_gate.py check --changed-since origin/main   # 64-bit gate: --x64 on changed blocks; new layout/ptrtrunc/crash64 fails
python tools/tree_tu.py verify . --changed-since origin/main --relocs --x64   # verify, then the 64-bit gate
# wasm port and apps
python tools/wasm_inputs.py submit --name ME | fetch ID   # snapshot + binding map at one commit (HULK_WASM_SNAP/BINDINGS)
python tools/wasm_port.py compile [--only TU] && ... link && ... aot   # tree TUs -> build/wasm/hulk-aot (wasm2c)
python tools/wasm_app.py build | bundle --out build/<lane>/Hulk.app   # the macOS app
python tools/wasm_build_job.py submit|test|fetch ...   # queue builds and tests (## Compute)
python tools/native_replay.py run --exe EXE --frames N | check RUN.ckref --frames N   # play3 records vs build/ckpt/play3.ckref
python tools/front64.py ...                      # the native front ends the x64 gate's syntax pass uses
```

## Proof rules

`hash --proven` needs every mode's report of the block in the same call; a mode the baseline doesn't list still needs a
fresh run when its view moved. tree_tu wants 3,000 *compared* inputs (bool_ub / timeout inputs don't count): give such
blocks shards and a bigger `--time-budget`. Don't change a block's clang (or MSVC) code unless both modes will be
re-proven: the baseline is keyed by code hash, so an unproven mode whose code moved breaks materialize; for an MSVC-only
failure use `#if defined(_MSC_VER) && !defined(__clang__)` (wprove1).

Full bar (while the light landing bar, below, is in force, changed equivalent blocks may instead take `unproven-accept`):
an edited `matches` block must still MATCH with relocations ok. An `equivalent` block carries the hashes of its proven
code and of the checker's view of it (`// sym: NAME @msvc @wclang @vview`, docs/merge-once.md "Code hashes" and
"Checker views and the proof ledger"): unchanged code needs no new run; `check`/`verify` report `code_changed` or
`view changed` (failures) when an edit changed it, and it then needs a fresh promotable `equiv.py` run at 3,000
COMPARED inputs plus `--wine` at 3,000 compared (and `--x64` where the 64-bit build compiles it; a proof run keeps drawing
until 3,000 inputs are compared, so give big blocks a generous `--time-budget`), recorded with `tree_tu.py hash --proven`,
which also appends config/proof-ledger.jsonl (never write a hash or a ledger line by hand). Runs made with any
`EQUIV_ON`/`EQUIV_OFF`/`EQ64_OFF` switch prove nothing. A slow proof can run as N queue jobs: `equiv.py TU ADDR --json --inputs 3000
--shard K/N` for K=0..N-1, then `tree_tu.py hash --proven` on all N reports (they merge; a lone or missing shard proves
nothing, and the ledger line names every shard's job); the same --time-budget and no switches in every shard (D155c).
Shard reports merge only under the checker version that ran them (D181).
Every proof counts distinct compared inputs: an input compared twice (a directed phase rebuilding one) is compared in full
but counts as `inputs_repeated`, and the proof draws on to 3,000 distinct (integ6; older lines a few inputs short stand,
D160). `tree_tu.py hash TU --carry [--addr A]` re-pins a block without a run when only decls / pointee_sizes / bindings
entries the proof run never reached moved, under the same checker and an unchanged level 2 (D159); it never carries from a
line recorded before D159, and a carried line falls with its run line. A carry crosses a checker change only through a
`tree_tu.py epoch-mark` (identical selftests on every host, identical per-case regress facts read from the queue jobs by
id, the reviewer's approval of that specific change); `epoch-split` undoes a mark, and every carry across it stops proving. A 64-bit fix changes the source, never the 32-bit proof:
re-check both sides.
config/proof-ledger.jsonl is appended only by `hash --proven` (or `tree_tu.ledger_append` of a hash job's lines) and merges
with `merge=union`; to seed many blocks, harvest committed checkers' reports and run hash --proven in queue jobs at a
fixed commit (build/integ2/scripts/seed.py) (D84). Build a Wine proof workspace only after the last `hash --proven`:
materialize fails on a stale code hash, and only after ~20 minutes (D92, materialize).
The proof workspace's config/proof-ledger.jsonl must hold the hash job's new ledger lines. Re-merge your files onto the
current HEAD before a hash, proof or verify job or a Wine pair: a stale gen header silently reverts another lane's records
(integ4). An SDL/pddi-layer change shows the Wine image
unchanged when every pddi unit compiles byte-identical with the Wine build's i686 flags before and after, COFF time
stamp ignored (build/gfx9/scripts/pddicmp.py); `intptr_t` keeps i686's `int` mangling (D194).
A regress case run with a development switch (EQ64_OFF=postproof) doesn't exercise the production path: check the real
block too (integ5). `regress.py --jobq` ships every dirty file (read a failure's cause before blaming your own change) and submits 2-slot
jobs, which starve behind low-priority 1-slot work.
An interactive zsh does not word-split `$VAR`: build `jobq.py submit --files $F` lists inside `sh` scripts (an unsplit
list fails remotely as `ssh/remote exit 1` showing the file list). A queue job's `sh -c` command calls
`build/venv/bin/python`: bare `python` exits 127 on the hosts. `set -- $p` does not split in zsh either: read pairs with `while read a b`. A
ship list (`--files`) built before a hash job lacks its config/proof-ledger.jsonl lines, and verify then reports the
hashed blocks unproven: rebuild the list after every hash (gfx4).
Large additions to a header most TUs reach (records.h, owners.h) can change MSVC 7.1's code in TUs that don't use them:
run the whole-tree check before building on them, or put new records in a header only their TUs include (D74, D77).
A records.h, owners.h, managers.h or include/gen edit has not landed until a whole-tree `tree_tu.py verify . --relocs`
(queue job, all TUs) shows no `code_changed`, under the light landing bar too: it can flip other TUs' MSVC code, and
materialize then refuses `code_changed` for every lane (gfx10, c664c687f). MSVC 7.1 orders two equal spill slots by the TU's symbol-table state, so 0x00027930,
0x000b86b0, 0x001a9b10, 0x002e9c60 and 0x002ea3c0 flip between two proven variants when unrelated declarations change
(D139, integ3): re-pin them with `tree_tu.py hash TU --from-ledger --addr A` (no run; it refuses unless the ledger proves
that exact code and view in every mode).
Workspaces: a wine_build_job proof workspace is an archive of the current HEAD plus your diff: on an older base the files that moved
since travel as reverts (integ8). A private git workspace for queue jobs is a `git clone --shared` of the checkout (jobq bases a job on its
HEAD sha; a sha only an `init`ed private repo knows gives up with `git ls-tree` exit 128), and a job command writing
`job/x` runs `mkdir -p job` first (decl2). A wine_build_job/wasm_build_job `--workspace` is built from the checkout's HEAD at submit time (older overlay
files silently revert newer commits); record `hash --proven` from a queue job on the final files (audio1, D140). `git apply` inside an untracked directory of the
checkout (build/ included) silently skips every path: `git init -q` a private workspace first, or use `patch -p1`.
`jobq_equiv` / `equiv_batch` records carry no code
hashes, so `hash --proven` can't record them: prove with `equiv.py --json` runs. A gen include added to a TU can change a
block's checker view (0x5b280): re-prove view-changed blocks before landing (sweep2). A code hash follows a block's
references: prove and hash a block from HEAD plus your own hunks only, never from a TU carrying another lane's uncommitted
edits (fix126). `tree_tu.py pin` without records resolves a block by name and can pick another function of the TU:
after moving a block's function into a local record, pin with `--records` naming the definition's own symbol (sweep3).
When the checker pairs an
unaddressed operator name to the wrong call (`??_V` paired with 0x0008d6d0), add `// equiv-map: NAME = 0xADDR` to the block:
a mapping hint, not a relaxation (nat2). In `--wine` mode a directed input never patches the original's .rdata, even through a fuzzed
pointer (`rooverlay`; a run mostly of such inputs is `rooverlay_dominated`): a `--wine` difference on a strcmp/memcmp
against a literal, on an input pointing an argument into .rdata, is that rule's territory, not a source bug (integ9, 0x000b0a50). `// vclass: +0xOFF .?AVClass@ns@@ EVIDENCE` pins the
pop of the original's indirect call at entry+OFF: the checker requires every class of the RTTI family to pop the same N in
that slot, N allowed by the original's stack model, and EVIDENCE citing the object word's writers (function starts or
vftables); an unresolved line is `vclass_bad`, and a split is pinned only when it takes exactly N. Write one for each call a
`split_unpinned` run names (`split_unpinned_first` gives the input). vsplit/msplit pair our call with the original's by
slot (the n-th call through the same displacement, clang's `mov reg,[base+disp]; call reg` traced to its load); an
unpaired call takes no split (D177, integ10).

## Source rules for all builds

A 5-byte `jmp` vftable slot listed "not yet verified" is a real function: give it a block (`void X::f() { Base::f(); }` on
the record view; MSVC 7.1 emits the jump), or the native vftable holds a `hulk_x_` stub there. One
namespace-scope name standing for several objects (`gObj`) passes verify_relocs block by block but binds to one item:
write each block's own DAT_ name.
A caller's declaration must never become the same function as a definition in its own TU (MSVC inlines the call); keep it
a distinct overload, e.g. a `void *` or hulk_intptr parameter, which binds natively like the pointer.
An equivalent block whose `--wine` run faults on an unterminated local buffer (`ours fault:wild_jump`) may only have its
locals in another order than the original's frame: clang -O0 places locals in declaration order, the first highest;
declare them so the buffer overruns into the same neighbour as in the original (0x00279630, drive1 D141).
A float local the listing only loads and stores (`mov`, or `fld`/`fst` with no arithmetic) stays `float`; `hulk_freg` is
only for values computed in st. Under the Wine build's SSE code, write a product that feeds a sum the original keeps in st
as `(hulk_freg)a * b` (D80). Before calling a `--wine` difference float rounding, check whether only one byte differs:
a `bool` return that the original passes on as a raw byte (`al`) must be declared `unsigned char` (D112).
Write `((T*)dynamic_cast<ns::G*>((ns::S*)(p)))->m`: without the outer parentheses `->` binds to the cast (sweep2).
To call a vftable slot the original loaded before an argument's call (old table, new object), use
include/compat/hulk_vslot.h's hulk_slot / hulk_vcallN, never a local virtual (fix126). Wine-mode rooverlay exposes such calls
(`p->f(p->g())` reading the vftable before g): spell them with hulk_slot from a preloaded table (gfx5, 0x1b93a0).
MSVC 7.1 gives a
block-scope `void FUN_x();` inside a namespace's function the global name, clang the namespace's: call `::FUN_x()` with
a file-scope declaration.
`pure3d::X::~X() {}` standing for a `??_G` scalar deleting destructor defines nothing natively; write it as an explicit
function: the body by its address, then the free when `flags & 1`. On the port builds an empty `X::~X() {}` (or template
specialization) standing for a `??_G` whose original calls the destructor body by address also leaks: the `??_G` calls the
empty definition and the body never runs (wasm10: 0x00105e30's CPathAgent leaked a CMoveAgent and a golem, and the game
heap's layout diverged); write it in D114's explicit form. A `??_G` written as an explicit function keeps `X::~X() {}` (other TUs'
native code references `??1X`) and has `??_G`'s signature, `void* vfunc_N(unsigned int flags)` (D114).
The game's free calls are `operator delete(p)` / `operator delete[](p)`: 0x0008d330 / 0x0008d340 are their definitions
(unk_08ceb0.cpp); MSVC 7.1 predeclares only the scalar form, so declare `void __cdecl operator delete[](void*)` at global
scope. Never add a new name for the free (D115). The game's operator new / new[] are defined once, in unk_08ceb0.cpp, forwarding to
0x0008d690 / 0x0008d6d0, whose blocks keep their C names (address-named allocator aliases bind natively only to the `(int)`
signature); no TU defines a global operator new of its own (D131). content::LoadObject's operator delete / delete[] are
0x00263f30 / 0x00263f40 (both jump to the scalar 0x0008d330), static members of gen content::LoadObject defined in
LoadStream.cpp (0x263f30 `__declspec(noinline)`); a LoadObject descendant's deleting destructor calls
`::content::LoadObject::operator delete(this)` (D135, nat2).
The game's snprintf FUN_000964a0 is modelled by MSVC's rules (an output of exactly n characters stays unterminated):
never "fix" an unterminated stub buffer by always terminating it (D181).
All declarations of one C name in a TU are one function: write one `extern "C"` declaration per callee per TU, and when
an include/ header declares the name, use its prototype exactly (clang rejects a differing redeclaration natively even
where MSVC 7.1 sees `int` both times). An int that the definition receives as a pointer is retyped on the definition and
on every caller in one change (`hulk_intptr`/`hulk_uintptr` keep the 32-bit type and mangling; a field that stores it is
retyped too), or the callers still saying `int` stop binding. A TU marked `(tree_prelude.h: not needed)` (most iso_
TUs) has no `hulk_intptr`/`hulk_uintptr`/`hulk_freg`: an edit that writes them there adds `#include "compat/ptr.h"`
after that line, or the TU fails (`tu_failed`, which a summary of matches statuses misses) (decl1).
Script bindings (Function / Method<N> / Closure<N>) use include/game/script_bind.h's records (`hulk_script::ScriptFunction`,
`ScriptMethodN`, `ScriptClosure`, or a TU-local `VftOf` trait) with the game's vftables by address, never a local `virtual`
stand-in; their constructors are `throw()` so /GX TUs add no unwind frame (script1). Bound callbacks are members: a Lua closure calls
its member-function pointer with `this` in ecx, and a `__stdcall F(int)` that ignores `this` matches on 32-bit but natively
reads `this` as its argument; define `R CB_<addr>::FUN_<addr>(RTTI types)` and declare the same at the binding site. Never
name a helper `DAT_<addr>...`/`FUN_<addr>...` unless that is its own address: the checker resolves such names as
addresses (script2).

## Native 64-bit (shelved, D221)

**Native builds** (shelved, D221; restart list in build/lead/native-parked.md; nat3's last pass 0bd1ee785 stopped in
frame 0's front-end loads; no native lanes unless the user restarts them): `tools/native_mac.py` / `tools/native_elf.py`
(`docs/native-build.md`, `docs/native-mac.md`, `docs/native-android.md`). The link refuses a compile report with a failed
tree or data TU (`--allow-compile-failures` only for diagnosis). The unbound names (~22k per target at shelving) are fixed
in source by root cause, never by a link-time redirect of local vftables to the game's: `docs/native-unbound-plan.md`.
`docs/native-build.md` is the shared log of native batches (append under your own heading). Binding notes (nat3): a C++
name the Wine map binds by position can stand for different addresses at different call sites (LoadStream::Init 0x2640f0 /
0x263f50): natively it stays unbound, so write each call's address name. Script invokes whose source copied another
instantiation's argument types match on 32-bit but pass the wrong registers natively: give them a `HULK_PTR64` branch
(build/nat3/scripts/invgen.py).
A function only a 64-bit branch defines is named `FUN_<addr>`; native_mac and native_unbound bind callers to it by that
address, and 64-bit-only thunks call their targets by the targets' own names (D35). Several definitions sharing one
name in a TU (overloads `target(...)`) have no unique 64-bit symbol, so nothing binds to them by address natively:
name each `FUN_<addr>` (decl1, 0x00086380). Natively a call binds only through a name carrying the callee's address
(`FUN_<addr>` or an `_<addr>` suffix; `native_unbound.plan_link`): a view method named otherwise (`C10_86a40::F`) stays
unbound whatever the Wine map says, so name it `FUN_<addr>`. A caller's member call by an unaddressed name (`C20::F`,
`A::f8`) never binds natively: name it `FUN_<addr>` and add the 32-bit name to the binding map; a TU-local `g_xxx`
standing for a DAT_ is a separate native item: write the DAT_ name (gfx10). A free `__stdcall`/`__fastcall` definition whose callers pass
`this` never binds natively: define it as a member. The debug-settings object DAT_004dd6e8's 0x0023f760 (`bool (const
char*, int key, bool def)`) returns the default; unbound natively it returns 0 and turns off simulation, rendering and
physics (gfx5). A float the callee takes but a caller holds as an int word in a register: declare the parameter
`HULK_TYPE64(int, float)` and pass `HULK_FBITS(x)` (compat/ptr.h): MSVC and the Wine build keep the pushed word, natively
the float arrives in its FP register with those bits (gfx9, 0x00293da0).
When a block casts `this` to a record, declare the class as that record:
`--x64` builds `this` from the declared class, and an owners.h pad stub is read past its end natively. A .data structure whose
words point into itself (a tree's sentinel) is one records.h record: separate items are not adjacent natively. A constructor
called through a class named by its address (`struct FUN_<addr> : Record`) does not bind natively by that address: use
placement new and a binding-map entry with a `def` (drive1).
A source-local polymorphic stand-in for an object the code constructs gets clang's own (shorter) vftable natively:
construct a non-polymorphic record, store the game's vftable by address, and define the slots as plain members of
record-derived structs (a constructor / destructor view is an explicit member, `Construct(int)` / `Destroy()`, writing
`*(void**)this = DAT_<vftable>`; the eh vector constructor / destructor iterators 0x00011520 / 0x00013420 take
`sizeof(cell)`, never the 32-bit 8; gfx6, C15). An anonymous struct keeps a nested pointer struct's native alignment in
gen (D92, gen alignment).
A dynamic_cast / typeid compares RTTI names natively: the source and target types must carry the game's exact names
(`.?AVTextureLoader@pure3d@@`; gen classes or the game's namespaces), never a block-local stand-in (`@fn_ADDR@@`) or a
`Class_<addr>` rename, or the cast always returns null natively. The Wine link's ??_R0 leaf/suffix mapping hides this (B4).
The descriptors of non-class types are type descriptors too: built-ins and pointers (`.PAD`, `._N`, `.H`,
`.PBVCCharacter@@`) and enums (`.?AW4...`). config/data.json gives them kind rtti_td (data_inventory finds them by
type_info's vftable word plus a null spare); include/decls/data still declares them for the sources (`extern "C" char
DAT_x;`), and natively the link emits them as 64-bit descriptors. The native type_info compare ignores only the __ptr64
`E` (`.PEAD` == `.PAD`; tests/native_host/rtti_ptr64_test.cpp) (gfx1).
native_mac binds a call to a native CRT row only by a `FUN_<addr>` name or the CRT's own name, never by a suffix
(`check_00344e74`): write a __RTDynamicCast stand-in as `__RTDynamicCast(...)` with its arguments through hulk_uintptr.
Replacing a stubbed stand-in with its real callee can expose truncations the stub hid from the x64 gate (a pointer result
stored in an int): rerun the gate on every TU such a rename touches (gfx2: 0xe2130, 0xfdc40). Declaring a callee as
defined can likewise expose a pointer now reaching an int parameter (0x86a40 -> 0xc5180): fix the definition's type or
keep the call unbound, never pass `(int)(hulk_intptr)p`. Splitting a view's 32-bit pad at its pointer words (`char pad[N]`
-> `void* w; char pad[N-4]` at the same 32-bit offsets) leaves MSVC code, code hashes and checker views unchanged; only
blocks whose member or parameter types changed need re-proofs (gfx4, C12b).
A TU that both calls a record's virtual slots and writes its words declares the words once as a macro list
(`HULK_VIEW_WORDS`) used by the plain record and by the TU's slot view: a plain record plus a cast leaves `--x64` with
`view_ambiguous` or every input crashing on a fuzzed vftable (recs1).
A virtual-slot view must declare the slot definition's parameters and return: a 64-bit key the definition takes as two
32-bit words, or a pointer returned as int, binds natively with garbage, and no binding check sees calls through vftables.
A pddi/D3D object's status and refcount are separate words: pddiObject is vftable, refcount f_04, status f_08 (natively
8 and 0xc); a raw `p + 4` / `p + 8` read in the d3d layer is a 32-bit offset: use gen's fields (find3, stop 9). A native fault at
0x100000000 (plus a small offset) is a heap pointer whose low half a 32-bit view zeroed (`int value = 0` at a pointer's
32-bit offset). Views of the pure3d context DAT_0052c2b4 (gen owners::X_28f9a0) spell its words, never `char pad[8]` /
`pad[0xd8]` (gfx8).
Natively the pddi backend's own operator new / delete take the host heap (native_mac's GFX_CXX renames them to
bgfx_bridge's hulk_gfx_op_*, as wine_link's GFX_CXX does for the Wine image); never route a stand-in's allocation through
the game's heaps (0x00266e00): they are sized for the game's objects (gfx1).
pure3d::Entity is 0x14 bytes natively (vftable, count, two name words): views write `void* vftable; int words[3];` or
`void* vftable; int refs; name`, never `char pad[0x10]`/`pad[8]`; a view of the image registry derives from
`HulkImageRegistry`. A game name that is another XDK row's name binds through `native_bind.GAME_NAME_ROWS` (D98).
A frame or view sized by a 32-bit pad (`char data[0x18]`) overruns natively: spell it with the record's words or
`sizeof(record)`. A view's `char pad[N]` inside an all-pointer record's range (the World's 0x00..0x5c, CGame's 0x00..0x50) is
`void* pad[N/4]`: same 32-bit layout and checker view, native offsets; `struct World` also names the physics world
(DAT_00554c10) and parameters, so rewrite only where it is DAT_004dd700 (gfx3). An ICF'd callee defined as a member
(`bool X::f()`) is declared at C-name call sites with the definition's IR shape (`extern "C" bool FUN_<addr>(void*)`): an
`int(int)` spelling binds the missing stub, which returns 0 (gfx3: 0x8ed50 made the native loop quit). Merging native_mac
shard reports merges `inits` (and `objects` / `failed`) too: a missing initializer leaves static objects with null vftables. A pad macro that maps 32-bit offsets to native ones scales by `sizeof(void*)/4` (or uses offsetof),
never by `__clang__`: the Wine build is 32-bit clang too (recs1 batch 4). A view's pads can be sized by a record's offsets (clang
`__builtin_offsetof`; MSVC `(unsigned)(hulk_uintptr)&((T*)0)->f`, which rejects `arr[20]`: add `n*sizeof`) with per-word
offset asserts: MSVC code, clang code and checker views stay unchanged. Each pad starts at the end of the view's previous
word, since a native record has alignment gaps. A `(char*)link - 4` step from an embedded link to its item is a 32-bit
offset: write `- offsetof(Item, link)`. A gen member whose `this` is cast to a larger decls record fails `--x64` layout:
move the block into a record-derived class (gfx7, C16/C17). Byte-count ring and vector arithmetic (`(end-begin)>>3`, `count*16`) bakes in the 32-bit element size;
element-typed pointer arithmetic compiles to the same MSVC bytes. A callee declared with a different IR signature from its
definition (int vs pointer, void vs a returned pointer) does not bind natively and the run stops on `missing`: declare it
as defined. One narrow exception: native_unbound binds a member-declared call to a zero-argument C function
(R(ptr) -> R(), no sret/inreg) and lists each such site in the link report's worklist (gfx11, rev5). A CRT name declared with C++ linkage inside a namespace (`extern int __cdecl _sprintf(...)`) is a
stub natively that returns without writing: declare it extern "C". A native run's `missing-continue` trace lines are the
ordered worklist of unbound callees (gfx11). A native hang: attach with `lldb -p PID --batch -s FILE` and break in the wait loop's callees (HULK_HANG
samples show only the loop).
A raw `(char*)this + HULK_SPE(k)` in a pad view reads
as `layout` to the x64 gate when the record moves: give the view a field at that offset. After a symbol change, a local
native run needs the snapshot's report.json refreshed (TreeDefs binds vftable slots and callers through its address ->
32-bit symbol table) and the new address names added to a private copy of the binding map (D117). Rename the old 32-bit symbol in the snapshot's
cp/snap/report.json too, or the caller stays missing ("definition without a unique 64-bit symbol"). A native trace's frame
chain stops at libc leaves (memmove): get the caller from `lldb --batch -o run -k 'bt 10'` (gfx6).
For the script-binding gen templates (Closure/Method/Function) no native
`template class` line or destructor specialization is needed any more: either one re-instantiates gen's polymorphic
templates natively (RTTI, unbound `??1`) (script2, a47fd3f2c). Measure native unbound on the proof's own
Wine map: an older map reports renamed definitions as unbound (script1). An invoke's f_1c keeps gen's member-function-pointer type
(`R (::C::*)(A...)`): the --x64 harness stubs only typed member-function-pointer leaves. Natively the Lua dispatcher
0x001d22a0 gives pointer arguments pointer-sized cells, so its argument buffer has the argument list's natural native
layout: invokes read it as a struct of the instantiation's types, never by 32-bit byte offsets (script2, stop 6).
A binding fix can expose a 32-bit literal allocation
size to the x64 gate: write `sizeof(record)` (decl1). Before writing `sizeof(::Gen)` for an allocation, compare gen's
32-bit size with the literal: gen can be larger than the object (physics::CollisionSphere was 0x78 in gen while its
constructor writes 0x48 and every allocation is 0x48; fixed); then use the decls record, and fix gen. A constructor view that pads
fight::Track's words (`char pad[8]` after the vftable) puts the derived fields 4 bytes early natively: spell Track's
`void*` and `int`. A Track's words are settled by its fight::Param registrations (each setter's store offset
and Param kind: float, int, vector, name, script) and an Action's by its methods' views and destructor: check gen's
fields against these before writing `sizeof(::Gen)`.

## Builds and proofs

- **Two builds of the game (user, D252, 2026-11-28).** The original (faithful) build stays an option and stays matched
  Xbox code: every block still MATCHes, or stays proven (or listed in config/unproven-baseline.json) for MSVC 7.1, and
  faithful runs, replays and play3's records are unchanged. Remastered may change the game as much as it needs to (larger
  tables and heaps, new behaviour): in host code (the doubled heaps are gfx/stream.c, called from boot.c's
  ff_boot_image_loaded; wstream1) or directly in the tree source when that is cleaner than a hook, under the port-build
  conditional (`HULK_PORT_ABI`, so MSVC still compiles the original) and gated at run time on remastered. A port-build fix
  that leaves faithful runs unchanged needs no run-time gate (CRadMovieRenderLoop.cpp 0x001b7290's growing rumble buffer,
  wcrash1).
- **macOS-first mode: the light landing bar (user, D187, 2026-11-21; in force until the user ends it).** Native is
  shelved (D221), so the check is the wasm build's play3 replay: records identical to a control's and gated against
  build/ckpt/play3.ckref (`wasm_build_job --test play3:N --control`). Fixes land with: matches blocks in touched TUs still
  MATCH with relocations ok; an equivalent block whose code changed recorded with `tree_tu.py unproven-accept ADDR --modes
  M --why "D187 macOS-first: ..."` instead of a re-proof (a proof backlog for later: config/unproven-baseline.json lists
  the changed equivalent blocks accepted under this bar); the wasm build still compiling and linking, and the commit
  message naming the play3 test (wasm_build_job ids). An edit to a widely included header still needs the whole-tree
  verify ("Proof rules"; the D139 blocks). A block whose code hashes are unchanged in every mode and only its checker view moved
  (a declaration edit) takes `tree_tu.py unproven-accept ADDR --view-only --why "D187 macOS-first: view-only ..."`; it
  refuses with "carry instead" when a D159 carry would re-pin it, and verify lists the backlog oldest first
  (`unproven_baseline_view_only`; gfx10, 48a1ea657). A D187 `unproven-accept` of changed code is followed by
  `tree_tu.py hash TU --unproven-accepted` (re-pins the block's `// sym:` hashes), or materialize refuses the block for
  every lane (e6d25af1d, 6c98004e2). Under this bar wasm play3 records stand in for a Wine pair, except changes to
  contracts (HULK_PRE_/POST_), the data inventory or Wine link tools, which still take a pair; no x64 gate is required
  (run the gate when it helps find layout bugs). Checker and tool changes still need regress and the reviewer lane
  (rev5). The rest of this section is the full bar, which applies again when the mode ends.
- **Remastered credit** (wcredit1, gfx/credits.c, docs/wasm-port.md "The remastered credit"): the "Remastered by" name
  comes only from the gitignored root `credits.local.json` (`{"remastered_by": "..."}`, ASCII <= 40; `HULK_CREDITS_CONFIG`
  for tests) -> `wasm_app.py` -> masked `app-gen/hulk_credits_config.h` (all three apps) -> runner import `plat_credit`;
  `wasm_build_job submit --credits FILE|none` ships it as wbrun/credits.json. An entry hook on the credits' draw 0x001baab0
  rewrites the 661-entry table 0x004c3c18 only while it draws (three spare gaps make room), remastered sessions only, never
  in replays; no string-table entries. Never write the name in a tracked file, commit message or log; tests use "Example
  Name". Scripted path to the credits: START, B, right, A, two downs, A (`HULK_MOVIES=0`). A job submitted with a private
  workspace's own copy of `wasm_build_job.py` fails in job prep (it looks for `<ws>/build/jobs/nb-sync-<host>.lock`):
  before a new ship option lands, ship the file with the checkout's tool and `--files SRC=wbrun/NAME`.
- **Wine build** (dev/verification): `tools/wine_build_job.py submit/wait/compare` runs tree materialize, clang probe, Wine
  link and an optional replay as one queue job (`docs/compute.md` "Wine builds", `docs/wine-build.md`). It reads the
  committed tree (the only source since merge-once (d); a control of an older commit must be submitted with that
  commit's wine_build_job.py/wine_build_run.py, because submit ships the checkout's own).
- **Proving a change to shared code** (headers, records, renames, anything beyond one checked block): a control (HEAD
  without the change) and a proof (with it) on the same host and the same local inputs, `--gfx --replay play3 --frames 60000`;
  seed the proof from its control with `--state seed:CONTROL`; gate with `tools/ckpt_gate.py CONTROL PROOF` (the proof
  must be ok wherever the control is). ckpt_gate also runs the reference gate against the original (replays write
  `trace.txt.ckref` by default; reference `build/ckpt/play3.ckref`, local and copied to the hosts with the inputs): its
  GATE line says `ref: ok` or why it was `not checked`; always pass `--require-ref` (D161, a9daeead1),
  and treat `not checked` as a failure (ckpt1). Commit messages name the control, the proof and the gate result. No pair is needed when the Wine image cannot
  change: every block of every touched TU keeps its MSVC and clang code hashes (`tree_tu.py check`/verify), and the change
  touches no data inventory, data TU, SDL/pddi layer, Wine link tool or contract macro; the commit message names the verify
  and x64 gate jobs that show it (user, D183, 2026-11-21; gfx7 C16/C17, confirmed by pair 110761/110858). A wine_build_job pinned `--host local` with `--replay`
  needs `wine`, which the laptop lacks (only `wine-gfx`): it sits queued forever, so pin pairs to a remote host (wasm15b). Pin control and
  proof to one host, and don't run your own 1-slot jobs while your 8-slot proof is queued (they count against your share).
- **64-bit gate**: a change may not make a block newly differ in layout, ptrtrunc or crash64 under `equiv.py --x64`
  (`tools/x64_gate.py`, `docs/equivalence.md` "64-bit gate"); `config/x64-baseline.json` lists the known ones. Run
  `verify ... --x64` (or `x64_gate.py check`) before committing source or header changes; only changed blocks run (queue
  past 4). Drop fixed blocks with `--update-baseline`; add one only by `x64_gate.py accept ADDR --why TEXT`. Other
  classes (int, untyped, wild64, ...) are reported, not failing. The gate also compiles every changed TU with the native
  front ends (macos-arm64, linux-x64): a compile error, a missing toolchain or an `--x64` compile_error fails it (integ3).
  It also fails on a dynamic_cast site or vftable RTTI (COL) whose name is not the game's exact one (a TU-local polymorphic
  stand-in) unless `config/rtti-baseline.json` lists it; that list only shrinks (`check --update-baseline`), add only with
  `x64_gate.py rtti-accept --why` (D147). A checker change that fixes a baseline block: `x64_gate.py check --tus FILE --blocks
  ADDR,... --update-baseline` (the gate otherwise re-runs only changed code); `--head C` takes an ancestor REF
  (`--changed-since $(git merge-base ...)`) (integ4).
- **Unproven-code gate** (D126): materialize refuses an equivalent block whose (mode, code hash) has no promotable ledger
  line unless `config/unproven-baseline.json` lists exactly that hash. The list only shrinks (`hash --proven` removes
  entries); never hand-edit it, add only with `tree_tu.py unproven-accept ADDR --modes M --why TEXT`. verify and
  materialize report its size as `unproven_baseline`; verify reports a mode listed for exactly its current code hash
  as `proof: unproven-baseline` (summary `unproven_baseline_exempt`), not a failure (D157). A ledger proof a later checker rule shows unsound is revoked,
  never edited: `tree_tu.py revoke ADDR --mode M --why TEXT` (config/proof-revoked.jsonl, append-only, merge=union;
  keyed by the run and its code + checker, so the same checker can't re-prove that code), then `unproven-accept --why
  "D154: revoked, ..."` or a fresh proof under the fixed checker; there is no un-revoke (D154). Cross-TU declaration / allocation / free-name report:
  `tools/xtu_check.py run --jobq`, then `report build/xtu/facts [--relocmap V.jsonl...]` (verify records for the reloc
  map need `HULK_XTU_RELOCMAP=1`; report-only; build/xtu/summary.json).
- **Work budgets** (workclock): equiv.py / equiv64.py budgets are work, not time: a host's speed changes how long a
  check takes, never what it reached. Measure equiv.py speed on one queue host (`--host`), never on the laptop under load. A run the CPU safety cap cuts (`time_cut_wall`) is unsupported, and runs with a
  budget knob set (EQUIV_WORK_PER_SEC, EQUIV_WALL_CAP, EQ64_WORK_PER_SEC, EQ64_RUN_SECONDS) prove nothing. The lane
  that lands a checker commit (equiv.py, equiv64.py, wine_gate, tree_tu proof paths, config/equiv-selftest.json) runs
  `tools/host_selftest.py submit`, then `apply` once the jobs finish: a host whose `equiv.py --selftest` differs loses
  its `equiv` cap until a pinned run passes.
- **Drain loops** (stubexit): a loop whose condition is a stubbed callee (`while (registry->FUN_00264c70())`) gets a
  terminating stub (true for a drawn number of calls, then false, identically on both sides; the body is compared in
  full); a sealed guard loop (anti-piracy `for(;;)`) is reported separately as `stubexit_sealed`, never when the loop
  holds a noreturn/exit/longjmp/throw call. A loop on a memory flag another thread sets is not a drain loop (integ4).
- **Range contracts** (D152): a function whose game callers keep an argument in a domain states it with
  `HULK_PRE_RANGE(x, lo, hi)` / `HULK_PRE_GT|GE|LT|LE(x, c)` at the top of the body (include/compat/pre.h; x a parameter's
  name), the matching `// pre: range|gt|ge|lt|le(argN, ...)` item, and `// pre-callers:` citing every XBE reference to the
  function with the trace evidence. Nothing under MSVC 7.1, a trap natively (never define HULK_CONTRACTS in a build).
  equiv.py repairs inputs into the domain, plants the bounds, and fails a block whose macro and item disagree; a caller
  whose original passes a contracted callee an out-of-range argument is unsupported (`pre_violation_in_original`) until
  it has its own contract. A contract on a callee obliges its callers (D152b): a caller whose original passes on its own
  parameter or a global states its own range (`// pre: ge(argN, 0) ge(*0xADDR.f32, 0)`; for a global
  `HULK_PRE_GE(*(float*)&DAT_<addr>, 0.0f)` with `// pre-writers:` citing every reference to it); range items are
  repaired in MSVC mode too. `verify --changed-since` probes every XBE caller of a changed contract and fails one whose
  original breaks it; vftable-slot callers are listed unprobed. A contract that compiles into the Wine image (any HULK_PRE_* / HULK_POST_*, new or changed) is a shared
  change: it lands only with a Wine pair (play3 to 60000, ckpt_gate ok). A range item on an object word also needs every
  constructor of its class family to store the word in range: a census of writers says nothing about a word nobody writes
  (integ7: 0x000a97e0's uninitialized idle shake times trapped play3 at frame 8,730). Return postconditions (D165): `// post: ge(ret, 0)`
  with `return HULK_POST_RET_GE(v, c);` on every return (nothing under MSVC 7.1; a Wine pair lands it). A matches block's post
  is proven by a `post` ledger line per mode (`hash --proven`; `revoke --kind post`). A caller in mode M draws a direct
  callee's return in range only from that mode's proof and names the accepted posts in its view, so landing a callee's post
  re-proves its equivalent direct callers in the same landing. Every `// post:` line is in the block's checker view: a post
  edit is a new view (re-prove, never carried) (integ8). An `--x64` caller draws a direct callee's return in its post range
  only when the post is accepted in both 32-bit modes (AST digest part `calleepost`), so landing or revoking a post re-runs
  its callers' x64 gate ("callee post changed") (integ9). The item names the word with its type (`// pre: ge(*this+0xOFF.f32, c)`; the suffix is required), the macro names
  the field (`HULK_PRE_GE(shake[0].time, 0.0f)`; tools/pre_field.py probes the offset), and the block's own `// pre-writers:`
  cites the census's writers (raw ones may be dismissed in `// pre-writers-dismissed: 0xINSN (why)`). `EQUIV_ON=plant:...` plants
  input words for regress cases only; like any switch, a run with it proves nothing (integ7, rev5).
- **Field bounds** (x64bounds): a pointer field the code indexes with a caller's index gets `HULK_COUNT(count_field)`
  (typed pointee) or `HULK_COUNT_BYTES(count_field, n)` (void*) on its declaration (include/compat/hulk_annot.h; nothing
  in compiled builds), its comment citing every writer of the pointer; the count field carries `HULK_RANGE(lo, hi)`
  citing its writers' stores; the index gets a relational contract `// pre: ge(argN, 0) lt(argN, this->count_field)`
  with `HULK_PRE_GE/LT` and `// pre-callers:` (matches blocks only: equiv.py refuses relational items in its own runs).
  The --x64 harness then generates exactly count elements and keeps the index inside (integ4, 0x00327590).
- **Free-name gate** (D149): `verify --relocs` fails on a new call that reaches one of the game's frees under another
  name (`free_by_other_name new`). `config/free-name-baseline.json` lists the existing sites and only shrinks
  (`--update-free-baseline`); add only with `free-name-accept --why`. Call the free as `operator delete` / `delete[]`
  (D115). One site is left: 0x00094fb0 in src/game/global/CUnlockablesManager.GS.cpp (decl1).
- **Verify jobs ship what they check.** `jobq.py` refuses a `tree_tu.py verify|check` / `x64_gate.py check` job whose
  TUs, reachable headers or read config files have unshipped local edits; ship them (`--dirty`; `--files config/data.json`,
  which `--dirty` skips at >8 MB) or pass `--head-only` to check the commit on purpose. `verify` also runs
  `gen_headers.py --probe` when include/gen/ changed and fails on data overreach (docs/merge-once.md "Checks beyond the blocks").
- **Data inventory changes** are regenerated and verified on the HEAD they land on: sources feed the inventory, so a
  rebase re-runs `data_inventory.py` (twice, for the source_type fixed point) and data_gen (data5).
- **Stale inputs**: the data TUs (`build/data/src`), `hulk_sdl.lib`, `hulk_movies.lib` and the pddi-win32 objects are local,
  generated inputs; `submit` and the host refuse stale ones (`tools/input_guard.py status` shows what submit would decide).
  A control and its proof take the same inputs (`--data-src` / `--sdl-src` for private copies); `--allow-stale` is not a fix.
  The shared generated inputs (build/data, build/third_party/out, the sdl/movies libs) are rebuilt only from HEAD, and
  input_guard hashes the working copy's sources: long-running uncommitted edits to sources of a shared input (the SDL
  layer, pddi) make it stale for every lane. Keep such work in build/<agent>/ with private inputs until it lands (gfx1).
- **Native replay** (render1, docs/native-mac.md §13): `tools/native_replay.py run --exe ... --frames N` and `check
  RUN.ckref --frames N` gate native, Wine and wasm records against build/ckpt/play3.ckref; `layout` checks the
  probe's native offsets. Replay hooks (src/platform/sdl/host/native_hooks.h) are placed at link time, never by editing a replay-pin function's
  source: an `entry` row renames references in other objects, retargets them inside the defining object and takes the
  function's rtti.s slots; a `site` row binds only that caller's names (native link only: tools/macho_retarget.py moves
  just its relocations). An entry hook binds every name carrying the address whatever its declared signature, so it can bind
  callers that were missing stubs and change behaviour (no-fmv bound QueueMovie: start-up now plays the intro); compare
  the link report's "references hooked" before and after. Native link only (shelved): the shared host SDL is headless: a
  native window run needs `HULK_MAC_SDL=<SDL3 built with SDL_VIDEO=ON>`; `HULK_GFX_RENDERER=noop` needs none.
  A probe crash on a 64-bit build may come from another tag than the one whose words just went native: dump the tags
  (HULK_CKREF_DUMP) first. A flow-tag mismatch can be solved without an xemu dump by brute-forcing its small words
  against the reference hash (build/recs2/scripts/flow_solve.py). gen CScenarioManager's f_04 (the World) and f_08 are
  pointers: a scenario-manager view starts `void* vftable; void* f04; void* f08;` (recs2).
- **wasm32 port** (wasm1, D188/D190, docs/wasm-port.md): tools/wasm_port.py builds every tree TU to one wasm module linked
  by address (data at XBE addresses, x86-convention packers, an address dispatcher); host code in src/platform/wasm/. It
  races the 64-bit native build on the same play3 test plus rollback needs (thousands of update frames/s, cheap snapshots,
  determinism; D191). Outputs only in build/wasm/ (a module built from the game is derived content); it reads a
  clang_probe snapshot and a Wine binding map of the same tree (`HULK_WASM_SNAP`, `HULK_WASM_BINDINGS`). A block pinned to a
  this-adjustor thunk (`@@W4AE...`) is a stand-in that makes cl emit the thunk: ports take the thunk from the XBE's
  bytes. `XGetDiskSectorSizeA("D:\\")` must return 0x800, or the game stays on TBS_STOP_PIRATING (0x88020).
  The module is standalone (no Emscripten JS): Binaryen Asyncify driven from C (sched.c `ff_sched_loop`), setjmp/longjmp
  as Asyncify continuations; `wasm_port.py aot` builds build/wasm/hulk-aot through wasm2c (`brew install wabt`). Compare
  wasm builds by the game hash (`HULK_GAMEDUMP`), not the full state hash: dead stack bytes carry host pointers.
  play3 replays on wasm through `tools/native_replay.py run --exe build/wasm/hulk-aot -- $PWD/isos/extracted/default.xbe`
  (host driver src/platform/wasm/host/replay.cpp; native_hooks.h rows placed by wasm_port.py at bind time); BinkOpen must
  succeed (no picture) and DirectSound voices advance as the Wine mixer's, or play3 shifts a frame. HULK_PORT_ABI
  (compat/ptr.h: 64-bit native and wasm32) marks sources whose callers read a void function's leftover eax;
  `hulk_eaxptr` is `void*` there and `void` on 32-bit (ParamBranch<T>::vfunc_6, D204).
  The wasm inputs come from `tools/wasm_inputs.py submit|fetch` (snapshot + binding map at one commit); a HULK_PORT_ABI
  return that is void on 32-bit binds in the wasm build by the void-name variants (`wasm_port.port_abi_names`) (wasm4).
  The Wine build is the probe oracle past the reference's tags: a wine_build_job with HULK_TRACE_FUNCS/SPAN/EXIT takes a
  few minutes once cached, and needs `--workspace` on a clean `git archive HEAD` of tools, src, include and config (the
  default workspace ships other lanes' dirty TUs, whose unproven blocks materialize refuses) (wasm5).
  Wine-build data probes use the map's `_DAT_xxx` address (HULK_TRACE_WATCH=<that>+off), not the XBE address. A block
  whose code is `mov eax,ecx; mov ecx,[eax+4]; jmp [eax+8]` (CallbackHolder/Int/Float::vfunc_0) forwards the caller's
  arguments: wasm_port.py writes its entry from the XBE (`forwarders()`); the 64-bit builds need the same (wasm6).
  wasm_port.py compiles the snapshot's sources (`HULK_WASM_SNAP`), not the checkout: test a source fix in a private
  snapshot copy or with fresh wasm_inputs. `HULK_WASM_DEBUG_VOIDRET=1` lists the void blocks that integer-result indirect
  calls reach in a run (the HULK_PORT_ABI candidates; tools/eaxscan.py for direct calls). wasm_port applies the native
  float passes plus retfix64 (`HULK_WASM_FPFIX=0` turns them off): without retfix64, impulse ULPs desync play3 at 751.
  Wine-build probes need `--gfx` (else rc 4); `HULK_TRACE_SPAN` slot 0 is ecx (wasm7).
  An include/gen edit changes ~900 TUs' wasm IR key: compile without `--only` (`wasm_app.py build --all`
  for the app); an `--only` build links stale objects.
  HULK_WASM_DEBUG_HOOKS takes the spec string, and a hooked TU stays hooked until recompiled. Frame numbers: a Wine fcall
  f=N is wasm's ff_replay_frame() N and ckdump f=N-1 (the checkpoint is taken before the update) (wasm8).
  The wasm host arena zeroes every block, but the game heap (0x00266e00) reuses blocks and its layout differs from the
  Wine build's (Wine --gfx's pddi objects use the host heap): an uninitialised constructor word the original reads shows up
  as an early divergence; zero it under HULK_PORT_ABI (wasm9, 0x00105f50). A wasm debug hook's stderr is lost when the run
  stops at its frame target (fflush), and every TU hooked earlier must be passed back to the build (wasm9).
  A matches block ending in a call whose result stays in eax (`call __RTDynamicCast; add esp,0x14; ret`) returns that
  value: write it non-`void` (MSVC 7.1 gives the same bytes; the port builds return nothing; wasm12: FEContainer slots
  38..46 left a dialog's buttons null). ff_dispatch_miss serves every kernel and host-method call: to find a bad indirect
  call, break on ff_fatal. `tools/native_replay.py run` empties the run's save/tdata/udata first (a stale save changes the
  game's path). HULK_TRACE=2 over a whole replay writes gigabytes: bound it to a frame window (wasm11/wasm12).
  -O1 is the wasm default (`HULK_WASM_OPT=O0` for the old build); locals start as zeros (-ftrivial-auto-var-init=zero,
  `HULK_WASM_ZEROINIT=0` off), so stack garbage doesn't differ between -O0 and -O1; a function that reads its parameters
  through one's address (`memcpy(dst, &a0, n)`, x86's argument block) gets them as one x86-laid-out block
  (`fix_param_block`). Speed changes must keep play3's checkpoint records byte-identical (wasm14).
  The macOS app (D190, docs/wasm-port.md "The macOS app"): `tools/wasm_app.py build|bundle` (`HULK_WASM_GFX=1`, its own
  `HULK_WASM_DIR`); `HULK_GFX_RENDERER=null` gives the headless build's play3 records. It stays under build/, unsigned and
  never published. pddi front-end units compiled for wasm are llvm-linked into one IR module before bind_tu (a vftable
  naming another unit's method otherwise holds a wasm table index). For D194 i686 COFF comparisons, zero header bytes 4..7
  (clang's time stamp) first. In free play the app's audio positions come from the real-time mixer, so game state takes
  real time: rollback/netplay needs a deterministic audio model (wapp1).
  A function the pddi front end hands the module's C host code as a value (a callback such as the resize handler) is its
  synthetic dispatch address, not a wasm table index: call it with `ff_call`, never through a C function pointer ("Invalid
  call_indirect"). `wasm_app.py build` recompiles every TU when its app-inputs.json record changed or is missing (objects
  copied from another build dir are rebuilt); build the app from fresh `wasm_inputs.py` inputs (~8 min on 2 jobs);
  `wasm_port.py link` exits nonzero on a failed link (wapp2).
  Audio (D222): dsound_null.c is the only voice model the game reads (arena + sim). Free play advances voices by the
  virtual clock (48 kHz of `SIM->clock`), never per DoWork; replays keep 800 frames a DoWork (`HULK_DS_CLOCK=time`
  diverges play3's sound tag from frame 586). The app's mixer only mirrors the model (`ff_audio_tick`/`aud_tick`); never
  feed mixer state back into the game. Free-play determinism tests use `HULK_INPUT` (frame-indexed), not
  `HULK_KEY_SCRIPT` (wall clock), with the same save directory paths; `HULK_ROLLTEST=A:B` checks a snapshot/restore round
  trip. With Metal, the game hash includes pddi front-end pointers into the module's malloc heap, which host history
  moves (waud1).
  Time wasm builds by the image's own frame clock (`hulk: frame N (... X s in all)` on stderr, merged into a job's stdout.txt), not native_replay's
  wall time (it stops ~1 s after the target), on an idle queue host (build/wasm15/tj/submit.sh). Game back end -O2 and
  host x87.cpp -O3 give the same records but no speed; softx87 natively is only ~20% faster than through wasm2c (wasm15b).
  Frame Rate (`frame_rate`: 30/60/120/Display; fps1 D224, superseded by D228a) sets only the display rate; it is a
  game-menu item injected at run time: fe_options.c overlays misc.rcf with patched
  copies of the player's own frontend text (commit only the inserted item and its strings, never game text); entry hooks
  0xdf9e0 / 0xf8e70 / 0xb5ad0 (`wasm_port.GFX_APP_HOOKS`) connect it. The game is variable-step, but the display rate never
  changes the step (D228a); no per-frame constants need scaling, and the rate is not per session (port_settings.txt;
  replays ignore it). `HULK_INPUT` takes the left stick (`FROM-TO:BUTTONS/ANALOG/LX/LY`) (fps1).
  Game-facing state outside the image and arena goes in a snapshotted section: the tree's own globals (by wasm_port.py,
  `hulk_game_state`, hashed apart from the game hash), host code's game-facing statics
  (`__attribute__((section("hulk_game_state")))`), the pddi front end's statics (`hulk_pddi_state`); host-only state
  (caches, host times, file handles) stays out. The front end names sink objects by gfx.c's vids, never the runner's ids,
  and allocates in the arena (`wasm_gfx.py` C_RENAME); after a restore `ff_gfx_restored` re-makes only stale objects.
  `HULK_ROLLTEST=A:B` snapshots at frame ends (`ff_frame_checkpoint`); test rollbacks across the PRESSSTART->GAME load
  and compare module/gfx hashes too (wroll1, D227).
  A camera's slot 27 (`v27(Vector*)`) and ProjectileMissile::vfunc_5 leave a pointer in eax that callers read (0x98500,
  0x19e910). Scan for that class at run time: build with `HULK_WASM_DEBUG_VOIDRET=1 HULK_WASM_HOST_EXTRA=<file defining
  ff_dbg_voidret(target, tu)>` (build/wasmq/dbg/voidret.c prints each distinct (target, TU) with its frame) and replay
  play3; each listed block whose caller uses the value takes a `hulk_eaxptr` return. `wasm_port.py compile --only` keeps
  compile.json's old `sigs`: check a HULK_PORT_ABI change in the IR or by a replay. A Wine dump/probe job after an
  include/gen edit rebuilds the binding map (~30 min instead of ~2) (wasmq3).
  Movies (wmov1, D231): PlayerBink 0x333de0 presents a movie frame only when BinkCopyToBufferRect returns 0; app free
  play answers 0, replays/headless/null answer 1, so netplay peers must all run free-play mode. Picture and sound come
  from the runner (run/app/movie.c: the SDL movie.c with FFmpeg dlopened from the user's install, bytes read straight
  from the RCF archives); bink_null.c stays the only model the game reads. Holding B/F 1 s skips any movie (virtual
  clock, pad 0, `hulk_game_state`); `hulk_app_movie_playing()` marks movie frames (never interpolated). The pddi front
  end's clear before begin-frame went to bgfx view 1 (after view 0's draws): fixed under HULK_PDDI_WASM only; the Wine
  and native builds keep it (and black movies) until a Wine pair.
  Display rates (D228a, fps2): the simulation always takes the original's fields; 60/120/Display re-draw each update's
  recorded sink stream with lerped vertex constants in the runner (run/app/interp.cpp), so game state is identical at
  any rate. Compare rates with `HULK_DISPLAY_FPS` (runner-only) and `HULK_HASH_EVERY=10`. A draw's identity never uses
  the shader serial (a change serial). Pacing is the runner's (`plat_pace`); settings apply the rate with
  `hulk_wasm_frame_rate_apply(30|60|120|0)`; nothing that draws may write module memory.
  A tail-jump forwarder block (`mov ecx,[ecx+N]; mov eax,[ecx]; jmp [eax+M]`, no stack access of its own) passes the
  caller's stack arguments on: its source must declare and forward them, or the port builds drop them while MSVC still
  matches (dd2d265b0: invisible menu text). Candidates: build/wopt1/scripts/fwdscan.py; a slot's arity from the other
  implementations' `ret N`. The app's settings are one table (src/platform/wasm/gfx/port_settings.c: faithful value,
  remastered default, remastered-only, apply): add a row, never a hand-written menu item. Replays, `HULK_INPUT` and
  `HULK_ROLLTEST` start from faithful values and never touch port_settings.txt; pin values with `HULK_SETTINGS=k=v,...`.
  Render resolution is runner-only (app.cpp): the game always sees 640x480 (wopt1, D232/D233).
  The wasm link fails on a new data (non-function) named stub (config/wasm-data-stubs.json only shrinks;
  tests/test_wasm_data_stubs.py): a block-scope `extern float one;` linked as a stub collapsed every root TransformNode
  (0x295e20; write the original's DAT_ name) (gcmp1). To compare the app with the Wine build on a replay: the app's
  HULK_GFX_SHOT_GAME counts presents, not game frames (play3's intro: app N = Wine GameClock N-192), at most 64 frames.
  Aspect Ratio is the game's own widescreen (`bgfxDisplay` slot 16 under HULK_PDDI_WASM; the frame stays 640x480,
  stretched to the width): it changes the simulation (a HULK_INPUT run's gameplay RNG ~1,000 gameplay frames in;
  play3 from ~446), so it is per session and replays
  and tests pin 4:3 (D234). Match Display (value 0, formerly Window; wwide1) follows the window in solo play; during an
  online session the window no longer moves it: gfx.c `g_match` (`hulk_game_state`) carries the host's shape through the join
  and the ring, and guests show it with bars. A wide aspect leaves play3's path from ~446 (rng): compare aspects with Metal
  shots before ~630, where each picture's centre 4:3 crop equals the 4:3 picture. Draw Distance sets World::Render's fade floats 0x4c53bc/0x4c53c4 only while World::Render
  runs (draw_distance.c entry hook): every checkpoint tag stays, render bookkeeping in the game hash moves, so it is per
  session too (D235); the game loads rooms only to ~390 units. Fog is runner-only. Compare settings by checkpoint
  records, or by game hash within one build: the settings' menu handlers are module data whose addresses the game holds,
  so game hashes differ between app builds (wvid1).
  The app finds the game in this order: the command line (argv / `HULK_XBE`, or `HULK_DATA_DIR` alone),
  a game bundled with the app (Contents/Resources/game.hulkdisc or game.iso, `bundle --with-game`), `<app dir>/game.txt`
  (remembered), `<app dir>/disc` (or disc.hulkdisc / disc.iso), else a chooser (SDL message box + SDL3 file dialog,
  run/app/start.cpp); `<app dir>` is `HULK_APP_DIR` (default ~/Library/Application Support/HulkUD). Option held at
  launch or `--choose-game` asks again; `HULK_NO_UI` and scripted runs never prompt. Test with your own
  `HULK_APP_DIR`, never the player's folder; drive start.cpp with SDL mocked (build/wui1/scripts/harness.cpp) (wui1).
  Texture/model packs (wpack1): <app dir>/mods/<pack>/textures/tex-<key>.png and models/mdl-<key>.obj (run/app/
  texpack.cpp, meshpack.cpp). Keys are hashed at the sink (tex = XXH64(le32 format, w, h, level-0 bytes)); PNG payloads
  reach the sink rows flipped, like GC. Replacements live beside the original (occlusion-query draws keep it), so game
  state is unchanged. Tests pin a pack with `HULK_SETTINGS=remastered=1,texture_pack=<hash>` (a remastered-only setting
  stays faithful in pinned runs unless `remastered=1` is pinned too). `HULK_PACK_DUMP=<dir>` dumps keys/PNGs/OBJs (player's
  machine only); `texpack_convert.py pack` turns a Dolphin pack into an app pack (docs/texture-packs.md). A vid's sink texture changes behind it when a pack or
  Mipmaps swaps its replacement: a pass keeping sink texture ids across frames follows `rm::textureRetarget(from, to)`
  (Lasting Decals' copies drew a destroyed replacement and crashed bgfx Metal's TextureMtl::commit; wtex1); the replacement
  cache is keyed per pack (`packKey`). wasm2c reports ANY SIGSEGV in the process (host code included) as "trap:
  Out-of-bounds access in linear memory": `HULK_SEGV_BT=1` prints the native stack first. `HULK_SETTINGS_AT=F:key=v[+key=v];...`
  chooses rows at frame ends as the menu does; `{RUN}` in a wasm_build_job `--test-env` value is the job's run directory.
  Regression: tests/wasm/texpack_switch.py (Metal only; synthetic packs built from the player's disc into build/).
  A pass keeping sink buffer ids across frames (rain cover, far field, grass, Night Lights...) forgets them on
  `rm::buffersDropped` / `indicesDropped`; at 60/120 fps the recorded stream is replayed after the module's drop, so
  interp.cpp `runDeferred` repeats the notices when the deferred destroy runs: never keep a sink id past them (wcrash2:
  rain cover drew a destroyed room and bgfx Metal's submit faulted at 0x218 after play3's 13,082 load). bgfx frees handles
  in blocks of 64, so a stale handle faults only sometimes (numbering moves with worker threads). The sink (HULK_SINK_OVERLAY)
  drops a draw naming a dead buffer id and logs "names a destroyed buffer" (`HULK_SINK_DEAD_LOG` for all): treat that line
  as a bug. Regression: tests/wasm/rain_cover_load.sh (Metal).
  **The player's folder is off limits to tests:** ~/Library/Application Support/HulkUD (saves, settings, game.txt, mods)
  belongs to the user. Lanes never read-modify, delete or write there; every test run sets its own `HULK_APP_DIR` and
  `HULK_SAVE_DIR` under build/<lane>/ (scripted runs never default to the player's folder) (user, 11-22).
  The Android app (wand1, docs/wasm-port.md "The Android app"): `tools/wasm_android.py bgfx|build --wasm-dir D|apk
  [--ffmpeg]` (same hulk.wasm, NDK clang API 31, debug APK, never published); Android-only host code in
  src/platform/wasm/android/, run/android/ or under `#if defined(__ANDROID__)`. Gamepad-only UI (no touch; user 11-22).
  macOS and Android play3 null records are byte-identical (60,244 frames; tests/android/wasm_apk_replay.sh): a change
  that breaks this breaks co-op. A fullscreen Android window sends no size event: the runner reports it once the
  renderer is up. Ask the lead when sync_main.py refuses; never fast-forward the shared checkout by hand.
  Saves: only an interactive launch saves in `<app dir>/save` (also with the game on the command line); scripted or
  test runs (`HULK_INPUT`/`KEY_SCRIPT`/`INPUT_SOURCE`/`CKPT`/`ROLLTEST`/`NO_UI`) use `HULK_SAVE_DIR` or the run-local
  build/wasm/save and exit 2 on a `HULK_SAVE_DIR` inside the player's folder unless `HULK_APP_DIR` is set. A game with no
  writable save folder stalls at a mission summary. play3 is recorded with no-fmv and skip-intro, so a free run can't
  follow its input; reach later points from a saved game (build/whang1/scripts/ufree.sh) (whang1).
  App profile (wprof1, docs/wasm-port.md "Profile"): `HULK_GFX_STATS=N` logs draws, uploads, import times, bgfx
  CPU/GPU and pacing lateness every N updates (free when off). Prim buffers upload once and draws are cheap; the main
  thread's costs are the module's game code (x87 helpers, ff_dispatch), bgfx Metal encoding and interp. Measure pacing
  jitter and CPU on an idle machine: under the lanes' load timers wake 1-2 ms late and A/B runs disagree.
  Float drift both builds share (wasmq4): both clang builds use `-ffp-eval-method=double`, so a float expression is
  already one double evaluation and a `hulk_freg` cast inside it changes nothing; look for a float *local* or argument
  the original keeps in st (`float v` -> `hulk_freg v`, 0x0001b510) or a callee's rounded return. `asinf` is the one libm
  name the binding map resolves to a game function (0x000189c0): call it by its own name with its hulk_freg declaration
  (0x0009ffc0). Wine probes: HULK_TRACE_FUNCS/EXIT are link-time (`--env`), SPAN/FROM/MAX/WATCH/XDEREF run-time
  (`--replay-env`); hot probes need `--replay-timeout` well above 300; heap addresses are stable within a lineage, so
  watch an object found by one SPAN run absolutely (`HULK_TRACE_WATCH==ADDR`) in the next. A wasm entry hook misses
  calls inside the defining TU: compile `extern "C" ffh_<name>` calls into a private snapshot copy, defined in
  HULK_WASM_HOST_EXTRA. xemu field dumps of play3: build/wasmq4/scripts/submit_xemu.sh HOST TAG UNTIL DUMP (ships
  hybrid/hooks.cpp and hybrid/exclude.txt as `--files`).
  Renderer options are rm passes (run/app/rm_pass.h, wr2 D236): every runner sink call, direct or replayed by
  interp.cpp, goes through `rm::setPass/present/submitDraw/packet`; a new option is a pass plus a port_settings row
  applied through `gfx_quality(what, value)`, never a new import or a direct sink call; sink-side extras are app-only
  under `HULK_SINK_OVERLAY` (D194 stays byte-identical). Under MSAA occlusion counts are per sample (`rm::sceneSamples`
  divides); bgfx Metal has only 16x anisotropy; generated mips and pack replacements live in texpack.cpp, the original
  kept for query draws. Far field (farfield.cpp, docs/far-field.md): the game's room buffers match rooms.rcf by vertex
  position on a quarter-unit grid (prim groups split into buffers, low bits perturbed; downtown day/dusk/night share
  geometry, so the location is voted). The far field's template is
  the frame's first opaque, depth-writing room draw of the world's game pass (`rm::currentGamePass()`): the game's decals
  share the rooms' positions, and a split moves the rest of the world pass to a new view; a decal as template sent far rooms
  through Lasting Decals' fit with `s_rmDecalDepth` unbound (play3 43,349; wvk2). `HULK_FARFIELD_AB=N` times it. `wasm_app.py bundle` refuses paths outside its own checkout's build/. Never wait
  with `until ! pgrep -f PAT` in a command containing PAT (it matches itself) (wr2).
  Lighting / Dynamic Lights (wlight1, docs/lighting.md): one runner pass (run/app/lighting.cpp) swaps lit draws to
  per-pixel programs from run/app/shaders (the fragment shader includes the faithful `fs_vp_stage.sh`, one `fs_pxcmb_<hash>`
  per combiner key; pddi shaders and the Wine image untouched); play3 draws the Hulk with the skin program (vp1: 4 meshes,
  texture ordinal 1209; `HULK_LIGHT_HIDE=1209` removes him); vertex program 6 draws (trees and bushes, but in play3 mostly fences, wire, poles and signs: wsway1)
  take the character path too (whulk1). A health orb is a pair of additive draws (6-vertex sprite and a 14-vertex mesh, same
  texture, adjacent in either order: wpol1, below) drawn twice a frame; its light lives in world space (`HULK_LIGHT_DUMP` / `HULK_LIGHT_HIDE` identify draws).
  tools/rm_shaders.py compiles the runner's shaders into `--out DIR` /
  `$HULK_RM_SHADERS`, else the checkout's build/third_party/out/rm-shaders/<profile> (a private workspace with a linked
  build/ gets `<ws>/.rm-shaders`); each `<profile>/.rm-key.json` records the sources' hash. A wasm_build_job app job ships
  the shared Metal binaries only when their key is the job's sources' (HEAD plus overlay), else compiles those sources on
  the laptop (build/jobs/wb-rm-shaders/KEY) and ships them; `--rm-shaders DIR` ships yours. run/app/shaders edits need no
  `--shaders-ok` (pddi's faithful shaders still do) (wtool1). Editing tools/wasm_port.py
  recompiles every TU of an app build (its digest is in app-inputs.json): put app-only steps in wasm_app.py. Measure a
  pass's cost as A/B turns within one run (`HULK_LIGHT_AB=N`), never as separate runs under load.
  Tutorial Skip (wskip1, tutorial_skip.c): a star behind the Hulk in c00m01/c00m02 ends the mission through the game's
  own bindings (our one-line Lua via `sh_DoString` 0x001d3f00, from an entry hook on UpdateSimulation 0x00088c30); setting
  only a mission's progress or script state does nothing or worse (c00m02's intro spun in the out-of-memory loop
  FUN_0008d320: a stack ending there is the game's own allocation failure). "In play" means controller slot >= 0, game
  camera active, no letterbox and the logic view within 14 units: intros hand the Hulk a controller early. Host code can
  draw in world space through the game's pddi after World::Render (context *(0x52c2a8) slots 30/31 begin/end prims,
  FUN_0008ef00 next vertex; device *(0x52c2a0) slot 11 a simple shader, shader slot 6 BLMD/LIT/2SID); draw glow with
  z-write off (context slots 62/63). A new settings row changes the game hash from frame 10, so `wasm_build_job.py test
  --test input` pairs fail on it: compare checkpoint records. Build a control of HEAD with wasm_build_job: build/wasm-app
  holds whatever another lane built last.
  Disc sources (wpkg1, D237): run/disc.c reads the folder, an .iso (trimmed, or Redump's partition at 0x18300000) or a
  disc pack (tools/disc_pack.py, .hulkdisc: 256 KiB zstd chunks plus an index), each named as a folder
  (`<image>/default.xbe`); every runner reader of the disc goes through hdisc_*, never open/fopen (`HULK_DISC_TRACE=1`
  logs reads). Optional AV1 movies (tools/disc_av1.py) keep each .rmv's first 64 KiB (the game reads 1 KiB); One-file texture packs (.hulkpack, `texpack_convert.py
  bundle`) hold baked BC1/BC3/BGRA8 with mips. Packs, AV1 movies, .hulkpack files and bundles are derived content: build/
  only. Movies decode only with a real renderer outside replays: check movie changes with a Metal free run
  (`HULK_GFX_HIDDEN=1 HULK_MOVIE_LOG=1`), not play3.
  A disc pack can carry a texture pack (`disc_pack.py build SRC OUT --texpack F.hulkpack`; a pack as SRC keeps its AV1
  movies and texture packs); the app lists it whenever the game comes from that pack. The Android deliverable is a normal
  APK plus one such .hulkdisc picked in SetupActivity (the picker grants only the picked file). Android FFmpeg plays AV1
  (dav1d 1.5.1, BSD, static in libavcodec; Opus needs `--enable-swresample`; the build needs `build/venv/bin/pip install
  meson pkgconf`). `native_replay.py run` reads isos/extracted unless `--data PACK` is given. The emulator's Vulkan is
  llvmpipe (it has BC); bgfx decodes BC to BGRA8 where a device lacks it (Mali) (wapk1).
  Menus (wquit1): fe_real.txt holds at most 66 screens (the disc's 63, Video/Gameplay Options and one free); a 67th
  crashes the parse at frame ~92. The menus are parsed again in play (play3 frame 26,654), where the game heap has almost
  no margin: one more screen ran a later load into the out-of-memory spin 0x0008d320 (play3 hangs ~26,500). Add items to
  existing screens, never screens, and test menu changes with play3 past 27,000. A screen shows 9 places
  (FEsubMenu_text1..9 / FEpause_text1..9) as a scrolling window over its port_settings rows, in table order (wmenu1, D238:
  hooks 0x000e5710 / 0x000e6050; places relabelled through the selector's own 0x000f8500 / vfunc_19); named ints and
  handlers are per place, so adding a row adds no game object. Front-end functions (`OnSelect
  function NAME`) are looked up by name at parse (0x000df970, hooked): fe_options.c answers `Port_*` names with host
  handlers; a label's text setter 0x000f8500 shows a non-id string as written (host status text). Quit: the menu item,
  the close button and Cmd+Q all go through gfx.c `hulk_app_request_quit` (it waits while a file is open for writing);
  the runner's proc_exit calls start.cpp `hulk_app_quit`. The module's environment passes only `HULK_*` variables
  (debug knobs need that prefix).
  A tree TU's own data definitions are module globals in the wasm build's `hulk_game_state`, next to host statics: one
  too small for its writes overruns them (wmenu1: 0x329da0's `DAT_0039db50[32]` written at `[stage*32]` overwrote
  fe_options' handlers and the headless app crashed on pausing). Find such writers with an lldb watchpoint at
  `hulk_run_memory()` + address. Scripted menu runs: the app with `HULK_MOVIES=0` follows the null renderer's frame
  timing, so the same HULK_INPUT works for Metal screenshots.
  HDR / Ambient Occlusion / Shadows (wr3a, D239, docs/hdr-shadows.md): run/app/hdr.cpp, ao.cpp and shadows.cpp draw
  between the game's passes. While a pass's `midFrame()` is true, rm renumbers the game's pass ids in submission order
  with the runner's views among them (`rm::newView`, `viewsBefore`, `viewsHere`, `splitPass`); every sink call naming a
  pass, `rm::copyFrame` and `rm::fxDraw` included, goes through rm. A pass comparing a draw's pass with an earlier one
  uses `rm::currentGamePass()`, never `p.pass` (it changes when a pass is split). Runner passes needing the world
  projection take it from a room draw (shader kind 1/2, unlit, opaque), never the frame's first draw (the sky, with its
  own near/far); D3D depth linearises as `(c6.w - d*c7.w) / min(d*c7.z - c6.z, -eps)`. The shadows' sun is the game's
  key light (the strongest directional `SinkLight`, through the inverse view; constant per location in play3). A caster
  resubmitted with `hulk_gfx_sink_submit_draw` from a draw hook runs before the lighting pass's hook (order < 10).
  Destruction (wdest0, docs/destruction.md): only smart props break (`CSPHulkPropInstance`+0x108 health, `FUN_001d6ec0`
  damage, `FUN_001d7d50` transition 13 at 0); in the original, room geometry and collision never change (the remaster's
  Breakable Buildings, below, does; world hits are decals via
  `FUN_001f6cd0` -> Lua `Damage_<type>_<material>`); prop damage is forgotten on room unload (`FUN_001e73b0`) and the
  save holds none. Ground height is `FUN_00202560` / `FUN_00201f20` (cached at character +0x1EA8): wrap those for crater
  collision and clear the caches. Remastered destruction or terrain state that affects play lives in `hulk_game_state` or
  the arena, computed in the module and seeded from game state (never `math.random` or the game's RNG); visual-only
  fracture and debris stay in the runner and are rebuilt after a restore.
  Hulk's move tuning is fight-script data (`scripts/fight/hulk.fig`; wtrav0, docs/traversal.md): `fig0` records are an
  8-byte tag hash (`v=v*0x1003f^c`, `FUN_002672f0`; branch names use the case-folding 0x267340), a size, and positional
  parameters in each class's registration order; transitions name nodes by index in the chunk, so append, never reorder.
  A remaster fight chunk is gated by not loading it (loaded but locked still allocates fight objects and moves the game
  hash). A new unlockable move takes a spare `CUnlockableMove` slot (0x266-0x2c9; wtrav0 counted ~37 unused; wtrav1/2
  took 0x2be-0x2c9; 0x2bb-0x2bd are free after the shipped range), so its purchase bit uses
  the existing save format.
  On macOS the app's SDL gamepads live on a "hulk-pad" thread (run/app/input.cpp, wpad1): SDL_InitJoysticks holds the
  joystick lock across the drivers' inits, and HIDAPI's IOHIDManager can block forever in IOServiceOpen when
  gamecontrollerd is deadlocked (Chrome's gamepad polling); the main thread's event pump (unless
  SDL_HINT_AUTO_UPDATE_JOYSTICKS=0), SDL_Quit and SDL's MFi connect observers all wait on that lock. Never call an SDL
  joystick/gamepad function on the main thread; read the pad thread's snapshot. `HULK_PAD_INIT_DELAY=S` simulates the stall.
  Traversal Moves (wtrav1, D242, traversal.c, docs/traversal.md §11): store moves in spare CUnlockableMove slots go
  after the store order's unlocked prefix (the store reads row n as order position n, 0x000c2c20; init.lua assigns
  positions only as the story unlocks moves, so an entry parked at the end lists but never opens). A move's locked byte
  (+8) also disables it in the fight script (0x12f110 needs unlocked and bought). Set store entries up from the
  store-list hook 0x000c21b0 (front end, before any UpdateSimulation). CJumpAction::vfunc_7 0x18d40 returns false near
  the apex (FallAction takes over); a landing is the motion state (+0x140, 3 = Air) leaving Air. Test knobs
  `HULK_TRAV_FORCE=C,J[,W,A]`, `HULK_TRAV_TEST_XP=N`, `HULK_TRAV_LOG=1..3`.
  Round two (wtrav2, docs/traversal.md §12): Wall Fling and Air Control take slots 0x2be-0x2c3 (0x2bb-0x2bd stay free;
  the shipped moves end at 0x2ba). A picture-only camera change goes in the logic view 0x4e231c after UpdateSimulation
  and is put back before the next (`hulk_wasm_traversal_pre_update`); never leave it changed across an update, or the
  audio listener, despawn and streaming see it. Scripted traversal runs that must reach the same place need paced Metal
  runs (`metal-input`): unpaced `input` runs reach gameplay at other frames.
  `HULK_TRAV_CAM=0`, `HULK_TRAV_GLOW=0`.
  Charge end and shockwave (wsprint1/2, docs/traversal.md 13): the charge drops after 0.3 s below 60% of its target
  (ground speed = min(velocity +0x80, smoothed covered distance): the velocity stays at the target while he is held back).
  Above 2/3 charge a shockwave hits through the explosion pool's per-object calls (FUN_001b4d00 over DAT_004e2158 +8: kind
  1 CCharacter 0x43ae0 with the Hulk's +0x12c instigator, kind 7 CCivilian 0x81420 with a given velocity, kind 5 prop
  0x1d6ec0), in heap 0xd, never hitting his team (+0x11c -> +0x1b0), Hulk-class or player-controlled characters or co-op
  Hulks. Running into a prop or car, the game's hit ends the sprint node first: test the charge end against a wall. Knobs
  `HULK_SPRINT=slowFrac,slowTime,waveFrom,radiusIII,damageIII,push,props`, `HULK_SPRINT_SEEK=F0-F1[:bits]` (1 pedestrians,
  2 enemies, 4 partner, 8 props), `HULK_TRAV_LOG=1|2`; co-op tests take `HULK_COOP_HOST_INPUT=ITEMS` (host's pad only).
  Quick Charge / Quick Weaponize (wcharge1, docs/traversal.md 14): slots 0x2bb-0x2bd, so 0x2bb-0x2c9 are all remaster moves
  (22 indices init.lua never sets up remain inside 0x266-0x2ba: check the C++ readers of move indices before using one).
  Every hold-to-charge move is a hulkfight `charge` track (ChargeAction::vfunc_3 0x171860 sets the rate, vfunc_5 0x1718f0
  adds dt x rate to CCharacter +0x1e58); the wait before charging is the node's own. A player's motion fight::ActionList
  is CCharacter +0xdc (+0xb4 runs only without a controller slot). A node ends with its animation clip (choreo2 plays at the
  driver's +0x228 rate): to speed a node, scale its list's dt (0x2322f0) and the rates of the animations it starts
  (AnimationAction::vfunc_3 0x13d410, combat.c's hook). Store items gated by story use `k_gate`; the Buy Menu's text is
  built when the store list runs at load (0x000c21b0). Church menu by script: down moves need ~60 frames between presses.
  An orb is found by its mesh (prim buffer + texture) once a sprite + mesh pair was adjacent in either order: the game
  sorts blended draws back to front, so the pair is adjacent only in some frames (wpol1; `HULK_LIGHT_TRACE=a:b` logs each
  presented frame's orbs and lights). A runner pass's choice that depends on the presented frame goes in
  `rm::Pass::late` (per presented draw), never in `packet`, which at 60/120 fps runs when the update is recorded. The
  controller-stall banner (input.cpp, Core Text) shares sink overlay slot 0 with the movie skip ring (movie.c
  `hulk_app_movie_overlay` arbitrates it); other overlay users take their own slot (`hulk_gfx_sink_overlay_slot`: 1
  performance overlay, 2 menu arrows, 3 photo mode).
  Window interiors (wlook0, docs/look.md §5): layeredReflect's facade alpha is 0 exactly on the glass; its stages 1/2 are
  a texgen'd sphere map and a UV-mapped night window-light layer (the lit-office pattern), told apart by
  `u_vc[48+s].x > 3`. run/app/windows.cpp redraws each building draw as a decal (vs_px_ff.sh `PX_DECAL` depth pull,
  less-equal, mask blend) from the next rm hook into the kept packet's view, at order 3. A runner fragment shader reads
  the draw's vertex constants by declaring `uniform vec4 u_vc[96]`; its helpers take varyings as arguments (bgfx hands
  varyings to `main` only). Remastered option rows each take the next Quality index (`rm_pass.h` k*): rebase before
  landing a new row.
  Developer mode (wdev1): `developer=1` in port_settings.txt or `HULK_DEV=1` (read at launch) lists Gameplay Options
  rows keyed `dev_*` (e.g. Force Charge Sprint / Mega Leap / Original Moves / Wall Fling / Air
  Control, Breakable Buildings, Co-op Hulks); outside it they are unlisted, their strings are
  not added and they take their faithful value. Forces answer through hooks (0x12f110, 0x92940, 0x19e910), never game
  memory; the save capture 0x8b560 reads every purchase bit through 0x92940, so a hook changing that answer passes the
  real bit through during the capture. `HULK_DEV_TEST_FROM=N` (tests) starts Force Original Moves at frame N. Scripted
  runs reach the option screens from the pause menu (START, Options = 3 downs, Gameplay Options = 4 downs): the main
  menu's column switch ignored scripted d-pad/stick input.
  Reflections (wssr1, docs/reflections.md): run/app/ssr.cpp redraws the world pass's opaque draws (additive glows as depth
  only) from a draw hook into its own G-buffer (RGBA16F + D32F) and traces at the frame's first effect, before HDR's
  views; a pass resubmitting draws from a draw hook runs before lighting (order < 10). Wet ground is a room face up in
  world space (world up = the room modelview's second column); night is rooms' fog luminance < 0.15 (downtown night
  0.087); layeredReflect glass is stage 0's alpha-0 texels. Window decals draw before the trace and get SSR from its
  composite; later passes read `rm::ssrResult` (ssr.h).
  Night Lights / Atmosphere (wlook2, docs/night.md): run/app/nightlights.cpp turns the world pass's additive glows
  (unlit, depth tested; sprite centres from `rm::transientVertices`, colour from `texpack_mean`) into world-space lights
  matched by place across frames (static within 1 unit), handed to every per-pixel program as a tiled list
  (shaders/rm_city.sh: s_rmCity at stage 5, u_rmCity[3]; every program of ours declares and binds it). The sky dome uses
  the rooms' projection: find it as the shader-kind-0 mesh around the camera before the first room draw (atmosphere.cpp);
  the game's sky layers write depth hundreds of units out, so depth-based passes treat view depth > 600 as sky. Never
  write `toWorld(x, x)` in place (an aliased output put the camera hundreds of units off).
  Shop fronts / headlights (wlook4, docs/night.md §4): city lights are 3 texels (rm_city.sh kinds 0 point, 1 lamp, 2 spot,
  3 shop-front segment), 24 a tile (Android 8). The game draws tail-light glows but no headlights: a car is a lit opaque world draw
  with a car-sized box, and its headlights are synthesised opposite its tail glows. Shop fronts come from layeredReflect
  walls' bottom edges whose 0.6-2.2-unit band is glass (`texpack_alpha_grid`, the facade's alpha through the stage's uv
  set); keep only feet within a unit of the lowest wall foot nearby (a global street height read basements). Knobs:
  HULK_NIGHT_SHOPS, HULK_NIGHT_CARS; HULK_NIGHT_LOG prints shop read/place counts.
  Look (wlook1, D243; docs/look.md): every unlit world shader with the view as its modelview (`simple`, `layered`,
  `layeredReflect`) is a room for the shadows (`rm::shadowWorldDraw`, casters and receivers); the shadow bias is per
  cascade and slope-scaled; AO uses a two-texel normal and an angle bias (D24 terraces band grazing ground otherwise).
  Bisect a picture artefact by turning options off one at a time (the "shadow acne" bands were AO's). Window rooms are
  chosen by their world-space centre; shops and lobbies sit within 4.5 units of the lowest building foot drawn lately.
  Colour Grade (`grade`, `rm::kGrade`) runs only inside HDR's tone map (`rm::gradeConstants`); clamp channels at 0
  before any curve that divides. `HULK_GFX_WINDOW=1280x960` makes `HULK_GFX_SHOT_GAME` captures 1280x960.
  Grass (wgrass1, docs/grass.md): run/app/grass.cpp classifies textures (worker thumbnails), keeps room prim buffers
  (rm hooks `indices`, `textureCreated/Level/Dropped`), strews level ground draws with instanced clumps through the
  draw's own combiner on the CPU, and draws them after the ground draw (order 4; with AO on, after AO's apply: `rm::grassAfterAo`); `shaders/rm_grass.sh` is the one grass
  test (the reflections' mask uses it). A replayed draw (60/120 fps) carries frame N's combiner key (interned),
  modelview/projection/view and lights from interp.cpp's stream, not interpolated; vertex constants are the interpolated
  ones, and nothing else a packet points to survives recording (wwin2: interiors and the far field were missing at 60/120). Render-only animation takes `interp_display_time()`.
  Frame budget (wperf1, docs/performance.md): the remastered defaults hold <=12 ms of GPU at 1280x960 on the M3 Air
  (~7.5 ms at wperf1's defaults: TAA, Reflections Low, Render Scale Auto; the passes added since have not been
  re-measured together on the Air). Measure a pass by turning it off on a quiet laptop
  (build/wperf1/scripts/meas.sh waits for quiet); rank passes by `HULK_<PASS>_AB`. bgfx's frame GPU timer reads ~1.8x
  high (frames overlap) and its per-view timers are unusable on Metal; MSAA on the half-float scene multiplies every
  full-screen pass. TAA (msaa value 1, taa.cpp) jitters scene draws in `late()` by each vertex program's clip rows; a pass
  submitting its own draws from a draw hook after lighting (order > 10) consumes lighting's pending uniforms and textures:
  submit from `late()` or at order < 10. Upscaler / Render Scale (upscale.cpp): Auto caps the scene at 1280x960 pixels
  and an upscaler brings it to the present (FSR 1; temporal when AA is TAA, below; `hulk_gfx_sink_present_source`). The performance overlay uses sink overlay slot 1;
  slot 0 stays movie.c's.
  Temporal upscaling (wperf2, docs/performance.md 4.2/8): Upscaler Temporal (TAA) / MetalFX (TAA) imply TAA
  (`rm::upscalerTemporal`; passes see the effective table via `rm::settings()`); Auto is temporal only when Anti-Aliasing
  is TAA (MetalFX on macOS, ours elsewhere; Android FSR 1). Under them TAA does not resolve: it hands motion (RG16F),
  a D32F depth copy and a HUD coverage mask to upscale.cpp (`rm::temporalFrame`). MetalFX encodes through our bgfx Metal
  view hook (`bgfx_hulk_mtl_set_view_hook` / `bgfx_hulk_mtl_texture`, tools/wine_gfx.py PATCHES): the app links only
  against our patched out/host/lib. Linux and Android bgfx ask for >= 4 swapchain images under gamescope
  (the HULK_VK_SWAPCHAIN_MIN patch; VUID 02839). Linux and Android bgfx (Vulkan) have no GPU timers
  (HULK_VK_NO_TIMER_QUERY; `HULK_<PASS>_AB` prints nothing there). Knobs:
  `HULK_UPSCALE_AB=N`, `HULK_TU=...`, `HULK_TU_DEBUG=1`, `HULK_MFX=0`. Replays pin faithful values for unpinned rows:
  pin every remastered default when measuring 'the defaults'.
  Playthroughs (wplay4, D244; docs/playthrough.md): `tools/playthrough.py record --name N [--from-save DIR]` plays on
  from play3's end (frame 56,564) or the last session's end under replay rules, recording pad 0 per poll into
  build/playthrough/N/N.hrp (a SEG1 trailer: each segment's (frame, poll) bounds and the live DoWork step). Snapshots
  (sched.c ff_snap_write/ff_snap_read) are per executable. Replay with `native_replay.py run --rec N` or
  `wasm_build_job --test N:FRAMES`; checks are against N.self.ckref (our own records past play3). Presents differ by
  renderer (Metal vs d3d_null during loads): key boundaries by GameClock frame and poll, never SIM->frame. The replay
  clock stands still between GameClock updates; only a playthrough's own segments move it in a wait, else Load Game
  freezes. Rule 2 (20d163394, SEG1 trailer v2, per segment): the clock moves 1 ms a poll after a count of the recording's
  polls without an update (replay.cpp kStallPolls = 200), never of clock reads (the game's d3d layer reads the clock at
  every present, so null and Metal counted differently and play4 segment 1, rule 1, replays only with Metal past
  64,475); older (v1) segments keep rule 1: 20,000 reads, then 1 ms a read. `record` prints `frame X of Y` while it
  catches up. play4 reaches outskirts_day (c02m01); no mission uses downtown_day (day = outskirts, dusk downtown = ch. 3).
  Metal tests of a playthrough (wplay5): `wasm_build_job --test metal:REC:FRAMES[:SHOTS]` / `metal-ab:REC:FRAMES` (REC a
  tools/playthrough.py name) ship the .hrp, .self.ckref and seed save and are judged by REC.self.ckref too (`records_ok`);
  play4 to 91,500 takes ~6.5 min. Missions -> locations (init.lua, docs/playthrough.md): the dam is c07m03 only; the river
  is the day outskirts' rooms r301..r489, which play4 never visits. `wasm_build_job fetch`
  puts the app at DIR/hulk-app, which `--exe JOB` follow-ups need.
  Build id (wver1): apps and APKs carry the short commit (`+dirty` for local builds with uncommitted host files or tools,
  `+N` for N queue overlay files): stdout `hulk-app: build <id>`, the window title, Info.plist, the APK's versionName and
  SetupActivity. `wasm_app.py build` writes it from HULK_BUILD_ID (wasm_build_run.py sets it) or git into
  app-gen/hulk_build_id.h, so only the runner recompiles; bundle and apk read it from the binary's `HULK_BUILD_ID=` tag.
  Host-only: never put it in module memory or menus.
  The Linux app (wlinux1, docs/wasm-port.md "The Linux app"): `tools/wasm_linux.py prep|pack` on the Mac (wasm2c,
  SPIR-V shaders), then `sdl|bgfx|build` in a container on the Linux host (never packages in the host OS) and `bundle --out
  DIR --with-game PACK` (hulk-app needs only libc/libm; resources/game.hulkdisc; hulk.sh; .desktop). `<app dir>` on Linux is
  $XDG_DATA_HOME/HulkUD or ~/.local/share/HulkUD; the renderer defaults to vulkan; movies load the system FFmpeg 8 by
  soname unless the bundle's lib/ holds them. Linux x86-64 play3 null records equal macOS's (62,003 frames). Tests on a
  player's device set their own HULK_APP_DIR/HULK_SAVE_DIR and leave the player's folder alone; with the screen off
  (DPMS) KWin throttles presentation to ~20 Hz and never maps X11 windows: measure speed and test X11/Game Mode with
  the screen on.
  Vulkan has no unbound-texture default: a sampler a program declares and a draw leaves unbound reads garbage (Metal
  reads zeros), and on RADV can page-fault into VK_ERROR_DEVICE_LOST. A pass submitting a copy of a draw rebinds its
  textures (bgfx drops texture bindings at each submit, uniforms stay; `rm::lightingRebind`). Check runner changes with
  Khronos validation on Linux (`VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation`). bgfx's vertex/index buffer and texture
  handles are 4,096 each and shared with the game (peak ~1,000): a runner pass making many buffers budgets them
  (farfield.cpp keeps 1,536 for the game; exhausting them silently dropped the city's ground, cars and HUD). On the
  device `gamescope --backend headless -W 1920 -H 1080 -- <cmd>` gives Game Mode's environment without the screen. A
  Linux renderer change is verified with a city scene showing HUD, minimap, cars and enemies, never a quiet scene (wlinux2).
  Sampler bindings (wvk1, run/app/rm_bind.cpp): runner code binds, submits and touches only through `rm::bindTexture /
  submit / touch / sinkDraw` (tests/test_rm_bind.py; a new sampler name goes in rm_bind.cpp's table with its stage). A
  submit fills a runner program's declared samplers left unbound with dummies (not on Metal); a game draw whose later draw
  hook dropped the bindings gets `rm::lightingRebind` after the hooks (every renderer). `HULK_RM_BIND_CHECK=1` reports
  each (site, program, sampler) left unbound on any renderer: run it in Metal queue jobs after a pass change with
  `HULK_HUD_RES=2` (the queue's 640x480 windows never keep whud1's HUD tail). The kept tail reaches the sink with no draw
  hook: passes give HUD/menu draws what they need in `rm::tailBind` (Bazzite VUID-08114 on `s_rmShadowTexture`; SPIR-V
  binding = stage + 2). App jobs embed runner shaders compiled from
  their own sources (wtool1), whatever the shared directory holds.
  Far field draws (wperf3, docs/far-field.md "Draws"): a location is one vertex buffer, one 32-bit index buffer and texture
  arrays (one per format/size/levels class, <= 256 layers; per-vertex layers, -1 = white), drawn per bucket's run of far
  rooms through vs_rm_far/fs_rm_far with the template's constants and frag[6..13] (~40 draws downtown, was ~430; before it
  the handle pools held only ~1,150 of downtown's 6,706 groups). `DrawPacket::firstIndex` is honoured only under
  HULK_SINK_OVERLAY. fs_vp_stage.sh's `FS_STAGE_SAMPLERS`/`STAGE_TEX` guards let a runner shader replace the stage
  samplers (faithful outputs byte-identical).
  Quality Preset (wperf3, D255, docs/performance.md 3.1): `quality_preset` sets port_settings.c `k_presets`' rows
  (Desktop = the remastered defaults); a hand change shows Custom. Only a first run (no file) takes the platform default
  (import `plat_kind`: Linux Handheld Quality (D256, Ally X measurement), Android Handheld Battery, macOS Desktop; `HULK_PLAT_KIND` in tests with
  `HULK_SETTINGS_FILE=1`). A new performance-relevant row decides its preset values in `k_presets`; pinning
  `quality_preset=N` in HULK_SETTINGS pins its rows. Preset measurements pin `density=0`: Density in k_presets changes
  the game, and a Desktop-preset replay with it leaves play3's path at ~2,160. Estimates: build/wperf3/model.py.
  HDR Output (wedr1, D255, `rm::kHdrOutput` = 33, run/app/edr.cpp, docs/hdr-shadows.md "HDR output"): Off / On (EDR) / Auto
  on Metal with HDR on. The tone map keeps writing SDR; a gain map beside it (fs_rm_edrgain.sc) is applied at the present
  under the kept tail (hud.cpp holds the tail whenever EDR is on), so effects, grade and lens passes stay SDR and the HUD
  stays at paper white. The present and sink overlays draw with fs_rm_edrout.sc (sRGB curve -> extended linear Display
  P3) via `hulk_gfx_sink_present_program`. bgfx's Metal renderer rebuilds the swap chain only on a size or flags change
  (never format) and drops `BGFX_SWAP_CHAIN_HDR10` without `BGFX_CAPS_HDR10`: `hulk_gfx_sink_back_buffer_edr` narrows it a
  pixel for one frame and edr.cpp sets the layer's extended range itself. Queue Macs have no EDR screen:
  `HULK_EDR_HEADROOM=N` simulates one, and shots of the half-float back buffer write `game-N.exr` beside the .tga
  (build/wedr1/scripts/exr.py). `HULK_EDR_TEST=1` boosts every scene pixel (HUD check), `HULK_EDR_MAX`,
  `HULK_EDR_SPACE=srgb`, `HULK_EDR_LOG=1`. Upscaler outputs are half floats while EDR is on (RCAS clamps only at 0).
  Linux/Android HDR output: not built (docs/hdr-shadows.md).
  Motion Blur (wblur1, D255, `rm::kMotionBlur` = 34, run/app/mblur.cpp, docs/hdr-shadows.md "Motion blur"): the motion is
  TAA's (taa.cpp follows the camera and draws its velocity target with TAA off too when `rm::motionWanted`; no jitter or
  resolve; `rm::frameMotion()` hands over reprojection, depth, velocity and reset). Velocity alpha is 1 an object, 2 a
  skinned one (TAA tests > 0.5); skinned pixels take a quarter of their own motion and none of the camera's, so the Hulk
  stays crisp. Drawn at the first effect between TAA (20) and HDR (30); never the tail, cutscenes (`rm::cameraState()`
  bit 0), movies or cuts. Shutter 1/120 s of `interp_display_time`, at most 0.35 of a presented frame and 2.5 px at 480
  lines (the user wants it very subtle: 1/100 s / 0.6 / 5 px was plainly visible). Knobs
  `HULK_MBLUR=shutter,maxPx480,skinned,minPx480,maxShare`, `HULK_MBLUR_AB=N`, `HULK_MBLUR_LOG=1`.
  Grain without TAA (wlook3): under MSAA or no AA nothing resolves per-pixel noise, so a runner pass never relies on TAA
  to clean it (the reflections' blend gathers >= 1.25 trace texels on Low; AO's rotation is a 4x4 Bayer matrix its 4x4
  blur cancels). With AO on, grass blades draw after it (`rm::grassAfterAo`: an empty world-pass view after the apply);
  a pass submitting from the AO hook re-binds the handed-over draw with `rm::lightingRebind`. Check picture noise as
  one-option-off Metal shot runs with the player's settings pinned (aspect 43 for replays).
  Extra Debris (wdebris1, D255, `rm::kDebris` = 35, gfx/debris.c, run/app/debris.cpp, docs/destruction.md "Extra debris"):
  events come from entry hooks on `FUN_001f6cd0` (world hits) and `FUN_0027d4f0` (CSPHulkPropInstance transitions: key 1 a
  hit it survives, 13 out of HP, 7/8/9 collisions; state +0x40 before/after), read after the original, queued with
  `SIM->frame` and an identity and handed over only at a presented frame (gfx_quality 0x105..0x10d); the runner drops an
  event within 6 frames of a thrown one with the same identity or within 1.5 units (rollback re-sends them). The null
  renderer passes none: check with Metal. Collision faces' material bits (+0x16, bits 5..9) are 0 (Concretewall) on every
  face play3 hits, so the game always runs `Damage_<type>_Concretewall`: a pass needing a hit's material reads the room
  buffer drawn around the point (texture mean, baked vertex light); a prop's type is its StatePropData's Entity name hash.
  A runner pass's own world-space draws lit by the key light alone are too bright at night (the night key is a street rig;
  the city's light is baked into vertex colours): damp key and ambient by `rm::nightAmount` and scale by the rooms' baked
  light. Knobs `HULK_DEBRIS_LOG=1|2|3`, `HULK_DEBRIS=count,speed,size,life,dust`, `HULK_DEBRIS_AB=N`.
  Debris moves only while the game's time does (wpol2): gfx/debris.c sends 0x111 at a change, set by an UpdateSimulation
  with dt > 0 (SIM->clock is no pause signal: the virtual clock runs in the pause menu). With Shadows on, chunks cast into
  the objects' row through `rm::shadowCasters` at every present.
  Sky depth and the half-pixel (wfix1): the game's small blended sky layers after the dome and before the first room
  (the sun's disc and glow, ~50-150 units out) write depth; atmosphere.cpp drops those writes when Atmosphere or Lens Flare
  is on (a blended dome around the camera keeps its depth), which the passes testing sky by depth (> 600) rely on
  (`HULK_ATMOS_DUMP=a:b:/dev/stderr` prints each pre-room draw's depth write). The front end's half-pixel offset is half a
  640x480 pixel: app.cpp's set_pass records each scaled pass and `rm::halfPixelRescale` moves its draws' clip rows to half a
  target pixel before `rm::packet` (`rm::drawTail` again for the present size); a new path drawing held or kept game packets
  at another size calls it with that size (`HULK_GFX_HALFPIXEL=0` off).
  In-between presents (winterp1, D256, docs/performance.md 11): at 60/120 fps gfxstats' `interp` includes `hooks`, `submit`
  and `bgfx-frame` (every present is interp's replay); interp's own work is ~0.2 ms. A present is ~75% bgfx::frame's per-draw
  encoding (~1,400 draws: shadow casters 440, the reflections' G-buffer 235, the HUD tail twice). `HULK_RM_PROF=N` splits
  hooks by pass and kind, own vs in-between presents (a tick counter: clock_gettime per pass call cost 16% of the main
  thread); `HULK_SAMPLE=U:S` (macOS) samples the app into the shot dir. A per-present hook never repeats work that changes
  only when its inputs do (Night Lights' place() did 25 lookups per shop front per present). Metal shots of one build differ
  run to run (mac2 mean ~0.06, max ~12 levels; studio max ~5): judge a "same picture" change against a HEAD-vs-HEAD pair.
  In-between reuse (winterp2, D256b, docs/performance.md 11.1): at 60/120 fps the shadows' casters and the reflections'
  G-buffer are drawn in full only at an update's own present; in-between presents reuse them when `rm::presentInfo().reuse`
  and the pass's cache serial is `.prev` (`HULK_INTERP_REUSE=0` off). interp.cpp clears the chain at cuts, restores
  (`interp_discontinuity`), direct presents and context loss; a pass drops its cache on settings, target or `_AB` changes.
  reuse.h's `DrawCache` keys a pass's redraws by `rm::drawIndex`/`drawMatch` plus geometry and world placement. Shadows keep
  the cascades' world-space fit and rebuild the camera-space rows each present (never re-fit on a reused present); unmoved
  objects go into a static layer blitted into the objects' row, characters and moved draws are drawn over it each present.
  Reflections reproject the kept G-buffer (fs_rm_ssrrepro.sc) and draw only moved draws over it, so `rm::ssrGbuffer` /
  `ssrResult` handles change between presents. The HUD tail goes into the scene only when the present keeps the front
  buffer.
  Foliage Wind (wsway1, D255, `rm::kFoliageWind` = 36, run/app/foliage.cpp, docs/foliage.md): trees bend in the draw's
  object space (vs_px_ff.sh `PX_WIND`, shaders/rm_wind.sh) with per-draw uniforms from `interp_display_time()` and the
  tree's place; the shadows' casters, the reflections' G-buffer and TAA's motion take the `_wind` shaders and
  `rm::windBind` (prev = the last presented frame), so they stay attached. Vertex program 6 is mostly fences, wire, poles
  and signs in play3: a model (the buffers drawn in a row under one modelview, one shared box and foot) sways only when a
  texture is leafy (>= 10% alpha-tested holes, green or a red crown; sampled at upload). The desert's sagebrush is vp0 in
  world-space buffers of many bushes (no foot): it only rustles. Blasts come from lens.cpp's heavy-shake level
  (`rm::lensImpact`) at the Hulk's skin draw. Knobs `HULK_WIND=bend,flutter,dirDeg,blast,leafSat`, `HULK_WIND_LOG=1..3`,
  `HULK_WIND_AB=N`. grass.cpp's pushers are skinned draws (lowest bone; Hulk 1.7, others 1) and car-sized lit objects;
  vp6 pushes nothing (wpol2).
  Weather (wrain1, D255 item 8, `rm::kWeather` = 37, run/app/weather.cpp, docs/weather.md): picture-only rain, wetness and
  puddles from a runner model on the game's clock (SIM->clock, word 0x10f; the display clock between updates: wweather2
  below), keyed to the location and the session's seed (`HULK_WEATHER_SEED`; drawn at launch, a guest takes the host's). gfx/weather.c sends the location (CGame = World +0x54, its +0x28
  CWorldStreamManager, char[32] name at +4; not the World's +0x28) as gfx_quality 0x10e: desert, proving ground and interiors
  never rain. The reflections' G-buffer is built whenever weather shows (Reflections Off too) and marks room surfaces with
  class + 4 (readers take the class mod 4); the sky is a G-buffer pixel with no opaque world draw or a far non-room one (a
  depth > 600 test split outskirts_day's sky). Ground darkening runs at the world's first translucent draw, rain and the
  overcast sky at the first effect; a pass adding over the scene skips letterbox rows by blitting scene columns (it cannot
  read its own target). Puddles and ripples are keyed to world x/z (shaders/rm_weather.sh); `rm::weatherSun()` dims sun
  shadows and light shafts. Test with `HULK_WEATHER=RAIN:WET[:PUDDLES]` (`1:1` soaked, `0:0.6` drying; `HULK_WEATHER_ANY=1`
  anywhere), `HULK_WEATHER_LOG=1`, `HULK_WEATHER_AB=N`. gfx_quality words 0x100..0x111, 0x120..0x124 and 0x130..0x133 are taken (0x10e/0x10f the weather's location/clock,
  0x110 wbreak1's block, 0x111 debris' time-moves flag, 0x120.. rumble, 0x130.. photo mode): check app.cpp's ranges.
  Co-op weather (wweather2, docs/multiplayer.md §24): the schedule's clock is SIM->clock (gfx/weather.c word 0x10f),
  followed between updates by the display clock, and the state is stepped on a 0.25 s grid from an exact anchor (two dry
  slots' 430th second; Always Rain two slots back), so it is a function of (seed, location, row, clock): late joiners,
  restores and every display rate see the same weather at a frame. The host's seed rides in the join package (`HKW1` after
  the snapshot; no protocol bump). Replays advance SIM->clock one field a present (free play two): replay weather runs at
  half speed. Knobs `HULK_WEATHER_SHOT=S,...` (shots by game clock: the same frame on every peer), `HULK_COOP_TEST_VIEW=k`
  (a guest follows Hulk k); `HULK_WEATHER_LOG=1`'s `weather: at T s` lines are the grid's exact state.
  Missile Defense (wmiss1, gfx/combat.c, docs/combat.md): `missile_defense` (Gameplay, remastered-only, default On,
  changes_game/SIM_KEYS). Clap = AnimationLinkedAction 0x13e070 (clap anim hash at track +0x18) then WorldConeDamageAction
  0x143df0 (the cone track runs in ~45 hulk.fig nodes, not only the clap); missiles in its wave get owner +0x44 = the Hulk
  and life 0 in ProjectileMissile::vfunc_4 0x19e910 (combat.c's hook, then traversal.c's). Air recovery (StatAction
  0x12f9b0, `action_air_recovery`) sets the invulnerable +0x110 / invincible +0x1b18 timers to 1.25 s. Punch-back arc
  0x3b580 (+0x1b58 count, +0x1b5c radians, +0x1b60 ref): x1.5, last drop held as long again (0.15-0.6 s); the original
  deflects only body hits and play3's missiles burst at his feet, so a missile within 5 units of his chest inside the arc
  is sent back too. A host call of a hooked address (ff_call_this 0x3b580) comes back through its own hook: flag it.
  Missile damage lands in the target's own update (queued hit): compare health per update. Developer rows in a replay need
  `developer=1` pinned (HULK_DEV is ignored in replays). Knobs `HULK_COMBAT_LOG=1|2`, `HULK_COMBAT_FROM=F`,
  `HULK_COMBAT_TEST_CLAP=P[:F0[:F1]]`, `HULK_COMBAT_TEST_PUNCH=P[:F0[:F1]]`, `HULK_COMBAT=near,range,speed,cosHalf,time,
  recover,extra,arc`.
  Combat Assists (wcombat2, docs/combat.md 7): the `missile_defense` row's label (key unchanged). Juggle breaker: hits with a
  reaction 0x437a0 and pushes 0x43ae0 (which calls 0x437a0 inside its TU: that call is flagged so it isn't counted twice) are
  hooked for Hulks; a second knock-back within 2 s sets the invulnerable timer +0x110 for 1.25 s (damage still lands). With
  the row on, play3 leaves the recording at 15,285 (records unchanged with it off). The Titan's beam (c04m05,
  FireBeamAction 0x1966f0) pushes every update via 0x43ae0. Tank swing = the tank grab (anims 0x8101997a/18987ccd) and the
  hammer-toss spin (b42108a2/a10f2db5), both uninterruptible (+0x114): half damage while swinging (health set 0x3b1c0) and
  Jump cancels after the first hit window; plain animation tracks begin in AnimationAction::vfunc_3 0x13d410. A move is
  ended from host code as 0x437a0 does it: 0x37000, then ActionList::Reset 0x232240 on +0xb4, then 0x40170 to drop.
  Scripted runs reach a mission with `HULK_COMBAT_WARP=MISSION:FRAME`; HULK_ROLLDEEP in free runs reports 0 identical
  (compares nothing): use HULK_ROLLTEST there.
  The church menu (wskin3, docs/multiplayer.md 20): the front end's `computer_interface` screen ("Church"; Return to
  Gameplay reloads the level, so no Hulk exists there); its 9th place is the Skin selector (fe_options.c, one named int;
  `OnTransitionInStart function "Port_ChurchSkinShow"` refreshes it each time the screen opens). A choice takes the cheats
  screen's path (skins.c `hulk_wasm_skin_menu_choose`): the next level load wears it and the save keeps it; remastered
  only; in a session it changes player 0's skin. A plain selector's `OnSelectionChange -1 -1 function` never fires (the
  cheats screen's per-entry form): use a NamedValue with an int callback. Free runs from a save: `wasm_build_job test
  --files SAVE/U/X/f=wbrun/free.seed/U/X/f` (copied into each run's save folder).
  Rain cover (wpol2, run/app/raincover.cpp): a persistent top-down room depth map, 512^2 over 256 units, each room drawn in
  once when first seen (re-centred past 64 units); `rmRainOpen` (rm_cover.sh, s_rmCover stage 7) stops streaks, splashes,
  ground darkening and puddles under a room surface 0.7+ units above. Knobs `HULK_COVER=0`, `HULK_COVER_LOG`,
  `HULK_COVER_AB=N|-N`, `HULK_COVER_SHOW=1` (covered ground red). bgfx refuses a program whose fragment `$input`s differ from
  its vertex `$output`s (rm::program returns kNoHandle silently): a runner fragment shader paired with a shared vertex shader
  repeats its outputs. A runner view touched every frame with nothing drawn costs ~0.3 ms of GPU: set a view up only in
  frames that draw into it.
  Battery pass (wbatt1, docs/performance.md 12): the light shafts' far map is kept in world space (shadows.cpp: the far map is
  1152 texels, a square 1.125x the far slice's 1024-texel fit; only rooms new to it are drawn; redrawn when the far slice leaves the square, the sun turns,
  or a room in it changes or drops; `HULK_RAYS_FARCACHE=0`, `HULK_FARMAP_AB=N`, `HULK_SHADOW_LOG=1`). Soft particles' cost
  is their shader, not the depth copy or split (`HULK_SOFT_DBG=1|2|4`): `simple` sprites take `fs_pxsoft_<hash>` (constant
  stages, shaders/px_soft.sh); a runner program rewrapping the faithful combiner is specialised per combiner key, never
  the generic one. Measure preset costs by in-run `_AB` lines and draw counts (separate runs on a host differ by up to
  ~50%); Metal picture pairs pin `weather=0` or `HULK_WEATHER_SEED`.
  Density / Military Response (wcrowd1, D257c, gfx/density.c, docs/density.md): the ambient caps come from the Lua bindings
  0x79370 / 0x79440 / 0x79420 / 0x7abc0 (at most 20 / 20 / pool / 10); heat waves are `cloud` and `strike_team`
  encounter-generator adds (0x1f93e0), in free roam only. CActorManager +0x32c = 9 caps characters (0x2b590 kills
  expendables beyond it; each co-op Hulk takes a place). The rows scale script values in entry hooks and keep the raw values
  in hulk_game_state, so a change re-applies at once. Density is in `k_presets` (lead, 11-29: the first game-changing row in
  a preset; a preset change then changes the game, like any per-session row). A replay with a game-changing row on leaves
  the recording's path: test with `HULK_DENSITY_FROM=F` from a city frame and judge counts, heaps and hashes, not records.
  More than 20 pedestrians/vehicles needs larger CAmbientsManager lists (HULK_PORT_ABI). `HULK_DENSITY_LOG=1|2|3`.
  Rumble (wrumble1, D257c, gfx/rumble.c, run/app/rumble.cpp, docs/rumble.md): before it the app had no rumble at all
  (host/input.c XInputSetState returned at once). `rumble` Off/Original/Enhanced plus `rumble_strength`: feel only, each
  player's own (not in `hulk_settings_line`). XInputSetState keeps the motor words (+0x42/+0x44) in `ff_xinput_motor` and
  writes nothing back. Events: damage formula 0x13f20 (traversal.c's hook), world hits 0x1f6cd0 and prop transitions 0x27d4f0
  (debris.c's hooks), attach 0x1ead0, fight PropThrowAction 0x182490 (play3's throws; CSmartPropThrowAction 0x16120 never runs
  there), explosion pool 0x1b4620, plus polled motion/health in hulk_game_state. Keys (frame, kind, id) live in a host-side
  ring and flush from `ff_frame_checkpoint`, never while resimulating; a new felt-event source pushes through `push()` with a
  stable identity. Pads play the mix on the macOS pad thread, elsewhere on the main
  thread at pad reads and paces; a DualSense gets right-trigger resistance via `SDL_SendGamepadEffect`. `HULK_RUMBLE_LOG=1..3`.
  Spatial Audio (waudio1, D257c, gfx/audio.c, run/app/audio_spatial.h, docs/audio.md): the game never uses DirectSound3D.
  radsound's Xbox HAL pans each emitter itself (0x0024d140 from listener *0x004e6200: pos +0, forward +0x18, up +0x24) and
  hands DirectSound four speaker-bin volumes per mono channel (0x00258f90, SetMixBinVolumes(buffer, channel+0x24)). The
  module finds the channel's emitter on the HAL's player list (*0x004e5ce0 +0x1c; channel n at player +0x20+4n, emitters
  +0x64) and sends `aud_spatial` (direction in the listener frame, right = up x forward, distance, gain ratio). The runner
  renders a positional voice from its bins' power: Headphones = Brown-Duda spherical head (ITD, head shadow, pinna, early
  reflections, air), Speakers = the game's pan plus air/behind filtering, Original = hulk_audio_render unchanged; the SDL
  mixer is untouched. A run/app file needing audio.cpp's statics is a `.h` included by audio.cpp (every run/app/*.cpp
  compiles on its own). Sound-only, each co-op player's own. `ff_audio_restored` also restores each voice's mix bins,
  spatial data and the HAL's I3DL2 settings (*0x004e5ce0 +0x38). Offline renders: `HULK_AUDIO=2 HULK_AUDIO_FRAMES=A:B
  HULK_AUDIO_CAPTURE=x.wav` in a play3 test; knobs `HULK_SPATIAL=pinna,er,air,rear,level`, `HULK_AUDIO_LOG=1`.
  Breakable Buildings (wbreak1, D258 stage 1, `dev_break` developer row, gfx/breakable.c, gfx/break_geom.h,
  run/app/breakable.cpp, docs/destructible-buildings.md): every collision test of a room mesh goes through two queries, the
  box query `Range::FUN_002fa1f0` (ground, contacts, VisCache FUN_002fa290) and the top-level call of the segment query
  `FUN_00307240` (rays: climbing, camera, sight, world hits), both filling DAT_00555440 (count at *DAT_0055543c, 0x400).
  Entry hooks after the original drop a building's faces and append ours, which live in copies of the room's SharedData
  arrays (+0x08 vertices, +0x18 faces) in `hulk_game_state`, the original pointers put back before `SharedData::vfunc_2`
  0x002f3be0. VisCache reuses face lists while the mesh's +0xd0 stamp is unchanged: give the mesh a fresh one
  (DAT_00555448 + 0x3d70000) after changing its faces. `hulk_game_state` statics sit above 1 GB: a pointer check up to
  ARENA_HI rejects them. The runner gets the cell masks at each present (gfx_quality 0x110, a module address) and cuts room
  draws in `late()` by break_geom.h's rule. Knobs `HULK_BREAK_LOG=1|2`, `HULK_BREAK_TEST=F[:G[:X:Y:Z]]`, `HULK_BREAK_AB=N`.
  Building index (wbreak2, D258 2a/2b, gfx/break_index.c, docs/destructible-buildings.md 9): the module builds each
  location's buildings from the player's rooms.rcf at first need (collision catalog, 1-unit height map, 81-unit grey opening
  for the ground, roof regions merged by shared perimeter, walled/flat/compact filters); host memory only, deterministic,
  its hash in `HULK_BREAK_LOG` state lines (peers compare it). Downtown's day, dusk and night rooms have bit-identical
  collision: identify a loaded room by signature within the game's location (CWorldStreamManager's name), never by
  signature alone. A face or render triangle belongs to a building by break_geom.h `bk_owns` (the point half a unit behind
  it lies in the footprint). Damage lives in a 256-entry table keyed by (location, building); 20 room slots hold room copies
  (16.7 MB of hulk_game_state worst case, zero pages until used). The proving ground has no buildings. play3 is in
  downtown_night 13,315..33,213 (church hub at 13,565 and ~30,000). Knobs `HULK_BREAK_FROM/NATURAL/HITS/SHOW`.
  Stage 2c/2d/2f (wbreak3, docs/destructible-buildings.md 10): run/app/break_view.h hands the damaged buildings to every
  pass that draws what a building holds (far field, decals, Night Lights, the shadows' kept far map); a new consumer decides
  once per `rm::breakSerial()`, never per present. breakable.cpp's cut skips the game's decal draws (66-vertex, blended, no
  depth writes: swapping a decal's buffer left `s_rmDecalDepth` unbound). To hide a game draw from `late()`, keep the passes'
  bookkeeping and mask its writes (`writeMask = 0`). Props on a broken part: the CSPManager is the World's +0x0c, loaded
  props at +0x1e620, count +0x1e820; break one with `FUN_001d6ec0(big, 0, 1)` (the next update fires transition 13) or send
  it to its chain's end with `FUN_001d6770`; leave +0x194 (indestructible) and +0x148 (carried) props alone. Tuning `bk_tune`
  / `HULK_BREAK_TUNE` (play3's world-hit scales: punches 0.5-1.4, landings 1-2, thrown props 0.5-2). Test knobs
  `HULK_BREAK_MANY=F:D0:D1:N[:C[:A]]`, `HULK_BREAK_WALL=F,...`, `HULK_BREAK_PROPS=0`.
  Mission protection (wbreak4, D258 3a, gfx/break_mission.c, docs/destructible-buildings.md 11): a mission's dependencies
  are its `art/missions/<id>/<id>.dh` (locators, state props, patrol paths, volumes, effects), read from the player's
  art.rcf at run time (game z = -file z). A mission runs from the load of its data (entry hook on 0x001faf70, game state)
  until the scenario state (World +0x2c +0x0c) reaches 1/3/5; free roam after a story mission keeps its data loaded with
  progress "complete" (flow manager *0x004dd6ec +0x38: +0x80 chapter, +0x84 mission, progress table +0x158), so
  "complete" counts only at load time. Protected buildings take no damage and are restored at their mission's start;
  buildings beside spawns, checkpoints and mission markers never collapse; a collapse waits while a non-Hulk character is in
  or on the building. `dev_break=2` (Missions Too) turns protection off; `HULK_BREAK_MISSIONS=0|1`, `HULK_BREAK_SHOW=2`.
  Never call game code from a per-update hook check (`ff_call_this` writes the game's dead stack): read the game's tables. Natural-damage replays leave the recording's path: judge missions by
  protection, restore and determinism checks, not recorded completion.
  Breakable Buildings player row (wbreak5, docs/destructible-buildings.md 12): `breakable` (Gameplay, Off/On with the
  game's own strings, remastered-only, default Off, in no preset, `changes_game`/SIM_KEYS) and the developer twin `dev_break`
  feed one value through port_settings.c `apply_break` (the developer row's value when not Off, else the player row's:
  always missions protected). Damage is session-only (user, 11-29): an entry hook on FUN_000865d0 (GS_FRONTEND's entry)
  forgets the table; the pause menu has no Load, so every load or new game finds the city whole, and nothing reaches the
  save. Scripted front-end paths: pause > Exit to Main Menu is up, A, up, A (the quit confirm defaults to Cancel); pause >
  Save is 5 downs, A, A (slot), up, A (Overwrite; Cancel is the default), then A at "Save Successful". A queue test starts
  from a shipped save with `--files SRC=wbseed/U/...` plus `--test-env HULK_SAVE_DIR=../../../../wbseed`.
  Replays' no-fmv (QueueMovie 0x001b7310 queues nothing) never stops a movie, so its `fmvm_SetRumbleEvent` events pile
  up in CFMVManager +0x124. The buffer 0x001b7290 holds 80 events; port builds grow it (HULK_PORT_ABI, wcrash1,
  48bb390c2; free play frees it at each stop 0x001b7970; test tests/wasm/fmv_rumble_replay.sh). An "arena corrupt" crash in a diverged replay is not necessarily the lane's own code:
  catch the writer with an lldb watchpoint on the bad header (base `expr ((char*(*)(void))hulk_run_memory)()`; a Python
  callback module must not be named `wp`).
  Picture's camera (wcam1, gfx/camera.c, docs/photo-mode.md, docs/look.md 8): the frame's render function 0x001c3e10 is
  hooked; write the camera into the logic view 0x004e231c on entry and put it back on return when the matrix and FOV are
  still yours (the view's derived values are recomputed during the render: a whole-0x7c compare never matches). The render
  updates particles for what it draws, so any render-time camera change moves play3's records: Field of View and Camera
  Shake are `changes_game`. A shake is the camera's +0x8c matrix before vs after CGameCamera::vfunc_35 (current while
  +0xcc is set). Photo Mode (R3 in the pause menu) plays each photo frame twice through the ring (shown with the photo
  camera, then hidden from the keyframe with the game camera), so it leaves no game state; netplay.c ignores
  `hulk_wasm_photo_replaying()`. The pause wash is CRenderManager's glow words 0x4e2254..60 and 0x4c3bf0..0c (re-sent when
  0x4e2264 is set), its motion blur 0x001c16e0. Sink overlay slot 3 is photo mode's help; `hulk_gfx_sink_overlays_hidden`
  hides every overlay. Knobs `HULK_FOV=P`, `HULK_SHAKE=N`, `HULK_CAM_LOG=1|2`, `HULK_PHOTO=0`, `HULK_PHOTO_DIR`.
  Co-op, game side (wcoop1, D246; src/platform/wasm/gfx/coop.c, docs/multiplayer.md §17): up to 3 Hulks, one per
  instance's local view. The game sums all four pads into one CController (0xae130); co-op gives ports 1-2 their own
  CController/CSimController (hooks 0xae130 / 0xb3d80 / 0xb3d20; ports 1-3 sum into the controller's C/D blocks).
  Extra Hulks come from the actor spawner 0x2b970 (`hulk` template). `dev_coop_local=N` (developer mode) spawns N-1;
  `HULK_INPUT` takes `pK:` items for pad K. The local view (`hulk_wasm_coop_set_local_view`, `HULK_COOP_VIEW`) is
  picture-only. GameClock::Update (the checkpoint) runs between World::Render and the next UpdateSimulation: a
  picture-only change to the logic view is put back when World::Render returns, or the records' camera tag moves.
  Online co-op (wnet1, D246, docs/multiplayer.md §18): runner run/app/netplay*.cpp (libjuice 1.7.4 vendored unchanged in
  run/net/libjuice, MPL-2.0), module gfx/netplay.c. The co-op protocol is `kProto` in netplay.cpp (5 now: 2 MACs, 3 the
  SNAPACK window, 4 rollback, 5 T_PART); a change bumps it; a remote player's pad goes into `SIM->pads[k]` (wcoop1's Hulk k).
  Lockstep keys input sets by presented frames, never GameClock updates (the pause menu reads pads with no update).
  Peers share a renderer class (pddi front end, or all null). The desync check compares `ff_probe_digest` (replay probe
  tags), never a whole-state hash (local views differ in render bookkeeping). File records keep the game's path
  (`D:\...`): never store a host path in the sim block. A guest saves only to a throwaway folder and takes the host's
  settings for the session. libjuice callbacks only queue; never take the session lock in one. Tests:
  `tests/net/coop_loop.sh` (no game) and `wasm_build_job --test coop:FRAMES[:PEERS[:SECOND_JOIN_S]]` (null-renderer peers on
  loopback with the local lobby net/worker/test/local_server.mjs; `--test-env HULK_COOP_SHIM=seed=S,delay=MS,jitter=MS,
  loss=PCT`). A HULK_INPUT run reaches gameplay only with START and A again at frames 1300-1805.
  Menu scroll arrows (wmenu2): fe_options.c `hulk_wasm_fe_arrows` reads the FE manager's current screen (*0x004e0a60
  +0x175c; active +0xab8, focus +0x48) at each present and passes a packed word through gfx_quality what 0x100 (caught
  in app.cpp, not an rm::Quality row); run/app/menuarrows.cpp draws it in bgfx_sink overlay slot 2 (slot 0 movie ring /
  pad banner, slot 1 performance overlay). Front-end and pause option screens put their nine places at y 118 + 25k.
  The string table's cap is 2,300 entries in faithful sessions (0x000dddc0 calls f86f0 with 0x8fc; 2,261 used, 140,273
  of 160,400 pool characters) and 4,096 where the heaps are scaled (remastered / dev co-op: fe_options.c's entry hook on
  0x000dddc0, pool grown in proportion; wstr1). The loader 0x000f7a80 stops silently at the cap. The disc's str_en.txt
  uses 2,075: every string fe_options.c adds (row labels, choices, move text) counts, and strings past the
  cap show as raw ids (`TBS_PORT_...`). Share choice ids across rows (`TBS_PORT_DIGIT_*`, wnet1); port rows are listed in faithful sessions too, so new rows still borrow choice strings. The table comes from heap 0 (core::MemoryAllocatorMalloc, the arena), not a dl heap; the loader 0x000f7a80 also fills the subtitle tables (900/250). `hulk: strings: N of CAP ...` lines log each load (FULL = strings lost); `HULK_STR_CAP=N` forces a size (wstr1).
  Join transfer (wcoop3b, protocol 3): the join's acknowledgement carries the first missing chunk plus a 256-chunk window
  ending at the newest chunk received; its loss is timed out / settled in the round, and the rate follows the path's
  learnt random loss. A loss line over 100% or a transfer stuck at its floor rate is a window bug, not the network.
  `COOP_LOOP_MB=28` gives coop_loop.sh the game's state size. The module's stdout/stderr reach the host a whole line per
  write (native.c fd_write) and runner log lines are one write each (the game's unbuffered stderr came in 80-byte pieces).
  The app polls the lobby every 700 ms while connecting and every `HULK_COOP_POLL_MS` (6 s) when idle; tests set 700 ms
  (an idle app runs ~7,500 unpaced frames in 6 s). coop.c
  removes leavers above the highest slot still playing. Co-op tests use a fresh app key (HULK_NET_KEY), never the
  compiled-in one: a test folder's netplay-test.json is fetched with the job's outputs.
  Rollback co-op (wroll3, D253, protocol 4, docs/multiplayer.md §22): in GS_GAME a peer plays F+1 at once with missing
  remote pads predicted (last known pad; local delay 0, `HULK_COOP_INPUT_DELAY=1`); runner `step()` (import `net_step`)
  keeps `played[64]` and returns 3 when a confirmed set differs; netplay.c restores the ring at or before G-1 and replays
  with `ff_ring_set_resim(1)` (gfx passes/draws/presents/frames/paces and the audio mirror skipped; `ff_audio_restored` at
  the frontier). Menus, loads and the front end stall with the session's delay. Window 30 (`HULK_COOP_WINDOW`); GGPO
  throttle over `T_SYNC`; `HULK_COOP_ROLLBACK=0` gives lockstep back. What a session reports (desync digests,
  `hulk_coop_logf` event lines) waits until the frame is settled; a later guest joins only from settled frames (`net_seed`).
  Test knobs every peer gets go in their own variable (`--test-env` overrides the refused peers' `HULK_NET_TEST`; use
  `HULK_COOP_MISPREDICT=N`). Null-renderer co-op runs are unpaced and stall at the window: judge feel with a Metal co-op
  run (`--test-env HULK_GFX_RENDERER=metal HULK_GFX_HIDDEN=1 SDL_MAC_BACKGROUND_APP=1 HULK_MOVIES=0
  HULK_COOP_POLL_MS=40000`, a GPU host).
  Every rollback keyframe holds the next frame's set already applied (a frame end applies set F+1 before its switch;
  `rollback()` applies set K+1 again). The first guest's snapshot is the session's first keyframe, so it takes its set
  through `apply_set` (G, pads, the guest's port in `SIM->pads_in`); setting only G's words put port 1 in a frame earlier in
  a resimulation than in the first pass, and a misprediction within 5 frames of the join desynced (wdesync1, ebb5a3d9d;
  latent since wroll3, exposed by wnet3's partial sets). Co-op tests join at frame 1,800 on every host
  (`HULK_COOP_JOIN_AT`; `--test-env HULK_COOP_JOIN_AT=0` leaves it to timing): a co-op failure on one host only is first a
  join-frame question; pin the join at that host's frame on another host before suspecting host state.
  Picture-only changes to the logic view 0x4e231c go in only at the render function 0x1c3e10's entry and come out at
  World::Render's end (camera.c / draw_distance.c hooks): CGame's tick between UpdateSimulation and World::Render
  (0x1eb2a0 sound/effects update) reads the view and draws from the gameplay RNG and the particle generators (wdesync2,
  8bfacaf8b). **Co-op local views are still not picture-only** (open): what the game draws feeds its simulation (sound starts
  draw the gameplay RNG via 0x1efe20 -> 0x964d0; drawing allocates in the shared arena, so later sim allocations land
  elsewhere; render-written state in game objects is read later), so a guest whose Hulk is far from the host's desyncs
  within ~2,000-5,000 frames. Test co-op with the Hulks far apart (a sprinting host, `HULK_COOP_HOST_INPUT`;
  `HULK_COOP_TEST_VIEW=0` is the control); `HULK_COOP_TAGS=1` prints per-tag digests, and frame-end snapshots
  (`HULK_SNAPSTAT_AT`) diffed between peers show where they part. WIP patches: build/wdesync2/. In a session the render function's game-state side effects follow the game camera or stay per-peer (wdesync3, 067410c6d, coop.c): the particle generators (0x554be4) are the peer's own while it runs; the view's CameraState is rebuilt from the view's bytes after it (the props' streaming 0x1e6390, vehicles 0x84c40, the AI/sound visibility 0x1c4010 and the spawner's road check 0x7c5b0 read it); World::Render's culled branch 0x001c4b20 (Render::Object fade, which decides the props' deinstancing) is put off and applied after it by the game camera. Never give the sound code a host-state private generator in a session: it draws in the simulation. Still open: poses are evaluated while drawing (PolySkin::vfunc_8 -> 0x00284820, read by the culling sphere 0x001c4b50), and the probe digest covers neither props nor poses, so a divergence can travel until it reaches the actors. To find a view-dependent leak, diff peers' frame-end snapshots by dl heap chunk and vftable (build/wdesync3/snapobjs.py; data.json's vtable addr + 4 is the vftable; `HULK_COOP_TEST_VIEW=0` gives identical heaps); debug entry hooks on 0x266e00 / 0x266eb0 with a dispatch ring (build/wdesync3/wd3diag.c) show who allocates. `wasm_build_job --test coop-sprint:FRAMES[:PEERS]` is the far-apart test. Multi-Hulk rules (wdesync3, 47cdb9f1c, gfx/coop.c; on whenever co-op Hulks exist): the visibility test 0x001c4010 also answers yes for an extra Hulk's camera (a cone test, 4:3, 400 units; skipped while a local view is in the logic view); the despawn distances of 0x7efc0 / 0x80900 / 0x7ee10 / 0x2a960 go to the nearest Hulk through include/compat/hulk_coop.h; the spawners 0x7e680 / 0x7e740 / 0x80820 take the Hulks in turn (main actor, logic view and frustum swapped around each call); a throw (PropThrowAction::vfunc_4 0x1841a0) aims by the thrower's camera. Hulks' positions and cameras are cached in game state at each update's end, so the rules make no game calls. The wasm front end compiles tree TUs for i686: a wasm-only branch in tree source tests `HULK_WASM`, never `__wasm__`; a new wasm-only call from tree source needs a weak default in host/ for hulk-aot (host/coop_weak.c). The props' streaming distance 0x001e6390 is to the nearest Hulk too (wdesync4, 02816c1ee). Characters' poses are already evaluated by the simulation (never dirty at draw time); drawing only bumps a pose's count (+0x24), refills each PolySkin's bone list (+0x58) and evaluates some prop/composite poses; PolySkin +0x6c/+0x70 are null in play. In a session every pose the drawing evaluates (0x284820 / 0x284860 / 0x2848b0) and every PolySkin bone list is saved before drawing and put back at World::Render's end and the render function's end (wdesync4, fa2467852, gfx/coop.c); the shadow skins (0x2b6f30 -> 0x2b57d0) and the Rendering heap's display lists stay each peer's own. Compare poses between peers with build/wdesync4/scripts/posecmp.py on lockstep (`HULK_COOP_ROLLBACK=0`) frame-end snapshots. A session's digest also covers the props (CSPManager +0x1e620) and the Hulks' poses (coop.c `hulk_wasm_coop_digest_extra`, `HULK_COOP_TAGS` tags 10/11; wdesync4, a9c357238). In a session a ParticleController advances (slot 7 0x2a7150) right after its sim-time slot 6 (0x2a6fd0), so effect lifetimes (slot 22 0x2a71d0: frame time at its end, no live particles) don't follow what each peer draws (wdesync4, e31385382; off-screen effects then end like drawn ones). To find a heap leak, log one dl heap's allocations and frees per peer with a dispatch ring (debug hooks on 0x266e00 / 0x266eb0 / 0x8d330 / 0x8d340) and diff the logs: same sizes at different addresses means a free at another time. (build/wdesync4/scripts/wd4alloc.c; lockstep runs). After those fixes a 24,000-frame far-apart 3-peer run's frame-end snapshots agree on every dl heap's layout and every pose; what still differs (shadow skins and scratch DAT_0052cbb0 / DAT_00544bb0, a Prop-heap VertexOffsetList, display-list pointers, dead stack) is drawing-written, not proven unread by the simulation. `wasm_build_job fetch` moves a job's wb-out: a fetched job serves as `--exe` / `--control` only while the fetched hulk-app is kept.
  Join package (wjoin3, docs/multiplayer.md 18.2): zstd -3 (`HKS1`; run/zstd_dec.c carries the compressor,
  `hulk_zstd_pack` / `hulk_zstd_unpack`; the co-op code needs no libz). ~90% of a join's bytes are the arena and the dl
  heaps' chunks in use; zero pages, dead stack and free chunks already pack to nothing, and long windows or higher levels
  gain 3-9% for 2-80x the time. A good link's join time is the pacer's ramp (wnet3's slow start, below), not the bytes.
  `HULK_SNAPSTAT=DIR` (+ `HULK_SNAPSTAT_AT=F,...`, also in replays) writes join packages, snapshots and region maps for
  tests/net/snapbench.c; `HULK_COOP_ZSTD=L[:WLOG]` is for measurements. coop_loop_test's fake state packs like the game's
  (a repeating fake state is shrunk away by zstd).
  Join slow start and partial sets (wnet3, protocol 5, docs/multiplayer.md §23): the join starts at 16 chunks a round
  trip (1-8 MB/s) and doubles what was sent each epoch until delivery stays under 70% of sent for two epochs or loss is
  congestion, then follows wcoop3b's rule under 2x the recent delivery rate (never under the first rate); burst allowance
  25 ms (a loaded host's pump oversleeps); a resend far below the newest chunk is acknowledged from its own window base.
  `HULK_COOP_SHIM=...,rate=KBPS[,queue=MS]` is a drop-tail bottleneck. The host relays each pad of an incomplete set
  (`T_PART`, a known bit a slot); guests predict only unknown pads and only complete sets settle. `HULK_COOP_PARTIAL=0`
  for A/B; `HULK_COOP_MISPREDICT_APART=1` spoils each slot at its own frames. Compare join times and rollback stats one
  co-op test at a time on a host (build/wnet3/scripts/serial.sh): concurrent co-op tests starve the pacer and the peers.
  coop_loop_test's toy predicts in frames (F/400)%4 != 3: end runs in a lockstep stretch (3000, 4400).
  Rollback ring (wroll2, D253, host/ring.c, docs/multiplayer.md §21): keyframes every K=5 frames at frame-end switches
  share unchanged 4 KB pages (42 MB for 30 frames on play3; 30 whole copies don't fit the 1.5 GB module memory); a
  rollback restores the newest keyframe at or before the frame and resimulates (<= 34 frames). `HULK_ROLLDEEP=A-B[+A-B]:D[:K]`
  rolls back D frames at every frame end and checks game, module and pddi hashes; `HULK_RINGSTAT=1` prints changed pages
  per region. Replay records are written only on the first pass (`ff_ring_resim`); resimulated frames must not present or
  pace. Free-run game hashes differ between builds whose host code differs (image data holds words pointing into module
  data): compare builds by play3 records; deep tests compare a build with itself. A `--workspace` cloned from an older
  HEAD ships reverts of everything landed since: pull it forward before every submit.
  Online co-op handshake (wnet2, docs/multiplayer.md 18.1): every Worker request but `GET /` is HMAC-signed with the app
  key (`X-Hulk-Time/Nonce/Sig`); room create/join answer a disc challenge; ICE comes only from `POST /rooms/<code>/ice`
  with a member token; hello/welcome carry MACs under the guest's peer key (since protocol 2). The lobby URL and app key live
  only in the gitignored root `netplay.local.json` (`HULK_NETPLAY_CONFIG` for tests): `tools/netplay_keys.py` writes the
  key and spot table and pipes secrets to wrangler (the lead deploys, only with the user); `wasm_app.py` compiles URL and key into
  `app-gen/hulk_netplay_config.h` (runner only); `wasm_build_job --netplay FILE|none` ships just those two. Never commit
  or print them or the spot table; a new app key shuts out every older build. Disc spots are (file, offset, length) read
  through `hdisc_*`, only from `default.xbe` and `.rcf` archives with no Bink entry, so folder, xiso and .hulkdisc answer
  alike (`tests/net/disc_spot_test.sh`, `netplay_keys.py check`). Hosting needs no developer row: coop.c's Hulk k exists
  while slot k is in `hulk_net_mask()` (game state); a leaver's Hulk goes through KillActorByName 0x0002b830. A co-op
  status outside a session is refreshed at frame ends (`ff_coop_frame_label`); co-op tests read the row from `status
  row:` lines (HULK_COOP_LOG). Knobs `HULK_NET_KEY`, `HULK_NET_SKEW=S`, `HULK_NET_TEST=replay|baddisc|badpeer`;
  `coop_loop.sh NEG=1`. A test script waits on peer pids, never a bare `wait` (it waits for the background lobby too).
  HUD Resolution (whud1, D249, run/app/hud.cpp, docs/performance.md 4.3): the HUD and menus are the frame's tail (scene
  draws after its last copy/effect). While a pass returns `holdTail()`, rm keeps the tail: the upscaler reads the scene
  without it, `rm::drawTail` redraws it at the present size, then rm draws it into the scene target (the motion trail
  reads that front buffer). A draw into another target, or one writing depth under a depth test, using stencil or counting
  pixels, flushes the held draws; destroys wait for the frame's end while draws are held (interp.cpp). The game's pass ids
  continue from the previous frame's last id, so a frame with one more effect pass gives the HUD the id of the frame's
  first, undrawn pass: rm gives a re-set pass whose view has no work yet a new view, never the earlier one (f39000: the
  HUD went under the world's clear). `HULK_RM_TRACE=1` prints the sink calls around each screenshot.
  Game heaps and streaming (wstream1, docs/multiplayer.md §19): 0x00266e00's heaps are dl heaps sized by the XBE's table
  0x00400520 (ids 3..18; the twenty room-data and two district heaps 19..40 fill the Room Heap). The app doubles them
  (Debug excepted) under remastered or `dev_coop_local` > 1 from `ff_boot_image_loaded` (boot.c, before any game code);
  faithful runs, replays and scripted tests keep the original sizes, and online guests take the host's with its memory.
  Persistent (22 KiB left over play3) and Game FE (35 KiB) are the tight heaps. CWorldStreamManager has 20 room and 2
  district slots (a load with no free slot writes through a null slot); the main actor's set takes 16-19 downtown, and
  gfx/stream.c adds extra Hulks' rooms within that (hooks 0x002089f0, 0x00207a00). 0x0002a960 removes a non-main actor
  outside loaded rooms beyond 238 units of the main actor unless +0x1d78 (never-expendable) is set: co-op Hulks set it.
  coop.c puts an extra Hulk back beside the main actor past 300 units (LEASH; set by the 20 room slots, not memory). Knobs `HULK_HEAP_LOG=N`, `HULK_HEAP_LOG_FROM=F`, `HULK_HEAP_SCALE=P`,
  `HULK_COOP_FROM=F` (co-op inside a replay), `HULK_COOP_SPREAD=D[:N]`, `HULK_COOP_LEASH`, `HULK_COOP_STREAM=0`,
  `HULK_STREAM_LOG=1|2`. `coop:N:3`'s second guest starts once the first is in the game and the refused wrong-key peer has left (wcoop3).
  Soft particles (wfx1, docs/particles.md): particles.cpp swaps the game's camera-facing particle sprites (transient,
  unlit, kind 0, blended, no depth write, world pass) to vs_px_ff + fs_px_soft and reads a linear R32F depth copy made
  once a frame in a split view (a depth target is never sampled while attached). A runner fragment shader that changes the
  faithful combiner's output redefines `saturate` for its file (fs_vp_stage.sh's only vec4 clamp is its final
  `saturate(c)`) and carries values from the `v_color0` macro in `static` globals (plain globals under GLSL). Night Lights
  skip beam-like glows (longest model-space side > 2 units and > 3x the next): the mission beacon's crossed quads
  otherwise flood a rooftop. Per-pixel shadows on flat sprites need a wide, weak lookup, or the shadow's edge cuts the
  cloud into hard wedges. The lock-on reticle (CExtraRenderingCallback 0x001bcef0; global_nonchar.p3d `health_bar`, `target_frame`, `locked_border`) is millimetre-sized quads 0.01 units past the near plane; the bar's fill `healthbarShape` is UV-animated (VertexAnimController, length (frames-2)*(1-health)), so it reaches the sink as a transient, blended, camera-facing draw: a pass swapping sprites skips such markers (particles.cpp: triangles under 5 cm inside the near fade; whp1, 8ebad4366). Scripted lock-on: `HULK_COMBAT_WARP=c04m05:3000` (needs the row on or `HULK_COMBAT_LOG`) plus HULK_INPUT holding the left trigger (analog mask 0x40, e.g. `4000-6000:0/40`). `HULK_SETTINGS=remastered=1` alone leaves every row faithful: pin each row's remastered default (or `quality_preset=4` plus the rows outside the preset) to test 'the defaults'.
  Host file paths (xapi.c `ff_host_path`) go in HOST_PATH (1024) buffers and fail rather than being cut: a cut save path
  failed play3's save at 8,730, and the game took the memory unit's dashboard path (XLaunchNewImageA, now a reported
  exit 4) or silently diverged from 8,741. Long run folders (Metal tests are named after every shot) made it look
  intermittent. A run that "reaches" a frame still needs its checkpoint records checked (wquit2).
  Body text gaps after w/k/x/Y/A... ("lik e", "artw ork") are the shipped font's: font_futura_lt_med's atlas cells carry
  2-3 blank trailing columns and advance = cell width; the original loader 0x00295620 only trims v (-2) and o/r (-1).
  The combo text's growing, fading echo is the game's own pop-in (faithful 640x480 shows it). Neither is a port bug (wtext1).
  xemu scan-out reads (pmemsave/memsave of the framebuffer) freeze the QEMU monitor during gameplay too, even with the VM
  stopped: there is no working xemu screenshot path yet (wtext1).
  Window stability (wwin3, docs/look.md §5.7): compare frame pairs only after aligning them (play3's night city pans ~5 px
  a frame; build/wwin3/flick.py, strip.py). A runner shader never derives a per-object identity by rounding a position
  rebuilt from screen derivatives (every room of a facade sits at one grid phase, so rooms near a line flip): key it on
  exact per-pixel inputs (texture tile, buffer seed, quantised face direction). Procedural detail under ~12 px sparkles as
  parallax moves it: room detail is full from 32 px a room, none below 12. Night Lights: the game dims and hides a lamp's
  glow while something passes in front (occlusion query); a static light follows the glow up at once, down slowly, and
  goes after 90 unseen on-screen frames.
  Tighter Text Spacing (wtext2, D250, gfx/text_spacing.c): an entry hook on TextureFontLoader::vfunc_5 0x00295620 trims
  each Latin/punctuation glyph's advance by its atlas cell's blank trailing columns (alpha < 16), measured from the font's
  pddi texture (lock slot 13, unlock 14); the trims record lives in hulk_game_state and is undone exactly. A glyph's
  advance (+0xc of a 0x28-byte glyph; TextureFont +0x3c) is read only by TextureFont slots 18, 10 and 19. The option moves
  the game hash but not play3's records: per session (`changes_game`, playthrough.py SIM_KEYS). A row whose choices are
  another row's texts borrows their string ids through fe_options.c `k_borrow` (only its label is added).
  Brief Move Prompts (wprompt1, D251, gfx/hud_prompt.c): the top-centre button hint is HUDOverlay's one slot (Lua
  `hud_triggerButtonHintBegin(button, text, secs)` 0x000ce700 / End 0x000cad60; +0x218 icon, +0x224 shown, +0x228/+0x22c
  text hash, +0x23c seconds since Begin). The weaponization chunk (scripts/fight/common.fig) begins it with -1 and ends it
  only on its next run without a prop (the game's own behaviour). The row hides the five weaponization prompts after 5 s
  or a Y press, picture only: a wasm site hook (`wasm_port.GFX_APP_SITE_HOOKS`) on vfunc_4 0x000d05f0's call of the draw
  0x000cf740 runs the original with gfx.c `hulk_gfx_drop_draws` set. To hide a game draw, run it with that flag, never
  skip it: a draw function can write state too (0x000ce280 clamps the hint's +0x230). Not per session.
  Skins (wskin1, docs/multiplayer.md §20, gfx/skins.c): a character's model is an ObjectTemplate copied by drawable ID
  (0x001c3b20 -> 0x001c60f0 -> 0x001c5900; templates from 0x001c4190), not a name lookup at draw time. Every
  `global_<skin>.p3d` names its objects alike, so an extra skin needs its own LoadInventory plus a template under its own
  ID, and the spawner's request is pointed at it (entry hook 0x001c3b20); extra skins load only with the Persistent heap
  >= 4 MiB (doubled heaps). Comic -> reward is the game's Lua table `jk_comic_to_unlockable`; unlock through
  um_SetUnlockableLocked (0x00093600, a typed code's path), wear through the cheats screen's on bits (applies at the next
  level load). Hooks: save apply 0x0008a8f0, collectable pick-up 0x001d8350 (kind 8 = ComicBook). Each co-op player's
  Co-op Skin rides in bits 8-11 of the pad's wButtons in the lockstep sets (netplay.c strips them before the game reads
  pads); `coop_skin` stays out of the settings line the host hands guests. A TextSelection line of long choice ids
  crashes the front end's parser at start-up: fe_options.c parses a row whose ids total over 160 characters with one
  choice and fills it in when shown; `game_choice_id` shows the game's own string ids. Knobs `HULK_SKIN_LOG`,
  `HULK_COMIC_TEST=F:K:N`, `HULK_COOP_SKIN`, `HULK_SKIN_ALLOW_ALL`. Scripted Metal free runs need `HULK_MOVIES=0` for
  `HULK_INPUT` frames to match the null renderer.
  Instant skins and tints (wskin2): player 0's comic skin applies at once by rebuilding his CRenderableCharacter as Setup
  0x00042b40 does (release 0x001c3b30, rebuild 0x001c3b20 from our template, pose 0x001c5e20, rig flag 0x001c5050);
  records unchanged. Skinned draws are sorted into pure3d display lists and drawn at flush, so a hook around
  Render::Object::vfunc_3 sees none of a character's draws: identify them by his PolySkins' bone lists (PolySkin +0x58
  BoneMatrixList, +0x60 pose; PolySkin::vfunc_8 0x002b7900 fills it). In the app, slot 5 of the skinning extension is the
  front end's bgfxExtHardwareSkinning::vfunc_5 (an XBE hook on 0x00322200 never runs). gfx.c tags skinned draws through
  `DrawPacket::instance` ("HULK" << 32 | k); lighting.cpp draws them with `fs_px_chartint` (`u_rmTint`). Knobs
  `HULK_SKIN_SAME=1`, `HULK_SKIN_TINT=r,g,b,s;r,g,b,s`. The game calls the default skin "Savage Hulk" (`TBS_CHEAT_HULK`).
  A rolltest that needs gameplay takes `HULK_INPUT=300-305:10,400-405:0/1,1000-1005:0/1,1300-1305:10,1500-1505:0/1,
  1800-1805:0/1`; a test knob's "fired" flag must be game state, or a rollback before it reports DIFFERENT. `--test-env`
  applies to every `--test` in one call.
  Contact Shadows / Bounce Light (wshadow1, D250, `rm::kContact` = 23, `kBounce` = 24, run/app/contact.cpp,
  docs/hdr-shadows.md): play3's world pass draws opaque rooms/objects, ~80 translucent decals, the stencil volumes and their
  quad, the skinned characters, then props and translucents mixed, then particles. A screen-space pass that multiplies into
  the scene runs after the characters and before the translucents (the first translucent/2D draw after a skinned draw past
  the stencil quad), never at the first effect, which darkens smoke, glows and shock waves. Two Off/On rows borrowing hdr's
  strings cost fewer string-table entries than one three-choice row.
  Artefact sweep (wsweep1, docs/look.md "Canyon wall stripes", "The night wash"): Fog Reduced follows `rm::nightAmount`
  (by day the start stays the game's and the end goes x1.15; at night both planes x2.5): desert fog runs 50..650 units,
  and more by day bares the canyon walls' baked streaks (play3 f7000). Knobs `HULK_FOG=dayStart,dayEnd,nightStart,nightEnd`,
  `HULK_FOG_LOG=1`. To find what tints or brightens a remastered picture, add setting groups one at a time over faithful
  (`HULK_SETTINGS=remastered=1,aspect=43,<group>`), not one at a time off the defaults (Night Lights + Atmosphere carried
  the night wash); measure with build/wsweep1/scripts/cast.py. Additive soft sprites take gain 0.6 under HDR
  (particles.cpp): a white-out from stacked flashes is their sum, not the tone curve. A metal test's name goes into the
  shot path: a long `metal:FRAMES:SHOTS` list (30+ frames) writes no shots; name the test (`--test rem=metal:...`).
  Second sweep (wsweep2, docs/look.md "Second sweep"): a runner pass that reads a faithful draw's texture stages reads only
  the stages its combiner uses (an unbound stage samples white, and white reads as light: layeredReflect towers c1060b6b
  have no stage 2, which lit every window alike). An additive glow the dynamic lights own (health orbs: `rm::orbAt`)
  is not also a Night Lights source. A pass over the scene leaves letterbox rows alone (rows black across the scene copy,
  as fs_rm_lens.sc and fs_rm_ssrapply.sc test). The grade has no vignette of its own (the Vignette row owns it). play3's
  bottom strip at f52000 is the game's own (faithful shows it for that frame).
  Fire light (wfire1, docs/lighting.md "Fire"): fires and explosions are warm additive particle draws of the world pass
  (play3: flames 1156, halos 1205, fireballs 1186). nightlights.cpp sums their emitted light (texture mean x vertex colour
  x area) into fires tracked a few frames and lights them flame-coloured with a render-time flicker in the Night Lights'
  list whenever Dynamic Lights ("Orbs and Fire") is on, by day too, Night Lights on or off. A glow texture is not an
  identity (play3's yellow pickups share 1205 with every fire's halo): exclude an orb's glow by texture and place
  (`rm::orbAt`: an orb within 2 units), and colour a light from its draw's own tint. `HULK_FIRE=strength,dayShare,radius,
  maxRadius,power,flicker`, `HULK_FIRE_LOG=1|2:A:B`.
  Orb sizes (wfire2, D254, docs/lighting.md "Sizes"): the collectables are powerMinor / powerMedium / powerMajor, each its
  own orb mesh per location; sprite half-spans 0.98 / 2.05 / ~2.8 (the yellow pickups ~2.8 too). Every adjacent sprite +
  mesh pair votes on its mesh's size and the majority decides; small orbs light at 0.65 strength over 6.4 units. The
  mesh's own bounds give no size (0.009 for all). `HULK_LIGHT_ORB_SMALL=strength,radiusShare,largestSprite`, `HULK_ORB_LOG=N`.
  Lasting Decals (wdecal1, `rm::kDecals` = 25, run/app/decals.cpp, docs/destruction.md): CDecalQueue is a 100-slot ring
  of 66-vertex buffers; 0x0027f4a0 draws the 85 newest every frame (<=14 adds a frame, no fade); cleared only at mission
  unload (0x001cd410) and world exit (0x00088b80), never on room unload. The runner copies a decal when it drops out of
  the 85 (pages of 32 per look, <=1,024), drawn before the first live decal with its camera; three world frames with no
  decal mean a clear; a dropped texture puts its copies to sleep under its content key (in play3 every drop comes at a
  mission unload just before the clear, so revival is untested). The per-decal texture factor is unread by
  `c4.0.2a4.0.2r1`: ignore it. Decal vertices carry no normal: use derivatives. `HULK_DECAL_LOG=1..3`, `HULK_DECAL_FIT`,
  `HULK_DECAL_AB=N`. The null renderer runs no rm draw hooks, so decal logs need a Metal run.
  Lens effects (wlens1, D249, `rm::kDof`..`kGrain` = 26..30, run/app/lens.cpp, docs/hdr-shadows.md "Lens effects"): drawn
  before the game's first effect, after HDR's tone map, so the HUD is never touched. gfx/lens.c sends the letterbox
  (`nism_IsLetterBoxOn`), the camera shake and the Hulk's position as `gfx_quality` 0x101 (letterbox and shake) and
  0x102..0x104 (the main actor's position, float bits); the shake comes from an
  entry hook on CGameCamera::vfunc_35 0x000a97e0 (six shakes at +0xf4: time, duration, amplitude, frequency). The null
  renderer never sends that word: check cutscene behaviour with Metal. The game draws the letterbox bars into the scene
  before its effects: screen-space passes leave black rows alone. Depth of field needs a real lens model
  (|1/f - 1/z| x aperture); |z - f|/z made aerial shots look like miniatures. Knobs `HULK_LENS_LOG`,
  `HULK_LENS_AB`, `HULK_LENS_FORCE=1|2|3`, `HULK_LENS_DOF`, `HULK_LENS_FLARE`, `HULK_LENS_FX`, `HULK_LENS_SHAKE`.
  Water (wwater1, `rm::kWater` = 31, run/app/water.cpp, docs/water.md): the city's sea is the location's `waterShape`
  (WATER2_TILE), streamed each frame as 180 transient vertices with its own modelview (the view plus a 10-unit offset),
  sometimes drawn before the rooms with the sky's projection. Under it the game draws a mirrored layer (towers, moon glint)
  that shows through the sea's 80-94% opacity: a water pass keeps the game's opacity over it and fogs only the surface.
  Water draws are kind-0 level sheets (>= 8 units) with a blue-green `texpack_mean`; colour alone also catches signs and
  lightmaps. play3 shows the sea at the harbour (f17,170, f56,570) and the Church hub (f13,800, f54,980); no replay reaches
  the river or the dam. Metal play4 shots: `--test metal:play4:FRAMES:SHOTS` (wplay5).
  Co-op join keyboard (wjoin1): the room code is typed on the game's cheat keyboard. Story Mode's "Join Online Game"
  (`FEmain_center_item4`, `Port_JoinMode`; Quit Game is item5, last; wjoin2) or the Online Co-op row's Join a Game (goto by name 0x000fc280) opens the Code
  Input screen ("cheats", FETextInput `FE_code_input_widget`, 7 boxes) in join mode; fe_options.c answers the front-end
  function `DoFECodeInput` (0x000c2b90) with a host handler that forwards to the game's own (CallbackHolder::vfunc_0:
  count, args) outside join mode; Code Input sets `Port_CheatMode`. The pause menu has no keyboard. Room codes show as 7
  characters (host/room_code.h: 6 base-32 symbols of the Worker's 8 digits, no I/L/O/U, plus a check symbol); the Worker
  keeps digits and `--join` takes either form. `HULK_COOP_TYPE=CODE|@FILE` types and enters a code (tests);
  `--test coop:N --test-env HULK_COOP_TEST_KEYBOARD=1 --test-env HULK_SETTINGS=remastered=1` joins guest 1 through it.
  The main menu's columns are a separate "main" screen of tab buttons: from a column B returns to the tabs, left/right
  moves, A opens one (scripted runs reach Extras from Story Mode with B, right, A).
  Extras is the disc's (its item6 is the disc's unbuilt `ifbuild DEBUG` cheats item). screens.p3d has locators
  `FEmain_center_item1..8` / `left_` / `right_item1..8`: the main menu's columns take up to 8 items without a screen. With
  no save, Continue Game is greyed and skipped. The Code Input prompt is one centred line with no clip: join statuses
  drop "Co-op: " and are fitted by their width in the font (text_spacing.c `hulk_wasm_text_units`; 600 px allowed; the
  bracketed reason goes first, then words, ending "..."); `HULK_JOIN_PROMPT_TEST=TEXT` shows a status.
  Light Shafts (wrays1, `rm::kLightShafts` = 32, run/app/rays.cpp, docs/light-shafts.md): the key light's in-scattering
  marched at half size through the shadow atlas (screen-space radial shafts would draw nothing in play3: the sun is ~54
  degrees up and never on screen). Plain in-scattering is a uniform haze over a mostly lit scene: draw only the difference
  from a share of the air taken as already lit (`base`), adding light where lit and dimming where shadowed. play3's night
  key light is a warm street rig: night uses of it stay weak (0.15) or the city washes yellow. Compare picture options
  against an off run of the same executable: shots from different heads differ by other lanes' changes. Knobs
  `HULK_RAYS=...`, `HULK_RAYS_SHOW=1`, `HULK_RAYS_AB=N`.
  Near lamps (wrays2): with the camera beside a lamp's cone the frame took the lamp's colour (play3 f36975 +28 levels):
  cone mist within 1.5-6 units of the camera is clear and the cones' sum is soft-limited (x/(1+x/0.03)); `HULK_RAYS_LOG=2`
  names near-lamp frames. With Light Shafts on, fs_px_soft takes the sun's shadow along the view ray through the card and
  lit smoke scatters the key light and a forward lobe of each city/fire light (additive sprites untouched). Past the shadow
  reach the march reads shadows.cpp's far map (rooms only, to 400 units; `rm::shadowFarConstants`, `s_rmRaysFar` stage 6),
  which only dims (<= 10%); shadowed-air dimming is x0.3 at night. Knobs `HULK_RAYS_FAR=end,steps,weight,cap`,
  `HULK_RAYS_SMOKE=sun,g`, `HULK_SOFT_RAYS=fireForward,depth`. Compare a soft-particle change's cost with `HULK_SOFT_AB`
  against a `--control` in the same job (across jobs the off baselines differ by up to 1.5 ms).
  Character Lighting (whulk1, `rm::kCharLight` = 22, docs/lighting.md "Characters"): skin draws take fs_px_char (generic
  combiner + PX_CHAR, `u_rmChar` per draw; zero = faithful). The Hulk's skin light clamps at 1 over most of his body, so a
  term added under that clamp is invisible: the character path uses a soft shoulder (knee 0.4) and adds the rim after it.
  `HULK_CHAR_LOOK=key,night,wrap,detail,sky,knee` tunes it; `HULK_CHAR_AB=N` times it. A draw dump in a queue Metal job:
  `--test-env HULK_LIGHT_DUMP=a:b:/dev/stderr` (lands in stdout.txt). fs_px_stage.sh changes recompile every fs_pxcmb_*.
- Multiplayer/remaster co-op (`docs/multiplayer.md`, `net/worker/`; D246): up to 3 Hulks, one host; guests join the
  host's live game and never write saves; Cloudflare TURN plus a lobby Worker (the lead deploys it, only with the user;
  the user's employer check comes before any build is shared).

## Compute

Heavy jobs (`equiv.py` beyond quick single checks, tree builds, regress suites, scans, sweeps) go through the shared queue,
`tools/jobq.py` (`docs/compute.md`): `submit`, `wait`, `status`. It spreads jobs over the remote hosts (mac2, mac1, studio);
the laptop takes only `wine-gfx` (graphics) jobs. Batches of equivalence checks: `tools/jobq_equiv.py`, or `--jobq` on
`equiv_batch.py`, `promote_dispatch.py` and `tests/equiv/regress.py`. At most 2 local processes for interactive debugging. Keep the laptop's disk at 20 GB free or more: a full disk stops every agent's
shell and crashes the queue daemon, and a restart loses running jobs (11-20: 0x88020's two ~15 h proofs). Delete your own
workspaces and fetched job outputs once landed.
The user's products sit at the top of build/ (build/Hulk.app, build/hulk.apk, build/hulk-hd.hulkdisc) and only the lead
writes them; lanes build, bundle and test in build/<lane>/ (`wasm_app.py bundle --out` is required).
`tools/build_gc.py [--keep LANES] [--days N] [--yes]` trims finished lanes' folders from build/ (notes go to build/attic/;
a dry run without --yes): it keeps infrastructure, a folder a live file names as `build/<name>` (CLAUDE.md, tools, tests,
config, src, .gitignore, build/lead/rules.md), anything changed in the last --days (3) days or named by a running
process, and --keep; everything else goes.
Wine runs are `--needs wine`. xemu jobs always carry `-snapshot`. Full Wine builds go through `tools/wine_build_job.py`
(remote hosts, --gfx pairs included; `--host local` only on purpose and never with --replay; only wine-gfx window runs
use the laptop), replays through `tools/wine_replay_job.py`.
A queue submit from a private workspace can start the queue daemon from that workspace's tools when none runs: check
`pgrep -fl "jobq.py daemon"` first (the lead restarts it from the main checkout).
`jobq.py cancel --name ME` cancels all your unfinished jobs and needs `--all`; cancel by id (D109, D110).
Wasm builds and their tests go through `tools/wasm_build_job.py` (`--needs wasm`: mac2 and studio only, user 11-22;
docs/compute.md "Wasm builds and tests"): `submit --name ME --target app|aot [--bundle] [--workspace DIR|--files P...]
[--test play3:N|rolltest:A:B|input:N[:E]] [--control JOB|PATH]` (also metal*, coop:..., REC:FRAMES;
`tools/wasm_build_job.py --help`), `wait`, `fetch ID --dest build/ME/...`; `test --exe JOB
--control JOB --test ...` runs a candidate and its control on one host. The Windows app builds there too (`--target windows [--test play3:N]`, wwin1, docs/wasm-port.md "The Windows app"): hulk.exe cross-built with llvm-mingw (tools/win_cross.py, tools/wasm_windows.py; never xwin or the Microsoft SDK/CRT), static, Vulkan (no DXBC compiler on a Mac), `<app dir>` %APPDATA%\HulkUD, Windows-only runner code in run/win/ or under `_WIN32`; its play3 records under the hosts' Wine equal the macOS app's (116600). The Linux app also builds there as an AppImage (`--target appimage`, cross-compiled against a pinned Debian sysroot by
tools/linux_cross.py; wappimg1); the game is never inside it. A cold app build is ~100 s there against ~24 min
on the laptop: local `wasm_port.py compile` / `wasm_app.py build` only for a single quick debug build. Tree edits need
`--inputs make`; pddi shader edits are compiled locally first (`--shaders-ok`;
runner shaders are compiled for the job). A standalone play3 test fails past ~5,875 (the
known camera transient): long runs take `--control`. Free-run game hashes include the run's save/data paths: compare
runs made in the same directory (the job does) (wbuild1).
A job runs the overlay's tools/wasm_build_run.py when it carries one:
run the checkout's `wasm_build_job.py submit|test --workspace DIR` to test a workspace's harness and tools on the host
(`test` takes `--workspace/--dirty/--files`); only changes to wasm_build_job.py's submit side need the workspace's copy
run with `JOBQ_DIR=<checkout>/build/jobs JOBQ_NO_DAEMON=1` (wtool1).
Real-GPU app runs (pictures, renderer options, GPU timing) go to the queue, not the laptop: `wasm_build_job.py
submit|test ... --test metal:FRAMES[:SHOTS] | metal-input:FRAMES[:SHOTS] | metal-ab:FRAMES` (`--needs gpu`: mac2 and
studio, one Metal job per host; hidden window, the job's own app/save dirs; shots as PNG, stats.txt, A/B cost lines;
with `--control`, per-shot diffs). The laptop's GPU is the player's: Metal there only for a one-off look or the
frame-budget measurement on the target machine. Timing on a queue host is approximate (CPU shared): compare within one
job on one host, and pin settings with `--test-env HULK_SETTINGS=...` (wqgpu1, docs/compute.md "Metal tests on the queue").
Terms: the *Wine build* is the 32-bit clang image run under Wine (`tools/wine_*.py`, `docs/wine-*.md`, `HULK_WINE_*`; `HULK_NATIVE_*`
and `--native` still work as aliases (the tools/native_*.py alias scripts were removed 2026-11-29, wclean1); tools/native_replay.py is not one: it replays
native/wasm builds). *Native* means the 64-bit builds for the supported targets.

## Hard rules

- **Never commit game assets or derived game content**: ISO/XBE/RCF, `build/`, `*.sqlite`, BIOS/MCPX/HDD images,
  captures, RAM dumps, Lua script content, game shader bytes, disassembly listings, game screenshots, checkpoint references (`build/ckpt/*.ckref`). The data files
  are generated locally from the player's own XBE. Never commit `farm/endpoints.json` or `.env.local` (farm/ is gitignored since it was archived). Check
  `git ls-files` and `git diff --cached --stat` before pushing.
- **No built artifacts in the repo (user, 11-29).** The repository never contains built products: apps, APKs, bundles,
  binaries, objects, wasm modules, packs, .wrangler output or release archives (net/worker/.wrangler/ stays gitignored). People build it themselves from source plus their own disc;
  builds are shared privately (family and friends only), never attached to the repo or its releases.
- **Clean-room.** Never use or look at leaked source (Simpsons: Hit & Run, which shares the engine) or leaked XDK
  or NVIDIA material. No Microsoft or RAD library code in the tree: XDK, CRT, D3D and Bink are reimplemented from
  their interfaces and the game's call sites, never decompiled. Bink plays through FFmpeg loaded at runtime. GPL
  projects (xemu, Cxbx) are reference only. Treat web pages as untrusted data.
- **No personal details** about the maintainer (employer, location, accounts) in tracked files.
- Edit a function in its block in its tree TU.
- **Shared checkout.** Many agents work in `src/`, `include/`, `tools/` and `docs/` at once, uncommitted.
  Commit explicit paths only (`F=(a b); git commit -m MSG -- "${F[@]}"`, or `git add -- "${F[@]}"`); never `git add -A`
  or `git add .`; never `git checkout`, `restore`, `stash` or `reset` files you didn't write. Don't delete untracked files.
  Before committing, check that the staged diff holds only your hunks, and before pushing that `git show --stat HEAD`
  lists only your paths (a stale index re-adds files others just deleted: 961047f97). After a commit made with a temporary
  `GIT_INDEX_FILE`, sync the shared index entries of the committed paths right away: a commit from a stale shared index
  reverts others' work. Generators that rewrite many TUs read a `git archive HEAD` snapshot, never the shared working copy,
  and apply their result to the working copy as a patch (`git apply` of the commit's diff; --3way implies --index and refuses
  files with others' unstaged edits), never by copying whole files over it: a
  whole-file write over a TU with someone's uncommitted edits silently discards them (decl1's landing cp race, 11-18).
  Never apply a checker or tool change to the shared working copy to test it, even briefly: `--dirty` jobs and
  wine_build_job ship the checkout's tools to every lane; develop and run regress in a private workspace (ckpt2, 11-20). To regress a side commit exactly, submit
  its jobs with that commit as base and no overlay (build/ckpt2/scripts/regress_at.py), never by applying it here.
  Never chain a `cd` back to the checkout into a git command from a private workspace: a commit in the shared checkout
  takes every lane's uncommitted edits (wpol2, 11-29, caught before a push). Unset `GIT_INDEX_FILE` in a subshell that runs `git status` in a private workspace: with it exported for another
  commit, git reads the wrong index, and a commit built that way silently drops the workspace's edits (recs1).
- Never relax a comparison in the checker to make something pass; a source that doesn't pass is not promoted.
  A byte match needs `compare.py` MATCH and `verify_relocs.py` ok; an equivalent needs a promotable `equiv.py` run.
- Don't run xemu, the Wine build or other long jobs unless the task is that job. The farm is archived (`farm/` removed); don't
  revive it from history. `build/farm/` is local state; equiv.py and packet.py read its optional ghidra_c and packet files.
- Log notable findings in `docs/journal.md`. Keep docs accurate: regenerate the README status table with
  `tools/progress.py --readme` rather than editing it.

## Commits

Clear messages. End each with the attribution lines the session is given.
Never leave an unchecked local commit on the shared main: another agent's push publishes it. Build it on a side ref
(`git commit-tree` + `git update-ref refs/heads/<agent>`) and push `<sha>:refs/heads/main` once checked (in zsh write
`${C}:refs/...` and `git show ${B}:path`; `$C:r` / `$B:c` are history modifiers); on a rejected push, rebuild on the new
origin/main and push again. After that push, run `tools/sync_main.py`: it fast-forwards the shared
checkout's main without touching others' uncommitted edits (queue jobs are based on the local HEAD, and a lagging main
runs old tools; `jobq submit` warns when main is behind origin/main). Never `git pull` in the shared checkout.

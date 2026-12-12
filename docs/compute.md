# Compute: the shared job queue

Heavy work does not run on the laptop. `tools/jobq.py` is a shared queue with a scheduler daemon that spreads jobs over
mac2 and mac1 by free capacity (the laptop takes only `wine-gfx` jobs: its `caps` in `hosts.json` are `["wine-gfx"]`) (it reads each host's load and sizes the slots from it). Everything that
takes more than a minute or a few cores goes through it: `equiv.py` beyond a quick single check, whole-tree
`tree_tu.py verify`, regress suites, scans and sweeps. At most 2 local processes for interactive debugging.

## Submit, wait, look

```sh
J=build/venv/bin/python; Q=tools/jobq.py
id=$($J $Q submit --name MYNAME --needs msvc --slots 8 --limit 5400 --out v.jsonl -- build/venv/bin/python tools/tree_tu.py verify . --relocs --jobs 8 --out v.jsonl)
$J $Q wait $id                 # exit 0 done, 1 failed or gave up, 2 timeout (--timeout S)
$J $Q result $id               # exit code, host, attempts, paths of the log and outputs under build/jobs/out/ID/
$J $Q status [--name MYNAME] [--all]    # per submitter counts, running jobs, host slots and load
$J $Q cancel $id | --name MYNAME
$J $Q submit-many cmds.txt --name MYNAME --needs equiv    # one shell command per line, or jsonl; one id per line
```

- Options: `--needs any|equiv|msvc|clang|wine|wine-gfx|xemu`, `--files PATH|SRC=DEST ...`, `--dirty`, `--out PATH ...` (paths relative
  to the workspace, fetched to `build/jobs/out/ID/PATH`), `--limit S` (wall clock per attempt, default 1800),
  `--slots N` (cores the job uses, default 1), `--attempts N` (default 3), `--prio N`, `--base PATHS`.
- The command is an argv after `--`; use `python` for `build/venv/bin/python`. Use `sh -c '...'` for pipes and redirects.
  Environment: `JOBQ_JOB`, `JOBQ_ATTEMPT`, `JOBQ_HOST`.
- The queue is `build/jobs/queue.sqlite`. `submit` starts the daemon (`jobq.py ensure`; log `build/jobs/daemon.log`,
  it exits after 15 idle minutes). Jobs survive a daemon restart.
- States: queued, running, done (exit 0), failed (the command exited non-zero: not retried), gaveup (infrastructure
  failed `--attempts` times: ssh drop, wall-clock limit), cancelled.

## Equivalence batches

```sh
$J tools/jobq_equiv.py LIST OUT.jsonl --name MYNAME [--per 2] -- --inputs 3000 --max-inputs 3000
$J tools/equiv_batch.py LIST OUT.jsonl --jobq --name MYNAME -- --inputs 3000     # same, from the old entry point
$J tools/promote_dispatch.py NAME LIST OUT.jsonl --hosts X --jobq ...            # same queue, same output format
$J tests/equiv/regress.py --jobq --name MYNAME                                   # all regress cases, sharded
```
**Promotion is gated on both modes** (round 23): `promote_dispatch.py` (and so `promote-remote.sh`) re-checks the MSVC passes
(3,000 inputs) with `--wine` at 3,000 inputs (600 before D38, 2026-11-15) through the queue (`OUT.wine.jsonl`) and marks each record's `wine_gate`; the
installers (`promote-remote.sh`, `wine_fix.py`, the farm; `clone_equivalent.py` was removed 2026-11-29, last in 3d2db694d) promote only sources that pass both
(`tools/wine_gate.py`). `--no-wine-gate` (`NO_WINE_GATE=1` for `promote-remote.sh`, `HULK_NO_WINE_GATE=1` anywhere) skips
the `--wine` check where the Wine toolchain (LLVM clang) is unavailable. `tools/decl_lint.py --all --jobq --name ME --out
OUT.jsonl` runs round 23's declaration-arity lint over every source (level 2 only, ~0.3 s a source).

LIST lines are `0xADDR path/to/source.cpp`. Sources travel with their job, so uncommitted candidates work. `OUT.jsonl`
is appended as results arrive and addresses already in it are skipped (rerun to resume).

## What runs where

| `--needs` | hosts |
| --- | --- |
| `equiv`, `msvc`, `clang`, `any` | mac2, mac1 (not the laptop) |
| `wine` | mac2, mac1 (headless Wine replays; `wine64` in argv0 is expanded to the host's Whisky Wine: the app's copy on the laptop, `~/wine-whisky` on the Macs) |
| `wine-gfx` | laptop only (a Wine run that draws through MoltenVK; see Wine replays) |
| `xemu` | mac2 and the Mac Studio (`studio`), one at a time on each, never the laptop |
| `wasm` | mac2 and studio (wasm builds and their tests: `tools/wasm_build_job.py`, "Wasm builds and tests" below) |
| `gpu` | mac2 and studio, one at a time on each (Metal app runs on the host's GPU: `wasm_build_job.py` metal tests, "Metal tests on the queue" below) |

Hosts and capabilities: `build/jobs/hosts.json` (untracked: it holds user and host names; created from
`build/agent-tools/hosts.json` on first use; fields `slots`, `caps`, `pref` (lower is preferred), `path`, `xemu_max`,
`python` (the host's interpreter for the runner, default `python3`; a host without the Command Line Tools names its venv's),
`any` (default true; false: the host takes only jobs whose `--needs` is one of its caps, for a host that cannot run
MSVC, such as the Mac Studio without Rosetta)).
A host added to `hosts.json` joins the running daemon within 30 s (no restart); see "Adding a host" below.

## Workspaces

A job runs in a fresh clone (APFS clonefile) of a per-host cached base tree, `git archive HEAD tools include tests config src`
(keyed by the content hash of those trees, kept under `~/hulk-jobs/ws`, newest 4 kept), plus the job's overlay files.
`build/ isos/ farm/ docs/` are symlinks to the host's own checkout (`~/hulk-permute` on the
Macs), so the jobs share its compilers, venv and caches. (Until merge-once (d), 2026-11-13, `matches/ equivalent/` were
too; the runner no longer links them, so a job sees no per-function sources even where a host's checkout still has them.) Consequences:

- Committed `tools/` and `include/` are what runs. For uncommitted files pass `--files` (or `--dirty`: every modified or
  untracked file under `tools include tests config src`; `jobq_equiv.py` and `regress.py --jobq` do this by default).
  A `tree_tu.py verify` job without them checks HEAD, and passes whatever your edit does (hash3: 28 such jobs
  "passed" a header change they never saw). Compare the summary's `inputs` with `tree_tu.py inputs . --tus LIST` locally.
- **The submit guard (tool2, 2026-11-13).** `submit` (any submitter: `make_job`) refuses a job that runs
  `tree_tu.py verify|check` or `x64_gate.py check` (directly or in an `sh -c` string) when a TU it lists, a file those
  TUs can `#include`, or a config file the check reads (config/data.json; x64-baseline.json for the gate;
  gen-sizes.json when the header probe runs) has an uncommitted edit or is untracked in the checkout and is not
  shipped. Ship the files (`--dirty`, or `--files PATH ...`; `--dirty` skips files over 8 MB, such as
  config/data.json: name it with `--files`), or add `--head-only` to the tree_tu.py / x64_gate.py command to check
  the commit (plus what you ship) on purpose. The job gets `.jobq/local-inputs.json` and its summary carries
  `inputs_vs_local` (the job's `inputs` digests against the checkout's at submit). A job has no git: `--changed-since`
  must name the job's base commit (HEAD), and the changed TUs are the shipped ones; `verify --x64` works in a job
  (`--needs clang`), its gate runs stay in the job. Wrapper scripts (`sh job/run.sh`) are not looked into.
- `src/` ships in the base tree (bink2, 2026-11-09). Before that it was a symlink to the host's checkout, which is a
  one-time `git archive` snapshot from the host's onboarding: mac2 and mac1 (onboarded before `jobq_host_setup.sh`
  existed) had no `src/` at all and studio's was three days stale, so a native compile job (`native_elf.py` /
  `native_mac.py`) failed its retarget stage on mac2 / mac1 for every TU with a float-returning call
  (`tools/native_float.py` reads `src/platform/sdl/crt/native_crt_table.h`: `FileNotFoundError`, 226 TUs) and
  silently used an old table on studio. The tools' only `src/` dependence is that table (`HULK_NATIVE_CRT_TABLE`
  overrides it in native_elf.py, native_mac.py and native_float.py alike); everything else a job needs from `src/`
  (the clang probe's platform sources) comes from the base tree, the same bytes on every host.
  Verified on one clang-probe snapshot (control 70622's): the linux-x64 compile on studio / mac2 / mac1 (jobs 70646 /
  70648 / 70650) and the android-arm64 compile on studio / mac2 (70647 / 70649) give the same report (2,649 of 2,652
  TUs, the 3 known front-end failures, identical diagnostic counts) and, linked locally against the same binding map,
  the same unbound totals (Linux 29,275 on all three hosts, Android 29,276 on both); before the fix mac2 / mac1 failed
  226 TUs more at the retarget stage.
- Do not write outside the workspace or into shared `build/` paths another job also writes; put outputs under a path in
  `--out` instead. The workspace and any leftover process group are removed when the job ends or times out.

## Safety rules

- xemu jobs must carry `-snapshot` as an argument; `drive-backup`, `blockdev-backup`, `blockdev-create`, `drive-mirror` and
  `Application Support/xemu` are refused at submit, at dispatch and on the host. xemu never runs on the laptop.
- Other agents' processes are not yours: `cancel` only your own jobs.

## Defaults

The queue is the default (2026-10-21): `equiv_batch.py` and `promote_dispatch.py` (so `promote-remote.sh` too) submit
through it unless given `--no-jobq`. Inside a queue job (`JOBQ_JOB` set) `equiv_batch.py` runs locally, and
`promote_dispatch.py --no-jobq` (its own ssh dispatcher) passes `--no-jobq` to the remote `equiv_batch.py`.

## Wine replays

`tools/wine_replay_job.py` runs the Wine image's replay as a job on any host:

```sh
J=build/venv/bin/python
id=$($J tools/wine_replay_job.py submit --name ME [--img build/native/link] [--rec build/rp1/play3.hrp] [--timeout 200] [--host mac2] [--env K=V])
$J tools/wine_replay_job.py wait $id                      # then: ckpt.txt (frame hash), trace.txt, result.json in build/jobs/out/ID/wine-out/
$J tools/wine_replay_job.py compare ID1 ID2 ...           # common checkpoint frames must be identical (exit 1 otherwise)
```

- The job ships the image and its DLLs (`hulk-strict.exe`, SDL3, hulkmovie, avutil/avcodec/avformat) and the `.hrp`
  recording as overlay files (content-hashed by jobq); the game data is never shipped: it is the host's own
  `~/hulk-permute/isos/extracted` (`HULK_DATA_DIR`), put there once with
  `rsync -a --exclude default.xbe isos/extracted/ HOST:hulk-permute/isos/extracted/` (2.3 GB; the `default.xbe` is already there).
- Wine on the Macs: a copy of Whisky's `Libraries/Wine` + `WhiskyWineVersion.plist` in `~/wine-whisky` (873 MB, needs
  Rosetta); `rsync -a "$HOME/Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine" HOST:wine-whisky/` (read-only
  use of the app's folder). `WINE=...` overrides. No per-host setting is needed. Each host makes one Wine prefix
  (`~/hulk-jobs/wine-template`, first job only, about a minute) and every job runs in a private clone of it.
- Both remote Macs run Python 3.12 and keep LLVM 22.1.8 in `~/llvm` (the clang jobs, `--needs clang`) beside `~/wine-whisky` (jobs
  that run the Wine build, `--needs wine`).
- **Headless works over ssh**: the job sets `HULK_GFX_RENDERER=noop` (bgfx's null renderer), no window session is needed,
  and checkpoint hashes do not depend on it. A graphics run (`--gfx`, Vulkan on MoltenVK) also started and ran over ssh on
  mac2 (which has a console login) but nobody has looked at its pixels there; `HULK_GFX_SHOT` crashed (frame - 210) in
  that image on mac2, so use `wine-gfx` (laptop only) when a picture matters.
- `HULK_SYNCIO=5` (lockstep, the default with a recording) makes runs deterministic: play3 gave identical checkpoint
  hashes on the laptop, mac2 and mac1 (2026-10-21, 120 s runs: 7,440, 8,460 and 2,040 frames; mac1 was loaded at the time).
- The queue daemon re-reads `hosts.json` every 30 s: `caps`, `xemu_max` and `slots` edits apply without a restart.


## Wine builds

`tools/wine_build_job.py` runs a whole Wine build as one queue job: the build stage, clang probe, Wine link, and
optionally a headless replay on the host. **Since the merge-once flip (build6, 2026-11-10) the build stage reads the
committed tree** (`src/{game,engine,platform/xbox}`, `src/link-order.txt`; [merge-once.md](merge-once.md)):
`tools/tree_tu.py materialize` copies it into build/tree and verifies every function from the object and verification
caches, with no build_tree fallback rounds. Since merge-once (d) (2026-11-13) that is the only source: the build_tree
path over matches/ and equivalent/ (`--env HULK_TREE_SOURCE=0`, or a commit from before the flip) went with those
directories, and the build stage refuses it; the `--state` text below about build_tree's state and seeding describes
that retired path (a tree-source build keeps no fallback state; `--state seed:CONTROL` pins the proof to the
control's host and toolchain). The queue picks the host when the job starts (any remote with the caps
and room; see "Placement" below); `--host H` pins it, `--host local` only on purpose; graphics and screenshot runs stay on
the laptop (`wine-gfx`).

```sh
J=build/venv/bin/python; N=tools/wine_build_job.py
id=$($J $N submit --name ME [--workspace DIR] [--live tools src/platform] --gfx [--replay play3 --frames 1000] [--fetch image])
$J $N wait $id          # summary (decision, wall times, link, replay, inputs_guard); files in build/jobs/out/ID/nb-out/
$J tools/input_guard.py status   # are build/data/src, hulk_sdl.lib, hulk_movies.lib, pddi-win32/obj current? (submit rebuilds or refuses)
$J $N compare ID1 ID2   # image hashes (PE time stamp zeroed) and replay checkpoints must agree
$J $N sync | lineages   # inputs on the hosts (submit does it) | lineage workspaces and sizes
```

- **Sources.** The job's base tree is `git archive HEAD` of `include src tools config` (before merge-once (d) also
  `matches equivalent`; cached per host by
  content hash). The overlay is what differs from HEAD: the checkout's dirty files, or with `--workspace DIR` the files of that
  private workspace that differ (files it lacks are deleted). `--live PATH...` takes paths (`tools`, `src/platform`) from the
  checkout instead: a private workspace's copy of the build tools can be older than HEAD's.
- **Lineages.** The host copies the run's sources by content hash into `~/hulk-jobs/nb/ws/LINEAGE` (default `NAME-DIRNAME`) and
  builds there, so build_tree's state, the clang snapshot and the binding map survive between jobs; object caches are per host
  and content-keyed. `--state auto` resumes build_tree only if nothing changed under `include/ config/` or in build_tree's
  imports since the last good build; `--map auto` reuses the binding map only if function sources were modified (none added or
  removed), wine_link's imports are untouched, and (fix1) the tree build left the map key unchanged: `wine_link.py --map-key`
  after the build stage, compared with `build/native/mapkey.json` saved with the map. The key covers what the map binds by
  name: per function its kind, status, symbol, TU and source, the external names its relocations reference (matches: also
  where), `// equiv-map:` lines, and per TU the object's undefined externals. A source that changes a mangled name (a return
  or parameter type, `extern "C"`, a calling convention) is mapped again; a body edit that keeps the names reuses the map
  (`summary.json` `decision.why.map` says which parts changed; a few seconds with warm caches). An equivalent's callees are
  keyed by name only: an edit that sends an unchanged name to another address needs `--map full`. A map made by an older
  wine_link has no key and is made again once. `--state fresh|resume`, `--map full|reuse` force it. A different toolchain
  (clang, lld-link, wibo, cl.exe, python minor version, disc) drops all derived state. Jobs on one lineage run one at a time.
- **Local-only inputs** (`build/functions.csv rtti.json xbsymbols.txt port/platform_calls.json`, `build/data/src`, the prebuilt
  libraries under `build/third_party/out`: pddi-win32/obj, win32/lib, sdl-*, fs1, ffmpeg-win32) are rsynced by `submit` to
  `~/hulk-jobs/nb/inputs-STAMP` (STAMP = content hash; immutable; newest 4 kept). Rebuild the libraries locally and the next
  submit ships them. (fix1) `hulk_fs.lib`, `hulk_sdl.lib` and `hulk_movies.lib` carry `<lib>.srchash`, the content hash of
  the `src/platform/sdl` sources they were built from (`tools/platform_libs.py`; `submit` stamps the ones that are fresh by
  mtime in the checkout). The host's wine_link compares that with the job's sources instead of mtimes (a lineage's copies
  are always newer), so `HULK_WINE_REFRESH_LIBS=0` is no longer needed. The host has no SDL3 sources to rebuild a library:
  an unstamped one is linked as shipped with a warning, listed in `summary.json` `platform_libs`; a stamped one that is
  stale stops the link (guard1; it was a warning until 2026-11-10) unless the job was submitted with `--allow-stale`. The extracted disc, compilers, wibo, the venv, LLVM and Wine are the host's own, as for every job.
- **Timing (play3 workspace, `--gfx`, 8 slots).** Cold on mac2, empty caches: build 56 min, probe 1 min, link 5 min. Same
  sources, warm caches, fresh state: build 17-19 min. One changed function source, state and map reused: 5 min in all
  (build 2 min of verification, probe 25 s, link 1.8 min) plus a 20 s replay to frame 1000. Laptop (2 slots, loaded): 12 min
  for the resumed link-only path, versus 5 min on mac2 and 8 min on mac1.
- **Object cache keys (build1, 2026-11-06).** build_tree's MSVC objects (`tree-cache/obj/`, also read by wine_link and
  data_inventory) and the clang probe's per-TU results are keyed by the TU's text, flags and the headers it can reach
  (`tools/include_keys.py`: the transitive `#include` closure, every candidate a name could resolve to in every includer's
  directory and search directory, `compat/native.h` for clang; a computed `#include` falls back to every header). Before,
  every TU that mentioned `gen/` or `decls/` was keyed on all of `include/` (and `include/compat/` on nothing: fixed in
  eed85215e). On the current tree a one-header edit now recompiles the TUs that see it: `decls/data/game/global.h` 608 of
  2,659 (was 2,517), `gen/hulkfight.h` 283, the mean header 425, median 126; `compat/ptr.h` still reaches 2,599.
  `[time]` lines in `build.log` give each round's generate / compile (cache misses) / verify times. Per round on mac1:
  generate ~120-160 s (single-threaded), verify ~80 s warm (mostly single-threaded; 2,240 s on a cold standalone cache),
  compile ~850 s when `common.h` changed (a new fallback moves hoisted declarations; 1,937 TUs include it), seconds
  otherwise. A fresh warm build stage is ~95% single-threaded time while it holds 8 slots.
- **Stale-input guard (guard1, 2026-11-10).** The generated local inputs carry the content hash of the sources they
  were generated from, and `submit` and the build host both check it (`tools/input_guard.py`):

  | input | generated by | stamp | sources hashed |
  | --- | --- | --- | --- |
  | `build/data/src` | `tools/data_gen.py --gen-only` | `src/.srchash` | config/data.json, splits.json, data-ptrs/-pointers/-not-pointers.json, include/decls/address.h, include/decls/data/records.h, tools/data_gen.py, data_inventory.py, xbe.py, build/functions.csv |
  | `.../sdl-backends/win32/hulk_sdl.lib` (also fs) | `tools/wine_sdl.py backends --target win32` | `hulk_sdl.lib.srchash` | src/platform/sdl top-level files, audio/, input/, replay/ (platform_libs.LIBS) |
  | `.../ffmpeg-win32/movies/hulk_movies.lib` (when built) | `tools/wine_ffmpeg.py movies` (also rebuilds hulk_sdl.lib) | `hulk_movies.lib.srchash` | src/platform/sdl top-level files, movies/, audio/hulk_audio.h (bink_player.cpp includes it), xdk/movies_bink.cpp (platform_libs.LIBS) |
  | `.../pddi-win32/obj` | `tools/wine_gfx.py shaders` + `pddi --target win32` | `obj/.srchash` | src/platform/sdl top-level files, pddi/ (shaders included, smoke/ not) |

  The producers write the stamp (and `<stamp>.files.json`, the per-file hashes that name what changed). At submit the
  job's view of those sources (the checkout, or `--workspace` with `--live` paths) is compared with each stamp:
  fresh goes through unchanged; **stale and clean** (the sources have no uncommitted or untracked edits and the job sees
  the checkout's copies) is rebuilt in the checkout and said so (data 3 s, hulk_sdl.lib and the pddi objects seconds
  with warm objects, minutes cold); **stale and dirty**, or a workspace whose copies differ, refuses the submit, naming the
  input, the changed files and the newest commit that touched its sources, and pointing to `--data-src` / `--sdl-src`
  (a private build) or `--allow-stale`. A refused submit rebuilds nothing. A private input (`--data-src`, `--sdl-src`)
  is never rebuilt: stamped and stale is refused, unstamped is a warning (data_gen with `HULK_DATA_DIR`, wine_sdl with
  `HULK_TP_OUT` stamp what they build). An input with no stamp yet (built before the guard) counts as stale (data) or is
  judged by mtime once and stamped (hulk_sdl.lib, hulk_movies.lib since guard2, pddi); hulk_fs is checked only once
  stamped. (guard2) hulk_movies.lib's source list gained audio/hulk_audio.h: a job whose tools/ predate 2026-11-10's
  guard2 commit hashes the movies sources without it and its host sees the stamped library as stale (exit 3); resubmit
  from a current workspace, or `--allow-stale`.
  `build/venv/bin/python tools/input_guard.py status [--workspace DIR] [--live ...]` shows what a submit would decide.
  On the host, `wine_build_run.py` runs the same check over the lineage's sources and the shipped inputs before any
  stage (`summary.json` `inputs_guard`); a stale stamped input ends the job with exit 3 unless the spec has `allow_stale`
  (`submit --allow-stale`, which also sets `HULK_WINE_ALLOW_STALE=1` for wine_link). Jobs whose tools predate the guard
  are not checked. data_gen now also deletes TUs of objects that no longer exist (the shared directory had 30 such on
  2026-11-10). Not covered: the other inputs (functions.csv, rtti.json, xbsymbols.txt, platform_calls.json, SDL3,
  FFmpeg, bgfx) and the shader binaries `pddi` embeds (the guard's rebuild compiles them first; a hand-run `pddi
  --target win32` after a shader edit without `shaders` stamps objects that embed old shaders).
- **Local inputs must be current (build6; now enforced by the guard above).** The shipped `build/data/src` (data TUs, `tools/data_gen.py --gen-only`) and
  `build/third_party/out/sdl-backends/win32/hulk_sdl.lib` (`tools/wine_sdl.py backends --target win32`) are the laptop's
  local builds. When they lag the commit being built the image breaks without a source change: on 2026-11-10 data TUs from
  11-06 (before 741fd13b2 / 8310fb004 / fa450f451 changed config/data.json) left the audio OmType .bss items unbound and
  crashed at init 332 (job 71106), and a hulk_sdl.lib from before 23ae2f213 lacked `hulk_session_*` and stopped the
  replay in main (71282). Regenerate them, or build a private copy from a clean `git archive` and pass `--data-src DIR`
  / `--sdl-src DIR` (with uncommitted platform edits in the checkout, a rebuild there would carry them in). A control
  and a proof meant to be compared byte for byte take the same inputs.
- **Seeding a proof from its control (build1, opt-in; the build_tree part retired with merge-once (d): `seed_decision()`
  is gone, a tree-source proof takes the control's empty state through `tree_seed_decision()`).** `--state seed:CONTROL` starts the proof's build_tree from the
  control job's final fallback state (`nb-out/tree-state.json`) instead of empty, so it skips the ~18 rounds that rediscover
  the same fallbacks. Measured on mac1 (batch: f9e1c9f1a's 125 renamed sources; control 64299 fresh, proof fresh 64300,
  proof seeded 64969, `--gfx`, play3 to 60000): the seeded proof's `tree-state.json` equals the fresh proof's, the image
  hash is the same (2f60fc01), and the checkpoints agree at all 2,006 common frames (`ckpt_gate.py`: GATE ok, prng 0 of
  2,006 differ). Build stage 3,113 s seeded vs 4,171 s fresh (total 3,866 vs 4,932 s). The saving is smaller than the
  round count suggests: a fresh proof after its control walks the control's states, so its compiles are cache hits (305 cl
  runs) and its time is generate (18 x ~150 s) and verify (15 x ~80 s), both single-threaded; the seed drops 73 fallbacks
  in the batch's 76 objects, which changes `common.h` and recompiles ~1,940 TUs twice (3,896 cl runs). The host (`seed_decision()`) takes the seed only when the control's sources
  (`nb-out/sources.json.gz`, written by every build since build1) differ from the proof's in function sources
  (`matches|equivalent/0xADDR.cpp`, added, modified or removed) and files the tree build does not read (src/, other tools),
  on the same toolchain; anything under `include/` or `config/`, a tool in build_tree's imports or another file in
  `matches/ equivalent/` means a fresh build (`decision.why.state` says which). build_tree (`--seed`, `seed_state()`) then
  drops every fallback in the objects (config/splits.json) of the changed functions, and all header-declaration
  fallbacks, so those are found again as in a fresh build; everything else is verified exactly as in any build (every
  match re-compared, every equivalent against its standalone object, regressions fall back). Rule: seed only from a
  control that ran on the same host (`--host`, as the gate needs anyway) and with the same tools; a control built before
  this change has no `sources.json.gz` and cannot seed (`submit` says so).
  **Tree mode (since the merge-once flip, x64t3 2026-11-11).** A tree-source build (`tools/tree_tu.py materialize`, the
  default) has no fallback rounds, so there is nothing to carry over; it still saves its (empty) state as
  `nb-out/tree-state.json` (`save_tree_state()` in tools/wine_build_run.py), so a tree-mode control is seedable: a
  proof submitted with `--state seed:CONTROL` is pinned to the control's host (submit) and the host takes the seed
  (`tree_seed_decision()`) when the control's state travelled and the toolchain is the same; no source comparison,
  since the empty state depends on no source. Controls built before this change have no `tree-state.json`: rebuild
  them. `decision.seed` names the control; `decision.why.state` reads "tree source: materialize (no fallback rounds);
  seed JOB: seed: control JOB (...)".
- **Faster generate and verify, fewer slots (build2, 2026-11-07).** gen_tree's generate step caches what is the same
  for every TU of a header list (include/gen variants, top-level names, C-linkage notes), parses each function source
  once per build_tree process and keeps tree files whose bytes did not change; its output is byte-identical
  (`tests/gen_tree_identity.py --ref REV --state fresh --state mid:STATE --state STATE ...`: both generators on the
  same sources, every state in one process as build_tree runs them; run it after any gen_tree change). build_tree's
  verification checks TUs in forked processes (`HULK_BUILD_TREE_VERIFY_PROCS=0`: one). After the first compile with
  few cache misses build_tree writes `--slots-low` (default 2; `wine_build_job.py submit --slots-low 0` keeps all) to
  `$JOBQ_RUN_DIR/.jq-slots`, so the daemon lowers the reservation from 8 to 2 for the rest of the build (it can only
  lower it: a later compile round with many misses runs on the host's idle cores by load average, as do the standalone
  builds and the map/probe/link stages). Measured on studio, play3 to 60000, `--gfx`, both fresh (control 65115+65234
  at b4ff21f77, proof 65218 at feb1354fc, same sources): images identical, `tree-state.json` identical, GATE ok (2,004
  common frames, 0 differ). Per stage, control / proof: generate 18 rounds 2,473 / 438 s (112-141 s / 14-39 s a
  round); verify 15 rounds 3,263 / 262 s (warm rounds 57-84 / 13-24 s; the control's first verify built the
  standalone objects cold, 2,414 s); compile 1,543 / 33 s (the control's caches were partly cold, the proof's warm);
  build 7,318 / 743 s; map 187 / 125, probe 52 / 25, link 122 / 121, replay 198 / 192; total about 7,900 / 1,216 s.
  A warm control would have been about 3,400 s of build. The proof held 8 slots for its first 60 s, then 2, then 1
  for the replay: about 2,600 slot-seconds where 8 slots for the whole job would be 8,400.
- **Replay speed (opt1, 2026-11-09; [wine-build.md](wine-build.md#replay-speed-and-optimised-objects-opt1-2026-11-09)).**
  A headless play3 replay to 60000 went from 168 s to 94-106 s on mac2 (357 -> 566-636 fps) with checkpoints identical:
  sqrt as `sqrtsd`, no audio mixing in headless replays (`HULK_AUDIO_NOMIX=1`, wine_replay_job's default), a memo of the
  x87 math, and `--opt hot` (the default: the 32 hottest game TUs at -O1, `tools/wine_opt_tus.txt`). `--opt o0` is the
  reference build (every TU -O0); `--opt all` compiles every game TU at -O1 but `tools/wine_opt_exclude.txt`'s (95 s on
  mac2). A divergence that only an optimised build shows: rebuild with `--opt o0`. The replay is 6-20% of a proof; the tree build is the rest when the lineage cannot resume. `HULK_PROF=1`
  (`--replay-env`) profiles a replay (`nb-out/trace.txt.prof`, `tools/opt_prof.py` with `--fetch image`'s map);
  `--sdl-src DIR` ships a private hulk_sdl.lib build.
- **Build speed: recorded inputs, the verify cache, cache-sync (build3, 2026-11-09; [wine-build.md](wine-build.md#build-speed-build3-2026-11-09)).**
  `--state auto` and `--state seed:CONTROL` decide from what the last build *recorded* loading (`build/tree/inputs.json`,
  copied to `nb-out/tree-inputs.json`: the tools/ modules the build and its verify workers imported, 9 files, and the
  config/ files it reads, `config/splits.json`) instead of build_tree's static import closure (21 files: equiv.py, jobq.py,
  clang_probe.py, data_gen.py, verify_relocs.py and others are imported lazily by features a Wine build never runs); under
  include/ only headers count. Of the 14 fresh builds in jobs 69769-70644, 9 were forced by such inputs (70239: equiv.py
  and verify_relocs.py, 2,269 s instead of about 60 s resumed). A lineage or control built before the record exists falls
  back to the closure; `decision.why.state` says which (`recorded inputs` / `static import closure`). build_tree caches
  each TU's check records in `tree-cache/verify/` (key: the object's content key, the manifest record, the standalone keys
  of its sources, the XBE, functions.csv and the verifier's code; `HULK_BUILD_TREE_VERIFY_CACHE=0` switches it off; the
  records are identical, tests/test_verify_cache.py); the `[time] verify` line counts the hits. `wine_build_job.py
  cache-sync SRC DST` copies the content-addressed entries one host has and another lacks (tree-cache/obj, tree-cache/verify,
  native-cache/equiv; each written under a temporary name and renamed into place; the compilers and disc are checked to be
  the same binaries) so a host that has not built the current sources skips its cold compile rounds (studio -> mac1, first full copy: 105,817
  objects, 1.3 GB, 153 s; then deltas of seconds; `submit --cache-from HOST` runs it in the job's prep step). wine_link's
  conv_check report is cached by its inputs (`HULK_WINE_CACHE/conv_check`: a link stage went from 187 to 47 s on mac1). On
  mac1 a proof of unchanged sources went from 8,050 s (fresh, cold) to 503 s resumed by the recorded inputs, image byte-identical,
  GATE ok. `wine_link.py` prints
  `[time]` phase marks into `map.log`/`link.log`.
- **SSE float (default since perf1, 2026-10-26; [wine-float.md](wine-float.md) section 13).** The game's TUs are built with
  SSE2 scalar float; `--env HULK_WINE_FLOAT=x87` builds the x87 image (checkpoint-identical, about 6x slower under Rosetta).
  An SSE build adds a `map` stage before the probe when the binding map is not reused (`wine_link.py --no-inventory --no-link`,
  about 100 s on mac2) and the probe computes the x87-keep list (an IR scan per TU, cached; about 40 s more on a cold cache);
  the link reuses the map. HEAD on mac2 (6 slots, fresh lineage): build 42 min, map 104 s, probe 64 s, link 2.6 min. play3
  headless to frame 8500: 23 s (x87: 123 s); gameplay 2.2 ms/frame (x87: 13.8), the level load at 420-480 2.5 s (x87: 9.3).
  The summary has `float`, `x87_keep` (the list's length) and `nb-out/x87_keep.txt`.
- **Reproducible.** Images from mac2, mac1 and the laptop are byte-identical except the PE link time stamp, and the play3
  checkpoints agree for every frame to 1020. Three things made them differ and are fixed: `wine_link` sorted objects by cache
  file name, which embeds the compiler's path (now by TU); a cold `build/equiv/crt2.json` raced between workers and the failed
  equivalence checks were cached for good (errors are retried and not cached; the job links the host's `build/equiv` and purges
  cached errors); and `PYTHONHASHSEED=0` for the build.
- **Big jobs.** A queued job of 4+ slots now reserves the hosts it could run on (`BIG_SLOTS` in `jobq.py`), else one-slot jobs
  starve it. This needs the daemon restarted; until then a build waits for an idle remote (or use `--slots 2`).
- **2- and 3-slot jobs can starve (integ1, 2026-11-15).** Below `BIG_SLOTS` nothing is reserved: while hundreds of 1-slot
  jobs are queued (integ1's re-audit at `--prio -10`), every slot that frees is taken by the next 1-slot job, and a
  2-slot job waits even at a higher priority. `regress.py --jobq` submits 2-slot jobs: 70 of 89 sat queued for hours.
  Workaround: submit such work as 1-slot jobs (build/integ1/scripts/regress_slots1.py: `regress.py --names ... --jobs 1`
  per job, `--slots 1 --prio 5`; ship tools/equiv.py, tests/equiv/regress.py and tests/equiv/cases). Fix (not done):
  let the dispatcher hold a freeing slot for a higher-priority multi-slot job.
- **Placement (jq3, 2026-11-04).** `submit` no longer picks a host. Without `--host` the job is unpinned and the daemon
  starts it on whichever build host (remote, `msvc` + `clang`, plus `wine` for a replay) has room. What used to be decided at
  submit is now host-independent or done at dispatch:
  - *inputs*: `submit` asks every build host (one ssh each, in parallel) whether it has the inputs `STAMP` and the lineage's
    state, and syncs the inputs to the ones lacking them. The job also carries a `prep` command (`wine_build_job.py prep
    --host H --stamp S`) that the daemon runs on the laptop before the job starts on H: a host that was down at submit gets
    the inputs then. If this checkout's inputs changed meanwhile (the stamp differs), prep fails and the attempt is retried
    on another host.
  - *lineage state*: the lineage workspace is per host. If a host has the lineage's last good tree build (`.nb/built.json`;
    the newest one if several do), the job gets an **affinity** for it: only that host may take it for `--affinity-wait`
    seconds (default 900), after that any host may (a fresh build there), the affinity host still first when it has room.
    `--affinity-wait 0` drops it; `--state fresh` has none. `--state resume`, `--map reuse` or `--stages` without `build` need that state: they **pin** to
    the host that has it (a lineage nowhere means a fresh build anywhere, as `decide()` already did).
  - *slots*: 8 on a remote unless `--slots` (no longer sized from the submit-time free capacity of one host).
  - `--host H` still pins (and syncs H only).
- **Slots during the replay (jq3).** The replay is one Wine process. Before it starts, `wine_build_run.py` writes `1` to
  `$JOBQ_RUN_DIR/.jq-slots` and releases the lineage lock (the replay runs on its own copy of the image, so the next job of
  the lineage can start). The daemon's 30 s probe (`jobq_run.py probe slots`) reports the file and the job then holds 1
  slot (`status` shows `1 of 8 slots`; DB column `slots_now`); the other 7 go back to the host at once. Slots are only ever
  lowered; any job can do this by writing a smaller number to `$JOBQ_RUN_DIR/.jq-slots`. One job, one id, one result:
  `wait`, `compare` and `nb-out/` are unchanged. (With SSE float the play3 replay to 60000 is about 150 s of a 60+ min build,
  so the gain is small today; it was most of the job with x87.)
- **Generic queue fields (jq3).** `jobq.make_job(..., prep=ARGV, affinity=HOST, affinity_wait=S)`, and `jobq.py submit
  --affinity HOST --affinity-wait S`. `prep` runs on the laptop in the checkout before each attempt with `{host}` replaced;
  a non-zero exit is an infrastructure failure (requeued, `--attempts` applies).

## Wasm builds and tests

`tools/wasm_build_job.py` builds the wasm port (the headless `hulk-aot`, or the macOS app `hulk-app` and its
`Hulk.app`) as one queue job on a remote Mac with the `wasm` capability, and runs tests on what it built (play3
replays against the original's records, `HULK_ROLLTEST` round trips, scripted `HULK_INPUT` runs), alone or against a
control executable on the same host. It takes the laptop's wasm builds (wasm_port.py compile of ~2,520 TUs, wasm2c,
the app link) off the laptop (wbuild1, 11-22).

```sh
J=build/venv/bin/python; W=tools/wasm_build_job.py
id=$($J $W submit --name ME --target app [--bundle] [--workspace DIR | --dirty | --files P ...] \
     [--inputs auto|make|JOB|FILE.tgz|DIR] [--env HULK_WASM_OPT=O0 ...] [--test play3:2000 ...] [--control EXE|JOB])
$J $W wait $id                    # the summary: steps and times, compile decision, test verdicts
$J $W fetch $id [--dest build/ME/app]    # moves wb-out/ (hulk-app, Hulk.app, link.json, tests/...) there
id=$($J $W test --name ME --exe JOB|PATH [--control JOB|PATH] --test play3:60000 --test rolltest:900:2500 \
     --test input:8000:10 [--test-env HULK_SETTINGS=...])    # tests only: a candidate and its control on one host
$J $W setup [--host H]            # toolchain and inputs onto the wasm hosts (prep does it at dispatch too)
id=$($J $W submit --name ME --target appimage [--workspace DIR])   # the x86-64 Linux app as Hulk-x86_64.AppImage
id=$($J $W submit --name ME --target windows [--test play3:N])    # the x86-64 Windows app as Hulk-windows-x64.zip
$J $W hosts                       # what each wasm host holds
```

- **AppImage** (wappimg1, docs/wasm-port.md "The AppImage"): `--target appimage` builds the app's module, then
  cross-compiles the Linux app (tools/linux_cross.py's Debian trixie sysroot and build-host tools, cached in
  `~/hulk-jobs/wasm/linux/` on each wasm host) and returns wb-out/Hulk-x86_64.AppImage with linux-check.json (needed
  libraries, GLIBC versions, sonames, the image's listing). No tests, `--bundle` or `--keep-wasm` with it.
- **Windows** (wwin1, docs/wasm-port.md "The Windows app"): `--target windows` builds the app's module, then
  cross-compiles the Windows app with llvm-mingw (tools/win_cross.py, cached in `~/hulk-jobs/wasm/windows/`) and returns
  wb-out/Hulk-windows-x64.zip, windows-check.json (PE machine, subsystem, imports) and hulk.pdb. `--test play3:N` runs
  hulk.exe under the host's Wine (mac2 and studio have it) against the same job's macOS app (control) with the null
  renderer; no other tests, `--control`, `--bundle` or `--keep-wasm`.
- **Sources.** The base is `git archive HEAD`; by default nothing else travels (the build is HEAD's). `--workspace DIR`
  ships what a private workspace changes against HEAD (and deletes what it lacks), `--dirty` this checkout's modified
  and untracked files (other lanes' too), `--files` named paths (on top of either). Host code and tools come from
  the job's sources; the game's TUs from the wasm inputs. Submit refuses an overlay the build would silently ignore:
  files the wasm inputs are made from (below) unless `--inputs make` / `--tree-ok`, and pddi shader sources
  (src/platform/sdl/pddi/shaders: the app embeds this machine's compiled Metal shaders, build/third_party/out/
  shaders/metal) unless they were compiled here first (`tools/wine_gfx.py shaders`) and `--shaders-ok` says so.
- **Runner shaders and harness from a workspace** (wtool1). The hosts have no shaderc, so the app embeds runner shaders
  (src/platform/wasm/run/app/shaders) compiled on the laptop. Each output root of `tools/rm_shaders.py` holds
  `<profile>/.rm-key.json`, the hash of the sources it was compiled from (run/app/shaders' .sc/.sh, pddi's
  shaders/vp .sh and combiners.txt). For an app job, submit takes the job's own sources (HEAD plus the overlay): if
  the shared build/third_party/out/rm-shaders/metal carries their key, it ships with the inputs as before; otherwise
  (a workspace's or overlay's shader edits, or a shared directory compiled from someone's uncommitted edits) submit
  compiles exactly those sources with the laptop's shaderc into build/jobs/wb-rm-shaders/KEY/ (~6 s, the 8 newest
  kept) and ships that. `--rm-shaders DIR` ships DIR/metal (`rm_shaders.py - --out DIR`) and is refused when its key
  isn't the job's. Submit never writes the shared directory, so run/app/shaders edits need no `--shaders-ok` (the
  faithful pddi binaries still do). On the host, wasm_build_run.py points `HULK_RM_SHADERS` at what was shipped, and
  rm_shaders.py refuses prebuilt binaries whose key is another tree's. `rm_shaders.py` itself writes to `--out`, else
  `$HULK_RM_SHADERS`, else the checkout's shared directory; run from a private workspace whose build/ (or third_party)
  links to the checkout's, it writes to `<workspace>/.rm-shaders` instead (wasm_app.py, wasm_linux.py prep and
  wasm_android.py go through it too). A binary is reused only while its directory's key matches, so a stale shared
  directory recompiles in full the next time the checkout runs it.
  The host runner is the job's own: an overlay holding tools/wasm_build_run.py (`--workspace` with a harness change,
  or `--files`) runs that copy; else this checkout's working copy, as before. `test` takes `--workspace` / `--dirty`
  / `--files` too, so a workspace's harness and the tools its tests call (native_replay.py, ...) run on the host. Run
  the *checkout's* wasm_build_job.py with `--workspace`: the job's base is the checkout's HEAD and the workspace's
  differences travel as files (a workspace's own commit is unknown to the daemon: `git ls-tree` exit 128). An app job
  whose shipped runner or tools/rm_shaders.py predates HULK_RM_SHADERS is refused: rebase the workspace. Only a change
  to wasm_build_job.py's own submit side still needs the workspace's copy run with `JOBQ_DIR=<checkout>/build/jobs`.
- **Wasm inputs.** `auto` (default) takes a fetched `tools/wasm_inputs.py` tarball (build/jobs/out/*/wasm-in.tgz) or
  directory (build/wasm-inputs/C12) whose commit has HEAD's tree (include, src/game, src/engine, src/platform/xbox,
  link order, config but config/wasm-data-stubs.json, and tools/wasm_inputs, tree_tu, wine_link, clang_probe
  unchanged), else makes them in the job (`make`, ~11 min more on 8 slots). The host unpacks a tarball once
  (~/hulk-jobs/wasm/winputs/KEY, the 6 most recent kept) under a lock; a job holds a shared lock on the directory it
  builds from (released before the tests), so no other job prunes it; unpacking takes its own lock.
- **On the host.** The job runs `wbrun/wasm_build_run.py` (tools/wasm_build_run.py, shipped with the job). The run
  directory's `build` becomes a directory of links to the host checkout's build/ with `third_party`, `functions.csv`,
  `ckpt` and `rp1` taken from the job's inputs, so nothing is written into the host's shared build/. The build
  directory is the lineage `~/hulk-jobs/wasm/ws/LINEAGE/out` (default lineage NAME-TARGET; one job at a time, a flock;
  the 8 most recently used kept; ~0.6 GB each: front-end IR, objects, the aot C objects): wasm_port's front-end IR is keyed by content and wasm_app's app-inputs.json stamp
  (snapshot, binding map, wasm_port/wasm_ir, native_hooks.h, knobs) decides whether every TU compiles again (the
  headless target uses the same stamp), so a rebuild with the same inputs only binds what it must and relinks.
  Stale IR is pruned after each full compile. The lineage lock is released before the tests, which run on the
  copy in wb-out with one slot (`.jq-slots`).
- **Toolchain** (`~/hulk-jobs/wasm/tc/`): copies of the laptop's Homebrew Emscripten (its own LLVM, Binaryen and the
  prebuilt system libraries, configured `FROZEN_CACHE`, so a module links the same C library bytes as a local build;
  no node: the standalone module needs none) and wabt (wasm2c with its Homebrew libcrypto copied beside it, re-signed
  ad hoc). The tree's front end is the host's LLVM (`~/llvm/bin`, the clang jobs' 22.1.8, the laptop's Homebrew
  version), the runner and app are compiled by the Command Line Tools (`/usr/bin/clang`, `xcrun`), with
  `MACOSX_DEPLOYMENT_TARGET=11.0` so a host on a newer macOS makes executables the laptop runs. `setup` copies the
  toolchain once per host (the version is the directory's name: a new Homebrew version is copied again, and only the
  2 newest versions of each piece stay: ~1.1 GB an Emscripten, 0.2 GB a node); `prep` (run by the daemon at
  dispatch) checks it and the inputs. Every copy to a host (toolchain or inputs, and wine_build_job's input syncs)
  holds build/jobs/nb-sync-HOST.lock, and an inputs copy is marked complete only if the local inputs still hash to
  its stamp afterwards.
- **Inputs** (`~/hulk-jobs/wasm/inputs-STAMP`, by content hash, the newest 4 kept): build/functions.csv, SDL3 with
  video, bgfx/bimg/bx and their headers, the Metal shader binaries, mingw-w64's headers (wasm_gfx), FFmpeg's headers
  (the app loads the player's FFmpeg at run time from the submitter's prefix, `HULK_FFMPEG_LIBDIR`), and play3's
  reference records (build/ckpt/play3.ckref, already on the hosts with the Wine inputs). The recording
  (build/rp1/play3.hrp) travels with the job, as wine_build_job ships it. The extracted disc is the host's own
  (`~/hulk-permute/isos/extracted`, put there for the Wine replays); nothing else from the game is copied.
- **Tests** (`--test`, repeatable; `NAME=` prefixes a name): `play3:FRAMES` replays play3 with
  tools/native_replay.py (the app with `HULK_GFX_RENDERER=null`) and checks the records against build/ckpt/play3.ckref;
  `rolltest:A:B` a free run with `HULK_ROLLTEST=A:B` (and the START/A input script); `input:FRAMES[:EVERY]` a free run of
  FRAMES frames with `HULK_HASH_EVERY` (default 10) and the START/A script (`--test-env HULK_INPUT=...` for another).
  Every run gets its own save / title / user data and `HULK_APP_DIR` (never the host user's Application Support) and
  `HULK_NO_UI=1`. With `--control`, each test runs on both executables on the same host, one after the other:
  play3's candidate records are checked against the control's as the reference (first divergence per tag) and gated
  against play3.ckref with the control's divergences allowed (ckpt_ref's gate), plus a byte comparison of the
  records over the shorter run; `input` compares the game hashes frame by frame (first differing frame). With a
  control the test's verdict is that comparison (the candidate may add no divergence the control lacks); alone, a
  play3 run must match the reference to its target frame (records past it, the image stops a little late, are
  reported but not judged), so standalone play3 tests are for short runs: the port's current records diverge from
  the original's at 5,875 (camera; then particle 14,584, hulk 34,240, actors 34,260 to 60,000, in every build
  of 5992da211's tree, 11-22), and a longer run needs `--control` (ckpt_gate's verdict). Both runs of a pair must
  reach the target frame, or the comparison fails whatever the common frames say: play3 by the trace's last
  checkpoint, input by its last hash (within EVERY of the target) and an exit status of 0. Results:
  wb-out/tests/NAME/{cand,ctl}/ (trace.txt.ckref, result.json, check.json, stdout.txt, hashes.txt; a trace over 4 MB
  keeps its last 256 KB as trace.txt.tail) and summary.json's `tests`; the job exits 5 when a test fails (its outputs
  still come back).
- **Hosts.** `wasm` is in mac2's and studio's caps (hosts.json). mac1 has no Command Line Tools (no `xcrun`, no SDK)
  and stays without `wasm` (user, 11-22: the wasm hosts are mac2 and studio).
- **Timing.** (wbuild1, 11-22, HEAD 5992da211, 8 slots.) Cold (empty lineage): the headless build on mac2
  80 s (compile 46 s, link 13 s, aot 21 s), the app with its bundle on studio 100 s. Warm (same inputs, a rebuild):
  the app 29 s on mac2 (hooked TUs, gfx, link, aot from cached objects), the headless build 34 s (link + aot; its
  compile is skipped). The laptop under its usual load (~60 on 8 cores, 2 jobs): 21 min headless (compile 630 s with
  warm IR, link 113 s, aot 548 s), 24 min the app. Tests on mac2: play3 to 2,000-5,000 frames 2-5 s, to 60,000 70 s;
  rolltest 900:2500 28 s; input:3000 28 s; a Metal run (paced, 30 frames/s) 600 frames 21 s. A host's first `setup`
  copies ~1.1 GB of Emscripten over the laptop's link (18-25 min); later prep runs take seconds.
- **Checked.** The headless build of the same commit and inputs from mac2 and from the laptop give byte-identical
  play3 records (prefix of the shorter run, 2,500 frames, run locally); the app built on studio and the app built
  locally likewise (3,000 frames, null renderer, run locally); on the hosts, apps built on mac2 and studio give
  identical records to 60,000 frames, the same game hashes over a 3,000-frame `input` run and identical rolltests.
  Free-run game hashes include the run's paths (save / data directories): the tests run every role in the same
  directory, and two runs in different directories differ from the first input (frame 310).
- **Metal.** The metal test kinds below run the app on the hosts' GPUs with screenshots and stats (wqgpu1).

## Metal tests on the queue

(wqgpu1, user 11-23: "the testing of features can be done elsewhere".) Real-GPU app runs (pictures, renderer
options, GPU timing) go to mac2 (M3 Max, 40-core GPU) and studio (M2 Ultra, 76-core GPU) instead of the laptop's GPU.
Both hosts have the queue user logged in at the console, so a job started over ssh reaches the window server and the
Metal device directly (checked 11-23: "bgfx Metal, 640x480", screenshots, GPU timer queries; no `launchctl asuser` or
LaunchAgent needed). The window is hidden (`HULK_GFX_HIDDEN=1`, plus `SDL_MAC_BACKGROUND_APP=1`: no Dock icon or focus
change), so the hosts' displays are not disturbed.

```sh
J=build/venv/bin/python; W=tools/wasm_build_job.py
# build the app and look at play3 frames 1500 and 4000 on a GPU (play3 replay, Metal, faithful settings)
id=$($J $W submit --name ME --target app [--workspace DIR] --test metal:4100:1500,4000)
# remastered options: pin settings (replays start from faithful values); HULK_* knobs go to every test of the job
id=$($J $W test --name ME --exe JOB --test metal:8000:3000,7900 --test-env HULK_SETTINGS=remastered=1,shadows=2)
# before/after on one host: both runs, the shots compared (shots-diff/), the records compared
id=$($J $W test --name ME --exe NEWJOB --control OLDJOB --test metal:6000:2000,5900)
# a scripted free run (HULK_INPUT; default START, A into the game) with shots, paced at 30 fps (1,500 frames ~50 s)
id=$($J $W test --name ME --exe JOB --test metal-input:1500:1200 [--test-env HULK_INPUT=...])
# a pass's cost: its A/B turns within one replay (the HULK_<PASS>_AB knob is required)
id=$($J $W test --name ME --exe JOB --test metal-ab:6000 --test-env HULK_LIGHT_AB=30 \
     --test-env HULK_SETTINGS=remastered=1,lighting=1)
$J $W wait $id; $J $W fetch $id --dest build/ME/metal-$id
```

- **Kinds.** `metal:FRAMES[:SHOTS]` replays play3 (tools/native_replay.py, as `play3`); `metal-input:FRAMES[:SHOTS]`
  is a free run as `input` (HULK_INPUT, HULK_FRAMES, HULK_HASH_EVERY=10); `metal-ab:FRAMES` is a play3 replay that
  must be given a `HULK_<PASS>_AB=N` knob with `--test-env`. `metal:REC:FRAMES[:SHOTS]` and `metal-ab:REC:FRAMES`
  replay the playthrough REC instead (tools/playthrough.py's NAME, build/playthrough/REC/: its .hrp, its .self.ckref
  and a from-save playthrough's seed save travel with the job, as for `REC:FRAMES`; wplay5), e.g.
  `--test metal:play4:91500:76816,89000`. SHOTS are game frames for `HULK_GFX_SHOT_GAME` (comma
  separated, at most 64, each at least 30 frames before FRAMES: the run stops about a second after its target and
  bgfx writes a shot a frame or two late). The job sets `HULK_GFX_RENDERER=metal`, `HULK_GFX_HIDDEN=1`,
  `HULK_GFX_SHOT_DIR`, its own `HULK_APP_DIR` / save / title / user data dirs in the run directory, and
  `HULK_GFX_STATS=300` unless the test env sets it (0 turns the stats off). Any other `HULK_*` / `SDL_*` knob goes
  through `--test-env` (`HULK_SETTINGS`, `HULK_GFX_WINDOW=1280x960` for bigger shots, `HULK_MOVIES=0`, ...); it applies
  to every test of the job, so submit separate jobs for different knobs. Metal tests need the app (`--target app`, or
  an `--exe` that is a hulk-app).
- **Verdict.** A Metal run is ok when it used the Metal device, reached its target frame (or, `metal-input`, exited 0
  with its hashes) and wrote every requested shot (`metal-ab`: and printed its pass's cost line). The records against
  play3.ckref are reported (`vs_reference`), not judged: play3 alone shows the camera transient from 5,875. A
  playthrough's run is judged by its records too (`records_ok`): REC.self.ckref is our own records, which every
  renderer must give (play4's first segment, clock rule 1, replays only with Metal; docs/playthrough.md). With
  `--control` the pair is reported, not judged beyond both runs being ok: per shot `identical` or the mean / max channel
  difference and the share of pixels off by more than 8, `records_identical` (replays), and for `metal-input` the game
  hashes (with Metal they include host heap pointers, waud1, so a difference there is not by itself a bug).
- **Outputs** (`fetch`): tests/NAME/{cand,ctl}/shots/game-N.png, stats.txt (the `gfxstats:` lines and every
  `hulk-app: <pass> cost:` line), stdout.txt, trace.txt.ckref / check.json (replays), hashes.txt (free runs);
  tests/NAME/shots-diff/diff-N.png (|cand - ctl| x4) with a control. summary.json's test entry carries `metal`,
  `shots`, `shots_missing`, `stats` (the update-weighted mean wall / bgfx CPU / GPU / wait ms per update over the stats
  windows), `ab` (each pass's last cost line), `gpu_wait_s`, `load` (the host's 1-minute load average before and after
  the run) and `host_cpu` ("Apple M3 Max" / "Apple M2 Ultra").
- **One GPU job at a time per host.** Metal jobs are `--needs gpu` (submit picks it when any test is a metal kind;
  hosts.json caps `gpu` and `gpu_max`, default 1): the daemon dispatches at most `gpu_max` of them to a host at a time,
  while the host's CPU work (equiv, builds, Wine replays) goes on. Every Metal run also holds ~/hulk-jobs/gpu.lock on
  the host for its duration (the wait is `gpu_wait_s`), so runs never overlap even across a daemon without the cap
  logic. A cancelled or timed-out job kills its images (wasm_build_run.py's SIGTERM handler): an app in its own session
  used to outlive its job.
- **Timing is approximate.** The GPU is exclusive, the CPU is not: a host may be running 15-20 slots of other work, so
  wall and bgfx CPU times move with its load (reported per run), and GPU times move less. Compare costs as A/B turns
  within one run (`metal-ab`) or as a candidate and control in one job on one host, never across hosts or jobs; for a
  number to quote, pin the host and run when `jobq.py status` shows it idle. mac2's M3 Max and studio's M2 Ultra time
  differently (play3 to 4,100, faithful: GPU 0.53 vs 0.30 ms per update, 11-23).
- **Checked** (11-23, app 111790 at 761e91dfd): metal:4100:1500,4000 on mac2 (111793) and studio (111794) gave the
  expected pictures; the two hosts' shots differ by at most 1 in a channel on 0.06% / 0.005% of pixels (GPU rounding);
  a control pair of one executable on studio (111795) gave identical shots, records and hashes; a metal-ab run
  (111796, `HULK_WINDOWS_AB=30`) reported its cost line; 111795 and 111796 submitted together to studio ran their Metal
  runs one after the other (gpu_wait_s 9.9 and 5.1 s); a cancelled metal-input job (111797) left no process on mac2.
- **The laptop** keeps its GPU for the player: lanes run Metal there only for a one-off look, never for test series or
  timing.

## Adding a host

`tools/jobq_host_setup.sh` brings up a macOS Apple-silicon host for the queue. Run it on the laptop from the repo root; it
works over ssh, checks before it changes anything and can be rerun at any time (`--check` only reports):

```sh
tools/jobq_host_setup.sh --check USER@NEWHOST                 # what is there, what is missing
tools/jobq_host_setup.sh --name NAME [--slots N] USER@NEWHOST  # install what is missing
tools/jobq_host_setup.sh --name NAME --register USER@NEWHOST   # once all is ok: add it to build/jobs/hosts.json
```

What it puts on the host (the same pieces the existing hosts have):

| piece | where | how |
| --- | --- | --- |
| Rosetta 2 | system | checked (`arch -x86_64 /usr/bin/true`); wibo and Wine are x86-64. Installing it needs sudo: the user |
| Python 3.12 venv | `~/hulk-permute/build/venv` | an existing 3.12 (uv's, Homebrew's or python.org's), else uv + `uv python install 3.12` (downloads); `pip install capstone==5.0.9 unicorn==2.1.4 clang==21.1.7` |
| LLVM 22.1.8 | `~/llvm` | copied from a reference queue host (`--ref`, default the first clang host in `hosts.json`; llvm.org's release build, the same bytes on every host), streamed through the laptop |
| MSVC 7.1 + wibo | `~/hulk-permute/build/compilers`, `build/tools/wibo` | rsync from the laptop's `build/` (checked by sha1) |
| Wine | `~/wine-whisky` | rsync of the laptop's Whisky `Libraries/Wine` and `WhiskyWineVersion.plist` (read-only use of the app's folder) |
| sources | `~/hulk-permute/{matches,equivalent,include,src,tools,config,tests}` | `git archive HEAD` (what jobs symlink from the host's checkout) |
| queue runner | `~/hulk-jobs/jobq_run.py` | copied (the daemon reinstalls it on every connect) |
| hosts.json entry | laptop `build/jobs/hosts.json` | `--register`: caps `equiv msvc clang wine` (never `xemu`: it stays on the one xemu host), `slots` = cores unless `--slots`, `path ["~/llvm/bin"]`, `python` = the venv's when the host has no Command Line Tools |

The Wine build's inputs (`~/hulk-jobs/nb/inputs-*`), the Wine prefix template and the base trees arrive through the queue
on first use, as on the other hosts. A running daemon picks the new `hosts.json` entry up within 30 s; jobs start going there
at once (Wine builds are unpinned, so it gets builds as soon as it has room). `tools/jobq.py status` shows it.

What the user does (the script stops or prints the command):

1. On the new Mac: System Settings > General > Sharing > **Remote Login** on; keep it awake on power (Energy settings: prevent
   automatic sleeping; build stages also run under `caffeinate`).
2. On the laptop: `ssh-copy-id USER@NEWHOST` (the queue uses `BatchMode=yes`: key login only). Add a fallback route (LAN
   address) to the entry's `routes` by hand if wanted.
3. Rosetta: `ssh USER@NEWHOST 'sudo softwareupdate --install-rosetta --agree-to-license'`.
4. If the script cannot download Python (permission or network): `ssh USER@NEWHOST 'curl -LsSf https://astral.sh/uv/install.sh | sh &&
   ~/.local/bin/uv python install 3.12'`, then rerun the script. If no reference host has `~/llvm`: `ssh USER@NEWHOST 'mkdir -p
   ~/llvm && curl -L https://github.com/llvm/llvm-project/releases/download/llvmorg-22.1.8/LLVM-22.1.8-macOS-ARM64.tar.xz | tar
   -xJ -C ~/llvm --strip-components 1'`. If the laptop has no Whisky: install Whisky and let it fetch its Wine.
5. **Game data**, the player's own copy, never shipped by the script or the queue:
   `rsync -a isos/extracted/ USER@NEWHOST:hulk-permute/isos/extracted/` (2.3 GB, with `default.xbe`) and
   `rsync -a build/functions.csv build/rtti.json USER@NEWHOST:hulk-permute/build/` (equivalence jobs read them from the
   host's checkout). Then rerun the script: its smoke test byte-matches one function there.
6. `--register`, then `tools/jobq.py status` (the host appears with its slots). A first `tools/wine_build_job.py submit
   --host NAME ...` with a short replay checks the Wine side (the first job on a host makes the Wine prefix, about a minute).

### An xemu host

xemu jobs run in the host's `~/hulk-tr1`: a plain copy (not a git checkout) of the xemu side, with `build/xemu/Xbox-Emulator-Files`
(the user's BIOS, MCPX and base HDD image, read-only), `build/hybrid` (hybrid ISOs, eeprom) and `build/replays` (recordings and
their snapshot disks). Job scripts `cd ~/hulk-tr1` and check `snapshot=True` in its `tools/hybrid_run.py`. A second xemu host
(the Mac Studio, `studio`, 2026-11-06) was brought up from mac2's:

1. `/Applications/xemu.app` copied from mac2 (the same release: VM snapshots only load in the version that saved them).
   xemu is a universal app, so an xemu host needs no Rosetta.
2. `~/hulk-tr1` streamed from mac2 (`tar` over ssh through the laptop, without `build/traces`, `*.out` and sockets); its
   symlinks (`isos`, `build/{venv,tools,compilers,equiv,functions.csv,rtti.json}`) re-pointed at the host's own
   `~/hulk-permute`.
3. A snapshot disk records its base image by absolute path; where the home directory differs, `rebase.py OVERLAY BASE` in
   `~/hulk-tr1` rewrites that header field of the host's copy (only the copy; mac2's files are untouched). Check the base
   image's sha1 against mac2's.
4. `hosts.json`: at first `"caps": ["xemu"], "xemu_max": 1, "any": false` (no MSVC or Wine without Rosetta). Check with a short
   replay pinned to the host: `hybrid_test.py replay build/replays/play3.json --from-snapshot 0 --until-frame 6500` (job 64292
   on studio: identical).

The host needs a console login (xemu opens a window) and must not sleep.

Rosetta on the Mac Studio: macOS 27.2.1 (build 26B125) had no entry in Apple's Rosetta catalog
(`index-rosettaupdateauto-1.sucatalog`, one `RosettaUpdateAuto.pkg` per OS build), so `softwareupdate --install-rosetta`
said "Rosetta 2 update is not available". The neighbouring build's package (26B123; Apple-signed, no OS-build check, three
files under `/Library/Apple`) installed with `sudo installer -pkg RosettaUpdateAuto.pkg -target /` and works: the setup
check passes (MSVC MATCH through wibo, Wine 7.7), and 80 `--x64` verdicts are identical to mac1's (job 64304 vs 64296).
The Studio now has every capability (22 slots). Without Rosetta, note: `equiv --wine` gives false fails (its MSVC-side
compile fails silently) and `--x64` returns "unsupported" for sources whose name it can only learn from the MSVC object.

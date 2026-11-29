#!/bin/sh
# fmv_rumble_replay.sh EXE [OUTDIR]: the wcrash1 regression run. play3 (null renderer) with 30 buildings collapsed
# round the Hulk at present 35,000 (dev_break, HULK_BREAK_MANY) leaves the recording's path; the recording's inputs then
# take the game to the front end and the Movie Gallery, which plays 1A_anim twice. Under a replay's no-fmv QueueMovie
# queues nothing, so the movies never stop and their fmvm_SetRumbleEvent events pile up in CFMVManager's 80-event buffer
# (0x001b7290): 86 events wrote over the next arena block's header and the run died at present 50,310 ("arena free of
# 0x028e5830, not an allocation"). Passes when the run reaches frame 52,000 with no arena error.
# Run from the repo root: sh tests/wasm/fmv_rumble_replay.sh build/LANE/hulk-app build/LANE/fmv-run
# (or on the queue: wasm_build_job.py test --exe JOB --test fmv=play3:52000 with the --test-env lines below).
set -e
EXE=$1; OUT=${2:-build/fmv-rumble-run}
[ -x "$EXE" ] || { echo "usage: $0 EXE [OUTDIR]"; exit 2; }
mkdir -p "$OUT/appdir"
build/venv/bin/python tools/native_replay.py run --exe "$EXE" --out "$OUT" --frames 52000 --timeout 1800 --no-check \
  --env HULK_SETTINGS=developer=1,dev_break=1 --env HULK_BREAK_FROM=34600 --env HULK_BREAK_NATURAL=0 \
  --env HULK_BREAK_MANY=35000:0:300:30:1 --env HULK_APP_DIR="$PWD/$OUT/appdir" --env HULK_NO_UI=1 \
  --env HULK_GFX_RENDERER=null -- "$PWD/isos/extracted/default.xbe" | tee "$OUT/run.txt"
if grep -q "game arena\|arena free of" "$OUT/stdout.txt"; then echo "FAIL: arena corrupted"; exit 1; fi
LAST=$(build/venv/bin/python -c "import json,sys; print(json.load(open(sys.argv[1]))['last_frame'] or 0)" "$OUT/result.json")
[ "$LAST" -ge 52000 ] || { echo "FAIL: last frame $LAST"; exit 1; }
echo "ok: last frame $LAST"

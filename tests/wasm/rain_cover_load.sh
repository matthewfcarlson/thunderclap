#!/bin/sh
# rain_cover_load.sh JOB [N] [DEST]: the wcrash2 regression run (Metal, on the queue). The remastered app replays play3
# past the tutorial -> c00m02 load at frame 13,082 N times (default 10) with wbar1's settings (Desktop preset, 60 fps,
# Weather on, 1920x1080). Before the fix the Metal app died there in 2 runs of 3 ("trap: Out-of-bounds access"; the
# native stack: bgfx RendererContextMtl::submit, a vertex buffer in a freed block): rain cover (raincover.cpp) kept a
# room that the 60 fps replay of the update's recorded stream showed it after the room's buffers were dropped, and drew
# the destroyed buffers after its next recentre. The sink now drops such a draw and says so ("names a destroyed
# buffer"), so a pass also needs no such line in any run. JOB: a wasm_build_job app job (or an executable's path).
# Run from the repo root: sh tests/wasm/rain_cover_load.sh 114310
set -e
JOB=$1; N=${2:-10}; DEST=${3:-build/rain-cover-load}
[ -n "$JOB" ] || { echo "usage: $0 JOB [N] [DEST]"; exit 2; }
T=""; i=1
while [ "$i" -le "$N" ]; do T="$T --test r$i=metal:13400"; i=$((i + 1)); done
OUT=$(build/venv/bin/python tools/wasm_build_job.py test --name rain-cover-load --exe "$JOB" $T \
  --test-env HULK_GFX_WINDOW=1920x1080 --test-env HULK_SEGV_BT=1 \
  --test-env "HULK_SETTINGS=remastered=1,quality_preset=4,density=0,aspect=43,hud_frame=1,draw_distance=400,fog=1,move_prompts=1,grade=2,aberration=1" \
  --test-timeout 1500 | tail -1)
echo "job $OUT"
build/venv/bin/python tools/wasm_build_job.py wait "$OUT" | grep "^TEST" | tee "$DEST.txt"
build/venv/bin/python tools/wasm_build_job.py fetch "$OUT" --dest "$DEST" >/dev/null
BAD=$(cat "$DEST"/tests/*/cand/stdout.txt | grep -c "names a destroyed buffer\|trap:" || true)
FAILED=$(grep -c "FAILED" "$DEST.txt" || true)
[ "$FAILED" -eq 0 ] && [ "$BAD" -eq 0 ] || { echo "FAIL: $FAILED runs failed, $BAD destroyed-buffer/trap lines"; exit 1; }
echo "ok: $N runs, no destroyed-buffer draws"

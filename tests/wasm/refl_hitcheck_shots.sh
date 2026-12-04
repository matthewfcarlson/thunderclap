#!/bin/sh
# refl_hitcheck_shots.sh JOB [DEST]: the wrefl2 regression (Metal, on the queue; docs/reflections.md "Hit checks").
# The remastered app replays play3's punching and wall-smashing in the night city (game frames 15,600-16,200, a shot
# every 40) three times on one host: Reflections Off, On, and On with HULK_SSR_HITCHECK=0 (the trace as it was). The
# user's report was a faint ghost copy of the Hulk in the buildings above him and long streaks: the trace took hits on
# the camera-facing side of the Hulk, a thug or a ring from rays a facade turned back to the camera, and on depth jumps
# behind thin silhouettes. The reflection's contribution (|On - Off|) over the upper 55% of the picture (the buildings
# and sky; the street is below) must not grow in any shot with the checks and must be at least 3% lower over the run
# (play3 here: 6.2%; individual shots up to 19%). JOB: a wasm_build_job app job. Run from the repo root.
set -e
JOB=$1; DEST=${2:-build/refl-hitcheck}
[ -n "$JOB" ] || { echo "usage: $0 JOB [DEST]"; exit 2; }
S=$(seq -s, 15600 40 16200 | sed 's/,$//')
ST="remastered=1,windows=1,hdr=1,ao=1,shadows=2,msaa=4,lighting=1,night_lights=1,atmosphere=1,dyn_lights=1,char_light=1,contact=1,decals=1"
PY=build/venv/bin/python
run() {  # NAME SETTINGS [env...]
  n=$1; s=$2; shift 2
  id=$($PY tools/wasm_build_job.py test --name refl-hitcheck --exe "$JOB" --test "$n=metal:16300:$S" \
       --test-env HULK_SETTINGS="$s" --test-env HULK_GFX_WINDOW=1280x960 "$@" | tail -1)
  $PY tools/wasm_build_job.py wait "$id" | grep "^TEST"
  $PY tools/wasm_build_job.py fetch "$id" --dest "$DEST/$n" > /dev/null
}
run off "$ST,reflections=0"
run on "$ST,reflections=1"
run old "$ST,reflections=1" --test-env HULK_SSR_HITCHECK=0
$PY - "$DEST" <<'P'
import sys, glob
import numpy as np
from PIL import Image
d = sys.argv[1]
def shots(n):
    return {int(f.split('-')[-1][:-4]): f for f in glob.glob('%s/%s/tests/*/cand/shots/game-*.png' % (d, n))}
off, on, old = shots('off'), shots('on'), shots('old')
ks = sorted(set(off) & set(on) & set(old))
assert len(ks) >= 12, "only %d shots" % len(ks)
def img(f): return np.asarray(Image.open(f).convert('RGB')).astype(float)
tot_on = tot_old = 0.0
worse = []
for k in ks:
    a = img(off[k]); h = int(a.shape[0] * 0.55)
    e_on = np.abs(img(on[k]) - a)[:h].mean(); e_old = np.abs(img(old[k]) - a)[:h].mean()
    tot_on += e_on; tot_old += e_old
    if e_on > e_old * 1.01 + 1e-3: worse.append(k)
    print("%d  upper reflection energy: checks off %.3f  on %.3f" % (k, e_old, e_on))
gain = 1 - tot_on / tot_old
print("total %.3f -> %.3f (%.1f%% lower)" % (tot_old, tot_on, 100 * gain))
if worse or gain < 0.03:
    print("FAIL: shots with more reflection energy with the checks: %s; gain %.1f%%" % (worse, 100 * gain)); sys.exit(1)
print("ok")
P

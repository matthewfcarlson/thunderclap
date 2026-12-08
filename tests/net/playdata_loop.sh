#!/bin/sh
# Play data end to end without the game (wplay1; docs/multiplayer.md 18.4): run/app/playdata.cpp packs made-up records
# (tests/net/playdata_test.cpp), queues them, uploads them to a local lobby (net/worker/test/local_server.mjs, its R2
# bucket in memory); tools/play_data.py lists, fetches (the maintainer's read key), decodes and ingests them; the decoded
# records must equal the ones fed, a player (app key only) must not list or read, and Off must empty the queue.
#   tests/net/playdata_loop.sh OUT_DIR [RECORDS=12000]
# Needs clang++, node, libzstd and build/venv (numpy).
set -eu
OUT=${1:?OUT_DIR}
N=${2:-12000}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
APP=$ROOT/src/platform/wasm/run/app
PY=${PY:-$ROOT/build/venv/bin/python}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)
CXX=${CXX:-clang++}
CC=${CC:-clang}
if [ ! -x "$OUT/playdata_test" ] || [ -n "${REBUILD:-}" ]; then
  for f in core mux thread server; do $CC -std=c11 -O2 -w -c "$APP/netplay_juice_$f.c" -o "$OUT/juice_$f.o"; done
  ZF=$($PY -c "import sys; sys.path.insert(0, sys.argv[1]); import disc_pack; print(' '.join(disc_pack.zstd_flags()))" "$ROOT/tools" | tail -1)
  $CC -O2 -w $ZF -c "$ROOT/src/platform/wasm/run/zstd_dec.c" -o "$OUT/zstd.o"
  $CXX -std=c++20 -O1 -g -fno-exceptions -fno-rtti -Wall -Wno-unused-parameter -I"$ROOT/tests/net/stub" \
    "$APP/netplay.cpp" "$APP/netplay_util.cpp" "$APP/playdata.cpp" "$ROOT/tests/net/playdata_test.cpp" "$OUT"/juice_*.o \
    "$OUT/zstd.o" -lpthread -ldl -o "$OUT/playdata_test" 2>&1 | grep -v 'unused' || true
fi
CFG=$OUT/netplay.json
$PY - "$CFG" <<'PYEOF'
import json, secrets, sys
json.dump({"app_key": secrets.token_hex(32), "report_read_key": secrets.token_hex(24)}, open(sys.argv[1], "w"))
PYEOF
KEY=$($PY -c "import json,sys; print(json.load(open(sys.argv[1]))['app_key'])" "$CFG")
PORT=$((20000 + $$ % 20000))
node "$ROOT/net/worker/test/local_server.mjs" --port $PORT --config "$CFG" --log > "$OUT/server.log" 2>&1 &
SRV=$!
trap 'kill $SRV 2>/dev/null || true' EXIT INT TERM
for i in 1 2 3 4 5 6 7 8 9 10; do grep -q listening "$OUT/server.log" && break; sleep 0.3; done
export HULK_NET_WORKER=http://127.0.0.1:$PORT HULK_NET_KEY=$KEY HULK_PLAYDATA_DIR=$OUT/pd HULK_PLAYDATA_LOG=1 HULK_NETPLAY_CONFIG=$CFG
rm -rf "$OUT/pd" "$OUT/got"
R=0
# 1. record: the uploader may already send while recording; the quit queues the rest
"$OUT/playdata_test" record "$N" "$OUT/fed.csv" > "$OUT/record.out" 2> "$OUT/record.err"
cat "$OUT/record.out"; grep "play data" "$OUT/record.err" | head -8
# 2. a later launch sends what is left
"$OUT/playdata_test" send 30 > "$OUT/send.out" 2> "$OUT/send.err" || { echo "playdata_loop: FAIL (queue not sent)"; R=1; }
cat "$OUT/send.out"
# 3. a player cannot list (app key only)
ST=$($PY - "$PORT" "$KEY" <<'PYEOF'
import sys
sys.path.insert(0, "tools")
import play_data
print(play_data.signed("GET", "http://127.0.0.1:%s/playdata" % sys.argv[1], sys.argv[2], "")[0])
PYEOF
)
if [ "$ST" = 404 ]; then echo "a player's list: 404 (ok)"; else echo "playdata_loop: FAIL (a player's list answered $ST)"; R=1; fi
# 4. the maintainer: list, fetch, decode, compare, ingest
cd "$ROOT"
$PY tools/play_data.py list
$PY tools/play_data.py fetch-all --dir "$OUT/got"
$PY tools/play_data.py decode "$OUT"/got/chunks/*.hpd
$PY - "$OUT" <<'PYEOF' || R=1
import os, sys
sys.path.insert(0, "tools")
import numpy as np, play_data
out = sys.argv[1]
fed = np.loadtxt(os.path.join(out, "fed.csv"), delimiter=",", dtype=np.int64)
parts = []
for f in sorted(os.listdir(os.path.join(out, "got", "chunks"))):
    h, rec = play_data.decode(open(os.path.join(out, "got", "chunks", f), "rb").read())
    parts.append((h["seq"], rec, h))
parts.sort(key=lambda p: p[0])
got = np.concatenate([p[1] for p in parts])
reasons = [play_data.REASONS.get(p[2]["reason"]) for p in parts]
size = sum(os.path.getsize(os.path.join(out, "got", "chunks", f)) for f in os.listdir(os.path.join(out, "got", "chunks")))
ok = got.shape == fed.shape and (got == fed).all()
print("decoded %d records in %d chunk(s) (%s): %s; %d bytes, %.1f bytes a record, %.2f MB an hour at 30 records/s" % (
    len(got), len(parts), ",".join(reasons), "identical to the records fed" if ok else "DIFFERENT", size, size / len(got),
    size / len(got) * 30 * 3600 / 1e6))
sys.exit(0 if ok else 1)
PYEOF
$PY tools/play_data.py ingest --dir "$OUT/got" || R=1
# 5. Off empties the queue and forgets the install id
"$OUT/playdata_test" record 600 "$OUT/fed2.csv" > /dev/null 2>&1
HULK_NET_WORKER=http://127.0.0.1:1 "$OUT/playdata_test" off > "$OUT/off.out" 2>&1
if grep -q "off, 0 queued" "$OUT/off.out" && [ ! -f "$OUT/pd/install.id" ]; then echo "Off: queue and install id gone (ok)"
else echo "playdata_loop: FAIL (Off kept data)"; cat "$OUT/off.out"; R=1; fi
if [ "$R" = 0 ]; then echo "playdata_loop: PASS"; else echo "playdata_loop: FAIL"; fi
exit $R

#!/bin/sh
# coop_emu.sh OUTDIR SECONDS [RENDERER]: the Android emulator as a co-op guest of a Mac host, both with the soak bot
# (docs/multiplayer.md 29.1). Needs: the emulator booted (build/android/env.sh; `emulator -avd NAME -no-window -no-audio
# -no-snapshot -gpu swiftshader_indirect`), the APK and the game pack installed (tools/wasm_android.py install --apk A --game P),
# a Hulk.app (HULK_APP_BIN, default build/lead/Hulk.app/Contents/MacOS/hulk-app), the disc folder (HULK_DATA_DIR, default
# isos/extracted). RENDERER (default null) is used by both peers: a headless game and one with a renderer refuse each
# other (a Mac host with a renderer: leave RENDERER null for the host via HOSTR=auto and give the guest vulkan or gles). Nothing outside OUTDIR (scratch app/save dirs) is touched. Prints the verdict; exit 1 on DESYNC / tag mismatch.
set -e
. build/android/env.sh
OUT=$1; SECS=${2:-600}; R=${3:-null}; HOSTR=${HOSTR:-$R}; P=org.thunderclap.hulkud; F=/data/user/0/$P/files
BIN=${HULK_APP_BIN:-$PWD/build/lead/Hulk.app/Contents/MacOS/hulk-app}; DATA=${HULK_DATA_DIR:-$PWD/isos/extracted}
[ "$HOSTR" = auto ] || export HULK_GFX_RENDERER=$HOSTR
mkdir -p $OUT/h/app $OUT/h/save; OUT=$(cd $OUT && pwd); rm -f $OUT/code.txt
adb shell am force-stop $P
HULK_BOT=1 HULK_BOT_LOG=1 HULK_COOP_TAGS=1 HULK_DATA_DIR=$DATA HULK_APP_DIR=$OUT/h/app \
  HULK_SAVE_DIR=$OUT/h/save HULK_COOP_HOST=1 HULK_COOP_CODE_FILE=$OUT/code.txt HULK_MOVIES=0 \
  $BIN $DATA/default.xbe > $OUT/host.log 2>&1 &
HPID=$!; echo $HPID > $OUT/host.pid
trap 'kill $HPID 2>/dev/null; adb shell am force-stop $P' EXIT
for i in $(seq 90); do [ -s $OUT/code.txt ] && break; sleep 2; done
C=$(cat $OUT/code.txt); echo "room $C"
adb logcat -c
adb shell run-as $P sh -c "'rm -f files/log.txt; rm -rf files/run; mkdir -p files/run/save files/run/tdata files/run/udata'"
adb shell am start -n $P/.SetupActivity --es HULK_BOT 1 --es HULK_BOT_LOG 1 --es HULK_COOP_TAGS 1 --es HULK_COOP_JOIN $C \
  --es HULK_MOVIES 0 --es HULK_SAVE_DIR $F/run/save --es HULK_TDATA_DIR $F/run/tdata --es HULK_UDATA_DIR $F/run/udata \
  --es HULK_GFX_RENDERER $R --es SDL_AUDIO_DRIVER dummy --es HULK_AUDIO_NOMIX 1 $EXTRA > /dev/null
sleep $SECS
adb logcat -d -s hulk > $OUT/guest.log
ALIVE=$(adb shell pidof $P | tr -d '\r'); echo "guest pid ${ALIVE:-gone}; host $(kill -0 $HPID 2>/dev/null && echo alive || echo gone)"
# per-tag lines: 'co-op: frame N tags ...' (host log and logcat; logcat's prefix is dropped)
sed -n 's/.*co-op: frame \([0-9]*\) tags \(.*\)/\1 \2/p' $OUT/host.log | sort -u > $OUT/host.tags
sed -n 's/.*co-op: frame \([0-9]*\) tags \(.*\)/\1 \2/p' $OUT/guest.log | sort -u > $OUT/guest.tags
join $OUT/host.tags $OUT/guest.tags > $OUT/both.tags
NB=$(wc -l < $OUT/both.tags)
NDIFF=$(awk '{n=(NF-1)/2; for(i=2;i<=n+1;i++) if($i!=$(i+n)){d++; break}} END{print d+0}' $OUT/both.tags)
echo "frames with tags in both: $NB, differing: $NDIFF"
echo "DESYNC lines: host $(grep -c DESYNC $OUT/host.log || true), guest $(grep -c DESYNC $OUT/guest.log || true)"
echo "stall lines: host $(grep -c -E 'sent no set|no pad for|stopped responding' $OUT/host.log || true), guest $(grep -c -E 'sent no set|no pad for|stopped responding' $OUT/guest.log || true)"
grep "rollback stats" $OUT/host.log | tail -1 | cut -c1-260
grep "rollback stats" $OUT/guest.log | tail -1 | cut -c1-300
grep -E "frame [0-9]+ \(" $OUT/host.log | tail -1; grep -E "frame [0-9]+ \(" $OUT/guest.log | tail -1 | cut -c1-200
[ "$NDIFF" = 0 ] && [ "$NB" -gt 0 ] && ! grep -q DESYNC $OUT/host.log $OUT/guest.log

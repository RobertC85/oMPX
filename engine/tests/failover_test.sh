#!/bin/sh
# failover_test.sh: live failover and failback against a local Icecast server
# Checks:   no pass/fail: prints the events and a per-second P/B timeline to compare with the schedule below
# Needs:    built obj/ompxd, python3, ffmpeg, a running icecast2; real-time speed for a clean timeline
# Runs on:  both (PowerEdge for timing)    Goes on air: no
# Usage:    ICE_PASS=<icecast source password> sh tests/failover_test.sh   (env: ICE=host:port, CODEC=flac|libopus, OUT=dir)
#
# Phase 2.
#   primary = Ogg FLAC stream (1 kHz tone) from ffmpeg via local Icecast; backup = tone (400 / 600 Hz)
#   The encoder is bypassed (mpx/encoder=false) so the output WAV holds the selected program audio and can
#   be analysed second by second; the VM is too slow to run the full encoder in real time.
# Timeline (s):  0 start      ~3 primary up -> failback at start-up (no delay)
#               25 source killed            -> failover once the buffer drains (~buffer_ms)
#               40 source back              -> reconnect, buffer, healthy for failback_delay_s -> failback
#               75 source sends silence     -> failover after silence_timeout_s
#               95 tone again               -> failback after failback_delay_s
#              130 stop
# The Icecast mount must accept source auth (the VM's test password is in vm/ssh/vm-credentials.txt).
set -u
HERE=$(cd "$(dirname "$0")" && pwd); B=$HERE/../obj/ompxd
OUT=${OUT:-$HOME/ompx/run/failover}; mkdir -p "$OUT"; rm -f "$OUT"/*
ICE=${ICE:-127.0.0.1:8000}; MOUNT=/oMPX-test.ogg; : "${ICE_PASS:?set ICE_PASS to the Icecast source password}"
FAILBACK=10; SILENCE=5

cat > "$OUT/test.conf" <<EOF
[engine]
rt_priority=0
lock_memory=false
status_file=$OUT/status.json
log_file=$OUT/ompxd.log
[primary]
type=stream
url=http://$ICE$MOUNT
buffer_ms=2000
timeout_s=4
reconnect_max_s=4
[backup]
type=tone
tone_left_hz=400
tone_right_hz=600
tone_dbfs=-12
[failover]
failback_delay_s=$FAILBACK
crossfade_ms=200
silence_dbfs=-50
silence_timeout_s=$SILENCE
event_log=$OUT/events.log
[output]
type=wav
path=$OUT/out.wav
[mpx]
encoder=false
EOF

CODEC=${CODEC:-flac}   # flac = like the station's stream; CODEC=libopus is lighter (use in the emulated VM)
# Pre-encode 30 s of each test signal once, then stream the file without re-encoding (-c copy): a live
# encoder can't keep real time in the emulated VM.
BR=""; [ "$CODEC" = libopus ] && BR="-b:a 128k"
for k in tone silence; do
  [ -s "$OUT/../src-$CODEC-$k.ogg" ] && continue
  if [ $k = tone ]; then IN="sine=frequency=1000:sample_rate=48000:duration=30"; else IN="anullsrc=r=48000:cl=stereo:d=30"; fi
  ffmpeg -nostdin -loglevel error -f lavfi -i "$IN" -ac 2 -c:a $CODEC $BR -metadata title="oMPX test $k" "$OUT/../src-$CODEC-$k.ogg"
done
src() {  # $1 = tone|silence
  ffmpeg -nostdin -loglevel error -re -stream_loop -1 -i "$OUT/../src-$CODEC-$1.ogg" -c copy -f ogg -content_type application/ogg \
         "icecast://source:$ICE_PASS@$ICE$MOUNT" &
  SRC=$!
}
t0=$(date +%s); at() { while [ $(( $(date +%s) - t0 )) -lt "$1" ]; do sleep 0.5; done; echo "--- t=$1 s: $2"; }

src tone
"$B" -c "$OUT/test.conf" -f > "$OUT/stderr.log" 2>&1 & ENG=$!
at 25 "kill source";            kill $SRC; wait $SRC 2>/dev/null
at 40 "source back (tone)";     src tone
at 75 "source sends silence";   kill $SRC; wait $SRC 2>/dev/null; src silence
at 95 "tone again";             kill $SRC; wait $SRC 2>/dev/null; src tone
at 130 "stop";                  kill $ENG; wait $ENG; kill $SRC 2>/dev/null; wait 2>/dev/null

echo "=== events"; cat "$OUT/events.log"
echo "=== engine warnings/errors"; grep -E "WARN|ERROR" "$OUT/ompxd.log" | grep -v "took longer" | cut -c12-
python3 "$HERE/which_source.py" "$OUT/out.wav"

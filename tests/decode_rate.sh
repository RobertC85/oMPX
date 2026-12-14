#!/bin/sh
# decode_rate.sh: how fast the stream input produces audio compared with real time
# Checks:   no pass/fail: prints decoded and consumed audio per wall second, underruns, late blocks
# Needs:    built obj/ompxd, python3, ffmpeg with libopus, a running icecast2 on 127.0.0.1:8000
# Runs on:  both                           Goes on air: no
# Usage:    ICE_PASS=<icecast source password> sh tests/decode_rate.sh [seconds]   (env: OMPX_NO_DRIFT=1)
#
# The source is a local Icecast Opus stream. OMPX_NO_DRIFT=1 disables drift compensation.
set -u
S=${1:-30}; HERE=$(cd "$(dirname "$0")" && pwd); O=$HOME/ompx/run/rate; mkdir -p "$O"
ffmpeg -nostdin -loglevel quiet -re -f lavfi -i sine=frequency=1000:sample_rate=48000 -ac 2 -c:a libopus -b:a 128k \
  -f ogg -content_type application/ogg "icecast://source:$ICE_PASS@127.0.0.1:8000/rate.ogg" & SRC=$!
sleep 3
printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s/st.json\nlog_file=%s/log\n[primary]\ntype=stream\nurl=http://127.0.0.1:8000/rate.ogg\n[backup]\ntype=silence\n[failover]\nevent_log=\n[output]\ntype=null\n[mpx]\nencoder=false\n' "$O" "$O" > "$O/c.conf"
"$HERE/../obj/ompxd" -c "$O/c.conf" & E=$!
sleep 5; a=$(cat "$O/st.json"); sleep "$S"; b=$(cat "$O/st.json")
kill $E; wait $E; kill $SRC; wait $SRC 2>/dev/null
python3 - "$a" "$b" <<'EOF'
import json, sys
a, b = json.loads(sys.argv[1]), json.loads(sys.argv[2])
dt = b['uptime_s'] - a['uptime_s']; dd = b['primary']['decoded_s'] - a['primary']['decoded_s']
db = (b['blocks'] - a['blocks']) * 0.06   # seconds per engine block (Mpx::BLOCK_MS = 60); own copy, see wait_lib.sh BLOCK_S
print('over %.0f s wall: decoded %.1f s (%.2fx), consumed %.1f s (%.2fx), underruns %d, late blocks %d' %
      (dt, dd, dd / dt, db, db / dt, b['primary']['underruns'] - a['primary']['underruns'], b['late_blocks'] - a['late_blocks']))
EOF

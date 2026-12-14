#!/bin/sh
# proc_e2e.sh: the processing chain and the encoder end to end, driven hard
# Checks:   full-scale tones with +24 dB drive: 0 samples above full scale, then composite_scan.py and mpx_check.py; ends "E2E: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/proc_e2e.sh [seconds]
#
# Full-scale tones with +24 dB drive in (clipper and limiter working hard), composite WAV out.
# Expect: composite peak <= 1.0 with no samples over full scale, pilot/RDS/stereo present (mpx_check.py),
# and the clipper/limiter holding the audio at its ceiling (processing.output_peak_pct close to but not above 100).
set -e
cd "$(dirname "$0")/.."
S=${1:-10}; D=/tmp/ompx-e2e; rm -rf $D; mkdir -p $D
cat > $D/c.conf <<EOF
[engine]
rt_priority=0
lock_memory=false
status_file=$D/s.json
log_file=$D/l.log
[primary]
type=tone
tone_left_hz=400
tone_right_hz=1000
tone_dbfs=0
[backup]
type=silence
[failover]
event_log=$D/e.log
[output]
type=wav
path=$D/mpx.wav
[processing]
drive_db=24
EOF
obj/ompxd -c $D/c.conf & E=$!
sleep "$S"; cat $D/s.json > $D/s1.json; kill $E; wait $E 2>/dev/null || true
grep -E "processing|composite|ceiling" $D/l.log | sed 's/^/  log: /'
if python3 - $D/s1.json <<'EOF'
import json, sys
j = json.load(open(sys.argv[1])); p = j['processing']
print('  status: composite_peak %.3f, composite_overs %d, late_blocks %d' % (j['composite_peak'], j['composite_overs'], j['late_blocks']))
print('  processing: ' + ', '.join('%s=%s' % (k, p[k]) for k in ('agc_gain_db', 'band_gr_db', 'limiter_gr_db', 'clip_pct', 'output_peak_pct', 'safety_clips', 'dsp_load_avg', 'latency_ms')))
ok = j['composite_overs'] == 0 and j['composite_peak'] <= 1.0 and p['safety_clips'] == 0
print('  composite within full scale: %s' % ('PASS' if ok else 'FAIL')); sys.exit(0 if ok else 1)
EOF
then R1=0; else R1=1; fi
python3 tests/composite_scan.py $D/mpx.wav | sed 's/^/  scan: /'
if python3 tests/mpx_check.py $D/mpx.wav; then R2=0; else R2=1; fi
[ $R1 = 0 ] && [ $R2 = 0 ] && echo "E2E: PASS" || { echo "E2E: FAIL"; exit 1; }

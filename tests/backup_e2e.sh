#!/bin/sh
# backup_e2e.sh: the backup as a second stream and as files (folder / NAS share)
# Checks:   config refusals, stream failover and failback, files skip/pause/resume, missing folder; ends "BACKUP E2E: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/backup_e2e.sh
#
# Phase 5b. No network or sound card needed: tests/tone_stream.py stands in for Icecast, the files are WAVs written here, and ompxd runs in
# bypass mode (encoder=false: the output WAV is the program audio itself), so a tone tells which source is on air:
#   P = primary stream (1 kHz)   S = backup stream (400 Hz L / 600 Hz R)   5 7 9 = backup files (500/700/900 Hz)
# Everything is scheduled by the engine's audio clock, so a machine slower than real time doesn't matter.
#  0. config: a backup stream equal to the primary, and files without a path, are refused
#  A. backup = stream: primary stops -> backup stream on air; the backup stream stops too (status/events say so);
#     primary returns -> failback
#  B. backup = files (bad.mp3, f1 500 Hz 3 s, f2 700 Hz 10 s, sub/f3 900 Hz 3 s; notes.txt ignored): two failovers.
#     The broken file is skipped, and the second failover continues inside f2 where the first one left off (f2 is
#     heard for 10 s in all, not more: the files are paused while off air), then f3, then the list starts again
#  C. restart: state_file names sub/f3.wav, so a new ompxd starts with f3, then goes on with the list
#  D. the folder is missing (NAS not mounted): ompxd runs on, the backup reports the error; once the folder
#     appears it is picked up by itself
# Timing: in the emulated VM sections A and B can fail on a stall (2026-12-09); run it again before blaming a change.
cd "$(dirname "$0")/.."
D=/tmp/ompx-bk; rm -rf $D; mkdir -p $D; FAIL=0; PA=8781; PB=8782
ok() { echo "  [ok] $1"; }
bad() { echo "  [FAIL] $1"; FAIL=1; }
js() { python3 -c "import json,sys; j=json.load(open('$1')); print($2)" 2>/dev/null; }
. tests/wait_lib.sh
leftovers "tone_stream.py 878[12]"; leftovers "ompxd -c /tmp/ompx-bk/"
engine_cleanup() { kill -CONT $A $B 2>/dev/null; kill $A $B 2>/dev/null; }
stream() {   # stream <port> <left> <right> <engine status json>: start a test stream, set $!
    python3 tests/tone_stream.py $1 --left $2 --right $3 --dbfs -10 --clock $4 >/dev/null 2>&1 &
}
cfg() {   # cfg <file> <backup section lines>
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n' $1 $1 > $1
    printf '[primary]\ntype=stream\nurl=http://127.0.0.1:%s/a.wav\nbuffer_ms=1000\ntimeout_s=3\nreconnect_max_s=2\n' $PA >> $1
    printf '[backup]\n%b\n' "$2" >> $1
    printf '[failover]\nfailback_delay_s=2\ncrossfade_ms=100\nevent_log=%s.events\n[output]\ntype=wav\npath=%s.wav\n' $1 $1 >> $1
    printf '[mpx]\nencoder=false\n[processing]\nenabled=false\n[rds]\nrt_source=none\n' >> $1
}
timeline() {   # timeline <wav>: one character per second of audio, then the run-collapsed sequence of sources
    python3 - "$1" <<'EOF'
import math, struct, sys
d = open(sys.argv[1], 'rb').read(); i = 12
while d[i:i+4] != b'data': i += 8 + struct.unpack('<I', d[i+4:i+8])[0]
fs = struct.unpack('<I', d[24:28])[0]; data = d[i+8:]; sec = len(data) // 8 // fs
def amp(x, f, r):
    w = 2*math.pi*f/r; c = 2*math.cos(w); s1 = s2 = 0.0
    for v in x: s0 = v + c*s1 - s2; s2 = s1; s1 = s0
    return 2*math.sqrt(max(s1*s1+s2*s2-c*s1*s2, 0))/len(x)
line = ''
for s in range(sec):   # 40 ms in the middle of each second, decimated x4 (the tones are low)
    off = (s*fs + fs//2) * 8; w = struct.unpack('<%df' % (2*7680), data[off:off+8*7680])
    L = w[0::8]; R = w[1::8]; r = fs/4
    a = {'P': amp(L, 1000, r), 'S': (amp(L, 400, r) + amp(R, 600, r)) / 2, '5': amp(L, 500, r), '7': amp(L, 700, r), '9': amp(L, 900, r)}
    k = sorted(a, key=a.get, reverse=True)
    line += '-' if a[k[0]] < 0.02 else 'x' if a[k[1]] > a[k[0]] / 3 else k[0]
seq = ''
for ch in line:
    if ch not in '-x' and (not seq or seq[-1] != ch): seq += ch
print(line); print(seq)
EOF
}
show() {   # show <name> <timeline output>
    echo "  timeline (1 char = 1 s of audio): $(echo "$2" | head -1)"
    echo "  sources in order: $(echo "$2" | tail -1)"
}

echo "0. config checks"
cfg $D/bad1 "type=stream\nurl=http://127.0.0.1:$PA/a.wav"
obj/ompxd -c $D/bad1 --check-config > $D/bad1.out 2>&1 && bad "a backup stream equal to the primary was accepted" \
    || { grep -q "same stream" $D/bad1.out && ok "backup stream = primary refused" || bad "refused for another reason: $(cat $D/bad1.out)"; }
cfg $D/bad2 "type=files"
obj/ompxd -c $D/bad2 --check-config > $D/bad2.out 2>&1 && bad "type=files without a path was accepted" \
    || { grep -q "backup/path" $D/bad2.out && ok "files without a path refused" || bad "refused for another reason: $(cat $D/bad2.out)"; }

# helpers for the scheduled parts: they wait for states, not for fixed times, because a test stream takes a few
# seconds to start on a slow machine. Each step prints the engine's audio time, so the timeline can be read along.
now() { awk "BEGIN { printf \"%.1f\", $(grep -o '"blocks":[0-9]*' $f.json | cut -d: -f2) * 0.06 }"; }   # no python: see wait_lib.sh. 0.06 = Mpx::BLOCK_MS in s (own copy, like BLOCK_S there)
say() { echo "    $(now) s: $1"; }
add() { awk "BEGIN { print $1 + $2 }"; }
give_up() { bad "$1. Engine log:"; tail -n 20 $f.log | sed 's/^/    /'; stop_pid $E ompxd; engine_cleanup; echo "BACKUP E2E: FAIL"; exit 1; }
listening() {   # listening <port>: wait until a test stream accepts connections
    i=0
    until python3 -c "import socket; socket.create_connection(('127.0.0.1', $1), 1)" 2>/dev/null; do
        i=$((i + 1)); [ $i -gt 300 ] && give_up "the test stream on port $1 did not start within 60 s"; sleep 0.2
    done
}
until_js() {   # until_js <python condition on the status j> <what>: wait up to 3 min for it
    i=0
    until [ "$(js $f.json "$1")" = True ]; do
        kill -0 $E 2>/dev/null || give_up "ompxd exited while waiting for: $2"
        i=$((i + 1)); [ $i -gt 180 ] && give_up "no '$2' within 3 min"; sleep 1
    done
    say "$2"
}
after() { engine_wait $f.json $(add $(now) $1) $E $f.log; }   # after <s>: let that much more audio play

echo "A. backup = a second stream"
f=$D/a; cfg $f "type=stream\nurl=http://127.0.0.1:$PB/b.wav\nbuffer_ms=1000\ntimeout_s=3\nreconnect_max_s=2"
stream $PA 1000 1000 $f.json; A=$!; stream $PB 400 600 $f.json; B=$!; listening $PA; listening $PB
OMPX_NO_DRIFT=1 obj/ompxd -c $f & E=$!   # the test streams follow the engine clock: no drift to correct
until_js "j['active_source'] == 'primary'" "primary on air"
after 3; kill -STOP $A; say "primary stream stopped (paused: a new one takes seconds to start here)"
until_js "j['active_source'] == 'backup'" "backup stream on air"
after 4; kill -STOP $B; say "backup stream stopped too"
until_js "j['backup']['connection'] != 'connected'" "status: backup stream down"
after 2; kill -CONT $A; say "primary stream back"
until_js "j['active_source'] == 'primary'" "failback to the primary"
kill -CONT $B; say "backup stream back"
until_js "j['backup']['connection'] == 'connected'" "backup stream reconnected by itself"
after 3; stop_pid $E ompxd; kill -CONT $A $B 2>/dev/null; kill $A $B 2>/dev/null
t=$(timeline $f.wav); show A "$t"
echo "$t" | tail -1 | grep -Eq '^S?PSP$' && ok "primary -> backup stream -> primary" || bad "expected P S P (the backup stream while the primary was down)"
grep -q '"connection":"error".*"event":"backup_stream"' $f.events && ok "event: backup stream down" || bad "no backup_stream error event"
grep -q "backup stream: connected" $f.log && ok "log names it 'backup stream'" || bad "no 'backup stream: connected' log line"

echo "B. backup = files"
M=$D/music; mkdir -p $M/sub
python3 - $M <<'EOF'
import math, struct, sys
def wav(path, hz, secs=5, fs=48000):
    a = 32767 * 10 ** (-10 / 20); n = int(fs * secs)
    pcm = b''.join(struct.pack('<hh', *(int(round(a * math.sin(2 * math.pi * hz * k / fs))),) * 2) for k in range(n))
    open(path, 'wb').write(b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 2, fs, fs * 4, 4, 16) + b'data' + struct.pack('<I', len(pcm)) + pcm)
d = sys.argv[1]
wav(d + '/f1.wav', 500, 3); wav(d + '/f2.wav', 700, 10); wav(d + '/sub/f3.wav', 900, 3)
open(d + '/bad.mp3', 'wb').write(bytes((i * 37 + 11) % 256 for i in range(20000)))   # not audio
open(d + '/notes.txt', 'w').write('not audio either\n')
EOF
f=$D/b; cfg $f "type=files\npath=$M\nstate_file=$D/position"
stream $PA 1000 1000 $f.json; A=$!; listening $PA
OMPX_NO_DRIFT=1 obj/ompxd -c $f & E=$!   # the test streams follow the engine clock: no drift to correct
until_js "j['active_source'] == 'primary'" "primary on air"
after 2; kill -STOP $A; say "primary stream stopped"
until_js "j['active_source'] == 'backup'" "backup files on air"
after 3; kill -CONT $A; say "primary stream back"
until_js "j['active_source'] == 'primary'" "failback to the primary"
until_js "j['backup']['paused']" "backup files paused (off air)"
idx=$(js $f.json "j['backup']['file_index']"); n=$(js $f.json "j['backup']['files']"); title=$(js $f.json "j['backup']['title']")
after 2; kill -STOP $A; say "primary stream stopped again"
until_js "j['active_source'] == 'backup'" "backup files on air again"
after 13; stop_pid $E ompxd; kill -CONT $A 2>/dev/null; kill $A 2>/dev/null
t=$(timeline $f.wav); show B "$t"
echo "$t" | tail -1 | grep -Eq '^5?P57P7957?$' && ok "f1, f2, back to the primary, then on inside f2, f3, and the list again" \
    || bad "expected P 5 7 P 7 9 5 (the second failover continuing in f2)"
s7=$(echo "$t" | head -1 | sed "s/9.*//" | tr -cd 7 | wc -c)   # seconds of f2 (10 s long) heard before f3: over both failovers
[ $s7 -ge 8 ] && [ $s7 -le 11 ] && ok "f2 heard for $s7 s in all: the second failover went on from where the first stopped" \
    || bad "f2 heard for $s7 s in all (10 expected; more means it started again from the top)"
[ "$title" = f2 ] && ok "while paused: file $idx of $n, title '$title' (from the file name)" || bad "while paused: file $idx of $n, title '$title' (f2 expected)"
[ "$n" = 4 ] && ok "4 audio files found (notes.txt ignored, sub/ included)" || bad "expected 4 files in the list, got $n"
grep -q "skipped $M/bad.mp3" $f.log && ok "broken file skipped" || bad "no 'skipped .../bad.mp3' in the log"
grep -q '"event":"backup_file"' $f.events && ok "backup_file events" || bad "no backup_file events"

echo "C. restart: continue with the remembered file"
echo "$M/sub/f3.wav" > $D/position
f=$D/c; cfg $f "type=files\npath=$M\nstate_file=$D/position"
obj/ompxd -c $f & E=$!   # nothing listens on the primary port: the backup plays all the time
# 11 s: 2-3 s of start-up silence + f3 3 s + f1 3 s, and f2 must be heard in the 9th second or later (8 s was a coin flip in the VM, 2026-12-09)
engine_wait $f.json 11 $E $f.log; stop_pid $E ompxd
t=$(timeline $f.wav); show C "$t"
echo "$t" | tail -1 | grep -Eq '^957$' && ok "started with sub/f3.wav, then the list from the top (f1, f2)" || bad "expected 9 5 7"
[ "$(cat $D/position)" = "$M/f2.wav" ] && ok "position file now names f2.wav" || bad "position file: $(cat $D/position)"

echo "D. folder missing at start (NAS not mounted), appears later"
f=$D/d; cfg $f "type=files\npath=$D/nas\nreconnect_max_s=4";sed -i 's/^type=stream$/type=tone/' $f   # primary: a steady tone
OMPX_NO_DRIFT=1 obj/ompxd -c $f & E=$!   # the test streams follow the engine clock: no drift to correct
engine_wait $f.json 3 $E $f.log
c1=$(js $f.json "j['backup']['connection']"); e1=$(js $f.json "j['backup']['last_error']")
[ "$c1" = error ] && ok "backup reports: $e1" || bad "missing folder not reported (connection=$c1)"
mkdir -p $D/nas; cp $M/f1.wav $D/nas/
i=0; while [ "$(js $f.json "j['backup']['connection']")" != ok ] && [ $i -lt 300 ] && kill -0 $E 2>/dev/null; do sleep 0.2; i=$((i + 1)); done
c2=$(js $f.json "j['backup']['connection']"); n2=$(js $f.json "j['backup']['files']")
kill -0 $E 2>/dev/null && ok "ompxd kept running" || bad "ompxd exited"
stop_pid $E ompxd
[ "$c2" = ok ] && [ "$n2" = 1 ] && ok "folder picked up once it appeared (1 file)" || bad "folder not picked up (connection=$c2, files=$n2)"

[ $FAIL = 0 ] && echo "BACKUP E2E: PASS" || { echo "BACKUP E2E: FAIL"; exit 1; }

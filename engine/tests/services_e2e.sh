#!/bin/sh
# services_e2e.sh: analog SCA and DSCA, each with its own sources and failover
# Checks:   config refusals, independent failovers, RDS and SCA decoded (DSCA too if dsca_rx is built); ends "SERVICES E2E: PASS"
# Needs:    built obj/ompxd, python3; optional JDSCA receiver (tests/dsca-loopback/rx)
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/services_e2e.sh   (env: DSCA_RX=/path/to/dsca_rx)
#
# Phase 5. No network or sound card needed
# (tests/tone_stream.py on 127.0.0.1 stands in for Icecast; it follows the engine's audio clock, so a machine slower
# than real time gets its streams at the rate it consumes them, like a real-time one).
#  0. config: overlapping subcarriers and an "input" source without a sound-card backup are refused
#  1. one run, composite to a WAV (audio-time schedule, so a slow machine doesn't matter):
#       DSCA primary = stream A (440/660 Hz, ICY title), backup = 440/660 Hz tones
#       SCA  primary = stream B (1 kHz),                  backup = 400 Hz tone
#       main program = tone, RDS on
#     ~7 s: stream A stops  -> DSCA fails over alone (SCA and the main program stay on their primaries)
#    ~12 s: stream B stops  -> SCA fails over alone
#    ~14 s: stream A is back -> DSCA fails back after 3 s healthy
#  2. receivers on the WAV: rds_decode.py (RDS intact), sca_check.py (SCA tone timeline and deviation), and
#     JDSCA's receiver (dsca_rx, if built: DCD must lock once and never drop through the DSCA switches, i.e. the modem
#     was never restarted; Opus packets all good; DSCA text follows the source)
cd "$(dirname "$0")/.."
D=/tmp/ompx-svc; rm -rf $D; mkdir -p $D; FAIL=0; PA=8771; PB=8772
DSCA_RX=${DSCA_RX:-../tests/dsca-loopback/rx/obj/dsca_rx}
ok() { echo "  [ok] $1"; }
bad() { echo "  [FAIL] $1"; FAIL=1; }
js() { python3 -c "import json,sys; j=json.load(open('$1')); print($2)" 2>/dev/null; }
now() { js $D/c.json "round(j['blocks'] * 0.06, 2)"; }   # audio time produced so far (60 ms blocks: Mpx::BLOCK_MS; own copy of the 0.06, like BLOCK_S in wait_lib.sh)
. tests/wait_lib.sh
engine_cleanup() { kill $A $B 2>/dev/null; }
audio_at() { engine_wait $D/c.json "$1" $E $D/c.log; }   # until the engine has produced <seconds> of audio
wait_src() {   # wait_src <sca|dsca> <primary|backup>: wait (up to 3 min) until that source is on air; prints the audio time
    i=0
    while [ "$(js $D/c.json "j['$1']['active_source']")" != "$2" ]; do
        kill -0 $E 2>/dev/null || { echo "timeout (ompxd exited)"; return; }
        i=$((i + 1)); [ $i -gt 900 ] && { echo "timeout"; return; }; sleep 0.2
    done
    now
}
need() {   # need <value> <what>: stop the test if a wait_src timed out (nothing after it would make sense)
    case "$1" in timeout*) bad "$2 did not happen within 3 min ($1). Engine log:"; tail -n 25 $D/c.log | sed 's/^/    /'
        stop_pid $E ompxd; kill $A $B 2>/dev/null; echo "SERVICES E2E: FAIL"; exit 1 ;; esac
}
add() { awk "BEGIN { print $1 + $2 }"; }
base() {   # base <file>: everything except the services
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n[primary]\ntype=tone\n[backup]\ntype=silence\n' "$1" "$1" > $1
    printf '[failover]\nevent_log=%s.events\n[output]\ntype=wav\npath=%s.wav\n[processing]\nenabled=false\n[rds]\npi=0x5717\nps=TEST PS\nrt=Main RDS text\n' "$1" "$1" >> $1
}

echo "0. config checks"
base $D/bad1; printf '[sca]\nenabled=true\ncarrier_hz=76000\n[dsca]\nenabled=true\n' >> $D/bad1
if obj/ompxd -c $D/bad1 --check-config > $D/bad1.out 2>&1; then bad "SCA at 76 kHz over DSCA at 80 kHz was accepted"
else grep -q "overlap" $D/bad1.out && ok "overlap refused: $(grep overlap $D/bad1.out | head -1 | sed 's/^ompxd: config error: //')" || bad "refused, but not for the overlap: $(cat $D/bad1.out)"; fi
base $D/bad2; printf '[sca]\nenabled=true\n[sca_backup]\ntype=input\n' >> $D/bad2
if obj/ompxd -c $D/bad2 --check-config > $D/bad2.out 2>&1; then bad "type=input without a sound-card [backup] was accepted"
else ok "input without a sound-card backup refused"; fi
base $D/good; printf '[sca]\nenabled=true\n[dsca]\nenabled=true\n' >> $D/good
obj/ompxd -c $D/good --check-config >/dev/null 2>&1 && ok "defaults (RDS, SCA 67 kHz, DSCA 80 kHz) fit together" || bad "the default SCA + DSCA plan was refused: $(obj/ompxd -c $D/good --check-config 2>&1)"

echo "1. SCA + DSCA run with independent failovers"
leftovers 'tone_stream.py 877[12]'; leftovers 'ompxd -c /tmp/ompx-svc/'
python3 tests/tone_stream.py $PA --clock $D/c.json --left 440 --right 660 --dbfs -10 --title "DSCA Stream Title" & A=$!
python3 tests/tone_stream.py $PB --clock $D/c.json --left 1000 --right 1000 --dbfs -10 & B=$!
sleep 1
base $D/c
for s in sca dsca; do printf '[%s]\nenabled=true\nfailback_delay_s=3\n' $s >> $D/c; done
printf 'rt=DSCA fallback text\n' >> $D/c
printf '[dsca_primary]\ntype=stream\nurl=http://127.0.0.1:%s/a.wav\nbuffer_ms=1000\ntimeout_s=20\nreconnect_max_s=2\n[dsca_backup]\ntype=tone\n' $PA >> $D/c
printf '[sca_primary]\ntype=stream\nurl=http://127.0.0.1:%s/b.wav\nbuffer_ms=1000\ntimeout_s=20\nreconnect_max_s=2\n[sca_backup]\ntype=tone\n' $PB >> $D/c
# The test streams follow the engine's clock, so there is no drift to correct. Without OMPX_NO_DRIFT the stream
# input's correction (up to 0.2 % pitch) still nudges the buffer toward its target and smears the tone measurement.
OMPX_NO_DRIFT=1 obj/ompxd -c $D/c & E=$!
i=0; while [ ! -s $D/c.json ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i+1)); done; engine_wait $D/c.json 0 $E $D/c.log
# The schedule follows the actual switches (a stream's buffer takes a while to run out, longer on a slow machine).
T0=$(wait_src sca primary); need "$T0" "SCA on its primary stream"; need "$(wait_src dsca primary)" "DSCA on its primary stream"; echo "  both services on their primary streams at $T0 s"
audio_at $(add $T0 4); stop_pid $A "test stream A"; echo "  stream A (DSCA primary) stopped at $(now) s"
T1=$(wait_src dsca backup); need "$T1" "the DSCA failover"; S1=$(js $D/c.json "j['sca']['active_source']"); M1=$(js $D/c.json "j['active_source']")
echo "  DSCA on backup at $T1 s; SCA then on $S1, main program on $M1"
[ "$S1" = primary ] && [ "$M1" = primary ] && ok "the DSCA failover left SCA and the main program alone" || bad "DSCA failover: SCA $S1, main $M1"
audio_at $(add $T1 1); stop_pid $B "test stream B"; echo "  stream B (SCA primary) stopped at $(now) s"
T2=$(wait_src sca backup); need "$T2" "the SCA failover"; echo "  SCA on backup at $T2 s"
python3 tests/tone_stream.py $PA --clock $D/c.json --left 440 --right 660 --dbfs -10 --title "DSCA Stream Title" & A=$!
echo "  stream A back at $(now) s"
T3=$(wait_src dsca primary); need "$T3" "the DSCA failback"; S3=$(js $D/c.json "j['sca']['active_source']"); echo "  DSCA back on primary at $T3 s (SCA on $S3)"
[ "$S3" = backup ] && ok "the DSCA failback left SCA on its backup" || bad "SCA on $S3 after the DSCA failback"
audio_at $(add $T3 3); TE=$(now); cp $D/c.json $D/end.json; stop_pid $E ompxd; stop_pid $A "test stream A"

grep -E " (sca|dsca)[ :]|failover|failback|ERROR" $D/c.log | sed 's/^/  log: /'
ev() { grep "\"event\":\"$1\"" $D/c.events | wc -l; }
[ "$(ev failover)" = 0 ] && ok "main program: no failover" || bad "main program failed over $(ev failover) time(s)"
[ "$(ev dsca_failover)" = 1 ] && ok "DSCA: 1 failover" || bad "DSCA: $(ev dsca_failover) failovers, expected 1"
[ "$(ev sca_failover)" = 1 ] && ok "SCA: 1 failover" || bad "SCA: $(ev sca_failover) failovers, expected 1"
[ "$(ev dsca_failback)" = 2 ] && ok "DSCA: failback at start-up and after stream A returned" || bad "DSCA: $(ev dsca_failback) failbacks, expected 2"
order=$(grep -oE '"event":"(dsca_failover|sca_failover)"' $D/c.events | tr '\n' ' ')
[ "$order" = '"event":"dsca_failover" "event":"sca_failover" ' ] && ok "DSCA failed over before SCA, each on its own" || bad "failover order: $order"
[ "$(js $D/end.json "j['sca']['active_source']")" = backup ] && ok "SCA ends on backup" || bad "SCA ends on $(js $D/end.json "j['sca']['active_source']")"
[ "$(js $D/end.json "j['dsca']['active_source']")" = primary ] && ok "DSCA ends on primary" || bad "DSCA ends on $(js $D/end.json "j['dsca']['active_source']")"
[ "$(js $D/end.json "j['dsca']['rt_origin']")" = primary ] && ok "DSCA text from the primary stream: '$(js $D/end.json "j['dsca']['rt']")'" || bad "DSCA text origin $(js $D/end.json "j['dsca']['rt_origin']")"
[ "$(js $D/end.json "j['active_source']")" = primary ] && ok "main program on primary throughout" || bad "main program on $(js $D/end.json "j['active_source']")"
[ "$(js $D/end.json "j['composite_overs']")" = 0 ] && ok "composite: 0 samples above full scale (peak $(js $D/end.json "j['composite_peak']"))" || bad "composite overs $(js $D/end.json "j['composite_overs']")"
grep -E '"event":"(dsca_rt|sca_failover|dsca_failover|dsca_failback|sca_failback)"' $D/c.events | sed 's/^/  event: /'
echo "  late blocks: $(js $D/end.json "j['late_blocks']"), dsp load avg $(js $D/end.json "j['dsp_load_avg']")"

echo "2. receivers"
echo "  RDS (pure Python, about a minute)..."
python3 tests/rds_decode.py $D/c.wav --expect-pi 0x5717 --expect-ps "TEST PS" --expect-rt "Main RDS text" > $D/rds.txt 2>&1 || FAIL=1
sed 's/^/  /' $D/rds.txt
echo "  SCA (pure Python, about a minute)..."
# stream B (1 kHz) from T0 until the SCA failover at T2, then the 400 Hz backup; 1 s margins for the crossfade and
# the status file's 1 s update
python3 tests/sca_check.py $D/c.wav --carrier 67000 --deviation 3000 --tones 400,1000 \
    --expect "$(add $T0 1)-$(add $T2 -1.5):1000" --expect "$(add $T2 1)-$TE:400" > $D/sca.txt 2>&1 || FAIL=1
sed 's/^/  /' $D/sca.txt
if [ -x "$DSCA_RX" ]; then
    echo "  DSCA with JDSCA's receiver (slow in a VM)..."
    "$DSCA_RX" $D/c.wav 16000 80000 > $D/dsca.txt 2>&1; R=$?
    sed 's/^/  /' $D/dsca.txt
    [ $R = 0 ] && ok "JDSCA receiver: PASS (lock, audio delivered, 440/660 Hz tones)" || bad "dsca_rx: FAIL"
    grep -q "DCD on 1 / off 0" $D/dsca.txt && ok "DCD locked once and never dropped: the modem ran through both DSCA switches" || bad "DCD dropped (see the DCD timeline)"
    grep -qE "Opus packets *: [0-9]+ ok, 0 bad" $D/dsca.txt && ok "all Opus packets good" || bad "bad Opus packets"
    grep -q 'RDS text.*DSCA Stream Title' $D/dsca.txt && grep -q 'RDS text.*DSCA fallback text' $D/dsca.txt && ok "DSCA text: stream title, fallback while on backup" || bad "DSCA text did not follow the source"
else echo "  DSCA receiver not built here ($DSCA_RX): skipped; JDSCA interoperability is checked in the dev VM"; fi
rm -f $D/c.wav

[ $FAIL = 0 ] && echo "SERVICES E2E: PASS" || { echo "SERVICES E2E: FAIL"; exit 1; }

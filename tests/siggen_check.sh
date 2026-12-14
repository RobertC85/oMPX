#!/bin/sh
# siggen_check.sh: the --siggen test signals, written to a WAV
# Checks:   levels, stereo sign, peaks, 5 refused commands, clean stop; ends "siggen check: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/siggen_check.sh
#
# ompxd --siggen into a WAV, checked by tests/siggen_check.py.
cd "$(dirname "$0")/.." || exit 1
T=/tmp/sgcheck; rm -f $T.conf $T.fifo $T.out $T.log $T.wav $T.times
printf '[engine]\nlog_file=%s.log\n[primary]\ntype=tone\n[output]\ntype=wav\npath=%s.wav\ngain_db=-6\n' $T $T > $T.conf
mkfifo $T.fifo || exit 1
obj/ompxd -c $T.conf --siggen < $T.fifo > $T.out 2>&1 & P=$!
exec 3> $T.fifo
i=0; while ! grep -q '^ready' $T.out && [ $i -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
t0=$(date +%s.%N); FAIL=0
grep -q '^ready' $T.out || { echo "[FAIL] not ready"; cat $T.out; exit 1; }
sleep 3
for c in "pilot" "mono 91" "left 91" "right 91" "tone 57000 50" "mono 91" "gain -20" "off" "pilotlevel 10" "left 90" "pilot"; do
    echo "$c" >&3; echo "$(awk "BEGIN { print $(date +%s.%N) - $t0 }") $c" >> $T.times; sleep 3
done
echo "bogus" >&3; echo "mono 150" >&3; echo "gain 3" >&3; echo "pilotlevel 20" >&3; echo "mono 95" >&3; echo "status" >&3; sleep 0.5
echo quit >&3; exec 3>&-
i=0; while kill -0 $P 2>/dev/null && [ $i -lt 50 ]; do sleep 0.2; i=$((i + 1)); done
kill -0 $P 2>/dev/null && { echo "[FAIL] siggen did not stop on quit"; kill -9 $P; FAIL=1; }
echo "generator's answers:"; sed 's/^/  /' $T.out
[ "$(grep -c '^error' $T.out)" = 5 ] || { echo "[FAIL] expected 5 refused commands (bogus, mono 150, gain 3, pilotlevel 20, mono 95 with a 10 % pilot)"; FAIL=1; }
grep -q '^stopped: output xruns 0' $T.out || { echo "[FAIL] no clean stop"; FAIL=1; }
python3 tests/siggen_check.py $T.wav $T.times || FAIL=1
[ $FAIL = 0 ] && echo "siggen check: PASS" || echo "siggen check: FAIL"
exit $FAIL

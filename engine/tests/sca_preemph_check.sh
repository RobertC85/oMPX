#!/bin/sh
# sca_preemph_check.sh: the SCA modulator's 75 us pre-emphasis gain
# Checks:   3 kHz raised by 4.5 dB, 400 Hz by 0.15 dB (+/-0.3 dB); ends "SCA PRE-EMPHASIS: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/sca_preemph_check.sh   (env: SECS=3)
#
# A 400 Hz and a 3 kHz tone (-10 dBFS) through the SCA modulator with preemphasis=none and
# =75us, demodulated by tests/sca_check.py. 75 us (with the modulator's 12 kHz upper pole) should raise 3 kHz by
# 4.5 dB and leave 400 Hz within 0.1 dB.
cd "$(dirname "$0")/.."
D=/tmp/ompx-sca-pe; rm -rf $D; mkdir -p $D; SECS=${SECS:-3}; FAIL=0
. tests/wait_lib.sh
leftovers "ompxd -c /tmp/ompx-sca-pe/"
run() {   # run <name> <tone Hz> <preemphasis>: print the median tone deviation
    f=$D/$1
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n[primary]\ntype=silence\n[backup]\ntype=silence\n' $f $f > $f
    printf '[failover]\nevent_log=\n[output]\ntype=wav\npath=%s.wav\n[processing]\nenabled=false\n[mpx]\nrds=false\n' $f >> $f
    printf '[sca]\nenabled=true\npreemphasis=%s\n[sca_primary]\ntype=tone\ntone_left_hz=%s\ntone_right_hz=%s\ntone_dbfs=-10\n' $3 $2 $2 >> $f
    obj/ompxd -c $f & E=$!
    engine_wait $f.json $SECS $E $f.log; stop_pid $E ompxd
    python3 tests/sca_check.py $f.wav --tones $2 > $f.txt 2>&1
    awk -v t="$2" '$2 == t && $1 > 0.9 { gsub(/ Hz/, ""); print $5 }' $f.txt | sort -n | awk '{ a[NR] = $1 } END { print a[int((NR + 1) / 2)] }'
}
for t in 400 3000; do
    n=$(run n$t $t none); p=$(run p$t $t 75us)
    if ! python3 -c "float('''$n'''); float('''$p''')" 2>/dev/null; then
        printf '%s\n%s\n' "$n" "$p"; echo "  [FAIL] $t Hz: no measurement"; FAIL=1; continue
    fi
    db=$(python3 -c "import math; print(round(20 * math.log10($p / $n), 2))")
    w=$(python3 -c "import math; w = 2 * math.pi * $t; print(round(20 * math.log10(abs(complex(1, w * 75e-6)) / abs(complex(1, w / (2 * math.pi * 12000)))), 2))")
    if python3 -c "import sys; sys.exit(0 if abs($db - $w) <= 0.3 else 1)"; then r=ok; else r=FAIL; FAIL=1; fi
    echo "  [$r] $t Hz: deviation $n Hz without, $p Hz with 75 us = $db dB (expected $w dB)"
done
[ $FAIL = 0 ] && echo "SCA PRE-EMPHASIS: PASS" || { echo "SCA PRE-EMPHASIS: FAIL"; exit 1; }

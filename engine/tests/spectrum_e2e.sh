#!/bin/sh
# spectrum_e2e.sh: how much each subcarrier leaks into its neighbours' bands
# Checks:   RDS, SCA and DSCA cross-band interference at or below -30 dB; ends "SPECTRUM: PASS"
# Needs:    built obj/ompxd, python3
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/spectrum_e2e.sh   (env: SECS=5)
#
# Phase 5 spectrum plan. Four short composites
# (no network or sound card needed), measured with tests/spectrum.py:
#   R  RDS only            S  SCA only, worst case: a 3 kHz tone at 0 dBFS = full deviation near the top of its band
#   D  DSCA only (tones)   A  all three together
# Interference = the power one signal puts into another's band, relative to that signal's own power there.
cd "$(dirname "$0")/.."
D=/tmp/ompx-spec; rm -rf $D; mkdir -p $D; FAIL=0; SECS=${SECS:-5}
. tests/wait_lib.sh
leftovers "ompxd -c /tmp/ompx-spec/"
run() {   # run <name> <rds true|false> <sca true|false> <dsca true|false>: write SECS of composite, measure it
    f=$D/$1
    printf '[engine]\nrt_priority=0\nlock_memory=false\nstatus_file=%s.json\nlog_file=%s.log\n[primary]\ntype=silence\n[backup]\ntype=silence\n' $f $f > $f
    printf '[failover]\nevent_log=\n[output]\ntype=wav\npath=%s.wav\n[processing]\nenabled=false\n[mpx]\nrds=%s\n[rds]\nrt_source=none\n' $f $2 >> $f
    printf '[sca]\nenabled=%s\n[sca_primary]\ntype=tone\ntone_left_hz=3000\ntone_right_hz=3000\ntone_dbfs=0\n[dsca]\nenabled=%s\n[dsca_primary]\ntype=tone\n' $3 $4 >> $f
    obj/ompxd -c $f & E=$!
    engine_wait $f.json $SECS $E $f.log; stop_pid $E ompxd
    python3 tests/spectrum.py $f.wav --skip 1 --json > $f.spec
    echo "  $1: $(cat $f.spec)"; rm -f $f.wav
}
echo "composites ($SECS s each)"
run R true false false; run S false true false; run D false false true; run A true true true
db() { python3 -c "import json; print(json.load(open('$D/$1.spec'))['$2'])"; }
check() {   # check <label> <offender run> <victim run> <band> <limit dB>
    v=$(python3 -c "print(round($(db $2 "$4") - $(db $3 "$4"), 1))")
    if python3 -c "import sys; sys.exit(0 if $v <= $5 else 1)"; then echo "  [ok] $1: $v dB (limit $5 dB)"; else echo "  [FAIL] $1: $v dB (limit $5 dB)"; FAIL=1; fi
}
echo "interference (power in the victim's band, relative to the victim)"
check "SCA into the DSCA band" S D DSCA -30
check "DSCA into the SCA band" D S SCA -30
check "SCA into the RDS band" S R RDS -30
check "DSCA into the RDS band" D R RDS -30
check "RDS into the SCA band" R S SCA -30
echo "  levels, all three on: RDS $(db A RDS) dB, SCA $(db A SCA) dB, DSCA $(db A DSCA) dB, above DSCA $(db A 'above DSCA') dB, 95-96 kHz $(db A '95-96 kHz') dB"
[ $FAIL = 0 ] && echo "SPECTRUM: PASS" || { echo "SPECTRUM: FAIL"; exit 1; }

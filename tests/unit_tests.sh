#!/bin/sh
# unit_tests.sh: builds and runs the hardware-free unit tests (tone generator, feed gate, scope buffer, config library).
# With JMPX_SRC set (a libJMPX tree) it also runs the metadata/RT+ parsing tests; with it PATCHED
# (patches/libJMPX-rtplus.patch applied) it also checks the RT+ group encoding.
# Runs on: any machine with g++ and Qt5 dev packages     Goes on air: no
# Usage:   sh tests/unit_tests.sh            or   JMPX_SRC=$HOME/src/JMPX sh tests/unit_tests.sh   (from the repository root)
cd "$(dirname "$0")/.." || exit 1
T=${TMPDIR:-/tmp}/ompx-unit; mkdir -p "$T"; F=0
Q2="$(pkg-config --cflags Qt5Core Qt5Network)"; L2="$(pkg-config --libs Qt5Core Qt5Network)"
run() { name=$1; shift; printf '== %s\n' "$name"; if "$@" >"$T/out.txt" 2>&1; then tail -n 1 "$T/out.txt"; else cat "$T/out.txt" | tail -n 15; F=1; fi; }
build() { out=$1; shift; g++ -std=c++14 -O2 -fPIC -w -Isrc "$@" -o "$T/$out" 2>"$T/err.txt" || { echo "build of $out failed:"; head -n 8 "$T/err.txt"; F=1; return 1; }; }
build testtone tests/testtone_test.cpp $Q2 $L2          && run "calibration tones" "$T/testtone"
build feedgate tests/feedgate_test.cpp $Q2 $L2          && run "exciter feed stop/resume" "$T/feedgate"
build scopetap tests/scope_tap_test.cpp -lpthread       && run "scope buffer and envelope" "$T/scopetap"
build configlib tests/configlib_test.cpp $Q2 $L2        && run "saved configurations" "$T/configlib"
if [ -n "$JMPX_SRC" ]; then
  J=$JMPX_SRC; JI="-DREAL_FASTFIR -Dkiss_fft_scalar=double -I$J/libJMPX -I$J/kiss_fft130 -I$J/rtaudio-4.1.2 -I$J/rtaudio-4.1.2/include -I$J/libopus-1.2-alpha/include"
  build rdsmeta tests/rds_meta_test.cpp src/rds_text.cpp $JI $Q2 $L2 && run "now-playing parsing, flags, RT+ tags" "$T/rdsmeta"
  if grep -q JMPX_HAS_RTPLUS "$J/libJMPX/rds.h" 2>/dev/null && command -v moc >/dev/null; then
    moc "$J/libJMPX/rds.h" -o "$T/moc_rds.cpp"
    build rtplus tests/rtplus_test.cpp "$J/libJMPX/rds.cpp" "$T/moc_rds.cpp" "$J/libJMPX/JDSP.cpp" "$J/kiss_fft130/kiss_fft.c" "$J/kiss_fft130/tools/kiss_fastfir.c" "$J/kiss_fft130/tools/kiss_fftr.c" -I"$T" $JI $Q2 $L2 && run "RT+ group encoding (patched libJMPX)" "$T/rtplus"
  else echo "== RT+ group encoding: skipped (libJMPX in JMPX_SRC is not patched with patches/libJMPX-rtplus.patch)"; fi
else echo "== now-playing parsing and RT+: skipped (set JMPX_SRC to a libJMPX tree to run them)"; fi
[ "$F" = 0 ] && echo "all unit tests passed" || echo "some unit tests FAILED"
exit $F

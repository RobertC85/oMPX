#!/bin/sh
# proc_test.sh: build and run the offline checks of the processing chain (proc_test.cpp)
# Checks:   crossover sum, pre-emphasis, low-pass stopband, compressor, AGC, limiter ceiling; ends "RESULT: PASS"
# Needs:    g++, qtbase5-dev, built libJMPX
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/proc_test.sh   (env: JMPX=~/src/JMPX, MARCH=core2)
#
# No sound card or network needed. MARCH=core2 for the PowerEdge 860.
set -e
cd "$(dirname "$0")"
JMPX=${JMPX:-$HOME/src/JMPX}
g++ -O2 ${MARCH:+-march=$MARCH} -std=c++14 -fPIC -Wno-deprecated-declarations -DREAL_FASTFIR -Dkiss_fft_scalar=double \
    -I../src -I"$JMPX/libJMPX" -I"$JMPX/kiss_fft130" $(pkg-config --cflags Qt5Core) \
    proc_test.cpp ../src/proc.cpp -L"$JMPX/build" -Wl,-rpath,"$JMPX/build" -llibJMPX $(pkg-config --libs Qt5Core) -o /tmp/proc_test
/tmp/proc_test

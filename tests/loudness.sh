#!/bin/sh
# loudness.sh: loudness of processing settings on real programme audio, offline
# Checks:   no pass/fail: prints loudness (BS.1770), peak, clipping and limiting per config
# Needs:    g++, qtbase5-dev, built libJMPX, an input file IN.f32 (raw float32 stereo, 192 kHz)
# Runs on:  both                           Goes on air: no
# Usage:    sh tests/loudness.sh IN.f32 SKIP_S CONF [CONF ...]   (env: JMPX=~/src/JMPX, MARCH=core2, WAV_DIR=dir)
#
# Builds tests/loudness.cpp into /tmp/loudness and runs it.
# Make IN.f32 from the stream, e.g.:
#   ffmpeg -loglevel error -i http://waxradioindy.com:8010/transmitter -t 70 -ar 192000 -ac 2 -f f32le /tmp/prog.f32
set -e
cd "$(dirname "$0")"
JMPX=${JMPX:-$HOME/src/JMPX}
[ -x /tmp/loudness ] && [ /tmp/loudness -nt loudness.cpp ] && [ /tmp/loudness -nt ../src/proc.cpp ] || \
g++ -O2 ${MARCH:+-march=$MARCH} -std=c++14 -fPIC -Wno-deprecated-declarations -DREAL_FASTFIR -Dkiss_fft_scalar=double \
    -I../src -I"$JMPX/libJMPX" -I"$JMPX/kiss_fft130" $(pkg-config --cflags Qt5Core Qt5Network) \
    loudness.cpp ../src/proc.cpp -L"$JMPX/build" -Wl,-rpath,"$JMPX/build" -llibJMPX $(pkg-config --libs Qt5Core Qt5Network) -o /tmp/loudness
cd - > /dev/null
/tmp/loudness "$@"

#!/usr/bin/env python3
"""which_source.py: which test tone is on air, second by second
Checks:   no pass/fail: prints a timeline, P = primary (1000 Hz), B = backup (400/600 Hz), - = neither
Needs:    python3, a bypass-mode ([mpx] encoder=false) output WAV
Runs on:  both                           Goes on air: no
Usage:    python3 tests/which_source.py out.wav

Per-second report of which test tone is in a bypass-mode ompxd output WAV (float32 stereo).
primary = 1000 Hz (both channels), backup = 400 Hz L / 600 Hz R, '-' = neither (silence/crossfade).
Prints a compact timeline, one character per second: P, B, '-' (mixed shows as the stronger one, lowercase)."""
import math, struct, sys

def amp(x, f, fs):
    w = 2*math.pi*f/fs; c = 2*math.cos(w); s1 = s2 = 0.0
    for v in x: s0 = v + c*s1 - s2; s2 = s1; s1 = s0
    return 2*math.sqrt(max(s1*s1+s2*s2-c*s1*s2, 0))/len(x)

if len(sys.argv) < 2: sys.exit(__doc__)
d = open(sys.argv[1], 'rb').read()
i = 12
while d[i:i+4] != b'data': i += 8 + struct.unpack('<I', d[i+4:i+8])[0]
fs = struct.unpack('<I', d[24:28])[0]; data = d[i+8:]
n = len(data) // 8; sec = n // fs
line = ''
for s in range(sec):
    # 20 ms window in the middle of each second, decimated x4 for speed (tones are low)
    off = (s*fs + fs//2) * 8; w = struct.unpack('<%df' % (2*3840), data[off:off+8*3840])
    L = w[0::8]; R = w[1::8]; f2 = fs/4
    p = amp(L, 1000, f2); b = (amp(L, 400, f2) + amp(R, 600, f2)) / 2
    line += '-' if max(p, b) < 0.02 else ('P' if p > 3*b else 'B' if b > 3*p else ('p' if p > b else 'b'))
print('timeline (1 char = 1 s):')
for k in range(0, len(line), 50): print('  %4d  %s' % (k, line[k:k+50]))

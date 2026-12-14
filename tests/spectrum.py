#!/usr/bin/env python3
"""spectrum.py: power in each band of the spectrum plan
Checks:   no pass/fail: prints each band's power (spectrum_e2e.sh judges the leakage)
Needs:    python3, an ompxd composite WAV
Runs on:  both                           Goes on air: no
Usage:    python3 tests/spectrum.py file.wav [--skip 1.0] [--sca CARRIER,DEVIATION,AUDIO] [--dsca CARRIER,BITRATE,ROLLOFF] [--json]

Power of an ompxd composite WAV (float32, 192 kHz) in each band of the spectrum plan: averaged Hann-windowed
FFTs (8192 points, 23.4 Hz bins), summed per band. Pure Python.

Prints each band's power in dB relative to a full-scale sine (0 dB = a sine of peak 1.0)."""
import cmath, json, math, struct, sys

FS = 192000; N = 8192

def read_left(path, skip):
    d = open(path, 'rb').read(); i = 12; ch = 2
    while i < len(d):
        cid, ln = d[i:i + 4], struct.unpack('<I', d[i + 4:i + 8])[0]
        if cid == b'fmt ': ch = struct.unpack('<H', d[i + 10:i + 12])[0]
        if cid == b'data': data = d[i + 8:i + 8 + ln]; break
        i += 8 + ln
    n = len(data) // 4
    return struct.unpack('<%df' % n, data[:n * 4])[int(skip * FS) * ch::ch]

def fft(x):   # iterative radix-2
    n = len(x); a = list(x); j = 0
    for i in range(1, n):
        b = n >> 1
        while j & b: j ^= b; b >>= 1
        j |= b
        if i < j: a[i], a[j] = a[j], a[i]
    m = 2
    while m <= n:
        w = cmath.exp(-2j * math.pi / m); h = m // 2
        tw = [w ** k for k in range(h)]
        for s in range(0, n, m):
            for k in range(h):
                u = a[s + k]; v = a[s + k + h] * tw[k]; a[s + k] = u + v; a[s + k + h] = u - v
        m *= 2
    return a

def main():
    a = sys.argv[1:]
    if not a: sys.exit(__doc__)
    path = a[0]; skip = 1.0; sca = (67000, 3000, 3500); dsca = (80000, 16000, 0.5); as_json = False; i = 1
    while i < len(a):
        if a[i] == '--skip': skip = float(a[i + 1]); i += 2
        elif a[i] == '--sca': sca = tuple(float(v) for v in a[i + 1].split(',')); i += 2
        elif a[i] == '--dsca': dsca = tuple(float(v) for v in a[i + 1].split(',')); i += 2
        elif a[i] == '--json': as_json = True; i += 1
        else: sys.exit('unknown option ' + a[i])
    x = read_left(path, skip)
    win = [0.5 - 0.5 * math.cos(2 * math.pi * k / N) for k in range(N)]
    wpow = sum(w * w for w in win)
    psd = [0.0] * (N // 2); segs = 0
    for s in range(0, len(x) - N + 1, N):
        X = fft([x[s + k] * win[k] for k in range(N)])
        for k in range(N // 2): psd[k] += abs(X[k]) ** 2
        segs += 1
    if not segs: sys.exit('file too short')
    # one-sided power per bin, normalised so a full-scale sine sums to 0.5 (its mean square) -> 0 dB at 0.5
    psd = [2 * p / (segs * wpow * N) for p in psd]
    sLo, sHi = sca[0] - sca[1] - sca[2], sca[0] + sca[1] + sca[2]
    dh = (1 + dsca[2]) * dsca[1] / 4; dLo, dHi = dsca[0] - dh, dsca[0] + dh
    bands = [('audio L+R', 0, 16500), ('pilot', 18900, 19100), ('stereo L-R', 23000, 53000), ('gap', 53000, 54600),
             ('RDS', 54600, 59400), ('gap below SCA', 59400, sLo), ('SCA', sLo, sHi), ('gap SCA-DSCA', sHi, dLo),
             ('DSCA', dLo, dHi), ('above DSCA', dHi, 95000), ('95-96 kHz', 95000, 96000)]
    out = []
    for name, lo, hi in bands:
        if hi <= lo: continue
        p = sum(psd[k] for k in range(N // 2) if lo <= k * FS / N < hi)
        out.append((name, lo, hi, 10 * math.log10(p / 0.5 + 1e-30)))
    if as_json: print(json.dumps({n: round(db, 1) for n, lo, hi, db in out})); return
    print('%s: %d x %d-point FFTs from %.1f s' % (path, segs, N, skip))
    for n, lo, hi, db in out: print('  %-15s %6.1f-%5.1f kHz  %7.1f dB' % (n, lo / 1000, hi / 1000, db))

main()

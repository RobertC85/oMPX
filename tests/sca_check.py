#!/usr/bin/env python3
"""sca_check.py: an analog SCA receiver for the composite WAV
Checks:   tone, purity and deviation every 0.5 s; exit 0 only if every --expect holds and the deviation stays in limits
Needs:    python3, an ompxd composite WAV with the SCA on
Runs on:  both                           Goes on air: no
Usage:    python3 tests/sca_check.py file.wav [--carrier 67000] [--deviation 3000] [--tones 400,1000] [--expect T0-T1:FREQ]...

Demodulate the analog SCA subcarrier from an ompxd composite WAV (float32, 192 kHz) and report, every 0.5 s,
which test tone it carries, how far above everything else it is, and its deviation. A receiver-side check.

  --expect 2-6:1000   every 0.5 s window inside 2..6 s must carry 1000 Hz, at least 10 dB above the rest
Exit status 0 only if every expectation holds and no window's peak deviation exceeds --deviation by over 5 %.

Method: mix to baseband at the carrier (an exact table: the carrier is a whole number of Hz), 3-stage CIC decimation
by 8 to 24 kHz in modular integer arithmetic, a 63-tap low-pass at deviation + 3.5 kHz, FM discriminator
(the phase step between samples), then Goertzel per window (searched +/-0.4 % around each tone, since a stream
input's drift correction moves pitch by up to 0.2 %). Pure Python."""
import math, struct, sys
from math import gcd

FS = 192000; DEC = 8; FD = FS // DEC

def read_left(path):
    f = open(path, 'rb'); h = f.read(12)
    if h[:4] != b'RIFF' or h[8:12] != b'WAVE': sys.exit('not a WAV file')
    ch = 2; bits = 32
    while True:
        c = f.read(8)
        if len(c) < 8: sys.exit('no data chunk')
        cid, ln = c[:4], struct.unpack('<I', c[4:])[0]
        if cid == b'fmt ': fmt = f.read(ln); ch = struct.unpack('<H', fmt[2:4])[0]; bits = struct.unpack('<H', fmt[14:16])[0]
        elif cid == b'data': break
        else: f.seek(ln, 1)
    if bits != 32: sys.exit('expected float32 samples')
    frame = 4 * ch
    while True:
        b = f.read(frame * 19200)
        if not b: return
        n = len(b) // frame
        yield struct.unpack('<%df' % (n * ch), b[:n * frame])[0::ch]

def baseband(path, fc):
    P = FS // gcd(int(fc), FS)
    cos_t = [int(round(32767 * math.cos(2 * math.pi * fc * k / FS))) for k in range(P)]
    sin_t = [int(round(-32767 * math.sin(2 * math.pi * fc * k / FS))) for k in range(P)]
    SC = 1 << 22; M = (1 << 56) - 1; HALF = 1 << 55; norm = float(DEC ** 3) * SC * 32767
    I, Q = [], []; n = 0; ph = 0; k = 0
    a0 = a1 = a2 = b0 = b1 = b2 = 0; ci = [0, 0, 0]; cq = [0, 0, 0]
    for chunk in read_left(path):
        for x in chunk:
            xi = int(x * SC)
            a0 = (a0 + xi * cos_t[k]) & M; a1 = (a1 + a0) & M; a2 = (a2 + a1) & M
            b0 = (b0 + xi * sin_t[k]) & M; b1 = (b1 + b0) & M; b2 = (b2 + b1) & M
            k += 1
            if k == P: k = 0
            ph += 1
            if ph == DEC:
                ph = 0; v = a2; w = b2
                for s in range(3):
                    v, ci[s] = (v - ci[s]) & M, v
                    w, cq[s] = (w - cq[s]) & M, w
                I.append((v - (1 << 56) if v >= HALF else v) / norm); Q.append((w - (1 << 56) if w >= HALF else w) / norm)
    return I, Q

def lowpass(x, fc, taps=63):
    import operator
    m = taps // 2; h = []
    for k in range(taps):
        t = k - m; s = 2 * fc / FD if t == 0 else math.sin(2 * math.pi * fc / FD * t) / (math.pi * t)
        h.append(s * (0.54 - 0.46 * math.cos(2 * math.pi * k / (taps - 1))))
    g = sum(h); h = [v / g for v in h]
    xp = [0.0] * m + list(x) + [0.0] * m; mul = operator.mul
    return [sum(map(mul, h, xp[i:i + taps])) for i in range(len(x))]

def goertzel(x, f):
    w = 2 * math.pi * f / FD; c = 2 * math.cos(w); s1 = s2 = 0.0
    for v in x: s1, s2 = v + c * s1 - s2, s1
    return 2.0 * (s1 * s1 + s2 * s2 - c * s1 * s2) / (len(x) ** 2)   # A^2/2 for a sine of amplitude A

def main():
    a = sys.argv[1:]
    if not a: sys.exit(__doc__)
    path = a[0]; fc = 67000; dev = 3000; tones = [400, 1000]; exp = []; i = 1
    while i < len(a):
        if a[i] == '--carrier': fc = float(a[i + 1])
        elif a[i] == '--deviation': dev = float(a[i + 1])
        elif a[i] == '--tones': tones = [float(v) for v in a[i + 1].split(',')]
        elif a[i] == '--expect':
            span, f = a[i + 1].split(':'); t0, t1 = span.split('-'); exp.append((float(t0), float(t1), float(f)))
        else: sys.exit('unknown option ' + a[i])
        i += 2
    I, Q = baseband(path, fc)
    I = lowpass(I, dev + 3500); Q = lowpass(Q, dev + 3500)
    k = FD / (2 * math.pi)
    fm = [0.0] + [k * math.atan2(Q[n] * I[n - 1] - I[n] * Q[n - 1], I[n] * I[n - 1] + Q[n] * Q[n - 1]) for n in range(1, len(I))]
    W = FD // 2; rows = []; ok = True
    for w0 in range(W, len(fm) - W + 1, W):   # skip the first window (filters settling)
        x = fm[w0:w0 + W]; mean = sum(x) / W; x = [v - mean for v in x]
        tot = sum(v * v for v in x) / W
        # +/-0.4 % around each tone: a stream input's drift correction shifts pitch by up to 0.2 %
        pw = {f: max(goertzel(x, f * (1 + d / 1000)) for d in range(-4, 5)) for f in tones}
        best = max(pw, key=pw.get); rest = max(tot - pw[best], 1e-9)
        snr = 10 * math.log10(max(pw[best], 1e-12) / rest)
        tone_dev = math.sqrt(2 * pw[best])   # Hz peak
        srt = sorted(abs(v) for v in x); peak = srt[int(0.999 * (len(srt) - 1))]
        rows.append((w0 / FD, best, snr, tone_dev, peak, mean))
    print('%s: SCA at %g Hz, %.1f s, %d windows' % (path, fc, len(fm) / FD, len(rows)))
    print('   time  tone   above rest  tone dev  peak dev  carrier offset')
    for t, f, snr, td, pk, mean in rows:
        print('  %5.1f  %4g Hz  %5.1f dB  %6.0f Hz  %6.0f Hz  %+5.0f Hz' % (t, f, snr, td, pk, mean))
    for t0, t1, f in exp:
        sel = [r for r in rows if r[0] >= t0 and r[0] + 0.5 <= t1]
        bad = [r for r in sel if r[1] != f or r[2] < 10]
        if not sel: print('FAIL: no windows in %g-%g s' % (t0, t1)); ok = False
        elif bad: print('FAIL: %g-%g s should carry %g Hz; %d of %d windows do not (first at %.1f s: %g Hz, %.1f dB)'
                        % (t0, t1, f, len(bad), len(sel), bad[0][0], bad[0][1], bad[0][2])); ok = False
        else: print('  [ok] %g-%g s: %g Hz in all %d windows' % (t0, t1, f, len(sel)))
    over = [r for r in rows if r[4] > dev * 1.05]
    if over: print('FAIL: peak deviation above %g Hz in %d windows (max %.0f Hz)' % (dev, len(over), max(r[4] for r in over))); ok = False
    print('SCA: %s' % ('PASS' if ok else 'FAIL'))
    sys.exit(0 if ok else 1)

main()

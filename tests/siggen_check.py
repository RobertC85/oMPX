#!/usr/bin/env python3
"""siggen_check.py: --siggen output against the commands it was given
Checks:   levels, stereo sign, right = left, peak; exit 0 only if all hold
Needs:    python3, the WAV and times file siggen_check.sh writes
Runs on:  both                           Goes on air: no
Usage:    python3 tests/siggen_check.py /tmp/sgcheck.wav /tmp/sgcheck.times

times.txt: "<seconds since the generator was ready> <command>" per line; each signal is measured from 1.2 s after
its command, over 0.2 s (whole cycles of 1, 19 and 38 kHz). Checks the levels, the stereo sign of left/right, that
the right channel equals the left, and that no sample exceeds the expected peak. Pure Python (no numpy)."""
import math, struct, sys

def read_wav(path):
    with open(path, 'rb') as f: d = f.read()
    i = 12
    while i < len(d):
        cid, ln = d[i:i+4], struct.unpack('<I', d[i+4:i+8])[0]
        if cid == b'fmt ': fmt = struct.unpack('<HHIIHH', d[i+8:i+24])
        if cid == b'data': data = d[i+8:i+8+ln]; break
        i += 8 + ln
    assert fmt[0] == 3 and fmt[1] == 2 and fmt[5] == 32, 'expect float32 stereo'
    n = len(data) // 4
    x = struct.unpack('<%df' % n, data[:n*4])
    return fmt[2], x[0::2], x[1::2]

def ph(f, n):
    """2 pi f n / RATE reduced exactly (integer Hz): sin() of a huge argument is not to be trusted (it was wrong in the
    emulated VM, where libm returned values below -1 at some 6e6 rad)"""
    return 2 * math.pi * ((int(f) * n) % RATE) / RATE

def proj(x, i0, f, g=None):
    """sum of x[k] * sin(2 pi f t) (t from sample 0), or x[k] * g(n) with the absolute sample index n"""
    s = 0.0
    for k, v in enumerate(x):
        n = i0 + k
        s += v * (math.sin(ph(f, n)) if g is None else g(n))
    return s

rate, L, R = read_wav(sys.argv[1]); RATE = rate
cmds = [l.split(None, 1) for l in open(sys.argv[2]) if l.strip()]
gain = 10 ** (-6 / 20); pilot = 0.09; fails = 0
def check(name, got, want, tol):
    global fails
    ok = abs(got - want) <= tol
    if not ok: fails += 1
    print('  %-34s %8.4f  expected %8.4f +/- %.4f  %s' % (name, got, want, tol, 'ok' if ok else 'WRONG'))

W = rate // 5   # 0.2 s
segs = [(0.0, 'off')] + [(float(t), c.strip()) for t, c in cmds]
state = 'off'
for t, c in segs:
    if c.startswith('gain'): gain = 10 ** (float(c.split()[1]) / 20)
    elif c.startswith('pilotlevel'): pilot = float(c.split()[1]) / 100
    else: state = c
    i0 = int((t + 1.2) * rate); x = L[i0:i0 + W]
    if len(x) < W: print('  %s: the WAV ends too early' % c); fails += 1; continue
    print('%s (from %.1f s; signal "%s", gain %.1f dB, pilot %g %%):' % (c, t, state, 20 * math.log10(gain), pilot * 100))
    n = len(x)
    a1k = 2 * proj(x, i0, 1000) / n
    a19 = 2 * proj(x, i0, 19000) / n
    st = proj(x, i0, 0, g=lambda n: math.sin(ph(1000, n)) * math.sin(ph(38000, n))) / (n / 4)
    rms = math.sqrt(sum(v * v for v in x) / n)
    tol = 0.003
    if state == 'off': check('rms', rms, 0, 1e-6)
    elif state == 'pilot': check('pilot 19 kHz', a19, pilot * gain, tol); check('1 kHz', a1k, 0, tol)
    elif state.startswith('mono'):
        a = float(state.split()[1]) / 100
        check('1 kHz', a1k, a * gain, tol); check('pilot 19 kHz', a19, pilot * gain, tol); check('stereo (L-R) 1 kHz', st, 0, tol)
    elif state.split()[0] in ('left', 'right'):
        a = float(state.split()[1]) / 100; sgn = 1 if state.startswith('left') else -1
        check('1 kHz (L+R)/2', a1k, a / 2 * gain, tol); check('stereo (L-R)/2 on 38 kHz', st, sgn * a / 2 * gain, tol)
        check('pilot 19 kHz', a19, pilot * gain, tol)
    elif state.startswith('tone'):
        f, p = float(state.split()[1]), float(state.split()[2]) / 100
        check('%g Hz' % f, 2 * proj(x, i0, f) / n, p * gain, tol); check('pilot 19 kHz', a19, 0, tol)
pk = max(abs(v) for v in L)
print('peak over the whole file: %.4f (the loudest signal here is 100 %% at -6 dB = %.4f)' % (pk, 10 ** (-6 / 20)))
if pk > 10 ** (-6 / 20) + 1e-4: fails += 1; print('  WRONG: above the expected peak')
same = all(L[i] == R[i] for i in range(0, len(L), 97))
print('right channel = left channel: %s' % ('ok' if same else 'WRONG')); fails += 0 if same else 1
print('siggen levels: %s' % ('PASS' if not fails else 'FAIL (%d)' % fails))
sys.exit(1 if fails else 0)

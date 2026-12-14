#!/usr/bin/env python3
"""mpx_check.py: the content of a composite WAV
Checks:   pilot, L+R tones, L-R, RDS, an EMPTY 66-70 kHz band, peak <= 1.0; ends "RESULT: PASS"
Needs:    python3, a composite WAV with 400/1000 Hz program tones, RDS on and the SCA DISABLED
Runs on:  both                           Goes on air: no
Usage:    python3 tests/mpx_check.py file.wav [--dsca CARRIER_HZ]

Requires the SCA disabled: the 66-70 kHz band is used as the empty reference, so a composite with the SCA on
(carrier 67 kHz) fails. The WAV is float32 stereo at 192 kHz.
Measures (left channel, after skipping 0.5 s): 19 kHz pilot level, energy at 57 kHz +/-2.4 kHz (RDS),
400/1000 Hz tones in L+R, L-R energy at 38 kHz +/- tone offsets, DSCA band energy, and peak level.
Pure Python (no numpy) so it runs on a minimal Devuan install."""
import math, struct, sys

def read_wav(path):
    with open(path, 'rb') as f: d = f.read()
    assert d[:4] == b'RIFF' and d[8:12] == b'WAVE'
    i = 12; fmt = None
    while i < len(d):
        cid, ln = d[i:i+4], struct.unpack('<I', d[i+4:i+8])[0]
        if cid == b'fmt ': fmt = struct.unpack('<HHIIHH', d[i+8:i+24])
        if cid == b'data': data = d[i+8:i+8+ln]; break
        i += 8 + ln
    tag, ch, rate, _, _, bits = fmt
    assert tag == 3 and bits == 32, 'expect float32'
    n = len(data) // 4
    x = struct.unpack('<%df' % n, data[:n*4])
    return rate, ch, x[0::ch]

def goertzel_amp(x, f, fs):
    w = 2*math.pi*f/fs; c = 2*math.cos(w); s1 = s2 = 0.0
    for v in x: s0 = v + c*s1 - s2; s2 = s1; s1 = s0
    p = s1*s1 + s2*s2 - c*s1*s2
    return 2*math.sqrt(max(p, 0))/len(x)

def band_rms(x, f0, f1, fs, step=200.0):
    # sum of Goertzel bin powers across the band (coarse, but enough to see presence/absence)
    tot = 0.0; f = f0
    while f <= f1: a = goertzel_amp(x, f, fs); tot += a*a/2; f += step
    return math.sqrt(tot)

if len(sys.argv) < 2 or sys.argv[1].startswith('-'):
    sys.exit(__doc__)
rate, ch, x = read_wav(sys.argv[1])
dsca = float(sys.argv[sys.argv.index('--dsca')+1]) if '--dsca' in sys.argv else None
seg = x[rate//2: rate//2 + rate//5]           # 0.2 s analysis window -> 5 Hz bins
db = lambda a: 20*math.log10(a) if a > 0 else -999
peak = max(abs(v) for v in x[rate//2:])
res = {
    'pilot_19k':   goertzel_amp(seg, 19000, rate),
    'mono_400':    goertzel_amp(seg, 400, rate),
    'mono_1000':   goertzel_amp(seg, 1000, rate),
    'lr_38k-400':  goertzel_amp(seg, 38000-400, rate),
    'lr_38k+1000': goertzel_amp(seg, 38000+1000, rate),
    'rds_57k':     band_rms(seg, 57000-2000, 57000+2000, rate),
    'empty_70k':   band_rms(seg, 66000, 70000, rate),
}
if dsca: res['dsca_band'] = band_rms(seg, dsca-6000, dsca+6000, rate)
print('%s: %d Hz, %d ch, %.1f s, peak %.3f' % (sys.argv[1], rate, ch, len(x)/rate, peak))
for k, v in res.items(): print('  %-12s %8.4f  (%6.1f dBFS)' % (k, v, db(v)))
ok = (0.06 < res['pilot_19k'] < 0.12 and res['mono_400'] > 0.05 and res['mono_1000'] > 0.05 and
      res['lr_38k-400'] > 0.01 and res['rds_57k'] > 5*res['empty_70k'] and peak <= 1.0)
if dsca: ok = ok and res['dsca_band'] > 5*res['empty_70k']
print('RESULT: %s' % ('PASS' if ok else 'FAIL')); sys.exit(0 if ok else 1)

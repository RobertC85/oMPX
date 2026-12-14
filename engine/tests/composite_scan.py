#!/usr/bin/env python3
"""composite_scan.py: find composite samples above full scale and split the worst one into its parts
Checks:   no pass/fail: counts samples above 1.0 and shows the worst one's components
Needs:    python3, an ompxd composite WAV
Runs on:  both                           Goes on air: no
Usage:    python3 tests/composite_scan.py file.wav

Find composite samples above digital full scale in an ompxd WAV (float32, 192 kHz) and, at the worst one,
split the composite into its parts: audio L+R (0-16.5 kHz), pilot (19 kHz), L-R subcarrier (23-53 kHz),
RDS (54.6-59.4 kHz) and the rest. Pure Python."""
import math, struct, sys

def read_left(path):
    d = open(path, 'rb').read(); i = 12
    while i < len(d):
        cid, ln = d[i:i+4], struct.unpack('<I', d[i+4:i+8])[0]
        if cid == b'fmt ': ch = struct.unpack('<H', d[i+10:i+12])[0]
        if cid == b'data': data = d[i+8:i+8+ln]; break
        i += 8 + ln
    n = len(data) // 4
    return struct.unpack('<%df' % n, data[:n*4])[0::ch]

def lowpass(f, fs, taps=401):   # Blackman-windowed sinc, unity DC gain
    m = taps // 2; h = []
    for k in range(taps):
        x = k - m; s = 2*f/fs if x == 0 else math.sin(2*math.pi*f/fs*x)/(math.pi*x)
        w = 0.42 - 0.5*math.cos(2*math.pi*k/(taps-1)) + 0.08*math.cos(4*math.pi*k/(taps-1)); h.append(s*w)
    g = sum(h); return [v/g for v in h]

def at(x, h, c):   # filtered value at index c
    m = len(h)//2; return sum(h[k]*x[c-m+k] for k in range(len(h)) if 0 <= c-m+k < len(x))

if len(sys.argv) < 2: sys.exit(__doc__)
fs = 192000; x = read_left(sys.argv[1]); n = len(x)
overs = [k for k in range(n) if abs(x[k]) > 1.0]
print('%s: %.2f s, peak %.4f, %d sample(s) above full scale' % (sys.argv[1], n/fs, max(abs(v) for v in x), len(overs)))
if not overs: sys.exit(0)
runs, s, p = [], overs[0], overs[0]
for k in overs[1:]:
    if k - p > 960: runs.append((s, p)); s = k
    p = k
runs.append((s, p))
print('%d burst(s) (gaps over 5 ms split them):' % len(runs))
for a, b in runs[:15]:
    seg = range(a, b+1); worst = max(seg, key=lambda k: abs(x[k]))
    print('  %8.4f-%8.4f s  %5d over  worst %.4f at %.5f s' % (a/fs, b/fs, sum(1 for k in seg if abs(x[k]) > 1), x[worst], worst/fs))
inner = [k for k in overs if 2000 <= k < n - 2000] or overs   # the filters need history on both sides
c = max(inner, key=lambda k: abs(x[k]))
h165, h23, h53, h546, h594 = (lowpass(f, fs) for f in (16500, 23000, 53000, 54600, 59400))
aud = at(x, h165, c); lr = at(x, h53, c) - at(x, h23, c); rds = at(x, h594, c) - at(x, h546, c)
# pilot: least-squares 19 kHz fit over +/-10 ms
w = range(max(0, c-1920), min(n, c+1920)); sc = cc = 0.0
for k in w: sc += x[k]*math.sin(2*math.pi*19000*k/fs); cc += x[k]*math.cos(2*math.pi*19000*k/fs)
sc *= 2/len(w); cc *= 2/len(w); pil = sc*math.sin(2*math.pi*19000*c/fs) + cc*math.cos(2*math.pi*19000*c/fs)
print('worst sample %.4f at %.5f s = audio L+R %+.4f, L-R subcarrier %+.4f, pilot %+.4f (amplitude %.4f), RDS %+.4f, rest %+.4f'
      % (x[c], c/fs, aud, lr, pil, math.hypot(sc, cc), rds, x[c]-aud-lr-pil-rds))

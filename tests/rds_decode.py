#!/usr/bin/env python3
"""rds_decode.py: an RDS receiver for the composite WAV
Checks:   PI, PTY, PS, RadioText, CT; with --expect-* options exit 0 only if every expectation holds
Needs:    python3, an ompxd composite WAV with RDS
Runs on:  both                           Goes on air: no
Usage:    python3 tests/rds_decode.py file.wav [--expect-pi 0x1234] [--expect-ps NAME] [--expect-rt TEXT]... [--quiet]

Decode RDS from an ompxd composite WAV (float32, 192 kHz): PI, PTY, PS, every RadioText with its A/B flag and
first-seen time, and CT. Pure Python. A receiver-side check of what actually goes out in the 57 kHz subcarrier.

Each --expect-rt must be received complete, in the given order. Exit status 0 only if every expectation holds.

Demodulation: I/Q mix at 57 kHz (exactly 19/64 of 192 kHz, so a 64-entry table), 3-stage CIC decimation by 10 to
19.2 kHz, BPSK phase from the squared signal, then a 2.4 kHz low-pass FIR. Bit timing comes from the biphase
symbol energy (the clock is exact in a file), then differential decoding and block sync with the RDS
checkword and offset words (IEC 62106)."""
import math, struct, sys

FS = 192000; DEC = 10; FD = FS / DEC; BITRATE = 1187.5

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

def baseband(path):
    """I and Q at 19.2 kHz. The 3-stage CIC (sinc^3: program audio that the 57 kHz mix folds next to the RDS band
    is 80 dB down) runs in modular integer arithmetic, so its integrators never lose precision."""
    SC = 1 << 22; M = (1 << 56) - 1; HALF = 1 << 55
    cos64 = [int(round(32767 * math.cos(2 * math.pi * 19 * k / 64))) for k in range(64)]
    sin64 = [int(round(-32767 * math.sin(2 * math.pi * 19 * k / 64))) for k in range(64)]
    I, Q = [], []; n = 0; ph = 0
    a0 = a1 = a2 = b0 = b1 = b2 = 0; ci = [0, 0, 0]; cq = [0, 0, 0]
    norm = float(DEC ** 3) * SC * 32767
    for chunk in read_left(path):
        for x in chunk:
            xi = int(x * SC); k = n & 63; n += 1
            a0 = (a0 + xi * cos64[k]) & M; a1 = (a1 + a0) & M; a2 = (a2 + a1) & M
            b0 = (b0 + xi * sin64[k]) & M; b1 = (b1 + b0) & M; b2 = (b2 + b1) & M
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
    g = sum(h); h = [v / g for v in h]; n = len(x)
    xp = [0.0] * m + list(x) + [0.0] * m; mul = operator.mul
    return [sum(map(mul, h, xp[i:i + taps])) for i in range(n)]

def bits_from(y):
    """Biphase decisions, one per bit: (first half - second half) integrated, at the best timing phase."""
    n = len(y); cs = [0.0] * (n + 1)
    for i, v in enumerate(y): cs[i + 1] = cs[i] + v
    def S(t):   # cumulative sum at fractional index t
        if t <= 0: return 0.0
        if t >= n: return cs[n]
        k = int(t); return cs[k] + (cs[k + 1] - cs[k]) * (t - k)
    T = FD / BITRATE; H = T / 2
    nb = int((n - 2 * T) / T)
    best, bp = -1, 0
    for step in range(32):   # timing search over the first ~20 s
        p = step * T / 32; e = 0.0
        for k in range(min(nb, 3000)):
            a = p + k * T; e += abs(2 * S(a + H) - S(a) - S(a + T))
        if e > best: best, bp = e, p
    return [1 if (2 * S(bp + k * T + H) - S(bp + k * T) - S(bp + k * T + T)) > 0 else 0 for k in range(nb)], T

POLY = 0x5B9   # x^10+x^8+x^7+x^5+x^4+x^3+1
OFFS = {'A': 0x0FC, 'B': 0x198, 'C': 0x168, "C'": 0x350, 'D': 0x1B4}
def check(info):
    r = info << 10
    for b in range(25, 9, -1):
        if r & (1 << b): r ^= POLY << (b - 10)
    return r & 0x3FF
def block(bits, i):
    v = 0
    for b in bits[i:i + 26]: v = (v << 1) | b
    return v >> 10, v & 0x3FF
def is_off(bits, i, name):
    info, chk = block(bits, i); return chk == check(info) ^ OFFS[name], info

def main():
    a = sys.argv[1:]
    if not a: sys.exit(__doc__)
    path = a[0]; exp_pi = exp_ps = None; exp_rt = []; quiet = False; i = 1
    while i < len(a):
        if a[i] == '--expect-pi': exp_pi = int(a[i + 1], 0); i += 2
        elif a[i] == '--expect-ps': exp_ps = a[i + 1]; i += 2
        elif a[i] == '--expect-rt': exp_rt.append(a[i + 1]); i += 2
        elif a[i] == '--quiet': quiet = True; i += 1
        else: sys.exit('unknown option ' + a[i])
    I, Q = baseband(path)
    # BPSK: the carrier phase is half the angle of the squared signal
    sii = sum(v * v for v in I); sqq = sum(v * v for v in Q); siq = sum(u * v for u, v in zip(I, Q))
    th = 0.5 * math.atan2(2 * siq, sii - sqq); c, s = math.cos(th), math.sin(th)
    y = lowpass([u * c + v * s for u, v in zip(I, Q)], 2400)
    raw, T = bits_from(y)
    d = [raw[k] ^ raw[k - 1] for k in range(1, len(raw))]   # differential decoding
    secs = lambda k: (k + 1) * T / FD

    # block sync: A,B,C/C',D in a row, then follow 104-bit groups; re-sync after 3 bad groups in a row
    pos, groups, bad = None, [], 0
    k = 0
    while k + 104 <= len(d):
        if pos is None:
            ok = is_off(d, k, 'A')[0] and is_off(d, k + 26, 'B')[0] and (is_off(d, k + 52, 'C')[0] or is_off(d, k + 52, "C'")[0]) and is_off(d, k + 78, 'D')[0]
            if not ok: k += 1; continue
            pos = k
        okA, A = is_off(d, k, 'A'); okB, B = is_off(d, k + 26, 'B')
        okC, C = is_off(d, k + 52, 'C'); okC2, C2 = is_off(d, k + 52, "C'"); okD, D = is_off(d, k + 78, 'D')
        if okA and okB and (okC or okC2) and okD: groups.append((secs(k), A, B, C if okC else C2)); groups[-1] += (D,); bad = 0
        else:
            bad += 1
            if bad >= 3: pos = None; bad = 0; k += 1; continue
        k += 104

    # PS the way a careful receiver takes it: segments 0, 1, 2, 3 in a row, with no group lost in between (a lost
    # group could have been a PS segment), so a changing (scrolling) PS is never shown as a mix of two.
    pis, ps = {}, [' '] * 8; ps_next = 0; pss = []; rt = [None] * 64; ab = None; rts = []; cts = []; pty = None
    last_t = None; GROUP_S = 104 / 1187.5
    for t, A, B, C, D in groups:
        pis[A] = pis.get(A, 0) + 1
        if last_t is not None and t - last_t > 1.5 * GROUP_S: ps_next = 0
        last_t = t
        gt, ver, seg = B >> 12, (B >> 11) & 1, B & 0xF; pty = (B >> 5) & 31
        if gt == 0:
            j = B & 3
            if j != ps_next: ps_next = 0
            if j == ps_next:
                ps[2 * j] = chr(D >> 8); ps[2 * j + 1] = chr(D & 0xFF); ps_next = j + 1
                if ps_next == 4:
                    name = ''.join(ps)
                    if not pss or pss[-1][1] != name: pss.append((t, name))
                    ps_next = 0
        elif gt == 2 and ver == 0:
            f = (B >> 4) & 1
            if ab is not None and f != ab: rt = [None] * 64
            ab = f
            for q, ch in enumerate((C >> 8, C & 0xFF, D >> 8, D & 0xFF)): rt[4 * seg + q] = chr(ch)
            # complete when every position up to a CR (or all 64) is filled
            cr = next((q for q, ch in enumerate(rt) if ch == '\r'), None)
            end = cr if cr is not None else 64
            if all(rt[q] is not None for q in range(end)):
                txt = ''.join(rt[:end]).rstrip()
                if not rts or rts[-1][1] != txt or rts[-1][2] != ab: rts.append((t, txt, ab))
        elif gt == 4 and ver == 0:
            mjd = ((B & 3) << 15) | (C >> 1); hr = ((C & 1) << 4) | (D >> 12); mn = (D >> 6) & 63
            off = (D & 31) * (-1 if D & 32 else 1) / 2
            yp = int((mjd - 15078.2) / 365.25); mp = int((mjd - 14956.1 - int(yp * 365.25)) / 30.6001)
            day = mjd - 14956 - int(yp * 365.25) - int(mp * 30.6001); kk = 1 if mp in (14, 15) else 0
            cts.append((t, '%04d-%02d-%02d %02d:%02d UTC (local offset %+g h)' % (1900 + yp + kk, mp - 1 - kk * 12, day, hr, mn, off)))

    total = len(d) // 104
    pi = max(pis, key=pis.get) if pis else None
    print('%s: %.1f s, %d good groups (of about %d), PI %s, PTY %s' % (path, len(I) / FD, len(groups), total,
          '0x%04X' % pi if pi is not None else 'none', pty))
    for t, n in pss: print('  PS  %6.2f s  "%s"' % (t, n))
    for t, x, f in rts: print('  RT  %6.2f s  [%s] "%s"' % (t, 'AB'[f], x))
    for t, x in cts: print('  CT  %6.2f s  %s' % (t, x))
    ok = True
    if exp_pi is not None and pi != exp_pi: print('FAIL: PI 0x%04X, expected 0x%04X' % (pi or 0, exp_pi)); ok = False
    if exp_ps is not None and not any(n.strip() == exp_ps for _, n in pss): print('FAIL: PS "%s" not received' % exp_ps); ok = False
    j = 0; flags = []
    for _, x, f in rts:
        if j < len(exp_rt) and x == exp_rt[j]: j += 1; flags.append(f)
    if j < len(exp_rt): print('FAIL: RT "%s" not received (in order)' % exp_rt[j]); ok = False
    elif len(flags) > 1 and any(flags[q] == flags[q + 1] for q in range(len(flags) - 1)):
        print('FAIL: A/B flag did not toggle between RT changes'); ok = False
    if len(groups) < 0.9 * total: print('FAIL: only %d of %d groups decoded' % (len(groups), total)); ok = False
    print('RDS: %s' % ('PASS' if ok else 'FAIL'))
    sys.exit(0 if ok else 1)

main()

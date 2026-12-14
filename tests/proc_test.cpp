// proc_test.cpp: offline checks of the processing chain (src/proc.cpp)
// Checks:   14 checks; ends "RESULT: PASS"
// Needs:    g++, qtbase5-dev, built libJMPX
// Runs on:  both                           Goes on air: no
// Usage:    sh tests/proc_test.sh   (builds and runs this file)
//
// Phase 3. No sound card, no encoder; runs as
// fast as the CPU allows and is deterministic.
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include "proc.h"

static const int FS = 192000, BLK = 11520;
static int fails = 0;
static void check(bool ok, const char *what, const std::string &detail) {
    printf("  [%s] %s: %s\n", ok ? "ok" : "FAIL", what, detail.c_str()); if (!ok) fails++;
}
static std::string fmt(const char *f, double a = 0, double b = 0, double c = 0) { char s[256]; snprintf(s, sizeof s, f, a, b, c); return s; }

// a neutral chain: everything off or unity, so one stage at a time can be switched on
static ProcSettings neutral() {
    ProcSettings s; s.hpfHz = 0; s.agc = false; s.multiband = false; s.driveDb = 0; s.preemphasis = "none";
    s.clipper = false; s.ceilingDb = 1; return s;
}

// run `seconds` of a signal generator through the processor, return the output (interleaved)
template <class Gen> static std::vector<double> run(Processor &p, double seconds, Gen gen) {
    const long n = (long)(seconds * FS); std::vector<double> out(2 * n), blk(2 * BLK);
    for (long i0 = 0; i0 < n; i0 += BLK) {
        const int m = (int)std::min<long>(BLK, n - i0);
        for (int j = 0; j < BLK; j++) { double l = 0, r = 0; if (j < m) gen(i0 + j, l, r); blk[2 * j] = l; blk[2 * j + 1] = r; }
        p.process(blk.data(), BLK);
        std::copy(blk.begin(), blk.begin() + 2 * m, out.begin() + 2 * i0);
    }
    return out;
}
static double rmsDb(const std::vector<double> &x, double fromS, double toS, int ch = 0) {
    long a = (long)(fromS * FS), b = std::min((long)(toS * FS), (long)x.size() / 2); double e = 0;
    for (long i = a; i < b; i++) e += x[2 * i + ch] * x[2 * i + ch];
    return 10 * std::log10(e / (b - a) + 1e-30);
}
static double peakAbs(const std::vector<double> &x, double fromS = 0) {
    double p = 0; for (size_t i = (size_t)(fromS * FS) * 2; i < x.size(); i++) p = std::max(p, std::fabs(x[i])); return p;
}
// Mean power of channel ch in [f1, f2] (dB, power of the signal itself: a sine of amplitude A reads A^2/2).
// Welch: 8192-sample Hann-windowed chunks, 50 % overlap; every DFT bin in the band (23.4 Hz apart) by Goertzel;
// one-sided power P = 2/(N*sum(w^2)) * sum |X_k|^2 (Parseval), averaged over chunks.
static double bandDb(const std::vector<double> &x, double f1, double f2, int ch = 0) {
    const int N = 8192; std::vector<double> w(N); double w2 = 0;
    for (int i = 0; i < N; i++) { w[i] = 0.5 - 0.5 * std::cos(2 * M_PI * i / N); w2 += w[i] * w[i]; }
    const long n = (long)x.size() / 2; double acc = 0; int chunks = 0;
    for (long a = 0; a + N <= n; a += N / 2, chunks++) {
        for (int k = (int)std::ceil(f1 * N / FS); k <= (int)std::floor(f2 * N / FS); k++) {
            const double c = 2 * std::cos(2 * M_PI * k / N); double s1 = 0, s2 = 0;
            for (int i = 0; i < N; i++) { double s0 = x[2 * (a + i) + ch] * w[i] + c * s1 - s2; s2 = s1; s1 = s0; }
            acc += (s1 * s1 + s2 * s2 - c * s1 * s2) * 2.0 / ((double)N * w2);
        }
    }
    return 10 * std::log10(acc / std::max(1, chunks) + 1e-30);
}

int main() {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    printf("processing chain checks (192 kHz)\n");

    // 1. multiband crossover: bands at unity add up flat (LR4 + allpass compensation)
    {
        ProcSettings s = neutral(); s.multiband = true; s.crossoverHz = {150, 4000};
        s.bands = {{0, 1, 10, 100, 0, 1}, {0, 1, 10, 100, 0, 1}, {0, 1, 10, 100, 0, 1}};
        double worst = 0, wf = 0;
        for (double f : {30.0, 60.0, 100.0, 150.0, 220.0, 500.0, 1000.0, 2500.0, 4000.0, 6000.0, 10000.0, 14000.0}) {
            Processor p(FS, BLK); p.configure(s);
            auto y = run(p, 0.5, [&](long i, double &l, double &r) { l = r = 0.1 * std::sin(2 * M_PI * f * i / FS); });
            double d = rmsDb(y, 0.25, 0.5) - (20 * std::log10(0.1) - 3.0103);
            if (std::fabs(d) > std::fabs(worst)) { worst = d; wf = f; }
        }
        check(std::fabs(worst) < 0.1, "3-band crossover sums flat 30 Hz-14 kHz", fmt("worst %+.3f dB at %.0f Hz", worst, wf));
    }
    // 2. pre-emphasis follows libJMPX's 75 us curve; low-pass passband flat
    {
        ProcSettings s = neutral(); s.preemphasis = "75us"; s.ceilingDb = 1;
        double worst = 0, wf = 0;
        for (double f : {100.0, 1000.0, 2122.0, 5000.0, 10000.0, 14000.0}) {
            Processor p(FS, BLK); p.configure(s);
            auto y = run(p, 0.3, [&](long i, double &l, double &r) { l = r = 0.01 * std::sin(2 * M_PI * f * i / FS); });
            std::complex<double> z = std::polar(1.0, -2 * M_PI * f / FS);
            double ref = 20 * std::log10(std::abs((7.681633687 - 7.170926091 * z) / (1.0 - 0.4892924010 * z)));
            double d = rmsDb(y, 0.15, 0.3) - (20 * std::log10(0.01) - 3.0103) - ref;
            if (std::fabs(d) > std::fabs(worst)) { worst = d; wf = f; }
        }
        check(std::fabs(worst) < 0.1, "pre-emphasis = libJMPX 75 us (+17 dB at 15 kHz), low-pass flat to 14 kHz", fmt("worst %+.3f dB at %.0f Hz", worst, wf));
    }
    // 3. low-pass stopband: 17.5-24 kHz well down (protects the 19 kHz pilot)
    {
        ProcSettings s = neutral(); double worst = -300, wf = 0;
        for (double f : {17500.0, 18000.0, 18500.0, 19000.0, 19500.0, 21000.0, 24000.0}) {
            Processor p(FS, BLK); p.configure(s);
            auto y = run(p, 0.2, [&](long i, double &l, double &r) { l = r = 0.5 * std::sin(2 * M_PI * f * i / FS); });
            double d = rmsDb(y, 0.1, 0.2) - (20 * std::log10(0.5) - 3.0103);
            if (d > worst) { worst = d; wf = f; }
        }
        check(worst < -65, "final low-pass stopband 17.5-24 kHz", fmt("worst %.1f dB at %.0f Hz", worst, wf));
    }
    // 4. compressor static curve: threshold -20, 4:1, peak -10 dBFS in -> 7.5 dB gain reduction
    {
        ProcSettings s = neutral(); s.multiband = true; s.crossoverHz.clear(); s.bands = {{-20, 4, 1, 50, 0, 0.1}};
        Processor p(FS, BLK); p.configure(s);
        const double A = std::pow(10.0, -10 / 20.0);
        auto y = run(p, 1.0, [&](long i, double &l, double &r) { l = r = A * std::sin(2 * M_PI * 1000 * i / FS); });
        double gr = (20 * std::log10(A) - 3.0103) - rmsDb(y, 0.5, 1.0);
        check(std::fabs(gr - 7.5) < 0.5, "compressor -20 dBFS 4:1, -10 dBFS sine", fmt("gain reduction %.2f dB (expected 7.5)", gr));
        // below threshold: untouched
        Processor q(FS, BLK); q.configure(s); const double B = std::pow(10.0, -30 / 20.0);
        auto z = run(q, 1.0, [&](long i, double &l, double &r) { l = r = B * std::sin(2 * M_PI * 1000 * i / FS); });
        double g2 = rmsDb(z, 0.5, 1.0) - (20 * std::log10(B) - 3.0103);
        check(std::fabs(g2) < 0.1, "compressor below threshold is unity", fmt("%+.3f dB", g2));
    }
    // 5. AGC: quiet noise is brought up to the target; loud noise down; a pause does not pump the gain up
    {
        std::mt19937 rng(1); std::normal_distribution<double> nd(0, 1);
        ProcSettings s = neutral(); s.agc = true; s.agcTargetDbfs = -20; s.agcMaxGainDb = 12; s.agcMaxCutDb = 12; s.agcAttackS = 3; s.agcReleaseS = 8;
        Processor p(FS, BLK); p.configure(s);
        const double q = std::pow(10.0, -28 / 20.0);   // noise RMS -28 dBFS -> needs +8 dB
        run(p, 40, [&](long, double &l, double &r) { l = q * nd(rng); r = q * nd(rng); });
        double g1 = p.meters.agcGainDb.load();
        check(std::fabs(g1 - 8) < 1, "AGC: -28 dBFS noise, target -20, after 40 s", fmt("gain %+.1f dB (expected about +8)", g1));
        run(p, 20, [&](long, double &l, double &r) { l = 1e-4 * nd(rng); r = 1e-4 * nd(rng); });   // -80 dBFS pause, 20 s
        double g2 = p.meters.agcGainDb.load();
        check(std::fabs(g2 - g1) < 0.5, "AGC gate: 20 s pause at -80 dBFS leaves the gain alone", fmt("gain %+.1f -> %+.1f dB", g1, g2));
        const double L = std::pow(10.0, -8 / 20.0);    // loud: -8 dBFS -> -12 dB (the cut limit)
        run(p, 20, [&](long, double &l, double &r) { l = L * nd(rng); r = L * nd(rng); });
        double g3 = p.meters.agcGainDb.load();
        check(std::fabs(g3 + 12) < 1, "AGC: -8 dBFS noise, after 20 s", fmt("gain %+.1f dB (expected -12, the cut limit)", g3));
    }
    // 6. full default chain, brutal input: output never above the ceiling; nothing near the 19 kHz pilot
    {
        ProcSettings s; s.agcAttackS = 0.5;   // defaults, faster AGC so the test is short
        Processor p(FS, BLK); p.configure(s);
        std::mt19937 rng(2); std::normal_distribution<double> nd(0, 1);
        auto gen = [&](long i, double &l, double &r) {
            const double t = (double)i / FS; const int seg = (int)(t / 2) % 5;
            if (seg == 0) { l = 0.7 * nd(rng); r = 0.7 * nd(rng); }                                          // loud white noise
            else if (seg == 1) { l = std::sin(2 * M_PI * 60 * t) > 0 ? 1.0 : -1.0; r = -l; }                  // full-scale square, out of phase
            else if (seg == 2) {   // full-scale log sweep 50 Hz -> 20 kHz over 2 s: phase = 2 pi f0 T / ln k * (k^(t/T) - 1)
                const double T = 2, k = 400, u = std::fmod(t, T);
                l = r = std::sin(2 * M_PI * 50 * T / std::log(k) * (std::pow(k, u / T) - 1));
            }
            else if (seg == 3) { l = 0.9 * std::sin(2 * M_PI * 9000 * t) + 0.1 * nd(rng); r = 0.9 * std::sin(2 * M_PI * 15000 * t); }   // HF tones (pre-emphasis worst case)
            else { l = (i % 4800 < 10) ? 1.0 : 0.0; r = -l; }                                                 // clicks
        };
        auto t0 = std::chrono::steady_clock::now();
        auto y = run(p, 30, gen);
        double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        double pk = peakAbs(y);
        check(pk <= p.ceiling() * (1 + 1e-12) && p.meters.safetyClips.load() == 0, "default chain, 30 s of noise/square/sweep/HF/clicks: output <= ceiling",
              fmt("peak %.4f of ceiling %.4f (%.2f %% modulation)", pk, p.ceiling(), 100 * pk / Processor::FULL) + fmt(", safety clamp %.0f samples", p.meters.safetyClips.load()));
        // pilot protection: power 18.5-19.5 kHz relative to a sine at 100 % (amplitude FULL: power FULL^2/2),
        // and relative to the segment's own total power. Segments of 2 s, skipping the first 0.5 s of each.
        {   // the measurement itself: a 100 % sine at 19 kHz reads 0 dB, one at 17 kHz (outside the band) far below
            std::vector<double> c1(2 * FS / 4), c2(2 * FS / 4);
            for (int i = 0; i < FS / 4; i++) { c1[2 * i] = Processor::FULL * std::sin(2 * M_PI * 19000.0 * i / FS); c2[2 * i] = Processor::FULL * std::sin(2 * M_PI * 17000.0 * i / FS); }
            const double ref = 10 * std::log10(Processor::FULL * Processor::FULL / 2), m1 = bandDb(c1, 18500, 19500) - ref, m2 = bandDb(c2, 18500, 19500) - ref;
            check(std::fabs(m1) < 0.2 && m2 < -60, "band-power measurement calibration", fmt("19 kHz sine %+.2f dB, 17 kHz sine %.1f dB", m1, m2));
        }
        double worst = -300, worstRel = -300; int ws = 0;
        const char *segName[] = {"noise", "square", "sweep", "HF tones", "clicks"};
        for (int seg = 0; seg < 5; seg++) {
            long a = (long)((seg * 2 + 0.5) * FS), b = (long)((seg * 2 + 2) * FS);
            std::vector<double> part(y.begin() + 2 * a, y.begin() + 2 * b);
            for (int ch = 0; ch < 2; ch++) {
                double pb = bandDb(part, 18500, 19500, ch), tot = rmsDb(part, 0, 1.5, ch);
                double d = pb - 10 * std::log10(Processor::FULL * Processor::FULL / 2);
                if (d > worst) { worst = d; ws = seg; }
                worstRel = std::max(worstRel, pb - tot);
            }
        }
        check(worst < -60, "pilot region 18.5-19.5 kHz (worst segment)", fmt("%.1f dB below 100 %% modulation", -worst) + " (" + segName[ws] + ")" +
              fmt(", %.1f dB below the program itself", -worstRel));
        printf("  [info] speed: 30 s of audio in %.2f s = %.1fx real time (%.0f %% of one core)\n", sec, 30 / sec, 100 * sec / 30);
        printf("  [info] latency %.1f ms\n", p.latencyFrames() * 1000.0 / FS);
    }
    // 7. linked stereo: a loud left channel pulls the quiet right channel down by the same amount (no image shift)
    {
        ProcSettings s = neutral(); s.ceilingDb = 0; Processor p(FS, BLK); p.configure(s);
        auto y = run(p, 0.5, [&](long i, double &l, double &r) { double v = std::sin(2 * M_PI * 1000 * i / FS); l = 3.0 * v; r = 0.3 * v; });
        double dl = rmsDb(y, 0.25, 0.5, 0) - (20 * std::log10(3.0) - 3.0103), dr = rmsDb(y, 0.25, 0.5, 1) - (20 * std::log10(0.3) - 3.0103);
        check(std::fabs(dl - dr) < 0.05, "linked limiter: L/R balance kept", fmt("L %+.2f dB, R %+.2f dB", dl, dr));
    }
    printf("RESULT: %s (%d failure%s)\n", fails ? "FAIL" : "PASS", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}

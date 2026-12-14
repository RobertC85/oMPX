// proc.cpp: the program-audio processing chain (TECHSPEC section 5). Stereo double samples at 192 kHz, in place,
// one 60 ms block per process() call.
//
// Thread: configure() runs on the main thread before the audio thread starts (it allocates). process() runs on the
// audio thread only and must stay real-time safe: no allocation, lock, blocking call or I/O. Meters are atomics read
// by the 1 s status timer.
//
// Invariants:
//  - Stage order is fixed: input gain, HPF, AGC, EQ, LR4 multiband, drive, 75/50 us pre-emphasis, soft clipper,
//    511-tap low-pass, look-ahead limiter. Mpx then turns libJMPX's own pre-emphasis and 16.5 kHz FIR off, so the
//    audio is pre-emphasized and band-limited exactly once (the "Pre-emphasis in the chain" note at process()).
//  - The limiter is the last stage and holds the ceiling as a hard guarantee (see runLookaheadLimiter).
//  - Changing any numeric detail changes the composite bytes: check with the bit-exactness test (CLAUDE.md).
#include "proc.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <xmmintrin.h>
#include "JDSP.h"   // libJMPX: FFT (overlap-save) FIR

constexpr double Processor::FULL;

// Constants of the chain. TECHSPEC section 5 has the reasoning and the measured numbers.
static constexpr int kTick = 32;                 // control-rate interval (samples): AGC and compressor gains are recomputed every 1/6 ms at 192 kHz
static constexpr unsigned kFtzDaz = 0x8040;      // MXCSR bits: flush-to-zero (0x8000) | denormals-are-zero (0x0040)
static constexpr int kFirTaps = 511;             // final low-pass length (odd: linear phase, group delay 255 samples)
static constexpr double kKaiserBeta = 6.76;      // its Kaiser window: ~70 dB stopband
static constexpr size_t kFirFft = 2048;          // its overlap-save FFT size (adds one FFT block of latency)
static constexpr double kLookaheadS = 0.0015;    // limiter look-ahead: 288 samples at 192 kHz
static constexpr double kClipKnee = 0.8;         // the soft clipper is linear up to this share of its level
static constexpr double kClipSoft = 0.2;         // width of its tanh part. Not written as 1 - kClipKnee: that is a different double
static constexpr double kGateS = 0.050;          // AGC gate: time constant of the fast level it is judged by
// Pre-emphasis coefficients in designFilters are libJMPX's own 192 kHz ones, not recomputed: the chain then matches
// the encoder's pre-emphasis to 0.001 dB (the response libJMPX would have applied), and the receiver's de-emphasis
// stays the standard 75/50 us.
static inline double db2lin(double d) { return std::pow(10.0, d / 20.0); }

struct Processor::Fir {
    std::vector<double> h; size_t nfft = kFirFft;
    std::unique_ptr<FastFIRFilterInterleavedStereo> f;
};

Processor::Processor(int rate, int) : rate_(rate) {}
Processor::~Processor() {}

Processor::Biquad Processor::Biquad::design(const std::string &t, double fs, double f, double g, double q) {
    const double w = 2 * M_PI * f / fs, c = std::cos(w), sn = std::sin(w), al = sn / (2 * q), A = std::pow(10.0, g / 40.0), sA = 2 * std::sqrt(A) * al;
    double b0, b1, b2, a0, a1, a2;
    if (t == "lowpass")       { b0 = (1 - c) / 2; b1 = 1 - c; b2 = b0; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; }
    else if (t == "highpass") { b0 = (1 + c) / 2; b1 = -(1 + c); b2 = b0; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; }
    else if (t == "allpass")  { b0 = 1 - al; b1 = -2 * c; b2 = 1 + al; a0 = 1 + al; a1 = -2 * c; a2 = 1 - al; }
    else if (t == "lowshelf") {
        b0 = A * ((A + 1) - (A - 1) * c + sA); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - sA);
        a0 = (A + 1) + (A - 1) * c + sA; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - sA;
    } else if (t == "highshelf") {
        b0 = A * ((A + 1) + (A - 1) * c + sA); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - sA);
        a0 = (A + 1) - (A - 1) * c + sA; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - sA;
    } else /* peak */         { b0 = 1 + al * A; b1 = -2 * c; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * c; a2 = 1 - al / A; }
    Biquad r; r.b0 = b0 / a0; r.b1 = b1 / a0; r.b2 = b2 / a0; r.a1 = a1 / a0; r.a2 = a2 / a0; return r;
}

double Processor::Biquad::magDb(double fs, double f) const {
    std::complex<double> z1 = std::polar(1.0, -2 * M_PI * f / fs), z2 = z1 * z1;
    return 20 * std::log10(std::abs((b0 + b1 * z1 + b2 * z2) / (1.0 + a1 * z1 + a2 * z2)));
}

static double besselI0(double x) { double s = 1, t = 1; for (int k = 1; k < 50; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; } return s; }

// Everything here allocates, so it runs before processing starts (never on the audio thread's steady state).
void Processor::configure(const ProcSettings &s) {
    s_ = s;
    designFilters(s);
    designMultiband(s);
    designLowpassFir(s);
    resetLimiter(s);
}

// gains, high-pass, EQ, AGC and the pre-emphasis coefficients
void Processor::designFilters(const ProcSettings &s) {
    const double fs = rate_;
    inGain_ = db2lin(s.inputGainDb); drive_ = db2lin(s.driveDb);
    ceil_ = FULL * db2lin(s.ceilingDb); clipT_ = ceil_ * db2lin(s.clipperDb);
    for (int ch = 0; ch < 2; ch++) {
        hpf_[ch].clear(); eq_[ch].clear(); ap_[ch].clear();
        if (s.hpfHz > 0) hpf_[ch].push_back(Biquad::design("highpass", fs, s.hpfHz, 0, M_SQRT1_2));
        for (auto &e : s.eq) eq_[ch].push_back(Biquad::design(e.type, fs, e.hz, e.gainDb, e.q));
    }
    // AGC
    agcA_ = 1 - std::exp(-1.0 / (s.agcWindowMs / 1000.0 * fs));
    agcPow_ = gatePow_ = std::pow(10.0, s.agcTargetDbfs / 10.0); agcG_ = 0; agcLin_ = 1;
    gateA_ = 1 - std::exp(-1.0 / (kGateS * fs));
    // pre-emphasis: libJMPX's own coefficients for 192 kHz (y = a0 x + a1 x[-1] + b1 y[-1]; unity at DC)
    if (s.preemphasis == "75us")      { pa0_ = 7.681633687; pa1_ = -7.170926091; pb1_ = 0.4892924010; }
    else if (s.preemphasis == "50us") { pa0_ = 5.309858008; pa1_ = -4.794606188; pb1_ = 0.4847481783; }
    else                              { pa0_ = 1; pa1_ = 0; pb1_ = 0; }
    px_[0] = px_[1] = py_[0] = py_[1] = 0;
}

// LR4 crossovers, the allpasses that keep the bands summing flat, and each band's compressor
void Processor::designMultiband(const ProcSettings &s) {
    const double fs = rate_;
    const int K = s.multiband ? (int)s.crossoverHz.size() : 0, NB = s.multiband ? K + 1 : 0;
    xo_.assign(K, Xover());
    for (int k = 0; k < K; k++)
        for (int ch = 0; ch < 2; ch++)
            for (int j = 0; j < 2; j++) {
                xo_[k].lp[ch][j] = Biquad::design("lowpass", fs, s.crossoverHz[k], 0, M_SQRT1_2);
                xo_[k].hp[ch][j] = Biquad::design("highpass", fs, s.crossoverHz[k], 0, M_SQRT1_2);
            }
    // band k went through the LR4 at crossover k only; everything above it also went through crossovers k+1..K-1,
    // whose LP+HP sum is a 2nd-order allpass. Give band k those allpasses so the bands add up flat.
    for (int ch = 0; ch < 2; ch++) {
        ap_[ch].assign(NB, {});
        for (int b = 0; b < NB; b++)
            for (int k = b + 1; k < K; k++) ap_[ch][b].push_back(Biquad::design("allpass", fs, s.crossoverHz[k], 0, M_SQRT1_2));
    }
    comp_.assign(NB, Comp());
    for (int b = 0; b < NB; b++) {
        comp_[b].aAtt = 1 - std::exp(-1.0 / (s.bands[b].attackMs / 1000.0 * fs));
        comp_[b].aRel = 1 - std::exp(-1.0 / (s.bands[b].releaseMs / 1000.0 * fs));
        comp_[b].gPrev = comp_[b].gNext = db2lin(s.bands[b].gainDb);
    }
}

// final low-pass: Kaiser-windowed sinc, kFirTaps taps, beta kKaiserBeta (~70 dB stopband), linear phase
void Processor::designLowpassFir(const ProcSettings &s) {
    const double fs = rate_;
    fir_.reset(new Fir);
    const int N = kFirTaps, M = N / 2; const double fc = s.lowpassHz / fs, beta = kKaiserBeta;
    fir_->h.resize(N); double sum = 0;
    for (int n = 0; n < N; n++) {
        double x = n - M, sinc = x == 0 ? 2 * fc : std::sin(2 * M_PI * fc * x) / (M_PI * x);
        double r = (double)(n - M) / M, w = besselI0(beta * std::sqrt(std::max(0.0, 1 - r * r))) / besselI0(beta);
        fir_->h[n] = sinc * w; sum += fir_->h[n];
    }
    for (auto &v : fir_->h) v /= sum;
    fir_->f.reset(new FastFIRFilterInterleavedStereo(fir_->h, fir_->nfft));
}

// look-ahead limiter: delay line, min-queue, boxcar and release state, all cleared
void Processor::resetLimiter(const ProcSettings &s) {
    const double fs = rate_;
    L_ = std::max(16, (int)std::lround(kLookaheadS * fs));
    dly_.assign(2 * L_, 0.0); minQv_.assign(L_ + 2, 1.0); minQi_.assign(L_ + 2, 0); qh_ = qt_ = 0;   // window holds L entries, plus one while pushing
    box_.assign(L_, 1.0); boxSum_ = L_; boxPos_ = 0; dpos_ = 0; r_ = 1; n_ = 0;
    relC_ = std::exp(-1.0 / (s.limiterReleaseMs / 1000.0 * fs));
}

int Processor::latencyFrames() const { return (int)fir_->h.size() / 2 + (int)fir_->nfft + L_ - 1; }

static inline void upMax(std::atomic<double> &a, double v) { if (v > a.load(std::memory_order_relaxed)) a.store(v, std::memory_order_relaxed); }

void Processor::tick(int n) {
    const double fs = rate_;
    if (s_.agc) {
        // The gate uses its own fast (50 ms) level: the slow RMS takes a second or more to fall through the range
        // just above the gate when the audio stops, and the AGC would turn up meanwhile.
        double lev = 10 * std::log10(agcPow_ + 1e-30), fast = 10 * std::log10(gatePow_ + 1e-30);
        if (fast > s_.agcGateDbfs && lev > s_.agcGateDbfs) {
            double tgt = std::max(-s_.agcMaxCutDb, std::min(s_.agcMaxGainDb, s_.agcTargetDbfs - lev));
            double tau = tgt < agcG_ ? s_.agcAttackS : s_.agcReleaseS;
            agcG_ += (tgt - agcG_) * (1 - std::exp(-n / (tau * fs)));
        }
    }
    for (size_t b = 0; b < comp_.size(); b++) {
        Comp &c = comp_[b]; const ProcSettings::Band &p = s_.bands[b];
        double over = 10 * std::log10(c.env + 1e-30) - p.thresholdDbfs, k = p.kneeDb, gr;
        if (over <= -k / 2) gr = 0;
        else if (over < k / 2) gr = (1 / p.ratio - 1) * (over + k / 2) * (over + k / 2) / (2 * k);
        else gr = (1 / p.ratio - 1) * over;
        c.gPrev = c.gNext; c.gNext = db2lin(p.gainDb + gr); c.grDb = std::max(c.grDb, -gr);
    }
}

// One block, in place. io: interleaved stereo, `frames` frames at the encoder's input scale (Processor::FULL = 100 %
// audio modulation). Audio thread, real-time safe. Side effects: smoothed AGC/compressor/pre-emphasis/limiter state
// and the atomics in `meters`.
//
// Pre-emphasis in the chain, and why the order is what it is:
//  - Pre-emphasis comes BEFORE the clipper, FIR and limiter. They then see the signal as it will modulate the
//    carrier: a 75 us pre-emphasis lifts 15 kHz by about 17 dB, and a limiter placed before it would let those
//    boosted highs overshoot the composite. Limiting after it controls them exactly.
//  - The 511-tap FIR (-6 dB at 16 kHz) comes after the clipper because the clipper's harmonics land above 16 kHz and
//    would otherwise reach the 19 kHz pilot. It comes BEFORE the limiter because the limiter's gain moves slowly
//    (1.5 ms look-ahead, boxcar-smoothed) and adds almost nothing above 16 kHz, whereas a filter placed after it
//    could overshoot the ceiling and defeat the limiter's guarantee.
//  - libJMPX has its own pre-emphasis and its own 16.5 kHz FIR. If both ran, the audio would be pre-emphasized twice
//    and band-limited twice. Mpx::activateDspWithoutSoundCard sets libJMPX's pre-emphasis to NONE and its FIR to one
//    unity tap whenever [processing] enabled=true. Never run both.
void Processor::process(double *io, int frames) {
    _mm_setcsr(_mm_getcsr() | kFtzDaz);   // flush denormals to zero (FTZ|DAZ): recursive filters on silence get very slow otherwise
    const int K = (int)xo_.size(), NB = (int)comp_.size();
    double inPk = 0; long clipped = 0;
    for (auto &c : comp_) c.grDb = 0;
    double agcFrom = agcLin_;

    for (int i0 = 0; i0 < frames; i0 += kTick) {
        const int n = std::min(kTick, frames - i0);
        tick(n);
        const double agcTo = s_.agc ? db2lin(agcG_) : 1.0;
        for (int j = 0; j < n; j++) {
            const int i = i0 + j; const double t = (j + 1.0) / n;
            double x[2], bnd[2][6];
            for (int ch = 0; ch < 2; ch++) {
                double v = io[2 * i + ch] * inGain_;
                if (!std::isfinite(v)) v = 0;   // a NaN/inf from a decoder would otherwise stick in every recursive filter
                inPk = std::max(inPk, std::fabs(v));
                for (auto &f : hpf_[ch]) v = f.run(v);
                x[ch] = v;
            }
            const double pw = 0.5 * (x[0] * x[0] + x[1] * x[1]);
            agcPow_ += agcA_ * (pw - agcPow_); gatePow_ += gateA_ * (pw - gatePow_);
            const double g = agcFrom + (agcTo - agcFrom) * t;
            for (int ch = 0; ch < 2; ch++) {
                double v = x[ch] * g;
                for (auto &f : eq_[ch]) v = f.run(v);
                if (NB) {
                    double rest = v;
                    for (int k = 0; k < K; k++) {
                        Xover &xo = xo_[k];
                        bnd[ch][k] = xo.lp[ch][1].run(xo.lp[ch][0].run(rest));
                        rest = xo.hp[ch][1].run(xo.hp[ch][0].run(rest));
                    }
                    bnd[ch][K] = rest;
                    for (int b = 0; b < NB; b++) for (auto &a : ap_[ch][b]) bnd[ch][b] = a.run(bnd[ch][b]);
                }
                x[ch] = v;
            }
            if (NB) {
                x[0] = x[1] = 0;
                for (int b = 0; b < NB; b++) {
                    Comp &c = comp_[b];
                    const double p = std::max(bnd[0][b] * bnd[0][b], bnd[1][b] * bnd[1][b]);
                    c.env += (p > c.env ? c.aAtt : c.aRel) * (p - c.env);
                    const double gb = c.gPrev + (c.gNext - c.gPrev) * t;
                    x[0] += bnd[0][b] * gb; x[1] += bnd[1][b] * gb;
                }
            }
            for (int ch = 0; ch < 2; ch++) {
                double v = x[ch] * drive_;
                double y = pa0_ * v + pa1_ * px_[ch] + pb1_ * py_[ch]; px_[ch] = v; py_[ch] = y;
                if (s_.clipper) {   // soft clipper: linear to 80 % of the clip level, then tanh into it
                    const double a = std::fabs(y), k = kClipKnee * clipT_;
                    if (a > k) { y = std::copysign(k + kClipSoft * clipT_ * std::tanh((a - k) / (kClipSoft * clipT_)), y); clipped++; }
                }
                io[2 * i + ch] = y;
            }
        }
        agcFrom = agcTo;
    }
    agcLin_ = agcFrom;

    fir_->f->Update(io, frames);   // band-limit before the limiter: the limiter's gain changes are slow and add almost nothing above 16 kHz

    publishMeters(frames, inPk, clipped, runLookaheadLimiter(io, frames));
}

// look-ahead limiter: g_req = ceiling/peak; m = min over the last L of g_req; r = m with exponential release;
// G = mean of r over the last L, applied to the input delayed by L-1. Every term in that mean was <= g_req at
// the sample it is applied to, so the output never exceeds the ceiling.
// Why a boxcar of a held minimum: the min over L makes the gain drop start L samples before the peak arrives, and
// the L-sample mean turns that drop into a smooth ramp that is still <= g_req at the peak (each of its L terms is
// at or below the requirement for it). So it is a guarantee, not an average that usually works, and the gain has no
// steps for the ear to hear. Release is exponential after the min window. The ceiling clamp below is a safety net
// that should never act (meters.safetyClips stays 0). io in: filtered stereo; out: limited stereo, delayed L-1
// samples. Returns the lowest gain G, the output peak and the clamp count (all per block). Audio thread.
Processor::LimiterStats Processor::runLookaheadLimiter(double *io, int frames) {
    double gMin = 1, outPk = 0; long safety = 0;   // locals, not out-parameters: a reference could alias io and force a store per sample
    const double lim = ceil_ * (1 - 1e-9);
    boxSum_ = 0; for (double v : box_) boxSum_ += v;   // re-sum once a block against rounding drift
    for (int i = 0; i < frames; i++, n_++) {
        const double l = io[2 * i], r = io[2 * i + 1], pk = std::max(std::fabs(l), std::fabs(r));
        const double greq = pk > lim ? lim / pk : 1.0;
        const int cap = L_ + 2;
        while (qt_ != qh_ && minQv_[(qt_ + cap - 1) % cap] >= greq) qt_ = (qt_ + cap - 1) % cap;
        minQv_[qt_] = greq; minQi_[qt_] = (int)(n_ % 0x40000000); qt_ = (qt_ + 1) % cap;
        while ((int)((n_ - minQi_[qh_]) & 0x3fffffff) >= L_) qh_ = (qh_ + 1) % cap;
        const double m = minQv_[qh_];
        r_ = std::min(m, 1 - (1 - r_) * relC_);
        boxSum_ += r_ - box_[boxPos_]; box_[boxPos_] = r_; boxPos_ = (boxPos_ + 1) % L_;
        const double G = boxSum_ / L_;
        dly_[2 * dpos_] = l; dly_[2 * dpos_ + 1] = r; dpos_ = (dpos_ + 1) % L_;   // dpos_ now points at x[n-L+1]
        for (int ch = 0; ch < 2; ch++) {
            double y = dly_[2 * dpos_ + ch] * G;
            if (std::fabs(y) > ceil_) { y = std::copysign(ceil_, y); safety++; }
            io[2 * i + ch] = y; outPk = std::max(outPk, std::fabs(y));
        }
        gMin = std::min(gMin, G);
    }
    return {gMin, outPk, safety};
}

// once per block: the meters the status timer reads (the "max since last take" ones only ever grow here)
void Processor::publishMeters(int frames, double inPk, long clipped, const LimiterStats &lim) {
    const int NB = (int)comp_.size();
    meters.agcGainDb.store(s_.agc ? agcG_ : 0, std::memory_order_relaxed);
    for (int b = 0; b < NB && b < 5; b++) upMax(meters.bandGrDb[b], comp_[b].grDb);
    upMax(meters.limiterGrDb, -20 * std::log10(lim.gMin));
    meters.clipPct.store(100.0 * clipped / (2.0 * frames), std::memory_order_relaxed);
    upMax(meters.inPeakDbfs, 20 * std::log10(inPk + 1e-20));
    upMax(meters.outPeakPct, 100.0 * lim.outPk / FULL);
    if (lim.safety) meters.safetyClips.fetch_add(lim.safety, std::memory_order_relaxed);
}

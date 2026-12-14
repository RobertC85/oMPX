// oMPX audio processing chain (Phase 3). Runs on the program audio at 192 kHz, between failover and the
// stereo encoder:
//
//   input gain -> high-pass -> AGC (wideband, slow) -> EQ (parametric) -> multiband compressor (LR4 bands)
//   -> drive -> pre-emphasis -> clipper -> 16 kHz linear-phase low-pass -> look-ahead peak limiter -> encoder
//
// The chain does the pre-emphasis itself, so the clipper and limiter act on the signal as it will modulate:
// high-frequency peaks that pre-emphasis boosts are controlled exactly. The encoder's own pre-emphasis and
// 16.5 kHz filter are switched off when the chain is on (see Mpx::configure).
//
// Levels: the limiter ceiling (ceiling_db = 0) is the encoder input level at which the audio reaches its
// configured share of the composite (mono_level / stereo_38k_level). With libJMPX that is 1/0.608 = 1.645,
// just below the encoder's own soft clipper (which starts at 1.7), so the clipper never engages.
// Because L and R are limited with linked gain, |L+R| + |L-R| = 2·max(|L|,|R|), so the mono and stereo parts
// together can't exceed it either.
//
// Threads: configure() on the main thread before start-up; process() on the audio thread only (real-time safe:
// buffers are sized in configure()); ProcMeters are atomics the status timer reads. One Processor per engine.
// Units: samples are doubles at the encoder's input scale (FULL = 100 % audio modulation); *Db are dB (dBFS where
// named so), *Hz Hz, *Ms ms, *S seconds. Why the stages are in this order: see Processor::process in proc.cpp.
#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <vector>

struct ProcSettings {
    bool enabled = true;
    double inputGainDb = 0, hpfHz = 30;              // hpf: 2nd-order Butterworth, 0 = off
    // AGC: slow wideband level control toward a target RMS level
    bool agc = true;
    double agcTargetDbfs = -20, agcMaxGainDb = 12, agcMaxCutDb = 12;
    double agcAttackS = 3, agcReleaseS = 8;          // time constants for turning down / up
    double agcGateDbfs = -45;                        // below this the gain is frozen (pauses, fades)
    double agcWindowMs = 500;                        // RMS averaging
    // EQ: up to 8 RBJ biquads, applied after the AGC
    struct Eq { std::string type; double hz, gainDb, q; };   // peak | lowshelf | highshelf | lowpass | highpass
    std::vector<Eq> eq;
    // multiband compressor: N-1 Linkwitz-Riley (24 dB/oct) crossovers -> N bands, stereo-linked per band
    bool multiband = true;
    std::vector<double> crossoverHz{150, 4000};
    struct Band { double thresholdDbfs, ratio, attackMs, releaseMs, gainDb, kneeDb; };
    std::vector<Band> bands{{-26, 3, 30, 400, 3, 6}, {-26, 3, 15, 250, 3, 6}, {-34, 2.5, 5, 150, 4, 6}};
    // final stage
    double driveDb = 8;                              // gain into the pre-emphasis / clipper / limiter
    std::string preemphasis = "75us";                // 75us | 50us | none
    bool clipper = true;
    double clipperDb = 0;                            // clip level relative to the ceiling (soft knee from -2 dB below it)
    double ceilingDb = 0;                            // limiter ceiling relative to 100 % audio modulation
    double limiterReleaseMs = 50;
    double lowpassHz = 16000;                        // -6 dB point of the final low-pass (flat to about 15.2 kHz; at least 65 dB down from 17.5 kHz)
};

// Meters, written by the audio thread once per block, read by the status thread. The *Max values hold the
// worst value since the last take() so a once-a-second reader sees every peak.
struct ProcMeters {
    std::atomic<double> agcGainDb{0};
    std::atomic<double> bandGrDb[5];                 // gain reduction (positive dB), max since last take
    std::atomic<double> limiterGrDb{0};              // max since last take
    std::atomic<double> clipPct{0};                  // % of samples the clipper changed, last block
    std::atomic<double> inPeakDbfs{-200};            // input peak, max since last take
    std::atomic<double> outPeakPct{0};               // output peak as % of 100 % modulation, max since last take
    std::atomic<long> safetyClips{0};                // samples the final safety clamp touched (should stay 0)
    ProcMeters() { for (auto &b : bandGrDb) b = 0; }
};

class Processor {
public:
    static constexpr double FULL = 1.0 / 0.608;      // encoder input for 100 % audio modulation (libJMPX)
    Processor(int rate, int /*maxFrames: not needed (blocks are processed in place), kept for the callers*/);
    ~Processor();
    void configure(const ProcSettings &s);           // not real-time safe (allocates); call before processing, never mid-run
    void process(double *io, int frames);            // interleaved stereo, in place; audio thread, real-time safe
    int latencyFrames() const;                       // samples at 192 kHz: FIR delay 255 + FFT block 2048 + limiter 287 = 2590 (13.5 ms)
    double ceiling() const { return ceil_; }
    ProcMeters meters;
    double takeMax(std::atomic<double> &a, double reset) { return a.exchange(reset); }

    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
        inline double run(double x) { double y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
        void reset() { z1 = z2 = 0; }
        static Biquad design(const std::string &type, double fs, double f, double gainDb, double q);
        double magDb(double fs, double f) const;     // response, for tests
    };

private:
    struct Comp {   // one band's detector and gain computer
        double aAtt, aRel, env = 0, gPrev = 1, gNext = 1, grDb = 0;
    };
    void tick(int n);                                // control-rate updates (AGC, compressor gains) for the next n samples
    // configure() steps (not real-time safe: they allocate)
    void designFilters(const ProcSettings &s);       // gains, high-pass, EQ, AGC, pre-emphasis coefficients
    void designMultiband(const ProcSettings &s);     // LR4 crossovers, allpass compensation, per-band compressors
    void designLowpassFir(const ProcSettings &s);    // the 511-tap Kaiser low-pass
    void resetLimiter(const ProcSettings &s);        // look-ahead limiter state
    // process() tail, once per block, in order: the limiter returns what publishMeters() reports
    struct LimiterStats { double gMin, outPk; long safety; };   // lowest limiter gain, output peak, samples the safety clamp touched
    LimiterStats runLookaheadLimiter(double *io, int frames);
    void publishMeters(int frames, double inPk, long clipped, const LimiterStats &lim);

    const int rate_;
    ProcSettings s_;
    double inGain_ = 1, drive_ = 1, ceil_ = FULL, clipT_ = FULL;
    // high-pass, EQ (per channel)
    std::vector<Biquad> hpf_[2], eq_[2];
    // AGC
    double agcPow_ = 0, agcA_ = 0, agcG_ = 0 /* dB */, agcLin_ = 1, gatePow_ = 0, gateA_ = 0;
    // multiband: per crossover k: LR4 low (2 biquads) and high (2 biquads) per channel; allpass compensation
    struct Xover { Biquad lp[2][2], hp[2][2]; };
    std::vector<Xover> xo_;
    std::vector<std::vector<Biquad>> ap_[2];         // ap_[ch][band] = allpasses for crossovers above the band
    std::vector<Comp> comp_;
    // pre-emphasis (same coefficients as libJMPX at 192 kHz)
    double pa0_ = 1, pa1_ = 0, pb1_ = 0, px_[2] = {0, 0}, py_[2] = {0, 0};
    // low-pass FIR (libJMPX's FFT convolution)
    struct Fir; std::unique_ptr<Fir> fir_;
    // look-ahead limiter
    int L_ = 288;                                    // look-ahead, samples (1.5 ms)
    std::vector<double> dly_;                        // delay line, 2*L_
    std::vector<double> minQv_; std::vector<int> minQi_; int qh_ = 0, qt_ = 0;   // monotonic min-queue (ring)
    std::vector<double> box_; double boxSum_ = 0; int boxPos_ = 0;
    double relC_ = 0, r_ = 1; long n_ = 0; int dpos_ = 0;
};

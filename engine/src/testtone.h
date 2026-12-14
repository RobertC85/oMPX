// testtone.h: calibration tones for the transmitter, put on air from the web UI (admins only).
//
//   audio      a sine or square wave as program audio, after the processor and before the stereo encoder, so it goes
//              through the encoder with pilot and RDS like programme does (level and channel balance, separation,
//              pre-emphasis checks). Level: % of 100 % audio modulation (Processor::FULL).
//   composite  the composite itself, instead of the encoder's output: a pure tone at any frequency up to about 90 kHz,
//              no pilot, no RDS. For setting the transmitter's input level against digital full scale, and the Bessel
//              carrier null: the carrier vanishes when the peak deviation = 2.405 x the modulating frequency (first
//              null; 5.520, 8.654, 11.792 ... for the next ones). Level: % of digital full scale composite.
//   Waveforms: sine, square, sweep (a repeating logarithmic sine sweep between two frequencies: broad frequency
//   response) and twotone (two sines at a chosen amplitude ratio: intermodulation, e.g. SMPTE 60 Hz + 7 kHz at 4:1 or
//   14 + 15 kHz). A two-tone signal is scaled so its PEAK equals the level, whatever the ratio.
//   The [output] gain_db trim is applied afterwards in both modes, as on air.
//
// Safety: a tone replaces the programme on air. It fades in and out over 50 ms (no click, no splatter), always stops by
// itself after its duration (capped by [testtone] max_minutes), and the web UI and kiosk show a banner while it runs.
// Threads: start()/stop()/status() on the main thread; beginBlock()/apply*() on the audio thread only; the
// parameters are atomics, so changing them while it runs is safe (the audio thread picks them up block by block).
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <QJsonObject>
#include <QString>

class TestTone {
public:
    enum Mode { Off = 0, Audio = 1, Composite = 2 };
    enum Wave { Sine = 0, Square = 1, Sweep = 2, TwoTone = 3 };
    enum Chan { Left = 0, Right = 1, Both = 2 };

    TestTone(int rate, double blockS) : rate_(rate), blockS_(blockS) {}

    // main thread: "" = started (or changed while running), else why not. mode: audio | composite
    // hz2: the sweep's end or the second tone; ratio: second / first amplitude (two-tone); sweepS: seconds per sweep
    QString start(const QString &mode, const QString &wave, double hz, double levelPct, const QString &chan, double seconds, double maxSeconds,
                  double hz2 = 0, double ratio = 1, double sweepS = 10) {
        const int m = mode == "audio" ? Audio : mode == "composite" ? Composite : Off;
        if (m == Off) return "mode: audio or composite";
        const int w = wave == "sine" ? Sine : wave == "square" ? Square : wave == "sweep" ? Sweep : wave == "twotone" ? TwoTone : -1;
        if (w < 0) return "wave: sine, square, sweep or twotone";
        const int c = chan == "left" ? Left : chan == "right" ? Right : chan == "both" ? Both : -1;
        if (m == Audio && c < 0) return "channel: left, right or both";
        const double maxHz = m == Audio ? 15000 : 0.47 * rate_;
        if (!(hz >= (m == Audio ? 20 : 1) && hz <= maxHz)) return QString("frequency: %1 to %2 Hz").arg(m == Audio ? 20 : 1).arg(maxHz, 0, 'f', 0);
        if (w == Sweep || w == TwoTone) {
            if (!(hz2 >= (m == Audio ? 20 : 1) && hz2 <= maxHz)) return QString("second frequency: %1 to %2 Hz").arg(m == Audio ? 20 : 1).arg(maxHz, 0, 'f', 0);
            if (std::fabs(hz2 - hz) < 1) return "the two frequencies must differ";
        }
        if (w == TwoTone && !(ratio >= 0.05 && ratio <= 20)) return "ratio: 0.05 to 20 (second tone / first tone)";
        if (w == Sweep && !(sweepS >= 1 && sweepS <= 600)) return "sweep time: 1 to 600 s";
        if (!(levelPct >= 0 && levelPct <= 100)) return "level: 0 to 100 %";
        if (!(seconds >= 1 && seconds <= maxSeconds)) return QString("duration: 1 to %1 s").arg(maxSeconds, 0, 'f', 0);
        hz2_.store(w == Sweep || w == TwoTone ? hz2 : hz); ratio_.store(ratio); sweepS_.store(sweepS);
        hz_.store(hz); level_.store(levelPct / 100.0); wave_.store(w); chan_.store(c < 0 ? Both : c);
        blocksLeft_.store((long)(seconds / blockS_));
        mode_.store(m, std::memory_order_release);
        return QString();
    }
    void stop() { mode_.store(Off, std::memory_order_release); }

    QJsonObject status() const {
        const int m = mode_.load();
        static const char *modes[] = {"off", "audio", "composite"}, *waves[] = {"sine", "square", "sweep", "twotone"}, *chans[] = {"left", "right", "both"};
        return QJsonObject{{"active", m != Off}, {"mode", modes[m]}, {"wave", waves[wave_.load()]}, {"hz", hz_.load()}, {"hz2", hz2_.load()}, {"ratio", ratio_.load()}, {"sweep_s", sweepS_.load()}, {"cur_hz", m != Off ? curHz_.load() : 0.0},
                           {"level_pct", level_.load() * 100}, {"channel", chans[chan_.load()]},
                           {"remaining_s", m != Off ? std::max(0L, blocksLeft_.load()) * blockS_ : 0.0}};
    }

    // ---- audio thread
    // Once per block, first: follows the requested mode, counts the duration down, decides what is fading in or out.
    void beginBlock() {
        int want = mode_.load(std::memory_order_acquire);
        if (want != Off && blocksLeft_.fetch_sub(1) <= 0) { mode_.store(Off); want = Off; }   // time is up: stop by itself
        if (cur_ == want) target_ = want != Off ? 1.0 : 0.0;
        else if (cur_ == Off) { cur_ = want; target_ = 1.0; blend_ = 0; phase_ = 0; phase2_ = 0; sweepU_ = 0; }          // starting
        else { target_ = 0.0; if (blend_ <= 0) { cur_ = want; target_ = want != Off ? 1.0 : 0.0; phase_ = 0; } }   // fade the old one out first
        if (cur_ != Off && want == Off && blend_ <= 0) cur_ = Off;
    }
    // After the processor, before the encoder: x = N stereo frames of programme, fullScale = Processor::FULL.
    void applyAudio(double *x, int frames, double fullScale) {
        if (cur_ != Audio) return;
        const int ch = chan_.load(std::memory_order_relaxed);
        run(frames, fullScale, [&](int i, double b, double t) {
            x[2 * i]     = x[2 * i] * (1 - b) + (ch != Right ? t : 0.0) * b;
            x[2 * i + 1] = x[2 * i + 1] * (1 - b) + (ch != Left ? t : 0.0) * b;
        });
    }
    // After the encoder: x = N stereo frames of composite. The right channel follows [output] right_channel.
    void applyComposite(double *x, int frames, bool rightIsComposite) {
        if (cur_ != Composite) return;
        run(frames, 1.0, [&](int i, double b, double t) {
            x[2 * i] = x[2 * i] * (1 - b) + t * b;
            if (rightIsComposite) x[2 * i + 1] = x[2 * i];
        });
    }

private:
    template <class F> void run(int frames, double scale, F put) {
        const int wave = wave_.load(std::memory_order_relaxed);
        const double f1 = hz_.load(std::memory_order_relaxed), f2 = hz2_.load(std::memory_order_relaxed);
        const double amp = level_.load(std::memory_order_relaxed) * scale;
        const double slew = 1.0 / (0.05 * rate_);                                  // 50 ms fade
        const double ratio = ratio_.load(std::memory_order_relaxed), a1 = 1.0 / (1.0 + ratio), a2 = ratio / (1.0 + ratio);   // two-tone: peak = level
        const double sweepStep = 1.0 / (sweepS_.load(std::memory_order_relaxed) * rate_), lr = std::log(f2 / f1);
        double inc = f1 / rate_;
        for (int i = 0; i < frames; i++) {
            blend_ += blend_ < target_ ? std::min(slew, target_ - blend_) : -std::min(slew, blend_ - target_);
            double s;
            if (wave == Square) {
                s = phase_ < 0.5 ? 1.0 : -1.0;                                    // band-limited edges (PolyBLEP)
                s += blep(phase_, inc) - blep(std::fmod(phase_ + 0.5, 1.0), inc);
            } else if (wave == TwoTone) {
                s = a1 * std::sin(2 * M_PI * phase_) + a2 * std::sin(2 * M_PI * phase2_);
                phase2_ += f2 / rate_; if (phase2_ >= 1.0) phase2_ -= 1.0;
            } else s = std::sin(2 * M_PI * phase_);
            if (wave == Sweep) {                                                  // f1 -> f2 on a log scale, then again; the phase never jumps
                inc = f1 * std::exp(lr * sweepU_) / rate_;
                sweepU_ += sweepStep; if (sweepU_ >= 1.0) sweepU_ -= 1.0;
            }
            phase_ += inc; if (phase_ >= 1.0) phase_ -= 1.0;
            put(i, blend_, s * amp);
        }
        curHz_.store(wave == Sweep ? inc * rate_ : f1, std::memory_order_relaxed);
    }
    static double blep(double t, double dt) {
        if (t < dt) { t /= dt; return t + t - t * t - 1.0; }
        if (t > 1.0 - dt) { t = (t - 1.0) / dt; return t * t + t + t + 1.0; }
        return 0.0;
    }

    const int rate_; const double blockS_;
    std::atomic<int> mode_{Off}, wave_{Sine}, chan_{Both};
    std::atomic<double> hz_{1000}, hz2_{1000}, ratio_{1}, sweepS_{10}, level_{0}, curHz_{0};
    std::atomic<long> blocksLeft_{0};
    int cur_ = Off; double target_ = 0, blend_ = 0, phase_ = 0, phase2_ = 0, sweepU_ = 0;   // audio thread only
};

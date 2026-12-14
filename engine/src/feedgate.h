// feedgate.h: stop and resume the composite feed to one exciter output, without stopping anything else.
//
// An "output" is one channel of the sound card's stereo output: output 0 = "main" (left, always present), output 1 =
// "second" (right; present only when [output] right_channel=mpx, i.e. a second exciter is fed the composite from the
// right channel). Stopping an output fades its composite to silence over 50 ms (no click, no splatter) and leaves the
// other output, the engine, the web UI, the scope, the listen feed and everything else running. A stopped output
// carries no pilot and no RDS either: the exciter is left with an unmodulated carrier (or none, depending on its
// squelch), so use it on purpose.
//
// Safety: the state is deliberately NOT remembered. After any engine restart every output is live again, so a watchdog
// restart can never leave the station silent. Stop and resume are logged by the caller with who asked.
// Threads: setRunning()/status() on the main thread; apply() on the audio thread only.
#pragma once
#include <algorithm>
#include <atomic>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

class FeedGate {
public:
    enum { MAXOUT = 2 };                       // an enum, not a constexpr int: std::min would odr-use a static member (C++14)
    FeedGate(int rate, int outputs) : rate_(rate), n_(std::max(1, std::min((int)MAXOUT, outputs))) {}

    int outputs() const { return n_; }
    static const char *id(int i) { return i == 0 ? "main" : "second"; }
    static int indexOf(const QString &id) { return id == "main" ? 0 : id == "second" ? 1 : -1; }

    // main thread. false = no such output. Returns the previous state through `was`.
    bool setRunning(int i, bool run, bool *was = nullptr) {
        if (i < 0 || i >= n_) return false;
        const bool prev = run_[i].exchange(run);
        if (was) *was = prev;
        if (prev != run) since_[i] = QDateTime::currentDateTimeUtc();
        return true;
    }
    bool running(int i) const { return i >= 0 && i < n_ && run_[i].load(); }
    bool anyStopped() const { for (int i = 0; i < n_; i++) if (!run_[i].load()) return true; return false; }

    QJsonObject status() const {
        QJsonArray a;
        for (int i = 0; i < n_; i++) {
            const bool on = run_[i].load();
            a.append(QJsonObject{{"id", id(i)}, {"name", i == 0 ? "Main exciter (left channel)" : "Second exciter (right channel)"},
                                 {"running", on}, {"since", on || !since_[i].isValid() ? QString() : since_[i].toString(Qt::ISODate)}});
        }
        return QJsonObject{{"outputs", a}, {"any_stopped", anyStopped()}};
    }

    // audio thread: x = frames of interleaved stereo composite, after the output gain, before the sound card
    void apply(double *x, int frames) {
        const double step = 1.0 / (0.05 * rate_);                        // 50 ms fade
        for (int o = 0; o < n_; o++) {
            const double target = run_[o].load(std::memory_order_relaxed) ? 1.0 : 0.0;
            double &g = gain_[o];
            if (g == target) { if (target == 0.0) for (int i = 0; i < frames; i++) x[2 * i + o] = 0.0; continue; }   // steady: muted or untouched
            for (int i = 0; i < frames; i++) {
                g += g < target ? std::min(step, target - g) : -std::min(step, g - target);
                x[2 * i + o] *= g;
            }
        }
    }

private:
    const int rate_, n_;
    std::atomic<bool> run_[MAXOUT] = {{true}, {true}};
    double gain_[MAXOUT] = {1.0, 1.0};                                   // audio thread only
    QDateTime since_[MAXOUT];                                            // main thread only
};

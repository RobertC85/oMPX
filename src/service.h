// SCA / DSCA audio services (Phase 5). Each service has its own primary and backup audio and its own failover,
// independent of the main program and of the other service. A switch changes only that service's audio: the
// composite, the SCA modulator and the DSCA modem keep running, so receivers stay locked.
//
// Services run at 48 kHz in blocks of Mpx::SCA_FRAMES (60 ms = exactly one Opus frame of DSCA audio), so a DSCA
// switch always starts on a codec-frame boundary. Sources:
//   stream   its own network stream (its own decoder thread and reconnects)
//   input    a tap on the main program's sound-card input ([backup] type=alsa, e.g. the Juli@): left, right or mix.
//            The card can be opened only once, and only one hardware clock can pace the engine, so services share it.
//   tone     test tones; silence
// Decimate4 is small and runs on the audio thread, so it stays inline here. ServicePath is implemented in service.cpp.
//
// Threads: ServicePath::process() runs on the audio thread, once per block, real-time safe (buffers sized in the
// constructor); its Failover event callback also runs there, on a switch only (a documented exception). poll(),
// status() and the setters run on the main thread. Its StreamInputs have their own decoder threads (48 kHz, 2 s buffer
// by default). Atomics carry the status to the main thread; reason_ and lastSwitch_ are guarded by m_.
#pragma once
#include <QJsonObject>
#include <QString>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>
#include "audio_io.h"
#include "config.h"
#include "failover.h"
#include "stream_input.h"

// 192 kHz stereo -> 48 kHz stereo, low-pass at 16 kHz (more than either service uses), 63-tap windowed sinc.
// 16 kHz sits below the 24 kHz output Nyquist with room for the short filter's transition band; a longer filter
// would cost CPU on the audio thread for no benefit to 3.5 kHz SCA or voice-grade DSCA audio. History carries across blocks.
class Decimate4 {
public:
    Decimate4() {
        const int m = T / 2; double g = 0;
        for (int k = 0; k < T; k++) {
            const double t = k - m, fc = kCutoffHz / 192000.0;
            h_[k] = (t == 0 ? 2 * fc : sin(2 * M_PI * fc * t) / (M_PI * t)) * (0.54 - 0.46 * cos(2 * M_PI * k / (T - 1)));
            g += h_[k];
        }
        for (double &v : h_) v /= g;
        hist_.assign(2 * T, 0.0);
    }
    // in: frames4 = 4 x outFrames stereo frames at 192 kHz; out: outFrames stereo frames at 48 kHz
    void process(const double *in, double *out, int outFrames) {
        buf_.resize((size_t)2 * (T + 4 * outFrames));
        std::copy(hist_.begin(), hist_.end(), buf_.begin());
        std::copy(in, in + 8 * outFrames, buf_.begin() + 2 * T);
        for (int o = 0; o < outFrames; o++) {
            const double *x = buf_.data() + 2 * (4 * o + 4);   // newest input sample at index T-1 of the window
            double l = 0, r = 0;
            for (int k = 0; k < T; k++) { l += h_[k] * x[2 * k]; r += h_[k] * x[2 * k + 1]; }
            out[2 * o] = l; out[2 * o + 1] = r;
        }
        std::copy(buf_.end() - 2 * T, buf_.end(), hist_.begin());
    }
private:
    static constexpr int T = 63;                 // taps
    static constexpr double kCutoffHz = 16000.0; // -6 dB point, well above the SCA (3.5 kHz) and the DSCA voice audio
    double h_[T]; std::vector<double> hist_, buf_;
};

class ServicePath {
public:
    static constexpr int RATE = 48000;
    using EventFn = std::function<void(const QString &event, const QJsonObject &fields)>;

    ServicePath(const QString &name, const Config::Svc &c, int frames, EventFn ev);
    ~ServicePath();

    bool needsInput() const { return c_.primary.type == "input" || c_.backup.type == "input"; }
    std::string desc(int i) const;
    void start(const std::string &userAgent);

    // Audio thread, once per block. input48: the main sound-card input decimated to 48 kHz (or nullptr).
    // Returns the service's stereo audio (frames_ frames at 48 kHz).
    const double *process(const double *input48);

    // main thread
    bool onPrimary() const { return active_.load() == Failover::Primary; }
    std::string activeTitle();   // metadata of the source on air, if it has any
    bool activeHasMetadata() const { return end_[onPrimary() ? 0 : 1].stream != nullptr; }
    void poll();                 // once a second: stream connection events, like the main program's
    QJsonObject status();
    long switches() const { return switches_.load(); }
    void setMode(Failover::Mode m) { fo_.setMode(m); }
    Failover::Mode mode() const { return fo_.mode(); }

private:
    static FailoverSettings fs(const Config::Svc &c);
    struct End { const Config::Src *c = nullptr; std::unique_ptr<StreamInput> stream; std::unique_ptr<Source> gen; int lastState = -1; long lastTitle = 0; };
    QString name_; Config::Svc c_; int frames_; EventFn ev_; Failover fo_;
    End end_[2];
    std::vector<double> pbuf_, bbuf_, out_;
    std::atomic<int> active_{Failover::Backup}; std::atomic<long> switches_{0};
    std::atomic<double> primaryDbfs_{-200}, healthyFor_{0}, silentFor_{0}, peak_{0};
    std::mutex m_; std::string reason_ = "start-up"; double lastSwitch_ = 0;
};

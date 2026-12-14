// Main-program source selection: primary (normally the stream) with automatic failover to the backup
// (normally the Juli@ analog input) and failback after the primary has been healthy for a set time.
// Runs inside the audio thread, once per block. Switches are crossfaded so they don't click.
// Manual selection (Phase 6, from the web UI): auto (the above), or hold the primary or the backup on air whatever
// their health. Holding the primary while it has no audio means dead air; the status shows the primary's state.
//
// Thread: process() runs on the audio thread, once per block, for the main program (192 kHz, main.cpp) and for each
// SCA/DSCA service (48 kHz, ServicePath). setMode() may come from any thread (atomic). The EventFn runs on the audio
// thread, on a switch only (a documented exception: it logs and writes the event log).
// Header-only on purpose: tests/failover_sim.cpp builds against it with nothing else.
// Units: seconds for the delays and timers, ms for the crossfade, dBFS for levels.
#pragma once
#include <atomic>
#include <cmath>
#include <functional>
#include <string>

// A stream's buffer counts as "ok" for failback at this share of its target. Below it, a stream that arrives slower
// than real time drains while still looking healthy, fails back and drops out again (flapping). One definition for
// the main program (main.cpp) and the services (service.cpp).
static constexpr double kFailbackMinBufferFraction = 0.5;

struct FailoverSettings {
    double failbackDelayS = 30;      // primary must be continuously healthy this long before switching back
    double crossfadeMs = 200;
    double silenceDbfs = -50;        // primary quieter than this counts as silent...
    // ...for this long -> unhealthy. 0 = silence detection off. The code default is 0 on purpose: a bare
    // `--check-config`, --bench or a synthetic run (a tone, or silence as the backup) must not trip a silence
    // failover. The on-air config (etc/ompxd.conf) sets 15 s for the main program; services keep it off.
    double silenceTimeoutS = 0;
};

class Failover {
public:
    enum Active { Primary = 0, Backup = 1 };
    enum Mode { Auto = 0, HoldPrimary = 1, HoldBackup = 2 };
    static const char *modeName(int m) { return m == HoldPrimary ? "primary" : m == HoldBackup ? "backup" : "auto"; }
    // any thread; takes effect at the next block
    void setMode(Mode m) { mode_.store(m); }
    Mode mode() const { return (Mode)mode_.load(); }
    using EventFn = std::function<void(const std::string &event, const std::string &from, const std::string &to, const std::string &reason)>;

    Failover(const FailoverSettings &s, int rate, EventFn ev) : s_(s), rate_(rate), ev_(std::move(ev)) {}

    // Decides which side is on air and mixes the block. Down (primary -> backup) is immediate; up needs the primary
    // healthy for failbackDelayS (flap guard) unless it is the first switch at start-up.
    // p, b: stereo blocks of `frames`; pGot = real primary frames in p (rest are zeros); out may alias neither.
    // primaryBufferOk: for a stream, its buffer is at least half full. Only then does healthy time count toward
    // failback; otherwise a stream arriving slower than real time drains its buffer while looking "healthy",
    // fails back, and drops out again moments later.
    void process(const double *p, int pGot, const double *b, double *out, int frames, bool primaryConnected, bool primaryBufferOk = true) {
        const double blockS = (double)frames / rate_;
        double e = 0; for (int i = 0; i < 2 * pGot; i++) e += p[i] * p[i];
        primaryDbfs_ = pGot ? 10 * log10(e / (2.0 * pGot) + 1e-20) + 3.01 : -200;   // +3 dB: sine peak = 0 dBFS reads 0
        silentFor_ = (pGot == frames && primaryDbfs_ < s_.silenceDbfs) ? silentFor_ + blockS : 0;
        const bool silent = s_.silenceTimeoutS > 0 && silentFor_ >= s_.silenceTimeoutS;
        const bool healthy = pGot == frames && !silent;
        // A partial block means the buffer just ran dry; say so even when the stream is also reconnecting.
        std::string why = pGot > 0 && pGot < frames ? (primaryConnected ? "primary underrun" : "primary buffer ran out while reconnecting")
                        : !primaryConnected ? "primary not connected" : pGot < frames ? "primary has no audio"
                        : silent ? "primary silent" : "";

        const int mode = mode_.load();
        if (mode != appliedMode_) {   // a manual change (or back to auto): switch at once, no failback delay
            appliedMode_ = mode;
            if (mode == HoldPrimary) switchTo(Primary, "manual: primary held on air");
            else if (mode == HoldBackup) switchTo(Backup, "manual: backup held on air");
            else if (active_ == Backup && healthy && primaryBufferOk) switchTo(Primary, "manual: back to automatic, primary healthy");
            else if (active_ == Primary && !healthy) switchTo(Backup, "manual: back to automatic, " + why);
            first_ = false;
        }
        if (mode == HoldPrimary || mode == HoldBackup) {
            healthyFor_ = healthy && primaryBufferOk ? healthyFor_ + blockS : 0;   // still shown in the status
        } else if (active_ == Primary && !healthy) {
            switchTo(Backup, why);
        } else if (active_ == Backup) {
            healthyFor_ = healthy && primaryBufferOk ? healthyFor_ + blockS : 0;
            if (healthy && primaryBufferOk && (first_ || healthyFor_ >= s_.failbackDelayS))
                switchTo(Primary, first_ ? "primary ready at start-up" : "primary healthy for " + fmt(healthyFor_) + " s");
        }
        // Crossfade gain g: 1 = primary. Linear in amplitude, moving by `step` per sample: out = g*p + (1-g)*b.
        // Linear because the two sources are usually the same programme (correlated), where a linear fade keeps the
        // sum constant; a constant-power fade would bump +3 dB mid-fade. It smooths a planned switch (largest
        // output step 0.008 in failover_sim with 200 ms) but cannot hide a hard cut: a stream that dies abruptly
        // has no audio after the cut to fade from, so the fade-out only covers what the buffer still holds.
        const double target = active_ == Primary ? 1.0 : 0.0, step = 1000.0 / (std::max(1.0, s_.crossfadeMs) * rate_);
        for (int i = 0; i < frames; i++) {
            if (g_ < target) g_ = std::min(target, g_ + step); else if (g_ > target) g_ = std::max(target, g_ - step);
            out[2 * i] = g_ * p[2 * i] + (1 - g_) * b[2 * i];
            out[2 * i + 1] = g_ * p[2 * i + 1] + (1 - g_) * b[2 * i + 1];
        }
    }
    Active active() const { return active_; }
    bool backupAudible() const { return active_ == Backup || g_ < 1.0; }   // on air, or still in a crossfade
    long switches() const { return switches_; }
    double healthyFor() const { return healthyFor_; }
    double primaryDbfs() const { return primaryDbfs_; }
    double silentFor() const { return silentFor_; }
    const std::string &lastReason() const { return reason_; }

private:
    static std::string fmt(double v) { char b[32]; snprintf(b, sizeof b, "%.0f", v); return b; }
    void switchTo(Active a, const std::string &why) {
        if (a == active_) return;
        static const char *n[] = {"primary", "backup"};
        ev_(a == Backup ? "failover" : "failback", n[active_], n[a], why);
        active_ = a; reason_ = why; healthyFor_ = 0; first_ = false; switches_++;
    }
    FailoverSettings s_; int rate_; EventFn ev_;
    Active active_ = Backup;        // start on backup until the primary has buffered
    bool first_ = true;             // first primary-ready switch at start-up has no failback delay
    double g_ = 0, healthyFor_ = 0, silentFor_ = 0, primaryDbfs_ = -200;
    long switches_ = 0; std::string reason_ = "start-up";
    std::atomic<int> mode_{Auto}; int appliedMode_ = Auto;
};

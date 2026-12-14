// Composite generator: wraps JMPX's libJMPX encoder (MIT) without its sound-card layer.
// Processes fixed blocks of BLOCK_FRAMES at 192 kHz (= one 60 ms Opus frame of DSCA audio at 48 kHz).
// Phase 5: analog SCA is ompxd's own FM subcarrier modulator (libJMPX can run only one of SCA or DSCA), so both
// can be on air together; DSCA stays libJMPX's modem.
//
// Threads: configure() runs on the main thread before the audio thread starts. process() runs on the audio thread
// (real-time safe apart from the documented DSCA callback exception in CLAUDE.md). setRT/setPS/setCT/sendDscaRds
// run on the main (Qt) thread, because libJMPX builds RDS groups and runs its queued signals there. Meters
// (takePeak, overs, takeScaClipPct) are atomics.
//
// Block size, one decision in three places: BLOCK_FRAMES (192 kHz) = SCA_FRAMES (48 kHz) x 4 = 60 ms = exactly one
// 2880-sample Opus frame. A DSCA source switch (crossfaded upstream) therefore always lands on a codec-frame
// boundary, and the engine's audio clock, RDS PS timing and test waits all count these 60 ms blocks. Never change
// one of RATE / SCA_FRAMES / the Opus frame alone.
//
// DSCA event barrier: libJMPX's OQPSK modulator asks for data through *queued* Qt signals that only run on the main
// thread. With DSCA on, the audio loop does one Qt::BlockingQueuedConnection no-op per block (needsEventBarrier) so
// those signals run once per block, in step with the audio. Cost: if the main thread is busy (big log tail, config
// save), that block waits and can be late. This is one of the documented audio-thread exceptions; do not add more.
#pragma once
#include <QObject>
#include <atomic>
#include <memory>
#include <vector>
#include "config.h"

class JMPXEncoder;
struct ScaMod;

class Mpx {
public:
    static constexpr int RATE = 192000;
    static constexpr int SCA_FRAMES = 2880;                     // 60 ms at 48 kHz
    static constexpr int BLOCK_FRAMES = SCA_FRAMES * RATE / 48000;
    static constexpr int BLOCK_MS = BLOCK_FRAMES * 1000 / RATE;    // 60: the engine's audio clock ticks in these
    static_assert(BLOCK_MS * RATE == BLOCK_FRAMES * 1000, "the block is a whole number of milliseconds (audio clock, RDS PS timing)");
    explicit Mpx(QObject *parent);
    ~Mpx();
    void configure(const Config &c);
    // in: stereo program audio (BLOCK_FRAMES frames), out: stereo composite. Called from the audio thread.
    // dsca48 / sca48: the services' stereo audio at 48 kHz (SCA_FRAMES frames), or nullptr for silence.
    void process(const double *in, double *out, const double *dsca48 = nullptr, const double *sca48 = nullptr);
    // DSCA's modulator asks for more data through queued Qt signals on the encoder's (main) thread;
    // the audio thread must let those run once per block.
    bool needsEventBarrier() const { return dsca_ && !bypass_; }
    QObject *qobject();
    void setRT(const QString &rt);   // main (Qt) thread only: libJMPX builds RDS groups there
    void setCT(bool on);
    void setPS(const QString &ps);
    // RT+ (needs libJMPX patched with patches/libJMPX-rtplus.patch; rtPlusSupported() says whether this build has it). Main thread.
    static bool rtPlusSupported();
    void setRtPlusTags(bool running, int ct1, int start1, int len1, int ct2, int start2, int len2);   // main thread; 8 characters (padded); starts a fresh PS cycle
    bool psPending() const;          // main thread: no group of the PS last set has been built yet
    void sendDscaRds(const QString &ps, const QString &rt);   // main thread: one PS/RT packet into the DSCA stream
    bool compositeClipper() const { return compClip_; }
    // composite peak since the last call (|x|, 1.0 = digital full scale), and samples above full scale since start
    double takePeak() { return peak_.exchange(0); }
    long overs() const { return overs_.load(); }
    // SCA modulator meters: share of 48 kHz samples clipped by the deviation limiter, since the last call
    double takeScaClipPct();
private:
    // configure() steps, in this order (TECHSPEC section 4)
    void configureLevelsAndRds(const Config &c);
    void configureDsca(const Config &c);
    void activateDspWithoutSoundCard(const Config &c);   // the JMPXEncoder::Active(true) replica, with the pthis/pnext fix
    void configureSca(const Config &c);
    void guardAndMeterComposite(double *out, double inPk);   // audio thread, last step of process()
    std::atomic<double> peak_{0}; std::atomic<long> overs_{0}; long blockNo_ = 0, overBlocks_ = 0;
    JMPXEncoder *enc_; bool bypass_ = false; bool dsca_ = false, sca_ = false; bool rightSilent_ = false, compClip_ = false;
    std::vector<short> dscaPcm_;
    std::unique_ptr<ScaMod> scaMod_;
};

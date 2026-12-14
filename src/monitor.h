// monitor.h: listen to the station from the web UI. The audio thread hands the chosen audio to push(); the main thread
// (a 20 ms timer) pipes it as float32 to an `ffmpeg` child, which resamples, encodes (MP3 or Opus) and sends it to an
// Icecast mount. ompxd's web server proxies that mount to logged-in browsers as /listen.mp3.
//
// Threads: push() and wants() belong to the audio thread, everything else to the main thread. The audio thread only
// stores floats into a ring and moves one counter: no lock, no allocation, no wait. If ffmpeg is slow, dies or is not
// installed, audio is dropped here and the on-air engine is not affected.
// Sources (chosen in the UI, any time; "test" is a 1 kHz tone from here, to check the path to the browser): program = the audio after the processor, as it modulates (100 % modulation =
// digital full scale); onair = the on-air source before processing; primary / backup = those inputs, whichever is on air.
#pragma once
#include <atomic>
#include <cstdint>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

struct MonitorSettings {
    QString ffmpeg = "ffmpeg", host = "127.0.0.1", mount = "/ompx-monitor.mp3", user = "source", password;
    QString codec = "mp3", name = "oMPX monitor";   // codec: mp3 | opus
    int port = 8000, kbps = 96;
};

class MonitorFeed : public QObject {
public:
    enum Source { Program = 0, OnAir = 1, Primary = 2, Backup = 3, Test = 4 };   // Test: a 1 kHz tone made here, to check the way to the browser
    static const char *sourceName(int s);
    static int sourceFromName(const QString &name);   // -1 = unknown

    MonitorFeed(const MonitorSettings &s, int sampleRate, int initialSource, QObject *parent = nullptr);
    ~MonitorFeed() override;

    void start();                                     // main thread: launch ffmpeg and keep it running
    void stop();
    bool setSource(const QString &name);              // false = unknown source name
    QJsonObject status() const;
    QStringList ffmpegArgs() const;                   // public so a test can show the command line

    // audio thread
    bool wants(int source) const { return on_.load(std::memory_order_relaxed) && sel_.load(std::memory_order_relaxed) == source; }
    void push(const double *interleaved, int frames, double gain);   // stereo, `frames` frames

private:
    static constexpr uint64_t kRingSize = 1u << 20;   // floats: 2.7 s of 192 kHz stereo; a power of two for the mask
    static constexpr qint64 kMaxPipeBacklog = 8 * 1024 * 1024;   // ffmpeg this far behind: drop, don't grow
    void launch();
    void tick();
    void onFinished(int code, QProcess::ExitStatus st);

    MonitorSettings s_;
    int rate_;
    std::atomic<int> sel_;
    std::atomic<bool> on_{false};                     // ffmpeg is running: the audio thread only pushes then
    std::atomic<uint64_t> wr_{0};                     // floats written
    std::atomic<float> *ring_;
    uint64_t rd_ = 0;                                 // main thread: floats consumed
    QProcess proc_;
    QTimer tickTimer_, restartTimer_;
    QElapsedTimer up_;
    QString lastError_;
    int fails_ = 0;
    bool wantRun_ = false;
    quint64 droppedFloats_ = 0, sentBytes_ = 0;
    // what is being sent, for the UI: the peak of the last second, so "silent engine audio" and "no sound in the browser" can be told apart
    float winPeak_ = 0, lastPeak_ = 0; qint64 winStartMs_ = 0;
    QElapsedTimer clock_;
    double testPhase_ = 0; qint64 testFrames_ = 0, testStartMs_ = -1;
    void meter(float peak);
};

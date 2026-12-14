#include "monitor.h"
#include <algorithm>
#include <cmath>
#include <QStandardPaths>
#include <QUrl>
#include "log.h"

namespace {
const char *kNames[] = {"program", "onair", "primary", "backup", "test"};
constexpr int kSources = 5;
constexpr int kTickMs = 20, kRestartMinS = 5, kRestartMaxS = 60, kLiveAfterMs = 3000;
}

const char *MonitorFeed::sourceName(int s) { return (s >= 0 && s < kSources) ? kNames[s] : "?"; }
int MonitorFeed::sourceFromName(const QString &n) {
    for (int i = 0; i < kSources; i++) if (n == kNames[i]) return i;
    return -1;
}

MonitorFeed::MonitorFeed(const MonitorSettings &s, int sampleRate, int initialSource, QObject *parent)
    : QObject(parent), s_(s), rate_(sampleRate), sel_(initialSource), ring_(new std::atomic<float>[kRingSize]()) {
    clock_.start();
    tickTimer_.setInterval(kTickMs);
    connect(&tickTimer_, &QTimer::timeout, this, [this] { tick(); });
    restartTimer_.setSingleShot(true);
    connect(&restartTimer_, &QTimer::timeout, this, [this] { launch(); });
    proc_.setProcessChannelMode(QProcess::SeparateChannels);
    proc_.setStandardOutputFile(QProcess::nullDevice());
    connect(&proc_, &QProcess::readyReadStandardError, this, [this] {
        const QList<QByteArray> lines = proc_.readAllStandardError().split('\n');
        for (const QByteArray &l : lines) {
            const QString t = QString::fromUtf8(l).trimmed();
            if (t.isEmpty()) continue;
            lastError_ = t.left(200);
            LOGW("monitor: ffmpeg: %s", qPrintable(lastError_));
        }
    });
    connect(&proc_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            on_ = false; lastError_ = "cannot run " + s_.ffmpeg + " (is ffmpeg installed?)";
            LOGE("monitor: %s", qPrintable(lastError_));
            onFinished(-1, QProcess::CrashExit);
        }
    });
    connect(&proc_, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this](int c, QProcess::ExitStatus st) { onFinished(c, st); });
}

MonitorFeed::~MonitorFeed() { stop(); delete[] ring_; }

QStringList MonitorFeed::ffmpegArgs() const {
    QStringList a{"-hide_banner", "-loglevel", "error", "-nostats",
                  "-f", "f32le", "-ar", QString::number(rate_), "-ac", "2", "-i", "pipe:0",
                  "-vn", "-ar", "48000", "-ac", "2"};
    if (s_.codec == "opus") a << "-c:a" << "libopus" << "-b:a" << QString::number(s_.kbps) + "k" << "-f" << "ogg" << "-content_type" << "audio/ogg";
    else a << "-c:a" << "libmp3lame" << "-b:a" << QString::number(s_.kbps) + "k" << "-f" << "mp3" << "-content_type" << "audio/mpeg";
    a << "-ice_name" << s_.name << "-ice_public" << "0" << "-password" << s_.password;
    // the user goes in the URL (percent-encoded); the password is an option so it is not part of the URL in logs
    const QString user = QString::fromUtf8(QUrl::toPercentEncoding(s_.user));
    a << "icecast://" + user + "@" + s_.host + ":" + QString::number(s_.port) + s_.mount;
    return a;
}

void MonitorFeed::start() { wantRun_ = true; tickTimer_.start(); launch(); }

void MonitorFeed::stop() {
    wantRun_ = false; on_ = false;
    tickTimer_.stop(); restartTimer_.stop();
    if (proc_.state() != QProcess::NotRunning) {
        proc_.closeWriteChannel();
        if (!proc_.waitForFinished(1500)) { proc_.terminate(); if (!proc_.waitForFinished(1500)) { proc_.kill(); proc_.waitForFinished(1000); } }
    }
}

void MonitorFeed::launch() {
    if (!wantRun_ || proc_.state() != QProcess::NotRunning) return;
    if (QStandardPaths::findExecutable(s_.ffmpeg).isEmpty()) {       // say so plainly instead of a bare "No such file"
        lastError_ = "cannot find the program " + s_.ffmpeg + " (sudo apt-get install ffmpeg)";
        LOGE("monitor: %s", qPrintable(lastError_));
        onFinished(-1, QProcess::CrashExit);
        return;
    }
    QStringList args = ffmpegArgs();
    QString prog = s_.ffmpeg;
    const QString nice = QStandardPaths::findExecutable("nice");   // the encoder never competes with the audio thread
    if (!nice.isEmpty()) { args.prepend(prog); args.prepend("10"); args.prepend("-n"); prog = nice; }
    lastError_.clear();
    rd_ = wr_.load(std::memory_order_acquire);
    LOGI("monitor: sending %s audio to icecast://%s:%d%s (%s, %d kb/s)", sourceName(sel_.load()), qPrintable(s_.host), s_.port, qPrintable(s_.mount), qPrintable(s_.codec), s_.kbps);
    up_.start();
    on_ = true;                      // before start(): a failed start clears it again from errorOccurred
    proc_.start(prog, args);
}

void MonitorFeed::onFinished(int code, QProcess::ExitStatus) {
    on_ = false;
    if (!wantRun_) return;
    // a run that lasted is not a failure streak
    fails_ = up_.isValid() && up_.elapsed() > 60000 ? 0 : fails_ + 1;
    const int delay = std::min(kRestartMaxS, kRestartMinS << std::min(fails_ - 1, 4));
    if (lastError_.isEmpty()) lastError_ = QString("ffmpeg exited with code %1").arg(code);
    LOGW("monitor: ffmpeg stopped (%s); trying again in %d s", qPrintable(lastError_), delay);
    restartTimer_.start(delay * 1000);
}

bool MonitorFeed::setSource(const QString &name) {
    const int s = sourceFromName(name);
    if (s < 0) return false;
    if (sel_.exchange(s) != s) LOGI("monitor: source is now %s", sourceName(s));
    return true;
}

void MonitorFeed::push(const double *x, int frames, double gain) {
    const uint64_t w = wr_.load(std::memory_order_relaxed);
    const int n = frames * 2;
    for (int i = 0; i < n; i++) ring_[(w + (uint64_t)i) & (kRingSize - 1)].store((float)(x[i] * gain), std::memory_order_relaxed);
    wr_.store(w + (uint64_t)n, std::memory_order_release);
}

void MonitorFeed::meter(float peak) {
    const qint64 now = clock_.elapsed();
    if (peak > winPeak_) winPeak_ = peak;
    if (now - winStartMs_ >= 1000) { lastPeak_ = winPeak_; winPeak_ = 0; winStartMs_ = now; }
}

void MonitorFeed::tick() {
    const uint64_t w = wr_.load(std::memory_order_acquire);
    if (proc_.state() != QProcess::Running || !on_.load()) { rd_ = w; testStartMs_ = -1; return; }   // nobody to send to: discard
    if (sel_.load() == Test) {                       // a tone made here, paced by the clock; the engine's audio is not used
        rd_ = w;
        const qint64 now = clock_.elapsed();
        if (testStartMs_ < 0) { testStartMs_ = now; testFrames_ = 0; }
        const qint64 want = (now - testStartMs_) * rate_ / 1000;
        qint64 n = want - testFrames_;
        if (n <= 0) return;
        if (n > rate_) { testFrames_ = want; return; }            // the timer stalled for a second: skip, don't burst
        QByteArray buf((int)(n * 8), Qt::Uninitialized);
        float *f = reinterpret_cast<float *>(buf.data());
        const double step = 2 * M_PI * 1000.0 / rate_;
        for (qint64 i = 0; i < n; i++) { const float v = (float)(0.3 * std::sin(testPhase_)); testPhase_ += step; if (testPhase_ > 2 * M_PI) testPhase_ -= 2 * M_PI; f[2 * i] = f[2 * i + 1] = v; }
        testFrames_ += n; sentBytes_ += (quint64)buf.size(); meter(0.3f);
        if (proc_.bytesToWrite() < kMaxPipeBacklog) proc_.write(buf);
        return;
    }
    testStartMs_ = -1;
    uint64_t avail = w - rd_;
    if (avail > kRingSize * 3 / 4 || proc_.bytesToWrite() > kMaxPipeBacklog) { droppedFloats_ += avail; rd_ = w; return; }   // too far behind: resync
    avail &= ~(uint64_t)1;                                                  // whole stereo frames
    if (!avail) { meter(0); return; }
    QByteArray buf((int)(avail * 4), Qt::Uninitialized);
    float *f = reinterpret_cast<float *>(buf.data());
    float peak = 0;
    for (uint64_t i = 0; i < avail; i++) {
        const float v = std::max(-1.0f, std::min(1.0f, ring_[(rd_ + i) & (kRingSize - 1)].load(std::memory_order_relaxed)));
        f[i] = v; if (std::fabs(v) > peak) peak = std::fabs(v);
    }
    meter(peak);
    if (wr_.load(std::memory_order_acquire) - rd_ > kRingSize) { droppedFloats_ += avail; rd_ = wr_.load(); return; }   // overwritten while copying
    rd_ += avail; sentBytes_ += (quint64)buf.size();
    proc_.write(buf);
}

QJsonObject MonitorFeed::status() const {
    QString state = "starting";
    if (!wantRun_) state = "stopped";
    else if (proc_.state() == QProcess::Running) state = up_.isValid() && up_.elapsed() > kLiveAfterMs ? "live" : "starting";
    else if (restartTimer_.isActive()) state = "retrying";
    return QJsonObject{{"enabled", true}, {"state", state}, {"error", state == "live" ? QString() : lastError_},
                       {"source", sourceName(sel_.load())}, {"codec", s_.codec}, {"kbps", s_.kbps},
                       {"level_dbfs", lastPeak_ > 1e-6f ? qRound(20 * std::log10((double)lastPeak_) * 10) / 10.0 : -120.0},
                       {"sent_kb", (double)(sentBytes_ / 1024)},
                       {"dropped_s", qRound(droppedFloats_ / 2.0 / rate_ * 10) / 10.0}};
}

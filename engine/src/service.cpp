// service.cpp: SCA / DSCA service paths: sources, failover and status of one subcarrier service. See service.h for the
// design, thread split and why `input` taps the main backup card. The audio-thread entry is ServicePath::process; the
// constructor's failover callback logs and writes the event log on a switch only (documented exception, CLAUDE.md).
#include "service.h"
#include <QDateTime>
#include <cstdio>
#include <ctime>
#include "log.h"

ServicePath::ServicePath(const QString &name, const Config::Svc &c, int frames, EventFn ev)
    : name_(name), c_(c), frames_(frames), ev_(std::move(ev)),
      fo_(fs(c), RATE, [this](const std::string &e, const std::string &from, const std::string &to, const std::string &why) {
          // audio thread; switch rate is low
          LOGW("%s %s: %s -> %s (%s)", qPrintable(name_), e.c_str(), from.c_str(), to.c_str(), why.c_str());
          ev_(name_ + "_" + QString::fromStdString(e), {{"from", QString::fromStdString(from)}, {"to", QString::fromStdString(to)},
                                                       {"reason", QString::fromStdString(why)}});
          std::lock_guard<std::mutex> g(m_); reason_ = e + ": " + why; lastSwitch_ = (double)time(nullptr);
      }) {
    for (int i = 0; i < 2; i++) end_[i].c = i == 0 ? &c_.primary : &c_.backup;
    pbuf_.assign(2 * frames, 0); bbuf_.assign(2 * frames, 0); out_.assign(2 * frames, 0);
}

ServicePath::~ServicePath() { for (auto &e : end_) if (e.stream) e.stream->stop(); }

FailoverSettings ServicePath::fs(const Config::Svc &c) {
    FailoverSettings f; f.failbackDelayS = c.failbackDelayS; f.crossfadeMs = c.crossfadeMs;
    f.silenceDbfs = c.silenceDbfs; f.silenceTimeoutS = c.silenceTimeoutS; return f;
}

std::string ServicePath::desc(int i) const {
    const Config::Src &s = *end_[i].c;
    if (s.type == "stream") return "stream:" + s.url.toStdString();
    if (s.type == "input") return "input:" + s.channel.toStdString();
    if (s.type == "tone") { char b[96]; snprintf(b, sizeof b, "tone L=%g Hz R=%g Hz %.1f dBFS", s.toneLeftHz, s.toneRightHz, s.toneDbfs); return b; }
    return "silence";
}

void ServicePath::start(const std::string &userAgent) {
    for (auto &e : end_) {
        if (e.c->type == "stream") {
            e.stream = std::make_unique<StreamInput>(int(RATE));   // a copy: RATE has no out-of-class definition (C++14)
            StreamSettings ss; ss.url = e.c->url.toStdString(); ss.bufferMs = e.c->bufferMs; ss.timeoutS = e.c->timeoutS;
            ss.reconnectMaxS = e.c->reconnectMaxS; ss.userAgent = userAgent;
            e.stream->start(ss);
        } else if (e.c->type == "tone") { e.gen = std::make_unique<ToneSource>(e.c->toneLeftHz, e.c->toneRightHz, e.c->toneDbfs); e.gen->open(RATE); }
    }
    LOGI("%s: primary %s, backup %s; failback after %g s healthy, crossfade %g ms, silence %s", qPrintable(name_),
         desc(0).c_str(), desc(1).c_str(), c_.failbackDelayS, c_.crossfadeMs,
         c_.silenceTimeoutS > 0 ? qPrintable(QString("below %1 dBFS for %2 s").arg(c_.silenceDbfs).arg(c_.silenceTimeoutS)) : "detection off");
}

const double *ServicePath::process(const double *input48) {
    int got[2] = {frames_, frames_}; bool conn[2] = {true, true}, bufOk[2] = {true, true};
    double *dst[2] = {pbuf_.data(), bbuf_.data()};
    for (int i = 0; i < 2; i++) {
        End &e = end_[i];
        if (e.stream) {
            got[i] = e.stream->read(dst[i], frames_);
            conn[i] = e.stream->state() == StreamInput::Playing || e.stream->state() == StreamInput::Buffering;
            bufOk[i] = e.stream->fillSeconds() >= kFailbackMinBufferFraction * e.c->bufferMs / 1000.0;
        } else if (e.gen) e.gen->read(dst[i], frames_);
        else if (e.c->type == "input" && input48) {
            const int ch = e.c->channel == "left" ? 0 : e.c->channel == "right" ? 1 : 2;
            for (int f = 0; f < frames_; f++) {
                const double v = ch == 2 ? 0.5 * (input48[2 * f] + input48[2 * f + 1]) : input48[2 * f + ch];
                dst[i][2 * f] = dst[i][2 * f + 1] = v;
            }
        } else std::fill(dst[i], dst[i] + 2 * frames_, 0.0);
    }
    // The backup is always "there"; a stream backup that has no audio simply plays its zeros.
    fo_.process(pbuf_.data(), got[0], bbuf_.data(), out_.data(), frames_, conn[0], bufOk[0]);
    double pk = 0; for (int i = 0; i < 2 * frames_; i++) pk = std::max(pk, std::fabs(out_[i]));
    if (pk > peak_.load(std::memory_order_relaxed)) peak_.store(pk, std::memory_order_relaxed);
    active_ = fo_.active(); switches_ = fo_.switches(); primaryDbfs_ = fo_.primaryDbfs(); healthyFor_ = fo_.healthyFor(); silentFor_ = fo_.silentFor();
    return out_.data();
}

std::string ServicePath::activeTitle() {
    End &e = end_[onPrimary() ? 0 : 1];
    return e.stream ? e.stream->title() : std::string();
}

void ServicePath::poll() {
    for (int i = 0; i < 2; i++) {
        End &e = end_[i]; if (!e.stream) continue;
        const int s = e.stream->connectionState();
        if (s != e.lastState) {
            QJsonObject f{{"end", i == 0 ? "primary" : "backup"}, {"connection", s == StreamInput::Buffering ? "connected" : StreamInput::stateName(s)}};
            if (s == StreamInput::Error) f["error"] = QString::fromStdString(e.stream->lastError());
            ev_(name_ + "_stream", f); e.lastState = s;
        }
        if (e.stream->titleSerial() != e.lastTitle) {
            e.lastTitle = e.stream->titleSerial(); const QString t = QString::fromStdString(e.stream->title());
            LOGI("%s %s stream metadata: %s", qPrintable(name_), i == 0 ? "primary" : "backup", qPrintable(t));
            ev_(name_ + "_metadata", {{"end", i == 0 ? "primary" : "backup"}, {"title", t}});
        }
    }
}

QJsonObject ServicePath::status() {
    auto r1 = [](double v) { return qRound(v * 10) / 10.0; };
    QJsonObject end[2];
    for (int i = 0; i < 2; i++) {
        End &e = end_[i]; end[i] = QJsonObject{{"source", QString::fromStdString(desc(i))}};
        if (e.stream) {
            end[i]["state"] = StreamInput::stateName(e.stream->state());
            end[i]["connection"] = e.stream->connectionState() == StreamInput::Buffering ? "connected" : StreamInput::stateName(e.stream->connectionState());
            end[i]["buffer_s"] = qRound(e.stream->fillSeconds() * 100) / 100.0; end[i]["format"] = QString::fromStdString(e.stream->info());
            end[i]["title"] = QString::fromStdString(e.stream->title()); end[i]["last_error"] = QString::fromStdString(e.stream->lastError());
            end[i]["reconnects"] = (qint64)e.stream->reconnects(); end[i]["underruns"] = (qint64)e.stream->underruns();
            end[i]["overruns"] = (qint64)e.stream->overruns();
        }
    }
    end[0]["level_dbfs"] = r1(primaryDbfs_); end[0]["healthy_for_s"] = r1(healthyFor_); end[0]["silent_for_s"] = r1(silentFor_);
    std::string reason; double lastSw; { std::lock_guard<std::mutex> g(m_); reason = reason_; lastSw = lastSwitch_; }
    return QJsonObject{{"enabled", true}, {"active_source", onPrimary() ? "primary" : "backup"}, {"mode", Failover::modeName(fo_.mode())},
                       {"switches", (qint64)switches_.load()},
                       {"last_switch", lastSw > 0 ? QDateTime::fromSecsSinceEpoch((qint64)lastSw).toString(Qt::ISODate) : QString()},
                       {"last_switch_reason", QString::fromStdString(reason)}, {"primary", end[0]}, {"backup", end[1]},
                       {"audio_peak", qRound(peak_.exchange(0) * 1000) / 1000.0}};
}

// ompxd: oMPX headless broadcast engine.
//   Phase 1: libJMPX stereo/RDS/DSCA composite -> output, logging, JSON health file, clean signal handling.
//   Phase 2: primary stream input (Icecast/HTTP) with automatic failover to a backup source and delayed failback,
//            plus an event log (JSON lines).
//   Phase 3: audio processing chain (AGC, EQ, multiband compressor, pre-emphasis, clipper, look-ahead limiter).
//   Phase 4: RDS RadioText from now-playing (AzuraCast URL, file or stream metadata), CT clock guard, RDS status.
//   Phase 5: analog SCA and DSCA services, each with its own sources and failover (service.h); DSCA text.
//   Phase 6: browser UI and kiosk page (web.h), manual source selection, settings saved from the browser.
// Runs in the foreground; the SysV init script backgrounds it.
// Layout (Phase 2): small start-up steps, then one flat Engine struct of references that the audio loop, the 1 s status
// timer, the DSCA text timer and the web callbacks work on; main() only wires them in the order that matters.
//
// usage: ompxd [-c /etc/ompx/ompxd.conf] [-f] [--check-config] [--bench SECONDS] [--set-password]
//   -f              also log to stderr
//   --check-config  validate the config and exit (0 = ok)
//   --bench N       process N seconds of audio as fast as possible (tone in, output=null); print the real-time factor
//   --siggen        composite test signals to [output] for setting up the transmitter, commands on stdin (siggen.h)
//   --set-password  set the web UI password ([web] password_file): asks twice on a terminal, else reads one line
// Exit codes: 0 stopped (or a restart asked for from the web UI: the supervisor starts it again), 1 failed, 2 usage/config.
// The exit codes are an interface: etc/ompxd-run restarts on 0 after 1 s, backs off 2, 4 ... 30 s on 1, and quotes
// --check-config on 2. ompxd never daemonizes itself: the init script's start-stop-daemon backgrounds the supervisor,
// which runs this process in the foreground (so its exit status is visible and signals reach it).
//
// Threads (TECHSPEC section 3):
//   main (Qt event loop)  the 1 s status timer, signal notifier, RDS text timers, DSCA text timer, web server and
//                         libJMPX's queued signals (RDS groups, OQPSK data requests). Everything not named below.
//   audio                 audioLoop(): one 60 ms block per iteration, SCHED_FIFO [engine] rt_priority (default 70)
//                         when permitted. No allocation, locks, blocking calls or I/O in it beyond the documented
//                         exceptions (CLAUDE.md section 3). Reports to the main thread only through atomics (Health).
//   decoder threads       one per StreamInput (primary, backup, each stream service); they only touch their ring buffer.
// Start-up order matters and is fixed in main(): RDS starts before the audio thread; the web server after the status timer.
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QSocketNotifier>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

#include "audio_io.h"
#include "config.h"
#include "failover.h"
#include "log.h"
#include "mpx.h"
#include "playlist.h"
#include "proc.h"
#include "rds_text.h"
#include "service.h"
#include "siggen.h"
#include "stream_input.h"
#include "version.h"
#include "scope_tap.h"
#include "configlib.h"
#include "feedgate.h"
#include "testtone.h"
#include "monitor.h"
#include "web.h"

// Levels, timings and limits of the main program. TECHSPEC sections 3, 5 and 12 explain each.
static constexpr double kCompositeTarget = 0.999;    // audio + pilot + RDS + SCA + DSCA must stay within this share of digital full scale
static constexpr double kStallS = 2.0;               // the audio thread counts as stalled after this long without a block
static constexpr int kStatusMs = 1000;               // status file, watchdog and stream events run this often
static constexpr int kDscaTickMs = 1000;             // DSCA text timer...
static constexpr int kDscaTextEveryS = 4;            // ...re-sends the unchanged text every 4th tick (= every 4 s, as libJMPX did)
static constexpr int kConfigHistoryKeep = 50;        // saved configs kept in /var/lib/ompx/config-history
static constexpr qint64 kTailBytes = 256 * 1024;     // the web log view reads at most this much from the end of a file
static constexpr double kLoadWindowS = 1.0;          // dsp_load_avg / dsp_load_peak_1s are figures over this window of audio-thread time
static constexpr const char *kConfigHistoryDir = "/var/lib/ompx/config-history";   // install.sh creates it (ompx-owned)

using Clock = std::chrono::steady_clock;
static int sigFd[2];
static void onSignal(int s) { char c = (char)s; (void)!::write(sigFd[0], &c, 1); }
static double nowS() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

struct Health {
    std::atomic<long> blocks{0}, late{0};
    std::atomic<double> heartbeat{0}, loadAvg{0}, loadPeak{0}, loadPeakEver{0}, procLoadAvg{0};
    std::atomic<int> state{0};   // 0 starting, 1 running, 2 stopping, 3 failed
    std::atomic<bool> rt{false};
    // failover (written by the audio thread)
    std::atomic<int> active{1}; std::atomic<long> switches{0};
    std::atomic<double> primaryDbfs{-200}, healthyFor{0}, silentFor{0}, lastSwitch{0};
    std::mutex m; std::string lastReason = "start-up";
};

// Event log: one JSON object per line, for the web UI (Phase 6) and for audits. SIGHUP reopens it.
class EventLog {
public:
    void open(const QString &p) { std::lock_guard<std::mutex> g(m_); path_ = p; reopenLocked(); }
    void reopen() { std::lock_guard<std::mutex> g(m_); reopenLocked(); }
    void write(const QString &event, const QJsonObject &fields) {
        QJsonObject o = fields; o["time"] = QDateTime::currentDateTime().toString(Qt::ISODateWithMs); o["event"] = event;
        QByteArray line = QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n";
        std::lock_guard<std::mutex> g(m_);
        if (f_) { fwrite(line.constData(), 1, line.size(), f_); fflush(f_); }
    }
private:
    void reopenLocked() {
        if (f_) fclose(f_);
        f_ = path_.isEmpty() ? nullptr : fopen(qPrintable(path_), "a");
        if (!path_.isEmpty() && !f_) LOGW("cannot open event log %s", qPrintable(path_));
    }
    std::mutex m_; QString path_; FILE *f_ = nullptr;
};

// last `lines` lines of a text file (reads at most the last kTailBytes)
static QByteArray tailFile(const QString &path, int lines) {
    QFile f(path); if (path.isEmpty() || !f.open(QIODevice::ReadOnly)) return "(" + path.toUtf8() + " cannot be read)\n";
    const qint64 n = std::min<qint64>(f.size(), kTailBytes); f.seek(f.size() - n);
    QList<QByteArray> l = f.read(n).split('\n'); if (!l.isEmpty() && l.last().isEmpty()) l.removeLast();
    if (n < f.size() && !l.isEmpty()) l.removeFirst();   // partial first line
    return (l.mid(std::max(0, l.size() - lines)).join('\n') + "\n");
}

static int setPassword(const QString &file) {
    auto readLine = [](const char *prompt, bool tty) {
        if (tty) { fprintf(stderr, "%s", prompt); fflush(stderr); }
        termios old{}; if (tty) { tcgetattr(0, &old); termios t = old; t.c_lflag &= ~ECHO; tcsetattr(0, TCSANOW, &t); }
        char b[512] = {0}; const bool ok = fgets(b, sizeof b, stdin) != nullptr;
        if (tty) { tcsetattr(0, TCSANOW, &old); fprintf(stderr, "\n"); }
        QByteArray s = ok ? QByteArray(b) : QByteArray(); while (s.endsWith('\n') || s.endsWith('\r')) s.chop(1); return s;
    };
    const bool tty = isatty(0);
    const QByteArray a = readLine("New web UI password (at least 8 characters): ", tty);
    if (a.size() < 8) { fprintf(stderr, "ompxd: the password needs at least 8 characters; nothing changed\n"); return 2; }
    if (tty && readLine("Again: ", tty) != a) { fprintf(stderr, "ompxd: the two passwords differ; nothing changed\n"); return 2; }
    QSaveFile f(file); f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly) || f.write(web::makePwLine(a)) < 0 || !f.commit()) { fprintf(stderr, "ompxd: cannot write %s\n", qPrintable(file)); return 1; }
    chmod(qPrintable(file), 0640);
    printf("web UI password written to %s\n", qPrintable(file));
    return 0;
}

static long rssKb() {
    QFile f("/proc/self/status"); if (!f.open(QIODevice::ReadOnly)) return -1;
    for (const QByteArray &l : f.readAll().split('\n')) if (l.startsWith("VmRSS:")) return l.mid(6).trimmed().split(' ').first().toLong();
    return -1;
}

static std::unique_ptr<Source> makeSource(const Config::Src &c) {
    if (c.type == "tone") return std::make_unique<ToneSource>(c.toneLeftHz, c.toneRightHz, c.toneDbfs);
    if (c.type == "alsa") return std::make_unique<AlsaSource>(c.device.toStdString(), c.latencyMs);
    return std::make_unique<SilenceSource>();
}
static std::unique_ptr<Sink> makeSink(const Config &c) {
    if (c.outType == "wav") return std::make_unique<WavSink>(c.outPath.toStdString());
    if (c.outType == "alsa") return std::make_unique<AlsaSink>(c.outDevice.toStdString(), c.outLatencyMs);
    return std::make_unique<NullSink>();
}

// ---- command line and start-up steps (called by main(), in this order)

struct Options {
    QString cfgPath = "/etc/ompx/ompxd.conf";
    bool fg = false, check = false, siggen = false, setPw = false;
    double bench = 0;
    int exitCode = 0;   // what main() returns when parseArgs() says to stop
};

// false = stop now and return opt.exitCode (--version, or a usage error)
static bool parseArgs(int argc, char **argv, Options &opt) {
    for (int i = 1; i < argc; i++) {
        QString a = argv[i];
        if (a == "-c" && i + 1 < argc) opt.cfgPath = argv[++i];
        else if (a == "-f") opt.fg = true;
        else if (a == "--check-config") opt.check = true;
        else if (a == "--siggen") opt.siggen = true;
        else if (a == "--set-password") opt.setPw = true;
        else if (a == "--bench" && i + 1 < argc) opt.bench = atof(argv[++i]);
        else if (a == "--version") { printf("ompxd %s\n", OMPX_VERSION); opt.exitCode = 0; return false; }
        else {
            fprintf(stderr, "usage: %s [-c config] [-f] [--check-config] [--bench SECONDS] [--siggen] [--set-password] [--version]\n", argv[0]);
            opt.exitCode = 2; return false;
        }
    }
    return true;
}

// false = the file is missing or invalid (the reason is on stderr); main() exits with 2
static bool loadConfig(const QString &path, Config &cfg) {
    if (!QFile::exists(path)) { fprintf(stderr, "ompxd: config %s not found\n", qPrintable(path)); return false; }
    if (!cfg.load(path)) { for (auto &e : cfg.errors) fprintf(stderr, "ompxd: config error: %s\n", qPrintable(e)); return false; }
    return true;
}

// --siggen: test signals only (no inputs, encoder or status file). Never returns.
[[noreturn]] static void runSiggen(const Config &cfg, const Options &opt) {
    Log::get().setup(cfg.logFile.toStdString(), opt.fg, Lvl::Info);
    LOGI("ompxd %s --siggen, config %s, pid %d", OMPX_VERSION, qPrintable(opt.cfgPath), (int)getpid());
    auto out = makeSink(cfg);
    const int r = siggen::run(cfg, *out, Mpx::RATE, Mpx::BLOCK_FRAMES);
    fflush(stdout); _exit(r);   // the stdin reader may still sit in fgets
}

// --bench: tones in, null out, no files, no real-time scheduling
static void applyBenchOverrides(Config &cfg) {
    cfg.outType = "null"; cfg.logFile.clear(); cfg.rtPriority = 0; cfg.lockMemory = false; cfg.statusFile.clear(); cfg.eventLog.clear();
    cfg.primary.type = "tone"; cfg.backup.type = "silence";
    for (Config::Svc *v : {&cfg.scaSvc, &cfg.dscaSvc}) { v->primary.type = "tone"; v->backup.type = "silence"; }   // enabled services cost the same with tones
}

static void setupLogging(const Config &cfg, const Options &opt) {
    const Lvl lvl = cfg.logLevel == "debug" ? Lvl::Debug : cfg.logLevel == "warn" ? Lvl::Warn : cfg.logLevel == "error" ? Lvl::Error : Lvl::Info;
    Log::get().setup(cfg.logFile.toStdString(), opt.fg || opt.bench > 0, lvl);
    qInstallMessageHandler([](QtMsgType t, const QMessageLogContext &, const QString &m) {
        Log::get().write(t == QtDebugMsg ? Lvl::Debug : t == QtInfoMsg ? Lvl::Info : t == QtWarningMsg ? Lvl::Warn : Lvl::Error, "libJMPX: %s", qPrintable(m)); });
    LOGI("ompxd %s starting, config %s, pid %d", OMPX_VERSION, qPrintable(opt.cfgPath), (int)getpid());
}

// SIGTERM/INT/HUP go through a socket pair to the Qt loop (onSignal writes one byte; see the QSocketNotifier in main()).
// Why a pipe: a signal handler may only call async-signal-safe functions, and write() is one; logging, Qt and the
// event log are not. HUP to ompxd reopens the log files (logrotate, `init.d reload`); HUP to the supervisor would stop it,
// which is why the init script's reload targets --exec ompxd. SIGPIPE is ignored so a closed web client or
// log pipe returns EPIPE instead of killing the engine.
static bool installSignalHandlers() {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sigFd)) { LOGE("socketpair failed"); return false; }
    struct sigaction sa = {}; sa.sa_handler = onSignal; sigemptyset(&sa.sa_mask); sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, nullptr); sigaction(SIGINT, &sa, nullptr); sigaction(SIGHUP, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    return true;
}

// mlockall(CURRENT|FUTURE) keeps page faults out of the audio path; the init script raises `ulimit -l unlimited` (and
// `ulimit -r 95` for SCHED_FIFO) before start-stop-daemon, and --chuid to the ompx user preserves them. A failure is a
// warning, not fatal: the station still runs, only with a risk of late blocks.
static void lockMemory(const Config &cfg) {
    if (cfg.lockMemory && mlockall(MCL_CURRENT | MCL_FUTURE)) LOGW("mlockall failed (%s): raise 'ulimit -l' to avoid page faults in the audio path", strerror(errno));
}

// Headroom cap: the composite is audio + pilot + RDS (+ DSCA) and must stay within digital full scale.
// The audio part peaks at max(mono_level, stereo_38k_level) x the ceiling (L and R share one gain), so
// the ceiling is capped where the sum reaches kCompositeTarget. Returns the cap in dB; cfg.proc.ceilingDb is lowered to it.
// Formula: sub = pilot (if stereo) + RDS + DSCA + SCA levels; aud = max(mono_level, stereo ? stereo_38k_level : 0);
// cap_dB = 20 log10(max(0.05, (kCompositeTarget - sub) / aud)). With the shipped levels (0.9 audio, pilot 0.09, RDS 0.04)
// that is -0.30 dB, and -2.6 dB with SCA and DSCA at 0.10 each. The 0.05 floor stops a silly config from asking for
// a ceiling of minus infinity. Without the cap, audio + subcarriers could exceed full scale and clip at the DAC.
static double capCeilingToHeadroom(Config &cfg) {
    const double sub = (cfg.stereo ? cfg.pilotLevel : 0) + (cfg.rds ? cfg.rdsLevel : 0) + (cfg.dsca ? cfg.dscaLevel : 0) + (cfg.sca ? cfg.scaLevel : 0);
    const double aud = std::max(cfg.monoLevel, cfg.stereo ? cfg.level38k : 0.0);
    const double ceilCapDb = aud > 0 ? 20 * log10(std::max(0.05, (kCompositeTarget - sub) / aud)) : 0;
    if (cfg.proc.ceilingDb > ceilCapDb) {
        LOGI("processing: ceiling %+.2f dB capped to %+.2f dB so audio %.2f + subcarriers %.2f stay within digital full scale",
             cfg.proc.ceilingDb, ceilCapDb, aud, sub);
        cfg.proc.ceilingDb = ceilCapDb;
    }
    return ceilCapDb;
}

static void logProcessing(const ProcSettings &p, const Processor &proc) {
    QString bands;
    for (size_t i = 0; p.multiband && i < p.bands.size(); i++)
        bands += QString(" [%1 dBFS %2:1 %3/%4 ms %5%6 dB]").arg(p.bands[i].thresholdDbfs).arg(p.bands[i].ratio).arg(p.bands[i].attackMs)
                     .arg(p.bands[i].releaseMs).arg(p.bands[i].gainDb >= 0 ? "+" : "").arg(p.bands[i].gainDb);
    QString xo; for (double f : p.crossoverHz) xo += QString::number(f) + " ";
    LOGI("processing: hpf %g Hz, agc %s, eq %d band(s), multiband %s%s, drive %+g dB, pre-emphasis %s, clipper %s, ceiling %+g dB, latency %.1f ms",
         p.hpfHz, p.agc ? qPrintable(QString("target %1 dBFS +%2/-%3 dB").arg(p.agcTargetDbfs).arg(p.agcMaxGainDb).arg(p.agcMaxCutDb)) : "off",
         (int)p.eq.size(), p.multiband ? qPrintable("crossovers " + xo.trimmed() + " Hz") : "off", qPrintable(bands), p.driveDb,
         p.preemphasis.c_str(), p.clipper ? qPrintable(QString("%1 dB").arg(p.clipperDb)) : "off", p.ceilingDb, proc.latencyFrames() * 1000.0 / Mpx::RATE);
}

// the audio chain: cap its ceiling, configure it, log it (or log that it is off)
static void setupProcessing(Config &cfg, Processor &proc) {
    if (!cfg.proc.enabled) { LOGI("processing: off (encoder pre-emphasis %s)", qPrintable(cfg.preemphasis)); return; }
    capCeilingToHeadroom(cfg);
    proc.configure(cfg.proc);
    logProcessing(cfg.proc, proc);
}

// Everything the audio thread reads and writes. The member order is the construction order and the reverse of the
// destruction order: the sink and backup go first, then bstream (its decoder thread reads from the playlist), then
// the playlist, then the primary.
struct Sources {
    std::unique_ptr<StreamInput> stream;      // primary, when it is a network stream
    std::unique_ptr<Source> primSrc;          // primary otherwise (sound card, tone, silence)
    std::unique_ptr<Playlist> playlist;       // files backup only. Declared before bstream: it must outlive bstream's thread
    std::unique_ptr<StreamInput> bstream;     // backup that is decoded: a second network stream, or files
    std::unique_ptr<Source> backup;           // backup sound card, tone or silence (silence stands in when bstream is used)
    std::unique_ptr<Sink> sink;
    std::string primDesc, backupDesc;
    bool paced = false;                       // a hardware clock (ALSA) paces the loop
};

static StreamSettings streamSettings(const Config::Src &c) {
    StreamSettings ss; ss.url = c.url.toStdString(); ss.bufferMs = c.bufferMs; ss.timeoutS = c.timeoutS;
    ss.reconnectMaxS = c.reconnectMaxS; ss.userAgent = std::string("oMPX/") + OMPX_VERSION;
    return ss;
}

// sources: primary is either a network stream or a Source; backup is a Source (sound card, tone, silence) or a
// decoder (bstream): a second network stream, or files from a folder / playlist / NAS share (playlist set).
// false = a device could not be opened (logged); main() exits with 1.
static bool openSources(const Config &cfg, Sources &s) {
    if (cfg.primary.type == "stream") s.stream = std::make_unique<StreamInput>(Mpx::RATE);
    else s.primSrc = makeSource(cfg.primary);
    const bool decodedBackup = cfg.backup.type == "stream" || cfg.backup.type == "files";
    s.backup = decodedBackup ? std::unique_ptr<Source>(new SilenceSource) : makeSource(cfg.backup);
    s.sink = makeSink(cfg);
    if (decodedBackup) {
        s.bstream = std::make_unique<StreamInput>(Mpx::RATE);
        StreamSettings ss = streamSettings(cfg.backup);
        ss.tag = cfg.backup.type == "files" ? "backup files" : "backup stream";
        if (cfg.backup.type == "files") { s.playlist = std::make_unique<Playlist>(cfg.backup.path, cfg.backup.shuffle, cfg.backup.stateFile); ss.playlist = s.playlist.get(); }
        s.bstream->start(ss);
    }
    s.backupDesc = !s.bstream ? s.backup->desc() : s.playlist ? s.playlist->desc() : "stream:" + cfg.backup.url.toStdString();
    if ((s.primSrc && !s.primSrc->open(Mpx::RATE)) || !s.backup->open(Mpx::RATE) || !s.sink->open(Mpx::RATE)) { LOGE("cannot open audio input/output, exiting"); return false; }
    if (s.stream) s.stream->start(streamSettings(cfg.primary));
    s.primDesc = s.stream ? "stream:" + cfg.primary.url.toStdString() : s.primSrc->desc();
    s.paced = s.backup->paced() || s.sink->paced() || (s.primSrc && s.primSrc->paced());
    return true;
}

static void logStartup(const Config &cfg, const Options &opt, const Sources &s) {
    LOGI("primary %s, backup %s -> output %s, %d Hz, block %d frames (%.0f ms), encoder=%d stereo=%d rds=%d dsca=%d%s",
         s.primDesc.c_str(), s.backupDesc.c_str(), s.sink->desc().c_str(), Mpx::RATE, Mpx::BLOCK_FRAMES, Mpx::BLOCK_FRAMES * 1000.0 / Mpx::RATE,
         cfg.encoder, cfg.stereo, cfg.rds, cfg.dsca, s.paced ? "" : (opt.bench > 0 ? ", unpaced (bench)" : ", paced by system clock"));
    LOGI("failover: failback after %g s healthy, crossfade %g ms, silence %s", cfg.failbackDelayS, cfg.crossfadeMs,
         cfg.silenceTimeoutS > 0 ? qPrintable(QString("below %1 dBFS for %2 s").arg(cfg.silenceDbfs).arg(cfg.silenceTimeoutS)) : "detection off");
    if (cfg.dsca) LOGI("dsca: %g b/s gross, carrier %g Hz (%.1f-%.1f kHz), roll-off %g, mode %d, opus %d b/s, level %g",
                       cfg.dscaBitrate, cfg.dscaCarrier, (cfg.dscaCarrier - cfg.dscaHalfBw()) / 1000, (cfg.dscaCarrier + cfg.dscaHalfBw()) / 1000,
                       cfg.dscaExcess, cfg.dscaMode, cfg.opusBitrate, cfg.dscaLevel);
    if (cfg.sca) LOGI("sca: carrier %g Hz, deviation %g Hz, audio to %g Hz (%.1f-%.1f kHz), pre-emphasis %s, level %g",
                      cfg.scaCarrier, cfg.scaDeviation, cfg.scaAudioHz, cfg.scaLo() / 1000, cfg.scaHi() / 1000, qPrintable(cfg.scaPreemphasis), cfg.scaLevel);
}

// Subcarrier services: own sources and failover each (service.h). Returns true when one of them taps the main input.
static bool startServices(const Config &cfg, EventLog &events, std::unique_ptr<ServicePath> &sca, std::unique_ptr<ServicePath> &dsca) {
    EventLog *evlog = &events;
    auto svcEvent = [evlog](const QString &ev, const QJsonObject &f) { evlog->write(ev, f); };
    if (cfg.encoder && cfg.sca) sca = std::make_unique<ServicePath>("sca", cfg.scaSvc, Mpx::SCA_FRAMES, svcEvent);
    if (cfg.encoder && cfg.dsca) dsca = std::make_unique<ServicePath>("dsca", cfg.dscaSvc, Mpx::SCA_FRAMES, svcEvent);
    const std::string ua = std::string("oMPX/") + OMPX_VERSION;
    if (sca) sca->start(ua);
    if (dsca) dsca->start(ua);
    return (sca && sca->needsInput()) || (dsca && dsca->needsInput());
}

static FailoverSettings failoverSettings(const Config &cfg) {
    FailoverSettings fs; fs.failbackDelayS = cfg.failbackDelayS; fs.crossfadeMs = cfg.crossfadeMs;
    fs.silenceDbfs = cfg.silenceDbfs; fs.silenceTimeoutS = cfg.silenceTimeoutS;
    return fs;
}

// Called from the audio thread on a switch only: logging is buffered stdio, cheap enough at switch rate
// (one of the documented exceptions in CLAUDE.md section 3).
static void onFailoverEvent(EventLog &events, Health &h, const std::string &ev, const std::string &from, const std::string &to, const std::string &why) {
    LOGW("%s: %s -> %s (%s)", ev.c_str(), from.c_str(), to.c_str(), why.c_str());
    events.write(QString::fromStdString(ev), {{"from", QString::fromStdString(from)}, {"to", QString::fromStdString(to)},
                                              {"reason", QString::fromStdString(why)}});
    std::lock_guard<std::mutex> g(h.m); h.lastReason = ev + ": " + why; h.lastSwitch = (double)time(nullptr);
}

// ---- the running engine: one flat struct of references to the objects main() owns. It is built after all of them
// (so every reference is valid) and outlives the audio thread, the timers and the web server.

// DSCA service text: the PS/RT packet inside the DSCA data stream (JDSCA shows it). It follows the active DSCA
// source's metadata, else the configured text; with rt_from=main it copies the main RDS RadioText. Sent every
// kDscaTextEveryS ticks (as libJMPX did) and at once on a change. Main thread only.
struct DscaText {
    QString ps, rtNow, rtOrigin, meta;
    long rtChanges = 0; int tick = 0;
};

// Engine of the 1 s status timer: what it has already reported, so it only writes events on a change. Main thread only.
struct StatusState {
    double started = 0; bool stallLogged = false; long lastLate = 0, lastTitle = 0;
    int lastStreamState = -1; long lastUnder = 0, lastOver = 0;
    QString lastBackupConn; long lastBackupItem = 0, lastBackupTitle = 0;
    QJsonObject lastStatus{{"state", "starting"}, {"version", OMPX_VERSION}};
};

struct Engine {
    QCoreApplication &app;
    const Options &opt;
    const Config &cfg;
    EventLog &events;
    Sources &src;
    Health &h;
    std::atomic<bool> &stop;
    Mpx &mpx;
    Processor &proc;
    Failover &fo;
    RdsText &rdsText;
    DscaText &dscaText;
    std::unique_ptr<ServicePath> &scaPath;
    std::unique_ptr<ServicePath> &dscaPath;
    // values fixed before the audio thread starts
    bool rdsOn = false, needInput = false;
    double blockS = 0, outGain = 1;
    long benchBlocks = 0;
    double benchWall = 0;   // written by the audio thread when a bench ends, read after it has joined
    std::unique_ptr<FeedGate> feed;   // stop/resume of each exciter output; created before the audio thread starts
    TestTone tt{Mpx::RATE, Mpx::BLOCK_MS / 1000.0};   // calibration tones (web UI); applied by the audio thread
    MonitorFeed *monitor = nullptr;   // [monitor]: the listen feed (null = off); set before the audio thread starts
    ScopeTap tap;           // the outgoing composite for the web scope/FFT: written by the audio thread, read by the web server
};

// ---- audio thread

// SCHED_FIFO at [engine] rt_priority (default 70). Needs `ulimit -r 95` from the init script (inherited through
// --chuid), or the kernel refuses a real-time priority for the unprivileged ompx user. Refused = a warning and normal scheduling, never fatal; the status shows realtime_sched.
static void setAudioThreadPriority(const Config &cfg, Health &h) {
    if (cfg.rtPriority <= 0) return;
    sched_param sp = {}; sp.sched_priority = cfg.rtPriority;
    int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (e) LOGW("audio thread: SCHED_FIFO %d refused (%s); running with normal priority. Raise 'ulimit -r'.", cfg.rtPriority, strerror(e));
    else { h.rt = true; LOGI("audio thread: SCHED_FIFO priority %d", cfg.rtPriority); }
}

// The audio thread body: one block per iteration (CLAUDE.md section 3 and TECHSPEC section 3 list the steps). Real-time
// rules apply to everything in this loop: no allocation, locks, blocking calls or I/O beyond the documented exceptions.
static void audioLoop(Engine &e) {
    const Config &cfg = e.cfg; Health &h = e.h; Sources &src = e.src; Failover &fo = e.fo; Processor &proc = e.proc; Mpx &mpx = e.mpx;
    auto &stream = src.stream; auto &bstream = src.bstream; auto &playlist = src.playlist; auto &primSrc = src.primSrc; auto &backup = src.backup; auto &sink = src.sink;
    auto &scaPath = e.scaPath; auto &dscaPath = e.dscaPath;
    const double blockS = e.blockS, outGain = e.outGain; const bool paced = src.paced, needInput = e.needInput; const long benchBlocks = e.benchBlocks;

    setAudioThreadPriority(cfg, h);
    MonitorFeed *const mon = e.monitor;
    TestTone &tt = e.tt;
    FeedGate *const fg = e.feed.get();
    const int N = Mpx::BLOCK_FRAMES;
    std::vector<double> pin(N * 2), bin(N * 2), prog(N * 2), out(N * 2), in48(Mpx::SCA_FRAMES * 2);
    Decimate4 dec;
    double next = nowS(), winStart = nowS(), winBusy = 0, winPeak = 0, winProc = 0; const double t0 = nowS();
    h.state = 1;
    while (!e.stop) {
        // backup first: when it is a sound card it paces the loop and must be drained every block
        if (bstream) bstream->read(bin.data(), N);
        else if (!backup->read(bin.data(), N)) { LOGE("backup input failed"); h.state = 3; break; }
        int pGot; bool pConn, pBufOk = true;
        if (stream) {
            pGot = stream->read(pin.data(), N); pConn = stream->state() == StreamInput::Playing || stream->state() == StreamInput::Buffering;
            // failback counts healthy time only while the buffer is at least half its target: a stream arriving slower
            // than real time looks healthy while it drains, would fail back and drop out again (flapping)
            pBufOk = stream->fillSeconds() >= kFailbackMinBufferFraction * cfg.primary.bufferMs / 1000.0;
        }
        else { if (!primSrc->read(pin.data(), N)) { LOGE("primary input failed"); h.state = 3; break; } pGot = N; pConn = true; }
        double a = nowS();
        fo.process(pin.data(), pGot, bin.data(), prog.data(), N, pConn, pBufOk);
        if (mon) {   // the listen feed takes one of these, as chosen in the web UI (it is told by wants() which; no cost when off)
            if (mon->wants(MonitorFeed::OnAir)) mon->push(prog.data(), N, 1.0);
            else if (mon->wants(MonitorFeed::Primary)) mon->push(pin.data(), N, 1.0);
            else if (mon->wants(MonitorFeed::Backup)) mon->push(bin.data(), N, 1.0);
        }
        if (playlist) bstream->setPaused(!fo.backupAudible());   // files keep their place while off air
        tt.beginBlock();
        if (cfg.proc.enabled) { double p0 = nowS(); proc.process(prog.data(), N); winProc += nowS() - p0; }
        tt.applyAudio(prog.data(), N, Processor::FULL);   // a calibration tone replaces the programme here (audio mode)
        if (mon && mon->wants(MonitorFeed::Program)) mon->push(prog.data(), N, 1.0 / Processor::FULL);   // as it modulates: 100 % = full scale
        // services: their sources and failover, then into the composite (a service switch never touches the rest)
        if (needInput) dec.process(bin.data(), in48.data(), Mpx::SCA_FRAMES);
        const double *sca48 = scaPath ? scaPath->process(needInput ? in48.data() : nullptr) : nullptr;
        const double *dsca48 = dscaPath ? dscaPath->process(needInput ? in48.data() : nullptr) : nullptr;
        mpx.process(prog.data(), out.data(), dsca48, sca48);
        tt.applyComposite(out.data(), N, cfg.rightChannel == "mpx");   // composite mode: the tone replaces the composite (the output gain still applies)
        // DSCA event barrier (documented exception 3): libJMPX's OQPSK modulator asks for more data through queued Qt
        // signals that only run on the main thread. This empty blocking call makes the audio thread wait once per block
        // until the main thread has run them, keeping the modem in step. The risk: a busy main thread (slow config
        // save, large log tail, HTTP burst) makes this block late. Do not add more waits like it.
        if (mpx.needsEventBarrier()) QMetaObject::invokeMethod(mpx.qobject(), [] {}, Qt::BlockingQueuedConnection);
        if (outGain != 1.0) for (double &x : out) x *= outGain;   // [output] gain_db: the transmitter's deviation trim
        if (fg) fg->apply(out.data(), N);                         // a stopped exciter output is faded to silence here; the scope tap below shows what is really sent
        double busy = nowS() - a;
        if (!sink->write(out.data(), N)) { LOGE("output failed"); h.state = 3; break; }
        e.tap.push(out.data(), N);   // read-only copy of what was just sent (a ring store: no lock, no wait)
        h.blocks++; h.heartbeat = nowS();
        h.active = fo.active(); h.switches = fo.switches(); h.primaryDbfs = fo.primaryDbfs(); h.healthyFor = fo.healthyFor(); h.silentFor = fo.silentFor();
        winBusy += busy; winPeak = std::max(winPeak, busy / blockS);
        if (busy > blockS) h.late++;
        if (h.heartbeat - winStart >= kLoadWindowS) {
            h.loadAvg = winBusy / (h.heartbeat - winStart); h.loadPeak = winPeak; h.procLoadAvg = winProc / (h.heartbeat - winStart); winProc = 0;
            if (winPeak > h.loadPeakEver) h.loadPeakEver = winPeak;
            winStart = h.heartbeat; winBusy = 0; winPeak = 0;
        }
        if (benchBlocks) { if (h.blocks >= benchBlocks) { e.benchWall = nowS() - t0; break; } continue; }
        if (!paced) {   // no hardware clock: pace by the system clock
            next += blockS; double d = next - nowS();
            if (d > 0) std::this_thread::sleep_for(std::chrono::duration<double>(d));
            else if (d < -blockS) { next = nowS(); }   // fell behind by more than a block: resync
        }
    }
    sink->close();
    if (h.state != 3) h.state = 2;
    QMetaObject::invokeMethod(&e.app, "quit", Qt::QueuedConnection);
}

// ---- DSCA text timer (main thread)

static void dscaTextTick(Engine &e, DscaText &d) {
    const Config &cfg = e.cfg;
    QString rt, origin;
    if (cfg.dscaRtFrom == "main" && e.rdsOn) { rt = e.rdsText.status()["rt"].toString(); origin = "main"; d.meta = "main RDS RadioText"; }
    else {
        ServicePath &svc = *e.dscaPath;
        const std::string t = svc.activeTitle(); const QString side = svc.onPrimary() ? "primary" : "backup";
        if (!t.empty()) { rt = RdsText::toRds(QString::fromStdString(t), 64); origin = side; d.meta = "available"; }
        else {
            rt = RdsText::toRds(cfg.dscaRt, 64); origin = "default";
            d.meta = svc.activeHasMetadata() ? "none received yet" : "unavailable (the " + side + " source has none)";
        }
    }
    const bool changed = rt != d.rtNow || origin != d.rtOrigin;
    if (changed) {
        d.rtNow = rt; d.rtOrigin = origin; d.rtChanges++;
        LOGI("dsca: text '%s' (%s)", qPrintable(rt), qPrintable(origin));
        e.events.write("dsca_rt", {{"text", rt}, {"origin", origin}});
    }
    if (cfg.dscaSendRds && (changed || ++d.tick % kDscaTextEveryS == 0)) e.mpx.sendDscaRds(d.ps, rt);
}

// ---- status file, watchdog and stream events: once per second (main thread)

static QString connName(int c) { return c == StreamInput::Buffering ? "connected" : StreamInput::stateName(c); }   // Buffering = connected and decoding

// A stream backup reports its connection like the primary; a file backup reports a problem (nothing playable) and
// each new file. Both are always ready, so failover finds audio at once.
static QString backupConnName(Engine &e) {
    const int s = e.src.bstream->connectionState();
    return e.src.playlist ? (s == StreamInput::Error ? "error" : "ok") : s == StreamInput::Buffering ? "connected" : StreamInput::stateName(s);
}

// true = the audio thread has not delivered a block for kStallS (logged once, with its own event, and again on recovery)
static bool checkWatchdog(Engine &e, StatusState &st, double age) {
    Health &h = e.h;
    const bool stalled = h.state == 1 && age > kStallS;
    if (stalled && !st.stallLogged) { LOGE("audio thread stalled: no block for %.1f s", age); e.events.write("stall", {{"seconds", age}}); st.stallLogged = true; }
    if (!stalled && st.stallLogged) { LOGI("audio thread recovered"); e.events.write("stall_end", {}); st.stallLogged = false; }
    if (h.late != st.lastLate && e.opt.bench <= 0) { LOGW("dsp: %ld block(s) took longer than real time (load peak %.0f%%)", h.late - st.lastLate, h.loadPeak * 100); st.lastLate = h.late; }
    return stalled;
}

// Events for what changed since the last second: the primary stream, the backup stream or files, and both services.
static void pollStreamEvents(Engine &e, StatusState &st) {
    StreamInput *stream = e.src.stream.get(), *bstream = e.src.bstream.get(); Playlist *playlist = e.src.playlist.get(); EventLog &events = e.events;
    if (stream) {
        const int s = stream->connectionState();
        if (s != st.lastStreamState) {
            QJsonObject f{{"connection", connName(s)}, {"buffer_s", qRound(stream->fillSeconds() * 100) / 100.0}};
            if (s == StreamInput::Error) f["error"] = QString::fromStdString(stream->lastError());
            if (s == StreamInput::Buffering && st.lastStreamState != StreamInput::Playing) f["format"] = QString::fromStdString(stream->info());
            events.write("stream", f); st.lastStreamState = s;
        }
        if (stream->underruns() != st.lastUnder) { events.write("stream_underrun", {{"count", (qint64)stream->underruns()}}); st.lastUnder = stream->underruns(); }
        if (stream->overruns() != st.lastOver) { events.write("stream_overrun", {{"count", (qint64)stream->overruns()}}); st.lastOver = stream->overruns(); }
        if (stream->titleSerial() != st.lastTitle) {
            st.lastTitle = stream->titleSerial(); QString t = QString::fromStdString(stream->title());
            LOGI("stream metadata: %s", qPrintable(t)); events.write("metadata", {{"title", t}});
        }
    }
    if (bstream) {
        const QString conn = backupConnName(e);
        if (conn != st.lastBackupConn) {
            QJsonObject f{{"connection", conn}};
            if (bstream->connectionState() == StreamInput::Error) {
                f["error"] = QString::fromStdString(bstream->lastError());
                LOGW("%s: %s", playlist ? "backup files" : "backup stream", bstream->lastError().c_str());
            }
            events.write("backup_stream", f); st.lastBackupConn = conn;
        }
        if (playlist && bstream->itemSerial() != st.lastBackupItem) {
            st.lastBackupItem = bstream->itemSerial();
            events.write("backup_file", {{"file", QString::fromStdString(bstream->item())}, {"index", playlist->index() + 1}, {"files", playlist->count()}});
        }
        if (bstream->titleSerial() != st.lastBackupTitle) {
            st.lastBackupTitle = bstream->titleSerial();
            events.write("backup_metadata", {{"title", QString::fromStdString(bstream->title())}});
        }
    }
    if (e.scaPath) e.scaPath->poll();
    if (e.dscaPath) e.dscaPath->poll();
}

static QJsonObject primaryStatus(Engine &e) {
    Health &h = e.h; StreamInput *stream = e.src.stream.get();
    QJsonObject prim{{"source", QString::fromStdString(e.src.primDesc)}, {"level_dbfs", qRound(h.primaryDbfs * 10) / 10.0},
                     {"healthy_for_s", qRound(h.healthyFor * 10) / 10.0}, {"silent_for_s", qRound(h.silentFor * 10) / 10.0}};
    if (stream) {   // the events follow the connection; the status also shows whether audio is being delivered
        prim["decoded_s"] = qRound(stream->decodedSeconds() * 10) / 10.0;
        prim["state"] = StreamInput::stateName(stream->state()); prim["connection"] = connName(stream->connectionState());
        prim["buffer_s"] = qRound(stream->fillSeconds() * 100) / 100.0;
        prim["format"] = QString::fromStdString(stream->info()); prim["title"] = QString::fromStdString(stream->title());
        prim["last_error"] = QString::fromStdString(stream->lastError());
        prim["reconnects"] = (qint64)stream->reconnects(); prim["underruns"] = (qint64)stream->underruns(); prim["overruns"] = (qint64)stream->overruns();
    }
    return prim;
}

static QJsonObject backupStatus(Engine &e) {
    StreamInput *bstream = e.src.bstream.get(); Playlist *playlist = e.src.playlist.get();
    QJsonObject bj{{"source", QString::fromStdString(e.src.backupDesc)}, {"xruns", (qint64)e.src.backup->stats.xruns}};
    if (bstream) {
        bj["state"] = StreamInput::stateName(bstream->state()); bj["connection"] = backupConnName(e);
        bj["buffer_s"] = qRound(bstream->fillSeconds() * 100) / 100.0; bj["format"] = QString::fromStdString(bstream->info());
        bj["title"] = QString::fromStdString(bstream->title()); bj["last_error"] = QString::fromStdString(bstream->lastError());
        bj["reconnects"] = (qint64)bstream->reconnects(); bj["underruns"] = (qint64)bstream->underruns(); bj["overruns"] = (qint64)bstream->overruns();
        if (playlist) {
            bj["file"] = QString::fromStdString(bstream->item()); bj["file_index"] = playlist->index() + 1; bj["files"] = playlist->count();
            bj["paused"] = bstream->paused();
        }
    }
    return bj;
}

static QJsonObject processingStatus(Engine &e) {
    const Config &cfg = e.cfg; Processor &proc = e.proc;
    QJsonObject procJ{{"enabled", cfg.proc.enabled}};
    if (cfg.proc.enabled) {
        ProcMeters &m = proc.meters; QJsonArray gr;
        auto r1 = [](double v) { return qRound(v * 10) / 10.0; };
        for (size_t b = 0; cfg.proc.multiband && b < cfg.proc.bands.size() && b < 5; b++) gr.append(r1(proc.takeMax(m.bandGrDb[b], 0)));
        procJ["agc_gain_db"] = r1(m.agcGainDb.load()); procJ["band_gr_db"] = gr;
        procJ["limiter_gr_db"] = r1(proc.takeMax(m.limiterGrDb, 0)); procJ["clip_pct"] = qRound(m.clipPct.load() * 100) / 100.0;
        procJ["input_peak_dbfs"] = r1(proc.takeMax(m.inPeakDbfs, -200)); procJ["output_peak_pct"] = r1(proc.takeMax(m.outPeakPct, 0));
        procJ["safety_clips"] = (qint64)m.safetyClips.load(); procJ["dsp_load_avg"] = qRound(e.h.procLoadAvg * 1000) / 1000.0;
        procJ["latency_ms"] = r1(proc.latencyFrames() * 1000.0 / Mpx::RATE);
    }
    return procJ;
}

static QJsonObject scaStatus(Engine &e) {
    const Config &cfg = e.cfg;
    if (!e.scaPath) return QJsonObject{{"enabled", false}};
    QJsonObject j = e.scaPath->status();
    j["carrier_hz"] = cfg.scaCarrier; j["deviation_hz"] = cfg.scaDeviation; j["audio_hz"] = cfg.scaAudioHz;
    j["level"] = cfg.scaLevel; j["preemphasis"] = cfg.scaPreemphasis;
    j["clip_pct"] = qRound(e.mpx.takeScaClipPct() * 100) / 100.0;
    return j;
}

static QJsonObject dscaStatus(Engine &e) {
    const Config &cfg = e.cfg; const DscaText &d = e.dscaText;
    if (!e.dscaPath) return QJsonObject{{"enabled", false}};
    QJsonObject j = e.dscaPath->status();
    j["carrier_hz"] = cfg.dscaCarrier; j["bitrate"] = cfg.dscaBitrate; j["rolloff"] = cfg.dscaExcess; j["mode"] = cfg.dscaMode;
    j["opus_bitrate"] = cfg.opusBitrate; j["level"] = cfg.dscaLevel;
    j["ps"] = d.ps; j["rt"] = d.rtNow; j["rt_origin"] = d.rtOrigin; j["metadata"] = d.meta;
    j["rt_changes"] = (qint64)d.rtChanges; j["send_rds"] = cfg.dscaSendRds;
    return j;
}

// the status object shared by the status file and /api/status (TECHSPEC section 12)
static QJsonObject buildStatus(Engine &e, const StatusState &st, double age, bool stalled) {
    const Config &cfg = e.cfg; Health &h = e.h;
    static const char *stateNames[] = {"starting", "running", "stopping", "failed"};
    std::string reason; double lastSw; { std::lock_guard<std::mutex> g(h.m); reason = h.lastReason; lastSw = h.lastSwitch; }
    return QJsonObject{
        {"version", OMPX_VERSION}, {"state", stalled ? "stalled" : stateNames[h.state.load()]}, {"pid", (int)getpid()},
        {"uptime_s", qRound((nowS() - st.started) * 10) / 10.0}, {"sample_rate", Mpx::RATE}, {"time", (qint64)time(nullptr)},
        {"active_source", h.active == Failover::Primary ? "primary" : "backup"}, {"mode", Failover::modeName(e.fo.mode())},
        {"switches", (qint64)h.switches.load()},
        {"last_switch", lastSw > 0 ? QDateTime::fromSecsSinceEpoch((qint64)lastSw).toString(Qt::ISODate) : QString()},
        {"last_switch_reason", QString::fromStdString(reason)},
        {"primary", primaryStatus(e)},
        {"backup", backupStatus(e)},
        {"output", QString::fromStdString(e.src.sink->desc())}, {"output_xruns", (qint64)e.src.sink->stats.xruns}, {"output_gain_db", cfg.outGainDb},
        {"blocks", (qint64)h.blocks.load()}, {"audio_heartbeat_age_s", qRound(age * 100) / 100.0},
        {"dsp_load_avg", qRound(h.loadAvg * 1000) / 1000.0}, {"dsp_load_peak_1s", qRound(h.loadPeak * 1000) / 1000.0},
        {"dsp_load_peak_ever", qRound(h.loadPeakEver * 1000) / 1000.0}, {"late_blocks", (qint64)h.late.load()},
        {"realtime_sched", h.rt.load()}, {"rss_kb", (qint64)rssKb()}, {"encoder", cfg.encoder}, {"processing", processingStatus(e)},
        {"sca", scaStatus(e)}, {"dsca", dscaStatus(e)}, {"testtone", e.tt.status()}, {"donate_url", e.cfg.webDonateUrl}, {"feed", e.feed ? e.feed->status() : QJsonObject()},
        {"composite_peak", qRound(e.mpx.takePeak() * 1000) / 1000.0}, {"composite_overs", (qint64)e.mpx.overs()},
        {"rds", e.rdsOn ? e.rdsText.status() : QJsonObject{{"enabled", false}}},
        {"station", QJsonObject{{"ps", cfg.ps}, {"pi", QString("0x%1").arg(cfg.pi, 4, 16, QChar('0')).toUpper().replace("0X", "0x")},
                                {"stream", cfg.primary.type == "stream" ? cfg.primary.url : QString()}}},
        {"config_file", cfg.path}, {"hostname", QSysInfo::machineHostName()}};
}

static void statusTick(Engine &e, StatusState &st) {
    const double age = e.h.heartbeat > 0 ? nowS() - e.h.heartbeat : nowS() - st.started;
    const bool stalled = checkWatchdog(e, st, age);
    pollStreamEvents(e, st);
    st.lastStatus = buildStatus(e, st, age, stalled);
    if (e.cfg.statusFile.isEmpty()) return;
    QSaveFile f(e.cfg.statusFile);   // atomic replace
    if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(st.lastStatus).toJson(QJsonDocument::Compact) + "\n"); f.commit(); }
}

// ---- web UI callbacks (main thread)

// "" = done, else the error shown in the browser
static QString setSourceFromWeb(Engine &e, const QString &path, const QString &mode) {
    const Failover::Mode m = mode == "primary" ? Failover::HoldPrimary : mode == "backup" ? Failover::HoldBackup : Failover::Auto;
    if (mode != "auto" && mode != "primary" && mode != "backup") return "mode: auto, primary or backup";
    if (path == "main") e.fo.setMode(m);
    else if (path == "sca" && e.scaPath) e.scaPath->setMode(m);
    else if (path == "dsca" && e.dscaPath) e.dscaPath->setMode(m);
    else return path == "sca" || path == "dsca" ? path + " is not enabled" : "path: main, sca or dsca";
    LOGW("manual: %s source %s (from the web UI)", qPrintable(path), mode == "auto" ? "automatic" : qPrintable("held on " + mode));
    e.events.write("manual", {{"path", path}, {"mode", mode}});
    return "";
}

// Copies the config being replaced into the history folder and keeps the newest kConfigHistoryKeep. Returns the copy's path.
static QString keepConfigHistory(const QString &cfgPath) {
    QString hist = kConfigHistoryDir;
    if (!QDir().mkpath(hist)) hist = QFileInfo(cfgPath).absolutePath();
    const QString copy = hist + "/ompxd.conf." + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
    if (!QFile::copy(cfgPath, copy)) LOGW("web: could not keep a copy of the config as %s", qPrintable(copy));
    QStringList old = QDir(hist).entryList({"ompxd.conf.2*"}, QDir::Files, QDir::Name);
    while (old.size() > kConfigHistoryKeep) QFile::remove(hist + "/" + old.takeFirst());
    return copy;
}

// validate, keep the old file, save. Returns the errors shown in the browser (empty = saved; the web UI then restarts the engine)
static QStringList saveConfigFromWeb(const Config &cfg, EventLog &events, const QByteArray &text) {
    if (!QFileInfo(cfg.path).isWritable()) return {"ompxd cannot write " + cfg.path + " (it runs as user " + qgetenv("USER") + "); see the guide"};
    // validate a copy first: a config that would not start never replaces the running one
    const QStringList bad = configlib::validate(text);
    if (!bad.isEmpty()) return bad;
    const QString copy = keepConfigHistory(cfg.path);
    QSaveFile f(cfg.path); f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly) || f.write(text) != text.size() || !f.commit()) return {"cannot write " + cfg.path};
    LOGW("web: config saved (previous one kept as %s); restarting", qPrintable(copy));
    events.write("config_saved", {{"previous", copy}});
    return {};
}

// ---- diagnostics for bug reports: one text file, secrets removed. Reads files only: no process is started, because a
// busy main thread makes the DSCA event barrier late (see mpx.h).
static QByteArray buildDiagnostics(Engine &e, StatusState &st) {
    QByteArray out;
    auto sec = [&](const QString &t) { out += "\n===== " + t.toUtf8() + " =====\n"; };
    auto file = [&](const QString &path, int maxLines = 0) {
        QFile f(path); if (!f.open(QIODevice::ReadOnly)) { out += "(cannot read " + path.toUtf8() + ")\n"; return; }
        QByteArray all = f.readAll();
        if (maxLines > 0) { const QList<QByteArray> l = all.split('\n'); all = QList<QByteArray>(l.mid(0, maxLines)).join('\n') + "\n"; }
        out += all; if (!all.endsWith('\n')) out += '\n';
    };
    out += "oMPX diagnostics\ngenerated: " + QDateTime::currentDateTime().toString(Qt::ISODate).toUtf8() + "\n";
    out += "Secrets in the config (passwords, tokens) are removed. Check the logs below before posting them publicly: they contain host names and addresses.\n";
    sec("Version and system");
    out += "ompxd: " + QByteArray(OMPX_VERSION) + "\nQt: " + qVersion() + "\nhost: " + QSysInfo::machineHostName().toUtf8() + "\nOS: " + QSysInfo::prettyProductName().toUtf8() +
           "\nkernel: " + QSysInfo::kernelType().toUtf8() + " " + QSysInfo::kernelVersion().toUtf8() + " " + QSysInfo::currentCpuArchitecture().toUtf8() + "\n";
    out += "ffmpeg: " + (QStandardPaths::findExecutable(e.cfg.monitorFfmpeg).isEmpty() ? QByteArray("not found") : QStandardPaths::findExecutable(e.cfg.monitorFfmpeg).toUtf8()) + "\n";
    out += "uptime (s): "; file("/proc/uptime", 1); out += "load: "; file("/proc/loadavg", 1);
    sec("Memory"); file("/proc/meminfo", 3);
    sec("Sound cards (ALSA)"); file("/proc/asound/cards"); file("/proc/asound/pcm");
    sec("Active configuration (" + e.cfg.path + ")");
    { QFile f(e.cfg.path); out += f.open(QIODevice::ReadOnly) ? configlib::redact(QString::fromUtf8(f.readAll())).toUtf8() : QByteArray("(cannot read)"); out += "\n"; }
    sec("Status"); out += QJsonDocument(st.lastStatus).toJson(QJsonDocument::Indented);
    sec("Events (newest 200)"); out += tailFile(e.cfg.eventLog, 200);
    sec("Engine log (newest 400)"); out += tailFile(e.cfg.logFile, 400);
    return out;
}

static web::Api makeWebApi(Engine &e, StatusState &st) {
    web::Api api;
    api.status = [&st] { return st.lastStatus; };
    api.setSource = [&e](const QString &path, const QString &mode) { return setSourceFromWeb(e, path, mode); };
    api.tail = [&e](const QString &which, int n) { return tailFile(which == "events" ? e.cfg.eventLog : e.cfg.logFile, n); };
    api.configText = [&e] { QFile f(e.cfg.path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
    api.saveConfig = [&e](const QByteArray &text) { return saveConfigFromWeb(e.cfg, e.events, text); };
    api.configLibrary = [&e] { return configlib::list(e.cfg.path); };
    api.configLibraryGet = [&e](const QString &name, QByteArray *text) { return configlib::get(e.cfg.path, name, text); };
    api.configLibrarySave = [&e](const QString &name, const QByteArray &text) { return configlib::save(e.cfg.path, name, text); };
    api.configLibraryDelete = [&e](const QString &name) { return configlib::remove(e.cfg.path, name); };
    api.rdsPreview = [&e](const QJsonObject &req) { return RdsText::preview(e.cfg, req); };
    api.diagnostics = [&e, &st] { return buildDiagnostics(e, st); };
    api.restart = [&e] { LOGW("web: restart requested"); e.events.write("restart_requested", {}); e.stop = true; };
    api.feedStatus = [&e] { return e.feed->status(); };
    api.setFeed = [&e](const QString &output, bool run, const QString &who) {
        const int i = FeedGate::indexOf(output); bool was = true;
        if (!e.feed->setRunning(i, run, &was)) return QString("no such output: ") + output;
        if (was != run) {
            if (run) LOGW("web: exciter feed RESUMED on %s by %s", qPrintable(output), qPrintable(who));
            else LOGW("web: exciter feed STOPPED on %s by %s: the composite is no longer sent", qPrintable(output), qPrintable(who));
            e.events.write(run ? "feed_resume" : "feed_stop", {{"output", output}, {"by", who}});
        }
        return QString();
    };
    if (e.cfg.testTone) {
        api.testToneStatus = [&e] { QJsonObject o = e.tt.status(); o["max_s"] = e.cfg.testToneMaxMin * 60; return o; };
        api.testTone = [&e](const QJsonObject &b, const QString &who) {
            if (b["mode"].toString() == "off") {
                if (e.tt.status()["active"].toBool()) { LOGW("web: test tone stopped by %s", qPrintable(who)); e.events.write("test_tone_stop", {{"by", who}}); }
                e.tt.stop(); return QString();
            }
            const double maxS = e.cfg.testToneMaxMin * 60.0;
            const QString err = e.tt.start(b["mode"].toString(), b["wave"].toString(), b["hz"].toDouble(), b["level_pct"].toDouble(), b["channel"].toString("both"),
                                           b["seconds"].toDouble(maxS < 300 ? maxS : 300), maxS,
                                           b["hz2"].toDouble(), b["ratio"].toDouble(1.0), b["sweep_s"].toDouble(10.0));
            if (err.isEmpty()) {
                LOGW("web: TEST TONE ON AIR by %s: %s %s %.3f Hz%s, %.1f %%", qPrintable(who), qPrintable(b["mode"].toString()), qPrintable(b["wave"].toString()), b["hz"].toDouble(),
                     qPrintable(b["wave"].toString() == "sweep" || b["wave"].toString() == "twotone" ? QString(" and %1 Hz").arg(b["hz2"].toDouble()) : QString()), b["level_pct"].toDouble());
                e.events.write("test_tone_start", {{"by", who}, {"mode", b["mode"].toString()}, {"wave", b["wave"].toString()}, {"hz", b["hz"].toDouble()}, {"hz2", b["hz2"].toDouble()}, {"level_pct", b["level_pct"].toDouble()}});
            }
            return err;
        };
    }
    api.scopeBridge = e.cfg.webScope == "bridge";
    if (e.cfg.webScope == "tap") { api.scopeTap = [&e](float *dst, int n) { return e.tap.latest(dst, n); }; api.scopeRate = Mpx::RATE;
        api.scopeEnv = [&e](int n, float *mn, float *mx) { return e.tap.envelope(n, mn, mx); };
        api.scopeEnvStepMs = 1000.0 * ScopeTap::kStepFrames / Mpx::RATE; }
    if (e.monitor) {
        api.monitor = [&e] { return e.monitor->status(); };
        api.setMonitorSource = [&e](const QString &name) { return e.monitor->setSource(name) ? QString() : QString("unknown source"); };
        api.monitorProxy = e.cfg.monitorProxy; api.monitorHost = e.cfg.monitorHost; api.monitorPort = e.cfg.monitorPort;
        api.monitorMount = e.cfg.monitorMount; api.monitorUrl = e.cfg.monitorUrl;
    }
    api.asset = [](const QString &name) { QFile f(":/web/" + name); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("missing " + name.toUtf8()); };
    return api;
}

// ---- signals and shutdown

// one byte from onSignal(): HUP reopens the logs, TERM/INT stop the engine
static void handleSignalByte(EventLog &events, std::atomic<bool> &stop) {
    char c; if (::read(sigFd[1], &c, 1) != 1) return;
    if (c == SIGHUP) { Log::get().reopen(); events.reopen(); LOGI("SIGHUP: logs reopened"); return; }
    if (!stop) LOGI("signal %d: stopping", (int)c);   // timeout(1) can deliver TERM twice
    stop = true;
}

// after the audio thread has joined and the web server is gone: stop the decoders, print the bench result, final log
static int finishRun(Engine &e, int rc) {
    const Health &h = e.h;
    if (e.src.stream) e.src.stream->stop();
    if (e.src.bstream) e.src.bstream->stop();
    if (e.opt.bench > 0) {
        const double rtf = (h.blocks * e.blockS) / std::max(e.benchWall, 1e-9);
        printf("bench: %.1f s of audio in %.2f s wall = %.2fx real time (dsp load %.0f%% of one core at real time; processing chain %.0f%%)\n",
               h.blocks * e.blockS, e.benchWall, rtf, 100.0 / rtf, 100.0 * h.procLoadAvg / rtf);   // procLoadAvg = share of wall time
    }
    const bool failed = h.state == 3;
    LOGI("ompxd stopped after %ld blocks (%.1f s of audio), %ld late, %ld switches, %ld output xruns, %ld backup xruns%s",
         h.blocks.load(), h.blocks * e.blockS, h.late.load(), h.switches.load(), (long)e.src.sink->stats.xruns, (long)e.src.backup->stats.xruns, failed ? ", FAILED" : "");
    e.events.write("stop", {{"failed", failed}, {"switches", (qint64)h.switches.load()}});
    if (!e.cfg.statusFile.isEmpty()) QFile::remove(e.cfg.statusFile);
    return failed ? 1 : rc;
}

// Start-up order matters: RDS starts before the audio thread (the first RT groups already carry the now-playing text),
// the web server after the status timer. Destruction runs in reverse, so everything the audio thread and the timers use
// outlives them (the audio thread is joined and the web server reset before main() returns).
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    Options opt;
    if (!parseArgs(argc, argv, opt)) return opt.exitCode;

    Config cfg;
    if (!loadConfig(opt.cfgPath, cfg)) return 2;
    if (opt.check) { printf("config ok: %s\n", qPrintable(opt.cfgPath)); return 0; }
    if (opt.setPw) return setPassword(cfg.webPasswordFile);
    if (opt.siggen) runSiggen(cfg, opt);
    if (opt.bench > 0) applyBenchOverrides(cfg);

    setupLogging(cfg, opt);
    EventLog events; events.open(cfg.eventLog);
    if (!installSignalHandlers()) return 1;
    lockMemory(cfg);

    Mpx mpx(&app);
    mpx.configure(cfg);
    Processor proc(Mpx::RATE, Mpx::BLOCK_FRAMES);
    setupProcessing(cfg, proc);
    LOGI("composite clipper: %s", mpx.compositeClipper() ? "on" : "off");
    LOGI("output gain: %+.1f dB%s", cfg.outGainDb, cfg.outGainDb == 0 ? " (composite full scale = card full scale)" : "");

    Sources src;
    if (!openSources(cfg, src)) return 1;
    logStartup(cfg, opt, src);
    std::unique_ptr<ServicePath> scaPath, dscaPath;
    const bool needInput = startServices(cfg, events, scaPath, dscaPath);
    events.write("start", {{"version", OMPX_VERSION}, {"primary", QString::fromStdString(src.primDesc)}, {"backup", QString::fromStdString(src.backupDesc)},
                           {"output", QString::fromStdString(src.sink->desc())}});

    Health h; std::atomic<bool> stop{false};
    const double blockS = (double)Mpx::BLOCK_FRAMES / Mpx::RATE;
    Failover fo(failoverSettings(cfg), Mpx::RATE, [&](const std::string &ev, const std::string &from, const std::string &to, const std::string &why) {
        onFailoverEvent(events, h, ev, from, to, why);
    });

    // RDS RadioText: started before the audio thread, so the first RT groups already carry the now-playing text
    // when it can be read quickly (a file); a URL fetch follows within a second or so.
    RdsText rdsText(cfg, mpx, [&] { return h.active.load() != Failover::Primary; },
                    [&] { return src.stream ? src.stream->title() : std::string(); },
                    [&](const QString &ev, const QJsonObject &f) { events.write(ev, f); });
    rdsText.setAudioClock([&] { return (qint64)h.blocks.load() * Mpx::BLOCK_MS; });
    const bool rdsOn = cfg.encoder && cfg.rds && opt.bench <= 0;
    if (rdsOn) rdsText.start();

    DscaText dscaText; dscaText.ps = RdsText::toRds(cfg.dscaPs.isEmpty() ? cfg.ps : cfg.dscaPs, 8);
    StatusState st;
    Engine eng{app, opt, cfg, events, src, h, stop, mpx, proc, fo, rdsText, dscaText, scaPath, dscaPath};
    eng.rdsOn = rdsOn; eng.needInput = needInput; eng.blockS = blockS; eng.outGain = pow(10.0, cfg.outGainDb / 20);
    eng.benchBlocks = opt.bench > 0 ? (long)ceil(opt.bench / blockS) : 0;

    QTimer dscaTimer; dscaTimer.setInterval(kDscaTickMs);
    QObject::connect(&dscaTimer, &QTimer::timeout, [&] { dscaTextTick(eng, dscaText); });
    if (dscaPath && opt.bench <= 0) dscaTimer.start();

    std::unique_ptr<MonitorFeed> monitor;
    if (cfg.monitor && opt.bench <= 0) {
        MonitorSettings ms; ms.ffmpeg = cfg.monitorFfmpeg; ms.host = cfg.monitorHost; ms.port = cfg.monitorPort; ms.mount = cfg.monitorMount;
        ms.user = cfg.monitorUser; ms.password = cfg.monitorPassword; ms.codec = cfg.monitorCodec; ms.kbps = cfg.monitorKbps; ms.name = cfg.monitorName;
        monitor = std::make_unique<MonitorFeed>(ms, Mpx::RATE, MonitorFeed::sourceFromName(cfg.monitorSource));
        eng.monitor = monitor.get();
    }

    if (cfg.rtPlus && cfg.rds && !Mpx::rtPlusSupported())
        LOGW("rds: rt_plus=true but this libJMPX has no RT+: apply patches/libJMPX-rtplus.patch to it and rebuild libJMPX; RT+ is off");
    eng.feed = std::make_unique<FeedGate>(Mpx::RATE, cfg.rightChannel == "mpx" ? 2 : 1);

    std::thread audio([&] { audioLoop(eng); });
    if (monitor) monitor->start();

    st.started = nowS();
    QTimer status; status.setInterval(kStatusMs);
    QObject::connect(&status, &QTimer::timeout, [&] { statusTick(eng, st); });
    status.start();

    std::unique_ptr<web::WebServer> webSrv;
    if (cfg.web && opt.bench <= 0) {
        const QString sessFile = (cfg.statusFile.isEmpty() ? QDir::tempPath() : QFileInfo(cfg.statusFile).absolutePath()) + "/web-sessions";
        webSrv = std::make_unique<web::WebServer>(cfg.webPasswordFile, sessFile, cfg.kioskFrom, cfg.webSessionH, makeWebApi(eng, st));
        webSrv->listen(cfg.webListen, cfg.webPort);   // a busy port is logged; the audio keeps running
    }

    QSocketNotifier sn(sigFd[1], QSocketNotifier::Read);
    QObject::connect(&sn, &QSocketNotifier::activated, [&] { handleSignalByte(events, stop); });

    const int rc = app.exec();
    stop = true; audio.join();
    webSrv.reset();
    eng.monitor = nullptr; monitor.reset();   // after the audio thread has joined: it was the only user of push()
    return finishRun(eng, rc);
}

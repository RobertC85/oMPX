// config.h: ompxd's configuration (INI file, read with QSettings). engine/etc/ompxd.conf is the user documentation of
// every key; TECHSPEC section 11 describes load()/validate().
//
// Thread: load() and validate() run on the main thread (at start-up and again for every web save, on a temp file
// first); the resulting Config is then read-only and shared by reference. Not used on the audio thread after start.
// Header-only (tests/loudness.cpp includes it and builds with only proc.cpp).
//
// Invariants: every key has a default here, a parse in load(), a range check in validate() and a line in
// ompxd.conf. Free-text values must be read with S() (QSettings splits unquoted commas into a list). validate()
// returns every error at once, and any error means exit code 2 (the supervisor quotes the first lines).
// The spectrum-plan check at the end of validate() must cover any new subcarrier.
#pragma once
#include <QFile>
#include <QHostAddress>
#include <QRegularExpression>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <string>
#include "proc.h"

struct Config {
    // [engine]
    int sampleRate = 192000;           // composite rate; fixed at 192 kHz for alpha
    int rtPriority = 70;               // SCHED_FIFO priority of the audio thread, 0 = normal scheduling
    bool lockMemory = true;            // mlockall() to avoid page faults in the audio path
    QString statusFile = "/run/ompx/status.json";
    QString logFile = "/var/log/ompx/ompxd.log";
    QString logLevel = "info";
    // [primary] / [backup]  program audio sources
    struct Src {
        QString type;                  // primary: stream | alsa | tone | silence
                                       // backup: alsa | stream | files | tone | silence
                                       // SCA/DSCA services: stream | input | tone | silence
        QString url, device = "hw:1,0";
        QString path, stateFile;       // type=files: folder, .m3u playlist or file; where the current file is remembered
        bool shuffle = false;
        QString channel = "mix";       // services, type=input: left | right | mix of the main [backup] sound-card input
        double toneLeftHz = 400, toneRightHz = 1000, toneDbfs = -12;
        int latencyMs = 150, bufferMs = 3000, timeoutS = 8, reconnectMaxS = 30;
    };
    Src primary = mk("stream"), backup = mk("silence");
    static Src mk(const char *t) { Src s; s.type = t; return s; }
    // [failover]
    double failbackDelayS = 30, crossfadeMs = 200, silenceDbfs = -50, silenceTimeoutS = 0;
    QString eventLog = "/var/log/ompx/events.log";
    // [output] composite
    QString outType = "null";          // null | wav | alsa
    QString outDevice = "hw:1,0";
    QString outPath = "/tmp/ompx-mpx.wav";
    QString rightChannel = "mpx";      // mpx (same composite on both) | silent
    int outLatencyMs = 150;
    double outGainDb = 0;              // composite trim before the output, -60..0 dB (sets the transmitter's deviation)
    // [mpx]
    bool encoder = true;               // false = bypass: output the program audio itself (testing / VM)
    bool stereo = true, rds = true;
    QString compositeClipper = "auto"; // auto (on only when [processing] is off) | true | false
    // [processing] [agc] [eq] [multiband] [band1..5]  audio processing chain (Phase 3)
    ProcSettings proc;
    QString preemphasis = "75us";      // 75us | 50us | none
    double monoLevel = 0.9, level38k = 0.9, pilotLevel = 0.09, rdsLevel = 0.04;
    // [rds]
    int pi = 0x1234, pty = 0; QString ps = "oMPX", rt = "oMPX headless engine";
    bool tp = false, ta = false, ct = true, rbds = true;
    // RadioText from now-playing (Phase 4): rt above is the default, used when there's nothing better
    QString rtSource = "none";         // none | url | file | stream
    QString rtUrl, rtFile = "/dev/shm/waxz-rds/rt.txt", rtFormat = "{artist} - {title}", rtOnBackup = "default";
    double rtPollS = 5, rtHoldS = 120, rtShare = 0.3; int rtTimeoutS = 5;
    // Metadata: how a combined "Artist - Title" string is split, what counts as non-music, when metadata is stale, and RT+
    QString parseSeparator = "-", parseOrder = "artist_title", parseRegex, nonMusicRegex;
    double staleMin = 30; bool rtPlus = false;
    // Dynamic PS: static (ps above) | scroll (an 8-character window moving along ps_text) | words (ps_text a page
    // of whole words at a time). ps_text fields: {ps} (the static PS) and {rt} (the RadioText on air now).
    QString psMode = "static", psText = "{ps} {rt}", psTextDefault;   // psTextDefault: while RT is the default (empty = ps_text)
    double psStepS = 0, psHoldS = 3; int psScrollChars = 1;   // step 0 = per mode (scroll 1 s, words 2 s)
    // Subcarrier services (Phase 5). Each has its own primary/backup audio and failover, independent of the main
    // program and of each other; a switch changes only that service's audio, never the composite or the modulators.
    struct Svc {
        Src primary = mk("silence"), backup = mk("silence");
        double failbackDelayS = 10, crossfadeMs = 200, silenceDbfs = -50, silenceTimeoutS = 0;
    };
    // [sca] analog SCA: FM subcarrier (ompxd's own modulator, see mpx.cpp)
    bool sca = false; Svc scaSvc;
    double scaCarrier = 67000, scaDeviation = 3000, scaAudioHz = 3500, scaLevel = 0.10; QString scaPreemphasis = "none";
    // [dsca] digital SCA: libJMPX's OQPSK modem with Opus audio
    bool dsca = false; Svc dscaSvc;
    double dscaBitrate = 16000, dscaCarrier = 80000, dscaExcess = 0.5, dscaLevel = 0.10;
    int dscaMode = 1, opusBitrate = 9000; bool dscaSendRds = true;
    QString dscaPs, dscaRt = "oMPX DSCA", dscaRtFrom = "source";   // ps empty = the RDS PS; rt_from source | main
    // occupied band edges (Hz) used by the spectrum plan
    double scaLo() const { return scaCarrier - scaDeviation - scaAudioHz; }
    double scaHi() const { return scaCarrier + scaDeviation + scaAudioHz; }
    double dscaHalfBw() const { return 0.5 * (1 + dscaExcess) * dscaBitrate / 2; }   // libJMPX's DSCA band-pass width / 2

    // [web] browser UI and kiosk screen (Phase 6)
    bool web = true;
    QString webListen = "0.0.0.0";     // address to listen on (127.0.0.1 = this machine only)
    // [testtone] calibration tones on air from the web UI (admins only; they always stop by themselves)
    bool testTone = true; int testToneMaxMin = 15;
    int webPort = 8080;
    // [monitor] listen to the station from the web UI: ompxd sends audio to an Icecast mount (via the ffmpeg program) and
    // the UI plays it through the login-protected /listen.mp3
    bool monitor = false;
    QString monitorHost = "127.0.0.1", monitorMount = "/ompx-monitor.mp3", monitorUser = "source", monitorPassword;
    QString monitorPasswordFile;       // alternative to password: first line of this file (the config file is world-readable)
    QString monitorCodec = "mp3", monitorName = "oMPX monitor", monitorSource = "program", monitorFfmpeg = "ffmpeg", monitorUrl;
    int monitorPort = 8000, monitorKbps = 96;
    bool monitorProxy = true;           // the UI plays /listen.mp3 (needs a login); false = plays monitorUrl directly
    QString webScope = "tap";           // scope/FFT source: tap = the engine's own composite (no sound-card input needed) | bridge = etc/ompx-scope-bridge.py | off
    QString webPasswordFile = "/etc/ompx/web.passwd";   // made with: ompxd --set-password (no file = no login possible)
    QStringList kioskFrom{"127.0.0.1", "::1"};          // addresses that see the read-only kiosk page and status without a login
    QString webDonateUrl;              // optional: shows one quiet "support development" line in the Account tab (nothing is shown when empty)
    int webSessionH = 12;              // a login lasts this many hours

    QStringList errors;
    QString path;                      // the file loaded

    Config() {
        // service test tones: DSCA 440/660 Hz at -10 dBFS (as in the JDSCA loopback test); SCA 1 kHz (primary), 400 Hz (backup)
        for (Src *s : {&dscaSvc.primary, &dscaSvc.backup}) { s->toneLeftHz = 440; s->toneRightHz = 660; s->toneDbfs = -10; }
        scaSvc.primary.toneLeftHz = scaSvc.primary.toneRightHz = 1000; scaSvc.backup.toneLeftHz = scaSvc.backup.toneRightHz = 400;
        scaSvc.primary.toneDbfs = scaSvc.backup.toneDbfs = -10;
        for (Svc *v : {&scaSvc, &dscaSvc}) v->primary.bufferMs = v->backup.bufferMs = 2000;
    }

    bool load(const QString &file) {
        path = file;
        QSettings s(path, QSettings::IniFormat);
        if (s.status() != QSettings::NoError) { errors << "cannot parse " + path; return false; }
        // QSettings splits unquoted values at commas into a list: join them back (texts like RT contain commas)
        auto S = [&](const char *k, QString &v) { QVariant x = s.value(k, v); v = (x.type() == QVariant::StringList ? x.toStringList().join(", ") : x.toString()).trimmed(); };
        auto I = [&](const char *k, int &v) { bool ok; int x = s.value(k, v).toString().toInt(&ok, 0); if (ok) v = x; else errors << QString("%1: not an integer").arg(k); };
        auto D = [&](const char *k, double &v) { bool ok; double x = s.value(k, v).toDouble(&ok); if (ok) v = x; else errors << QString("%1: not a number").arg(k); };
        auto B = [&](const char *k, bool &v) {
            QString x = s.value(k, v ? "true" : "false").toString().toLower();
            if (x == "true" || x == "yes" || x == "1" || x == "on") v = true; else if (x == "false" || x == "no" || x == "0" || x == "off") v = false;
            else errors << QString("%1: expected true/false").arg(k); };
        I("engine/sample_rate", sampleRate); I("engine/rt_priority", rtPriority); B("engine/lock_memory", lockMemory);
        S("engine/status_file", statusFile); S("engine/log_file", logFile); S("engine/log_level", logLevel);
        if (s.childGroups().contains("input")) errors << "[input] was replaced by [primary] and [backup] in Phase 2; see ompxd.conf";
        auto readSrc = [&](const QByteArray &sec, Src &c) {
            auto k = [&](const char *n) { static QByteArray b; b = sec + "/" + n; return b.constData(); };
            S(k("type"), c.type); S(k("url"), c.url); S(k("device"), c.device); S(k("channel"), c.channel);
            S(k("path"), c.path); S(k("state_file"), c.stateFile); B(k("shuffle"), c.shuffle);
            D(k("tone_left_hz"), c.toneLeftHz); D(k("tone_right_hz"), c.toneRightHz); D(k("tone_dbfs"), c.toneDbfs);
            I(k("latency_ms"), c.latencyMs); I(k("buffer_ms"), c.bufferMs); I(k("timeout_s"), c.timeoutS); I(k("reconnect_max_s"), c.reconnectMaxS);
            c.type = c.type.toLower(); c.channel = c.channel.toLower();
        };
        readSrc("primary", primary); readSrc("backup", backup);
        readSrc("sca_primary", scaSvc.primary); readSrc("sca_backup", scaSvc.backup);
        readSrc("dsca_primary", dscaSvc.primary); readSrc("dsca_backup", dscaSvc.backup);
        auto readSvc = [&](const QByteArray &sec, Svc &v) {
            D((sec + "/failback_delay_s").constData(), v.failbackDelayS); D((sec + "/crossfade_ms").constData(), v.crossfadeMs);
            D((sec + "/silence_dbfs").constData(), v.silenceDbfs); D((sec + "/silence_timeout_s").constData(), v.silenceTimeoutS);
        };
        readSvc("sca", scaSvc); readSvc("dsca", dscaSvc);
        D("failover/failback_delay_s", failbackDelayS); D("failover/crossfade_ms", crossfadeMs);
        D("failover/silence_dbfs", silenceDbfs); D("failover/silence_timeout_s", silenceTimeoutS); S("failover/event_log", eventLog);
        B("mpx/encoder", encoder);
        S("output/type", outType); S("output/device", outDevice); S("output/path", outPath); S("output/right_channel", rightChannel); I("output/latency_ms", outLatencyMs); D("output/gain_db", outGainDb);
        B("mpx/stereo", stereo); B("mpx/rds", rds); S("mpx/composite_clipper", compositeClipper); S("mpx/preemphasis", preemphasis);
        compositeClipper = compositeClipper.toLower();
        // processing chain
        ProcSettings &p = proc;
        B("processing/enabled", p.enabled); D("processing/input_gain_db", p.inputGainDb); D("processing/hpf_hz", p.hpfHz);
        D("processing/drive_db", p.driveDb); B("processing/clipper", p.clipper); D("processing/clipper_db", p.clipperDb);
        D("processing/ceiling_db", p.ceilingDb); D("processing/limiter_release_ms", p.limiterReleaseMs); D("processing/lowpass_hz", p.lowpassHz);
        B("agc/enabled", p.agc); D("agc/target_dbfs", p.agcTargetDbfs); D("agc/max_gain_db", p.agcMaxGainDb); D("agc/max_cut_db", p.agcMaxCutDb);
        D("agc/attack_s", p.agcAttackS); D("agc/release_s", p.agcReleaseS); D("agc/gate_dbfs", p.agcGateDbfs); D("agc/window_ms", p.agcWindowMs);
        // lists: "a b c" or "a, b, c" (QSettings turns comma lists into string lists)
        auto words = [&](const char *k, const QString &def) {
            QVariant v = s.value(k, def);
            QString str = v.type() == QVariant::StringList ? v.toStringList().join(" ") : v.toString();
            return str.split(QRegularExpression("[\\s,]+"), Qt::SkipEmptyParts);
        };
        auto nums = [&](const char *k, const QStringList &w, std::vector<double> &out) {
            out.clear(); for (auto &x : w) { bool ok; double d = x.toDouble(&ok); if (ok) out.push_back(d); else { errors << QString("%1: '%2' is not a number").arg(k, x); return false; } }
            return true;
        };
        p.eq.clear();
        for (int i = 1; i <= 8; i++) {
            QByteArray k = "eq/band" + QByteArray::number(i);
            QStringList w = words(k.constData(), "");
            if (w.isEmpty()) continue;
            std::vector<double> v;
            if (w.size() != 4 || !nums(k.constData(), w.mid(1), v)) { errors << QString("%1: expected 'type freq_hz gain_db q'").arg(k.constData()); continue; }
            const QString t = w[0].toLower(); const int n0 = errors.size();
            if (!QStringList{"peak", "lowshelf", "highshelf", "lowpass", "highpass"}.contains(t)) errors << QString("%1: type peak|lowshelf|highshelf|lowpass|highpass").arg(k.constData());
            if (v[0] < 10 || v[0] > 20000) errors << QString("%1: freq 10..20000 Hz").arg(k.constData());
            if (v[1] < -24 || v[1] > 24) errors << QString("%1: gain -24..24 dB").arg(k.constData());
            if (v[2] < 0.1 || v[2] > 20) errors << QString("%1: q 0.1..20").arg(k.constData());
            if (errors.size() == n0) p.eq.push_back({t.toStdString(), v[0], v[1], v[2]});
        }
        B("multiband/enabled", p.multiband);
        { std::vector<double> x; QString def; for (double f : p.crossoverHz) def += QString::number(f) + " ";
          if (nums("multiband/crossover_hz", words("multiband/crossover_hz", def), x)) p.crossoverHz = x; }
        { std::vector<ProcSettings::Band> b = p.bands; b.resize(p.crossoverHz.size() + 1, {-24, 3, 10, 200, 3, 6});
          for (size_t i = 0; i < b.size() && i < 5; i++) {
              QByteArray g = "band" + QByteArray::number((int)i + 1) + "/";
              D((g + "threshold_dbfs").constData(), b[i].thresholdDbfs); D((g + "ratio").constData(), b[i].ratio);
              D((g + "attack_ms").constData(), b[i].attackMs); D((g + "release_ms").constData(), b[i].releaseMs);
              D((g + "gain_db").constData(), b[i].gainDb); D((g + "knee_db").constData(), b[i].kneeDb);
          }
          p.bands = b; }
        D("mpx/mono_level", monoLevel); D("mpx/stereo_38k_level", level38k); D("mpx/pilot_level", pilotLevel); D("mpx/rds_level", rdsLevel);
        I("rds/pi", pi); I("rds/pty", pty); S("rds/ps", ps); S("rds/rt", rt); B("rds/tp", tp); B("rds/ta", ta); B("rds/ct", ct); B("rds/rbds", rbds);
        S("rds/rt_source", rtSource); S("rds/rt_url", rtUrl); S("rds/rt_file", rtFile); S("rds/rt_on_backup", rtOnBackup);
        S("rds/rt_format", rtFormat);
        S("rds/parse_separator", parseSeparator); S("rds/parse_order", parseOrder); S("rds/parse_regex", parseRegex); S("rds/non_music_regex", nonMusicRegex);
        D("rds/stale_minutes", staleMin); B("rds/rt_plus", rtPlus); parseOrder = parseOrder.toLower();
        S("rds/ps_mode", psMode); psMode = psMode.toLower(); S("rds/ps_text", psText); S("rds/ps_text_default", psTextDefault);
        D("rds/ps_step_s", psStepS); D("rds/ps_hold_s", psHoldS); I("rds/ps_scroll_chars", psScrollChars);
        D("rds/rt_poll_s", rtPollS); D("rds/rt_hold_s", rtHoldS); D("rds/rt_share", rtShare); I("rds/rt_timeout_s", rtTimeoutS);
        rtSource = rtSource.toLower(); rtOnBackup = rtOnBackup.toLower();
        B("sca/enabled", sca); D("sca/carrier_hz", scaCarrier); D("sca/deviation_hz", scaDeviation); D("sca/audio_hz", scaAudioHz);
        D("sca/level", scaLevel); S("sca/preemphasis", scaPreemphasis); scaPreemphasis = scaPreemphasis.toLower();
        B("dsca/enabled", dsca); D("dsca/bitrate", dscaBitrate); D("dsca/carrier_hz", dscaCarrier);
        D("dsca/rolloff", dscaExcess); D("dsca/level", dscaLevel); I("dsca/mode", dscaMode); I("dsca/opus_bitrate", opusBitrate); B("dsca/send_rds", dscaSendRds);
        S("dsca/ps", dscaPs); S("dsca/rt", dscaRt); S("dsca/rt_from", dscaRtFrom); dscaRtFrom = dscaRtFrom.toLower();
        if (s.contains("dsca/source")) {   // Phase 1-4 key: the DSCA test source, now [dsca_primary] type
            QString t; S("dsca/source", t);
            if (s.childGroups().contains("dsca_primary")) errors << "dsca/source: remove it; [dsca_primary] replaces it";
            else dscaSvc.primary.type = t.toLower();
        }
        B("web/enabled", web); S("web/listen", webListen); I("web/port", webPort); S("web/password_file", webPasswordFile); S("web/scope", webScope);
        I("web/session_hours", webSessionH); S("web/donate_url", webDonateUrl);
        B("testtone/enabled", testTone); I("testtone/max_minutes", testToneMaxMin);
        B("monitor/enabled", monitor); S("monitor/host", monitorHost); I("monitor/port", monitorPort); S("monitor/mount", monitorMount);
        S("monitor/user", monitorUser); S("monitor/password", monitorPassword); S("monitor/password_file", monitorPasswordFile); S("monitor/codec", monitorCodec); I("monitor/bitrate_kbps", monitorKbps);
        S("monitor/name", monitorName); S("monitor/source", monitorSource); S("monitor/ffmpeg", monitorFfmpeg);
        B("monitor/proxy", monitorProxy); S("monitor/listen_url", monitorUrl);
        monitorCodec = monitorCodec.toLower(); monitorSource = monitorSource.toLower();
        if (monitor && monitorPassword.isEmpty() && !monitorPasswordFile.isEmpty()) {
            QFile pf(monitorPasswordFile);
            if (pf.open(QIODevice::ReadOnly)) monitorPassword = QString::fromUtf8(pf.readLine()).trimmed();
            else errors << "monitor/password_file: cannot read " + monitorPasswordFile;
        }
        if (s.contains("web/kiosk_from")) kioskFrom = words("web/kiosk_from", "");
        p.preemphasis = preemphasis.toStdString();
        validate();
        return errors.isEmpty();
    }
    void validate() {
        auto in = [](const QString &v, const QStringList &ok) { return ok.contains(v); };
        if (sampleRate != 192000) errors << "engine/sample_rate: only 192000 is supported in alpha";
        if (rtPriority < 0 || rtPriority > 95) errors << "engine/rt_priority: 0..95";
        if (!in(logLevel, {"debug", "info", "warn", "error"})) errors << "engine/log_level: debug|info|warn|error";
        if (!in(primary.type, {"stream", "alsa", "tone", "silence"})) errors << "primary/type: stream|alsa|tone|silence";
        if (!in(backup.type, {"alsa", "stream", "files", "tone", "silence"})) errors << "backup/type: alsa|stream|files|tone|silence";
        if (primary.type == "stream" && !QRegularExpression("^(https?|icecast)://\\S+$").match(primary.url).hasMatch())
            errors << "primary/url: http(s):// URL required for type=stream";
        if (backup.type == "stream" && !QRegularExpression("^(https?|icecast)://\\S+$").match(backup.url).hasMatch())
            errors << "backup/url: http(s):// URL required for type=stream";
        if (backup.type == "stream" && primary.type == "stream" && backup.url == primary.url)
            errors << "backup/url: the same stream as the primary (it would fail together with it)";
        // a missing folder is not an error here: a NAS share may be mounted after ompxd starts (status shows it)
        if (backup.type == "files" && backup.path.isEmpty()) errors << "backup/path: a folder, .m3u playlist or file required for type=files";
        if (in(backup.type, {"stream", "files"})) {
            if (backup.bufferMs < 500 || backup.bufferMs > 20000) errors << "backup/buffer_ms: 500..20000";
            if (backup.timeoutS < 2 || backup.timeoutS > 60) errors << "backup/timeout_s: 2..60";
        }
        if (primary.type == "alsa" && backup.type == "alsa" && primary.device == backup.device) errors << "primary and backup use the same ALSA device";
        if (primary.bufferMs < 500 || primary.bufferMs > 20000) errors << "primary/buffer_ms: 500..20000";
        if (primary.timeoutS < 2 || primary.timeoutS > 60) errors << "primary/timeout_s: 2..60";
        if (failbackDelayS < 0 || failbackDelayS > 3600) errors << "failover/failback_delay_s: 0..3600";
        if (crossfadeMs < 0 || crossfadeMs > 5000) errors << "failover/crossfade_ms: 0..5000";
        if (silenceTimeoutS < 0) errors << "failover/silence_timeout_s: >= 0 (0 = off)";
        if (!in(outType, {"null", "wav", "alsa"})) errors << "output/type: null|wav|alsa";
        if (!in(rightChannel, {"mpx", "silent"})) errors << "output/right_channel: mpx|silent";
        if (outGainDb < -60 || outGainDb > 0) errors << "output/gain_db: -60..0 (0 = full scale; above it the composite would clip)";
        if (!in(preemphasis, {"75us", "50us", "none"})) errors << "mpx/preemphasis: 75us|50us|none";
        for (auto p : {std::make_pair("mpx/mono_level", monoLevel), std::make_pair("mpx/stereo_38k_level", level38k),
                       std::make_pair("mpx/pilot_level", pilotLevel), std::make_pair("mpx/rds_level", rdsLevel), std::make_pair("dsca/level", dscaLevel)})
            if (p.second < 0 || p.second > 1.0) errors << QString("%1: 0..1").arg(p.first);
        if (pilotLevel > 0.15) errors << "mpx/pilot_level: 0..0.15 (usually 0.08..0.10)";
        if (ps.size() > 8) errors << "rds/ps: at most 8 characters";
        if (rt.size() > 64) errors << "rds/rt: at most 64 characters";
        if (pi < 0 || pi > 0xFFFF) errors << "rds/pi: 0x0000..0xFFFF";
        if (pty < 0 || pty > 31) errors << "rds/pty: 0..31";
        if (!in(rtSource, {"none", "url", "file", "stream"})) errors << "rds/rt_source: none|url|file|stream";
        if (rtSource == "url" && !QRegularExpression("^https?://\\S+$").match(rtUrl).hasMatch()) errors << "rds/rt_url: http(s):// URL required for rt_source=url";
        if (rtSource == "file" && rtFile.isEmpty()) errors << "rds/rt_file: path required for rt_source=file";
        if (rtSource == "stream" && primary.type != "stream") errors << "rds/rt_source=stream needs primary/type=stream";
        if (rtFormat.isEmpty()) errors << "rds/rt_format: empty (e.g. {artist} - {title})";
        if (parseSeparator.trimmed().isEmpty()) errors << "rds/parse_separator: not empty (e.g. -)";
        if (!in(parseOrder, {"artist_title", "title_artist"})) errors << "rds/parse_order: artist_title|title_artist";
        // The config reader treats a backslash as an escape (\s becomes s, \b a control character): regexes need each one doubled.
        static const QRegularExpression ctl("[\\x00-\\x08\\x0b-\\x1f]");
        if (parseRegex.contains(ctl)) errors << "rds/parse_regex: contains a control character; write each backslash twice (\\\\s, \\\\b) or use [[:space:]]";
        if (nonMusicRegex.contains(ctl)) errors << "rds/non_music_regex: contains a control character; write each backslash twice (\\\\s, \\\\b) or use [[:space:]]";
        if (!parseRegex.isEmpty()) {
            const QRegularExpression re(parseRegex);
            if (!re.isValid()) errors << "rds/parse_regex: " + re.errorString();
            else if (!re.namedCaptureGroups().contains("artist") && !re.namedCaptureGroups().contains("title")) errors << "rds/parse_regex: needs a named group (?<artist>...) and/or (?<title>...)";
        }
        if (!nonMusicRegex.isEmpty() && !QRegularExpression(nonMusicRegex).isValid()) errors << "rds/non_music_regex: " + QRegularExpression(nonMusicRegex).errorString();
        if (staleMin < 0 || staleMin > 1440) errors << "rds/stale_minutes: 0 (off)..1440";
        if (!in(rtOnBackup, {"default", "keep"})) errors << "rds/rt_on_backup: default|keep";
        if (rtPollS < 1 || rtPollS > 600) errors << "rds/rt_poll_s: 1..600";
        if (rtTimeoutS < 1 || rtTimeoutS > 60) errors << "rds/rt_timeout_s: 1..60";
        if (rtHoldS < 0 || rtHoldS > 86400) errors << "rds/rt_hold_s: 0..86400";
        if (rtShare < 0.05 || rtShare > 0.8) errors << "rds/rt_share: 0.05..0.8";
        if (!in(psMode, {"static", "scroll", "words"})) errors << "rds/ps_mode: static|scroll|words";
        if (psMode != "static" && psText.trimmed().isEmpty()) errors << "rds/ps_text: empty (e.g. {ps} {rt})";
        // a receiver needs the full PS (4 groups) about twice before it shows it; at the default group mix that is ~1 s
        if (psStepS != 0 && (psStepS < 0.5 || psStepS > 60)) errors << "rds/ps_step_s: 0 (per mode) or 0.5..60";
        if (psHoldS < 0 || psHoldS > 60) errors << "rds/ps_hold_s: 0..60";
        if (psScrollChars < 1 || psScrollChars > 8) errors << "rds/ps_scroll_chars: 1..8";
        if (!in(compositeClipper, {"auto", "true", "false", "on", "off", "yes", "no", "1", "0"})) errors << "mpx/composite_clipper: auto|true|false";
        {
            const ProcSettings &p = proc;
            auto rng = [&](const char *k, double v, double lo, double hi) { if (v < lo || v > hi) errors << QString("%1: %2..%3").arg(k).arg(lo).arg(hi); };
            rng("processing/input_gain_db", p.inputGainDb, -30, 30); rng("processing/hpf_hz", p.hpfHz, 0, 200);
            rng("processing/drive_db", p.driveDb, -20, 30); rng("processing/clipper_db", p.clipperDb, -10, 3);
            rng("processing/ceiling_db", p.ceilingDb, -20, 0); rng("processing/limiter_release_ms", p.limiterReleaseMs, 5, 2000);
            rng("processing/lowpass_hz", p.lowpassHz, 10000, 16500);
            rng("agc/target_dbfs", p.agcTargetDbfs, -40, -6); rng("agc/max_gain_db", p.agcMaxGainDb, 0, 30); rng("agc/max_cut_db", p.agcMaxCutDb, 0, 30);
            rng("agc/attack_s", p.agcAttackS, 0.05, 60); rng("agc/release_s", p.agcReleaseS, 0.05, 120);
            rng("agc/gate_dbfs", p.agcGateDbfs, -90, -10); rng("agc/window_ms", p.agcWindowMs, 10, 10000);
            if (p.crossoverHz.size() > 4) errors << "multiband/crossover_hz: at most 4 crossovers (5 bands)";
            for (size_t i = 0; i < p.crossoverHz.size(); i++)
                if (p.crossoverHz[i] < 20 || p.crossoverHz[i] > 15000 || (i && p.crossoverHz[i] <= p.crossoverHz[i - 1] * 1.2))
                    errors << "multiband/crossover_hz: 20..15000 Hz, ascending, at least 1.2x apart";
            for (size_t i = 0; i < p.bands.size(); i++) {
                const auto &b = p.bands[i]; QByteArray g = "band" + QByteArray::number((int)i + 1) + "/";
                rng((g + "threshold_dbfs").constData(), b.thresholdDbfs, -60, 0); rng((g + "ratio").constData(), b.ratio, 1, 20);
                rng((g + "attack_ms").constData(), b.attackMs, 0.1, 1000); rng((g + "release_ms").constData(), b.releaseMs, 5, 5000);
                rng((g + "gain_db").constData(), b.gainDb, -20, 20); rng((g + "knee_db").constData(), b.kneeDb, 0.1, 24);
            }
        }
        // services
        auto rng = [&](const QString &k, double v, double lo, double hi) { if (v < lo || v > hi) errors << QString("%1: %2..%3").arg(k).arg(lo).arg(hi); };
        const QStringList svcName{"sca", "dsca"}; Svc *svcs[2] = {&scaSvc, &dscaSvc}; const bool on[2] = {sca, dsca};
        for (int i = 0; i < 2; i++) {
            const Svc &v = *svcs[i]; const QString n = svcName[i];
            for (auto pr : {std::make_pair(QString("primary"), &v.primary), std::make_pair(QString("backup"), &v.backup)}) {
                const Src &c = *pr.second; const QString sec = n + "_" + pr.first;
                if (!in(c.type, {"stream", "input", "tone", "silence"})) errors << sec + "/type: stream|input|tone|silence";
                if (c.type == "stream" && !QRegularExpression("^(https?|icecast)://\\S+$").match(c.url).hasMatch()) errors << sec + "/url: http(s):// URL required for type=stream";
                if (on[i] && c.type == "input" && backup.type != "alsa")
                    errors << sec + "/type=input taps the main program's sound-card input, so [backup] type must be alsa";
                if (!in(c.channel, {"left", "right", "mix"})) errors << sec + "/channel: left|right|mix";
                if (c.type == "stream") { rng(sec + "/buffer_ms", c.bufferMs, 500, 20000); rng(sec + "/timeout_s", c.timeoutS, 2, 60); }
            }
            rng(n + "/failback_delay_s", v.failbackDelayS, 0, 3600); rng(n + "/crossfade_ms", v.crossfadeMs, 0, 5000);
            if (v.silenceTimeoutS < 0) errors << n + "/silence_timeout_s: >= 0 (0 = off)";
        }
        rng("sca/carrier_hz", scaCarrier, 20000, 94000); rng("sca/deviation_hz", scaDeviation, 500, 10000);
        rng("sca/audio_hz", scaAudioHz, 1000, 8000); rng("sca/level", scaLevel, 0, 0.3);
        if (!in(scaPreemphasis, {"none", "50us", "75us", "150us"})) errors << "sca/preemphasis: none|50us|75us|150us";
        rng("dsca/level", dscaLevel, 0, 0.3); rng("dsca/rolloff", dscaExcess, 0.1, 1.0); rng("dsca/bitrate", dscaBitrate, 2400, 32000);
        rng("dsca/opus_bitrate", opusBitrate, 2400, 32000);
        if (dscaMode < 0 || dscaMode > 4) errors << "dsca/mode: 0..4";
        if (!in(dscaRtFrom, {"source", "main"})) errors << "dsca/rt_from: source|main";
        if (dscaPs.size() > 8) errors << "dsca/ps: at most 8 characters";
        if (dscaRt.size() > 64) errors << "dsca/rt: at most 64 characters";
        if (web && (webPort < 1 || webPort > 65535)) errors << "web/port: 1..65535";
        if (web && QHostAddress(webListen).isNull()) errors << "web/listen: an IP address (0.0.0.0 = all, 127.0.0.1 = this machine only)";
        for (const QString &a : kioskFrom) if (QHostAddress(a).isNull()) errors << "web/kiosk_from: '" + a + "' is not an IP address";
        if (webScope != "tap" && webScope != "bridge" && webScope != "off") errors << "web/scope: tap, bridge or off";
        if (monitor) {
            if (monitorHost.trimmed().isEmpty() || monitorHost.contains(QRegularExpression("[\\s/@]"))) errors << "monitor/host: the Icecast server's host name or address";
            if (monitorPort < 1 || monitorPort > 65535) errors << "monitor/port: 1..65535";
            if (!monitorMount.startsWith('/') || monitorMount.size() < 2 || monitorMount.contains(QRegularExpression("[\\s?#]"))) errors << "monitor/mount: starts with / and has no spaces (for example /ompx-monitor.mp3)";
            if (monitorPassword.isEmpty() && monitorPasswordFile.isEmpty()) errors << "monitor/password or monitor/password_file: the Icecast source password";
            else if (monitorPassword.isEmpty()) errors << "monitor/password_file: " + monitorPasswordFile + " is empty";
            if (monitorCodec != "mp3" && monitorCodec != "opus") errors << "monitor/codec: mp3 or opus";
            if (monitorKbps < 16 || monitorKbps > 320) errors << "monitor/bitrate_kbps: 16..320";
            if (monitorSource != "program" && monitorSource != "onair" && monitorSource != "primary" && monitorSource != "backup") errors << "monitor/source: program|onair|primary|backup";
            if (monitorFfmpeg.trimmed().isEmpty()) errors << "monitor/ffmpeg: the ffmpeg program";
            if (!monitorProxy && monitorUrl.isEmpty()) errors << "monitor/listen_url: needed when proxy=false";
        }
        if (!webDonateUrl.isEmpty() && !webDonateUrl.startsWith("https://") && !webDonateUrl.startsWith("http://")) errors << "web/donate_url: an http(s):// address, or empty";
        if (testToneMaxMin < 1 || testToneMaxMin > 120) errors << "testtone/max_minutes: 1..120";
        if (webSessionH < 1 || webSessionH > 720) errors << "web/session_hours: 1..720";
        // Spectrum plan: the subcarriers must not overlap each other, RDS or the stereo signal, and must stay below
        // 95 kHz (Nyquist at 192 kHz is 96 kHz). SCA occupies carrier +/- (deviation + audio) (Carson's rule, which is
        // also its output band-pass); DSCA occupies carrier +/- (1 + roll-off) x bit rate / 4 (libJMPX's band-pass).
        // A 500 Hz guard is kept between neighbours.
        // Why these edges: the plan has to match what the signal chain really produces, because the band-pass
        // filters in mpx.cpp (RDS +/- 2.4 kHz, SCA carrier +/- (dev + audio), DSCA's root-raised-cosine band-pass)
        // are what keep each service inside its own edges. Defaults come out as SCA 60.5-73.5 kHz and DSCA 74-86 kHz,
        // which leaves 0.5 kHz and more between 59.4 / 60.5 and 73.5 / 74 (the DSCA roll-off was cut from 0.75 to 0.5
        // so the SCA fits below it). Leakage between bands is measured by tests/spectrum_e2e.sh (-95 dB or better).
        // A new subcarrier goes into this list.
        static constexpr double kStereoTopHz = 53000;   // the L-R sideband ends at 38 kHz + 15 kHz
        static constexpr double kMonoTopHz = 16500;     // mono: the audio only (libJMPX's 16.5 kHz filter)
        static constexpr double kRdsLoHz = 54600;       // RDS: the 57 kHz band-pass, +/- 2.4 kHz
        static constexpr double kRdsHiHz = 59400;
        static constexpr double kGuardHz = 500;         // clearance kept between neighbouring bands
        static constexpr double kCeilingHz = 95000;     // every band ends below this: Nyquist at 192 kHz is 96 kHz (1 kHz margin)
        struct Band { QString name; double lo, hi; };
        std::vector<Band> bands;
        bands.push_back({stereo ? "stereo audio (to 53 kHz)" : "mono audio (to 15 kHz)", 0, stereo ? kStereoTopHz : kMonoTopHz});
        if (rds) bands.push_back({"RDS (54.6-59.4 kHz)", kRdsLoHz, kRdsHiHz});
        if (sca) bands.push_back({QString("SCA (%1-%2 kHz)").arg(scaLo() / 1000).arg(scaHi() / 1000), scaLo(), scaHi()});
        if (dsca) bands.push_back({QString("DSCA (%1-%2 kHz)").arg((dscaCarrier - dscaHalfBw()) / 1000).arg((dscaCarrier + dscaHalfBw()) / 1000),
                                   dscaCarrier - dscaHalfBw(), dscaCarrier + dscaHalfBw()});
        for (size_t a = 0; a < bands.size(); a++) {
            if (bands[a].hi > kCeilingHz) errors << bands[a].name + ": must end below 95 kHz";
            for (size_t b = a + 1; b < bands.size(); b++)
                if (bands[a].lo < bands[b].hi + kGuardHz && bands[b].lo < bands[a].hi + kGuardHz)
                    errors << QString("spectrum: %1 and %2 overlap (500 Hz guard); move a carrier or narrow the deviation, audio band or roll-off")
                                  .arg(bands[a].name, bands[b].name);
        }
    }
};

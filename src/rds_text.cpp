// rds_text.cpp: RDS text policy (TECHSPEC section 9). Chooses the RadioText (now-playing from a URL, file or the
// primary stream's metadata, or the default), cleans text down to what receivers can show, steps the dynamic PS
// frames, and gates RDS CT on a plausible system clock.
//
// Thread: the Qt main thread only (QTimers, QNetworkAccessManager replies, and every Mpx::setRT/setPS/setCT call,
// because libJMPX builds its RDS groups on that thread, so no lock is needed). Nothing here runs on the audio thread;
// the PS clock reads the engine's audio time (blocks x 60 ms) through a callback, so a VM slower than real time still
// steps the PS per second of broadcast.
//
// Invariants: setRT is called only when the text changes (libJMPX toggles the RT A/B flag, so a repeat would make
// receivers clear a good text); a new PS frame waits for !Mpx::psPending() so frames are never skipped or mixed; the
// event names and their fields (text, origin, error) are an interface for the event log and the web UI.
#include "rds_text.h"
#include <algorithm>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QJsonArray>
#include <QRegularExpression>
#include "log.h"
#include "mpx.h"
#include "version.h"

static constexpr int kPsTickMs = 50;         // dynamic PS: how often a frame change is considered (the dwell times are in seconds)
static constexpr int kClockCheckMs = 60000;  // CT guard: how often the system clock is judged again
// CT guard: the earliest year the system clock may read for CT to be sent. Fixed on purpose, not derived from the build
// date: the PowerEdge once booted with an uninitialized CMOS clock at 2007-12-11, and CT would have set every receiver
// to that date. It resumes by itself once NTP has set the clock.
static constexpr int kCtMinYear = 2025;
static constexpr int kMaxBody = 1 << 20;     // now-playing text: read at most 1 MiB of a file or HTTP reply

RdsText::RdsText(const Config &c, Mpx &mpx, std::function<bool()> onBackup, std::function<std::string()> streamTitle, EventFn event)
    : c_(c), mpx_(mpx), onBackup_(std::move(onBackup)), streamTitle_(std::move(streamTitle)), event_(std::move(event)) {
    rules_.separator = c.parseSeparator; rules_.order = c.parseOrder; rules_.regex = c.parseRegex; rules_.nonMusic = c.nonMusicRegex;
}

// in: any Unicode text; maxLen: 8 (PS), 64 (RT) or 128 (PS source). Returns printable ASCII 0x20-0x7E only: typographic
// punctuation and a few letters are mapped by hand, the rest through NFKD with the combining marks dropped. Cuts at a
// word boundary if one lies in the last third, else hard. Pure function (any thread).
QString RdsText::toRds(const QString &in, int maxLen) {
    static const std::pair<const char16_t *, const char *> map[] = {
        {u"‘", "'"}, {u"’", "'"}, {u"‚", "'"}, {u"′", "'"}, {u"´", "'"}, {u"`", "'"},
        {u"“", "\""}, {u"”", "\""}, {u"„", "\""}, {u"″", "\""}, {u"«", "\""}, {u"»", "\""},
        {u"‐", "-"}, {u"‑", "-"}, {u"‒", "-"}, {u"–", "-"}, {u"—", "-"}, {u"―", "-"}, {u"−", "-"},
        {u"…", "..."}, {u"ß", "ss"}, {u"Æ", "AE"}, {u"æ", "ae"}, {u"Ø", "O"}, {u"ø", "o"},
        {u"Œ", "OE"}, {u"œ", "oe"}, {u"Ł", "L"}, {u"ł", "l"}, {u"Đ", "D"}, {u"đ", "d"},
        {u"Þ", "Th"}, {u"þ", "th"}, {u"×", "x"}, {u" ", " "}, {u"•", "-"}, {u"·", "-"},
        {u"♪", ""}, {u"♫", ""}};
    QString s = in;
    for (auto &m : map) s.replace(QString::fromUtf16(m.first), QString::fromLatin1(m.second));
    s = s.normalized(QString::NormalizationForm_KD);   // e + combining acute, ligatures split, full-width to ASCII
    QString out; out.reserve(s.size());
    for (QChar ch : s) {
        const ushort u = ch.unicode();
        if (u >= 0x20 && u <= 0x7E) out += ch;
        else if (ch.isSpace()) out += ' ';
        // anything else (combining marks, symbols, other scripts) is dropped
    }
    out = out.simplified();
    if (out.size() > maxLen) {
        int cut = out.lastIndexOf(' ', maxLen);
        out = (cut >= maxLen * 2 / 3 ? out.left(cut) : out.left(maxLen)).trimmed();
    }
    return out;
}

RdsMeta RdsText::parse(const QByteArray &body, const ParseRules &rules) {
    RdsMeta m;
    QJsonParseError pe; QJsonDocument d = QJsonDocument::fromJson(body, &pe);
    if (pe.error == QJsonParseError::NoError && d.isObject()) {
        // AzuraCast: /api/nowplaying_static/<station>.json or /api/nowplaying/<station>
        QJsonObject o = d.object(), np = o.value("now_playing").toObject();
        QJsonObject song = np.value("song").toObject();
        if (song.isEmpty()) song = o.value("song").toObject();
        m.artist = song.value("artist").toString().trimmed(); m.title = song.value("title").toString().trimmed();
        m.album = song.value("album").toString().trimmed(); m.text = song.value("text").toString().trimmed();
        QJsonObject live = o.value("live").toObject();
        if (live.value("is_live").toBool()) m.streamer = live.value("streamer_name").toString();
        if (m.text.isEmpty()) m.text = m.artist.isEmpty() || m.title.isEmpty() ? m.artist + m.title : m.artist + " - " + m.title;
    } else {
        // plain text: the first non-empty line
        for (const QString &l : QString::fromUtf8(body).split(QRegularExpression("[\r\n]+"), Qt::SkipEmptyParts))
            if (!l.trimmed().isEmpty()) { m.text = l.trimmed(); break; }
        if (!m.text.isEmpty()) {
            bool split = false;
            if (!rules.regex.isEmpty()) {
                const QRegularExpressionMatch mm = QRegularExpression(rules.regex).match(m.text);
                if (mm.hasMatch()) { m.artist = mm.captured("artist").trimmed(); m.title = mm.captured("title").trimmed(); split = true; }
                else m.flags << "regex_no_match";
            } else {
                // the separator needs a space on each side, so "AC-DC - Thunderstruck" splits at the right place
                const QRegularExpressionMatch mm = QRegularExpression("\\s+" + QRegularExpression::escape(rules.separator.trimmed()) + "\\s+").match(m.text);
                if (mm.hasMatch() && mm.capturedStart() > 0) {
                    const QString left = m.text.left(mm.capturedStart()).trimmed(), right = m.text.mid(mm.capturedEnd()).trimmed();
                    if (rules.order == "title_artist") { m.title = left; m.artist = right; } else { m.artist = left; m.title = right; }
                    split = true;
                } else m.flags << "no_separator";
            }
            if (!split) m.title = m.text;
        }
    }
    if (m.text.isEmpty()) m.flags << "empty";
    else {
        if (m.artist.isEmpty()) m.flags << "missing_artist";
        if (m.title.isEmpty()) m.flags << "missing_title";
        for (const QChar ch : m.text) if (ch == QChar(0xFFFD) || (ch.unicode() < 0x20 && ch != '\t')) { m.flags << "bad_characters"; break; }
    }
    if (!rules.nonMusic.isEmpty() && !m.text.isEmpty() && QRegularExpression(rules.nonMusic, QRegularExpression::CaseInsensitiveOption).match(m.text).hasMatch()) {
        m.nonMusic = true; m.flags << "non_music";
    }
    return m;
}

QString RdsText::formatMeta(const RdsMeta &m, const QString &tmpl) {
    if (m.nonMusic) return QString();                 // not music: the caller shows the default RadioText
    // A template field that came back empty would leave stray separators ("Artist - "): fall back to the full text.
    if ((tmpl.contains("{artist}") && m.artist.isEmpty()) || (tmpl.contains("{title}") && m.title.isEmpty())
        || (tmpl.contains("{album}") && m.album.isEmpty()) || (tmpl.contains("{streamer}") && m.streamer.isEmpty()))
        return m.text.trimmed();
    QString r = tmpl;
    r.replace("{artist}", m.artist).replace("{title}", m.title).replace("{album}", m.album).replace("{text}", m.text).replace("{streamer}", m.streamer);
    return r.trimmed();
}

QString RdsText::format(const QByteArray &body, const QString &tmpl) { return formatMeta(parse(body, ParseRules()), tmpl); }

// RT+ tags for the RadioText that goes out: artist and title are looked for in it, so any template works and a text that
// was cut short simply loses the tag it no longer holds. The longer tag goes first (it has 6 length bits, the second 5).
QList<RdsText::Tag> RdsText::rtPlusTags(const QString &rt, const RdsMeta &m) {
    QList<Tag> t;
    auto find = [&](int type, const QString &field) {
        const QString f = toRds(field, 64).trimmed(); if (f.isEmpty()) return;
        const int i = rt.indexOf(f); if (i < 0 || i > 63 || f.size() > 64) return;
        t << Tag{type, i, (int)f.size()};
    };
    find(4, m.artist); find(1, m.title);               // 4 = item.artist, 1 = item.title (RDS Forum R06/040_1)
    std::sort(t.begin(), t.end(), [](const Tag &a, const Tag &b) { return a.length > b.length; });
    if (t.size() == 2 && t[1].length > 32) t.removeLast();   // the second tag cannot be longer than 32
    return t;
}

QJsonObject RdsText::preview(const Config &c, const QJsonObject &req) {
    ParseRules r; r.separator = c.parseSeparator; r.order = c.parseOrder; r.regex = c.parseRegex; r.nonMusic = c.nonMusicRegex;
    if (req.contains("separator") && !req["separator"].toString().trimmed().isEmpty()) r.separator = req["separator"].toString();
    if (req["order"].toString() == "artist_title" || req["order"].toString() == "title_artist") r.order = req["order"].toString();
    if (req.contains("regex")) r.regex = req["regex"].toString();
    if (req.contains("non_music")) r.nonMusic = req["non_music"].toString();
    QString err;
    if (!r.regex.isEmpty()) { const QRegularExpression re(r.regex); if (!re.isValid()) err = "regex: " + re.errorString(); }
    if (err.isEmpty() && !r.nonMusic.isEmpty()) { const QRegularExpression re(r.nonMusic); if (!re.isValid()) err = "non-music regex: " + re.errorString(); }
    if (!err.isEmpty()) return QJsonObject{{"error", err}};
    const QString tmpl = req.contains("format") && !req["format"].toString().isEmpty() ? req["format"].toString() : c.rtFormat;
    const RdsMeta m = parse(req["text"].toString().toUtf8(), r);
    const QString full = formatMeta(m, tmpl), rt = m.nonMusic || full.isEmpty() ? toRds(c.rt, 64) : toRds(full, 64);
    QJsonArray tags; for (const Tag &t : rtPlusTags(rt, m)) if (!m.nonMusic) tags.append(QJsonObject{{"type", t.type == 4 ? "item.artist" : "item.title"}, {"start", t.start}, {"length", t.length}, {"text", rt.mid(t.start, t.length)}});
    QStringList flags = m.flags; if (toRds(full, 4096).size() > 64) flags << "too_long";
    return QJsonObject{{"artist", m.artist}, {"title", m.title}, {"album", m.album}, {"flags", QJsonArray::fromStringList(flags)}, {"formatted", full},
                       {"rt", rt}, {"too_long", flags.contains("too_long")}, {"non_music", m.nonMusic}, {"rt_plus", tags}};
}

QStringList RdsText::psFrames(const QString &text, const QString &mode, int step) {
    QStringList f;
    if (text.isEmpty()) return {QString(8, ' ')};
    if (mode == "words") {
        QStringList words;
        for (QString w : text.split(' ', Qt::SkipEmptyParts)) { while (w.size() > 8) { words << w.left(8); w = w.mid(8); } words << w; }
        QString page;
        for (const QString &w : words) {
            if (!page.isEmpty() && page.size() + 1 + w.size() > 8) { f << page; page.clear(); }
            page = page.isEmpty() ? w : page + ' ' + w;
        }
        if (!page.isEmpty()) f << page;
        for (QString &p : f) p = QString((8 - p.size()) / 2, ' ') + p;   // centred
    } else {   // scroll: an 8-character window, moved step characters at a time; the last frame ends on the text's end
        if (text.size() <= 8) return {text};
        const int last = text.size() - 8;
        for (int i = 0; i < last; i += step) f << text.mid(i, 8);
        f << text.mid(last, 8);
    }
    for (QString &p : f) p = p.leftJustified(8, ' ', true);
    return f;
}

// The text the dynamic PS shows: ps_text (or ps_text_default when there is no now-playing text), {ps} and {rt} filled in
QString RdsText::psSourceText() const {
    const bool noNowPlaying = origin_ == "default" || origin_ == "backup";
    QString src = noNowPlaying && !c_.psTextDefault.trimmed().isEmpty() ? c_.psTextDefault : c_.psText;
    src.replace("{ps}", toRds(c_.ps, 8)).replace("{rt}", current_);
    return toRds(src, 128);
}

void RdsText::psTick() {
    static QElapsedTimer clock; if (!clock.isValid()) clock.start();
    const qint64 now = audioMs_ ? audioMs_() : clock.elapsed();
    const QString src = psSourceText();   // no now-playing text (RT is the default): the station's own default PS text, if set
    if (src != psSrc_) {   // new text (a new song): start again from its first frame
        psSrc_ = src; psFrames_ = psFrames(src, c_.psMode, c_.psScrollChars); psIdx_ = -1; psDueAt_ = now;
        LOGI("rds: PS %s '%s' (%d frames)", qPrintable(c_.psMode), qPrintable(src), (int)psFrames_.size());
        event_("rds_ps", {{"mode", c_.psMode}, {"text", src}, {"frames", (int)psFrames_.size()}});
    }
    // the next frame waits for its step time and until the current one has gone into RDS groups (libJMPX builds
    // them about once a second), so no frame is skipped
    if (now < psDueAt_ || mpx_.psPending()) return;
    psIdx_ = (psIdx_ + 1) % psFrames_.size();
    const double step = c_.psStepS > 0 ? c_.psStepS : (c_.psMode == "words" ? 2.0 : 1.0);
    const double dwell = psIdx_ == 0 || psIdx_ == psFrames_.size() - 1 ? std::max(step, c_.psHoldS) : step;
    psDueAt_ = now + qint64(dwell * 1000); psShownAt_ = now;
    if (psFrames_[psIdx_] == psNow_) return;
    psNow_ = psFrames_[psIdx_]; mpx_.setPS(psNow_); psChanges_++;
}

void RdsText::start() {
    origin_ = "default"; current_ = toRds(c_.rt, 64);
    if (c_.rds && c_.psMode != "static") {
        QObject::connect(&psT_, &QTimer::timeout, [this] { psTick(); });
        psT_.start(kPsTickMs); psTick();
    }
    QObject::connect(&clockT_, &QTimer::timeout, [this] { checkClock(); });
    clockT_.start(kClockCheckMs); checkClock();
    if (c_.rtSource == "none") { LOGI("rds: PI 0x%04X, PS '%s', RT '%s' (static)", c_.pi, qPrintable(toRds(c_.ps, 8)), qPrintable(current_)); return; }
    nam_.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy);
    QObject::connect(&pollT_, &QTimer::timeout, [this] { poll(); });
    QObject::connect(&chooseT_, &QTimer::timeout, [this] { choose(); });
    pollT_.start(int(c_.rtPollS * 1000)); chooseT_.start(1000);
    const QString src = c_.rtSource == "url" ? c_.rtUrl : c_.rtSource == "file" ? c_.rtFile : QString("stream metadata");
    LOGI("rds: PI 0x%04X, PS '%s', RT from %s every %g s, format '%s', default '%s'%s", c_.pi, qPrintable(toRds(c_.ps, 8)),
         qPrintable(src), c_.rtPollS, qPrintable(c_.rtFormat), qPrintable(current_),
         c_.rtOnBackup == "default" ? ", default while on backup" : "");
    poll();
}

// once per rt_poll_s: read the now-playing text from the configured source; the result goes to result()
void RdsText::poll() {
    if (c_.rtSource == "stream") pollStream();
    else if (c_.rtSource == "file") pollFile();
    else pollUrl();
}

void RdsText::pollStream() {
    const QString t = QString::fromStdString(streamTitle_ ? streamTitle_() : std::string());
    fetches_++; ingest(t.toUtf8());
}

void RdsText::pollFile() {
    fetches_++;
    QFile f(c_.rtFile);
    if (!f.open(QIODevice::ReadOnly)) { result(QString(), "cannot read " + c_.rtFile + ": " + f.errorString()); return; }
    ingest(f.read(kMaxBody));
}

void RdsText::pollUrl() {
    if (busy_) return;   // the previous request is still running (it has its own timeout)
    QNetworkRequest rq{QUrl(c_.rtUrl)};
    rq.setHeader(QNetworkRequest::UserAgentHeader, QString("oMPX/") + OMPX_VERSION);
    rq.setTransferTimeout(c_.rtTimeoutS * 1000);
    rq.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    busy_ = true; fetches_++;
    QNetworkReply *r = nam_.get(rq);
    QObject::connect(r, &QNetworkReply::finished, [this, r] { onUrlReply(r); });
}

void RdsText::onUrlReply(QNetworkReply *r) {
    busy_ = false; r->deleteLater();
    const int code = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (r->error() != QNetworkReply::NoError) { result(QString(), r->errorString()); return; }
    if (code && code != 200) { result(QString(), QString("HTTP %1").arg(code)); return; }
    ingest(r->read(kMaxBody));
}

void RdsText::ingest(const QByteArray &body) {
    meta_ = parse(body, rules_);
    result(formatMeta(meta_, c_.rtFormat), QString());
}

void RdsText::result(const QString &text, const QString &err) {
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (err.isEmpty()) {
        if (!err_.isEmpty()) { LOGI("rds: now-playing source OK again"); event_("rds_source", {{"ok", true}}); }
        err_.clear(); errSince_ = QDateTime(); lastLoggedErr_.clear();
        const QString prev = np_; np_ = toRds(text, 64); npTime_ = now;
        if (np_ != prev || !npChanged_.isValid()) npChanged_ = now;
    } else {
        failures_++;
        if (err_.isEmpty()) errSince_ = now;
        err_ = err;
        if (err != lastLoggedErr_) { LOGW("rds: now-playing source failed: %s", qPrintable(err)); event_("rds_source", {{"ok", false}, {"error", err}}); lastLoggedErr_ = err; }
    }
    choose();
}

void RdsText::choose() {
    QString text, origin;
    const bool failingTooLong = !err_.isEmpty() && errSince_.isValid() && errSince_.secsTo(QDateTime::currentDateTimeUtc()) >= c_.rtHoldS;
    if (c_.rtOnBackup == "default" && onBackup_ && onBackup_()) { text = toRds(c_.rt, 64); origin = "backup"; }
    else if (!np_.isEmpty() && !failingTooLong) { text = np_; origin = c_.rtSource; }
    else { text = toRds(c_.rt, 64); origin = "default"; }
    if (text == current_ && origin == origin_) return;
    const bool textChanged = text != current_;
    current_ = text; origin_ = origin;
    if (!textChanged) return;   // same words from another origin: receivers need no A/B toggle
    mpx_.setRT(text); changed_ = QDateTime::currentDateTimeUtc(); changes_++;
    LOGI("rds: RT '%s' (%s)", qPrintable(text), qPrintable(origin));
    event_("rds_rt", {{"text", text}, {"origin", origin}});
    if (c_.rtPlus) sendRtPlus(text, origin);
}

// RT+: tell receivers where the artist and the title are in this RadioText, once per new text. Default text, backup and
// non-music items have no item: "item running" is cleared so receivers drop the old tags.
void RdsText::sendRtPlus(const QString &rt, const QString &origin) {
    const bool music = origin != "default" && origin != "backup" && !meta_.nonMusic;
    const QList<Tag> t = music ? rtPlusTags(rt, meta_) : QList<Tag>();
    const Tag a = t.value(0, Tag{0, 0, 1}), b = t.value(1, Tag{0, 0, 1});
    mpx_.setRtPlusTags(!t.isEmpty(), a.type, a.start, a.length, b.type, b.start, b.length);
    QStringList d; for (const Tag &x : t) d << QString("%1 %2+%3").arg(x.type == 4 ? "artist" : "title").arg(x.start).arg(x.length);
    rtPlusNow_ = d.isEmpty() ? QString("no item") : d.join(", "); rtPlusSent_ = true;
    LOGI("rds: RT+ %s", qPrintable(rtPlusNow_));
    event_("rds_rtplus", {{"tags", rtPlusNow_}});
}

void RdsText::checkClock() {
    // RDS CT broadcasts the system clock; a machine that booted with a dead CMOS battery would set every receiver wrong.
    const bool plausible = QDateTime::currentDateTimeUtc().date().year() >= kCtMinYear;
    const bool want = c_.ct && c_.rds && plausible;
    if (want == ctOn_) return;
    ctOn_ = want; mpx_.setCT(want);
    if (c_.ct && c_.rds) {
        if (!plausible) LOGW("rds: system clock reads %s, which can't be right: CT (clock time) is off until the clock is set (NTP)",
                             qPrintable(QDateTime::currentDateTime().toString(Qt::ISODate)));
        else LOGI("rds: CT (clock time) on, system clock %s", qPrintable(QDateTime::currentDateTime().toString(Qt::ISODate)));
    }
}

QJsonObject RdsText::status() const {
    auto iso = [](const QDateTime &t) { return t.isValid() ? t.toLocalTime().toString(Qt::ISODate) : QString(); };
    QJsonObject o{{"enabled", c_.rds}, {"pi", QString("0x%1").arg(c_.pi, 4, 16, QChar('0')).toUpper().replace("0X", "0x")},
                  {"ps", c_.psMode == "static" ? toRds(c_.ps, 8) : psNow_}, {"ps_mode", c_.psMode}, {"rt", current_}, {"rt_origin", origin_}, {"rt_source", c_.rtSource},
                  {"rt_changed", iso(changed_)}, {"rt_changes", (qint64)changes_}, {"ct", ctOn_}};
    o["rt_plus"] = QJsonObject{{"enabled", c_.rtPlus}, {"supported", Mpx::rtPlusSupported()}, {"tags", rtPlusNow_}};
    if (c_.psMode != "static") { o["ps_text"] = psSrc_; o["ps_changes"] = (qint64)psChanges_; }
    if (c_.rtSource != "none") {
        QStringList flags = meta_.flags;
        if (meta_.text.size() && toRds(formatMeta(meta_, c_.rtFormat), 4096).size() > 64) flags << "too_long";
        const bool stale = c_.staleMin > 0 && err_.isEmpty() && npChanged_.isValid() && !np_.isEmpty() && npChanged_.secsTo(QDateTime::currentDateTimeUtc()) >= c_.staleMin * 60;
        if (stale) flags << "stale";
        o["meta"] = QJsonObject{{"artist", meta_.artist}, {"title", meta_.title}, {"album", meta_.album}, {"flags", QJsonArray::fromStringList(flags)},
                                {"unchanged_min", npChanged_.isValid() ? (double)npChanged_.secsTo(QDateTime::currentDateTimeUtc()) / 60.0 : 0.0}};
        o["now_playing"] = np_; o["now_playing_time"] = iso(npTime_); o["source_error"] = err_;
        o["source_failing_since"] = iso(errSince_); o["fetches"] = (qint64)fetches_; o["failures"] = (qint64)failures_;
    }
    return o;
}

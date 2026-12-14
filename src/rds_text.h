// RDS RadioText from a now-playing source (Phase 4): an HTTP(S) URL (AzuraCast JSON or plain text), a file, or the
// primary stream's own metadata. Runs on the Qt main thread, which is also where libJMPX builds its RDS groups,
// so setting the text needs no locking. Also watches the system clock and holds RDS CT off while it is implausible.
// Thread: main (Qt) thread only; never call into it from the audio thread. Policy and why: rds_text.cpp.
#pragma once
#include <QDateTime>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <functional>
#include <string>
#include "config.h"

class Mpx;

// What a now-playing source said, split into fields, with the problems found in it.
struct RdsMeta {
    QString artist, title, album, text, streamer;
    QStringList flags;          // empty, missing_artist, missing_title, no_separator, regex_no_match, bad_characters, non_music
    bool nonMusic = false;      // matched rds/non_music_regex: the default RadioText is shown and RT+ is told "no item running"
};
struct ParseRules { QString separator = "-", order = "artist_title", regex, nonMusic; };

class RdsText {
public:
    using EventFn = std::function<void(const QString &, const QJsonObject &)>;
    RdsText(const Config &c, Mpx &mpx, std::function<bool()> onBackup, std::function<std::string()> streamTitle, EventFn event);
    void start();
    // Clock for PS scrolling: the engine's audio time in ms (blocks x 60 ms), so steps are measured in broadcast time
    // even on a machine slower than real time. Without it, wall time.
    void setAudioClock(std::function<qint64()> ms) { audioMs_ = std::move(ms); }
    QJsonObject status() const;

    // Text as RDS receivers can show it: printable ASCII only (accents dropped, typographic quotes and dashes
    // mapped), whitespace collapsed, at most maxLen characters, cut at a word boundary when possible.
    static QString toRds(const QString &s, int maxLen);
    // Now-playing body (AzuraCast JSON, or plain text "Artist - Title") through a template with
    // {artist} {title} {album} {text} {streamer}. Returns an empty string when there is nothing to show.
    static QString format(const QByteArray &body, const QString &tmpl);
    // The same in two steps, with the rules of [rds] (parse_separator, parse_order, parse_regex, non_music_regex).
    // A plain "Artist - Title" is split at the first separator with a space on each side (so AC-DC stays whole);
    // parse_regex with named groups (?<artist>...) (?<title>...) replaces that. AzuraCast JSON already has the fields.
    static RdsMeta parse(const QByteArray &body, const ParseRules &rules);
    static QString formatMeta(const RdsMeta &m, const QString &tmpl);
    // For the web UI's preview: {text, separator, order, regex, non_music, format} (each optional, default = the config's)
    // -> {artist, title, flags, formatted, rt, too_long, rt_plus: [...]}. Pure computation, nothing is sent.
    static QJsonObject preview(const Config &c, const QJsonObject &req);
    struct Tag { int type, start, length; };    // an RT+ tag: content type (1 item.title, 4 item.artist), position in the RT
    static QList<Tag> rtPlusTags(const QString &rt, const RdsMeta &m);
    // Dynamic PS frames (8 characters each) for ps_mode scroll (window moved by step chars) or words (whole-word
    // pages, centred; longer words split).
    static QStringList psFrames(const QString &text, const QString &mode, int step);

private:
    void poll();                                // dispatches to the three below by [rds] rt_source
    void pollStream();                          // the primary stream's own metadata
    void pollFile();
    void pollUrl();                             // asynchronous: the reply arrives in onUrlReply()
    void onUrlReply(QNetworkReply *r);
    QString psSourceText() const;               // text the dynamic PS is built from
    void result(const QString &text, const QString &err);
    void ingest(const QByteArray &body);        // parse, remember the fields, hand the formatted text to result()
    void sendRtPlus(const QString &rt, const QString &origin);
    void choose();
    void checkClock();
    void psTick();

    const Config &c_; Mpx &mpx_;
    std::function<bool()> onBackup_; std::function<std::string()> streamTitle_; EventFn event_; std::function<qint64()> audioMs_;
    QNetworkAccessManager nam_; QTimer pollT_, chooseT_, clockT_, psT_;
    bool busy_ = false, ctOn_ = false;
    QString np_, err_, lastLoggedErr_, current_, origin_;
    QDateTime npTime_, errSince_, changed_;
    long fetches_ = 0, failures_ = 0, changes_ = 0;
    ParseRules rules_; RdsMeta meta_; QDateTime npChanged_; QString rtPlusNow_; bool rtPlusSent_ = false;
    QString psSrc_, psNow_; QStringList psFrames_; int psIdx_ = -1; qint64 psShownAt_ = 0, psDueAt_ = 0; long psChanges_ = 0;
};

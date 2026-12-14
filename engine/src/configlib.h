// configlib.h: the library of saved configurations (named config files in <config dir>/configs, beside the active one),
// config validation without touching the running config, and secret removal for exports and diagnostics.
// Header-only so a unit test can use exactly what ompxd uses.
#pragma once
#include <unistd.h>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>
#include <QStringList>
#include "config.h"

namespace configlib {

inline QString dir(const QString &activePath) { return QFileInfo(activePath).absolutePath() + "/configs"; }
inline bool validName(const QString &n) { static const QRegularExpression re("^[A-Za-z0-9][A-Za-z0-9._-]{0,47}$"); return re.match(n).hasMatch(); }
inline QString norm(const QByteArray &t) { return QString::fromUtf8(t).replace("\r\n", "\n").trimmed(); }

// Errors that would stop ompxd starting with this text; empty = fine. The running config is not touched.
inline QStringList validate(const QByteArray &text) {
    const QString tmp = QDir::tempPath() + QString("/ompxd-web-%1.conf").arg(getpid());
    { QFile t(tmp); if (!t.open(QIODevice::WriteOnly) || t.write(text) != text.size()) return {"cannot write " + tmp}; }
    Config test; const bool ok = test.load(tmp); QFile::remove(tmp);
    return ok ? QStringList() : test.errors;
}

// password, secret and token values are replaced by <removed>; *_file keys (paths) and comments are kept
inline QString redact(const QString &text) {
    QStringList out;
    for (const QString &l : text.split('\n')) {
        const int eq = l.indexOf('=');
        const QString key = eq > 0 ? l.left(eq).trimmed().toLower() : QString();
        const bool secret = (key.contains("password") && !key.endsWith("_file")) || key.contains("secret") || key.contains("token");
        if (eq > 0 && !l.trimmed().startsWith('#') && secret && !l.mid(eq + 1).trimmed().isEmpty()) out << l.left(eq + 1) + "<removed>";
        else out << l;
    }
    return out.join("\n");
}

inline QJsonObject list(const QString &activePath) {
    QFile act(activePath); const QString active = act.open(QIODevice::ReadOnly) ? norm(act.readAll()) : QString();
    QJsonArray a;
    for (const QFileInfo &fi : QDir(dir(activePath)).entryInfoList({"*.conf"}, QDir::Files, QDir::Name | QDir::IgnoreCase)) {
        QFile f(fi.absoluteFilePath()); const QString t = f.open(QIODevice::ReadOnly) ? norm(f.readAll()) : QString();
        a.append(QJsonObject{{"name", fi.completeBaseName()}, {"modified", fi.lastModified().toString("yyyy-MM-dd HH:mm")}, {"bytes", (double)fi.size()}, {"active", !t.isEmpty() && t == active}});
    }
    return QJsonObject{{"active_path", activePath}, {"active_modified", QFileInfo(activePath).lastModified().toString("yyyy-MM-dd HH:mm")}, {"entries", a}};
}
inline QString get(const QString &activePath, const QString &name, QByteArray *text) {
    if (!validName(name)) return "bad name";
    QFile f(dir(activePath) + "/" + name + ".conf"); if (!f.open(QIODevice::ReadOnly)) return "no saved configuration called " + name;
    *text = f.readAll(); return QString();
}
inline QStringList save(const QString &activePath, const QString &name, const QByteArray &text) {   // validated first; the errors, empty = saved
    if (!validName(name)) return {"a name is 1 to 48 characters: letters, digits, dot, dash, underscore"};
    const QStringList bad = validate(text); if (!bad.isEmpty()) return bad;
    if (!QDir().mkpath(dir(activePath))) return {"cannot create " + dir(activePath)};
    QSaveFile f(dir(activePath) + "/" + name + ".conf"); f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly) || f.write(text) != text.size() || !f.commit()) return {"cannot write " + dir(activePath) + "/" + name + ".conf"};
    return {};
}
inline QString remove(const QString &activePath, const QString &name) {
    if (!validName(name)) return "bad name";
    return QFile::remove(dir(activePath) + "/" + name + ".conf") ? QString() : "no saved configuration called " + name;
}

}   // namespace configlib

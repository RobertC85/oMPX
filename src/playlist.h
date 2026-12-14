// File backup content (Phase 5b): the files a [backup] type=files source plays, one after another.
//   path = a folder (every audio file in it and its subfolders, in name order), an .m3u/.m3u8 playlist (entries
//          relative to the playlist's folder; http(s) entries are allowed), or a single audio file.
// The list is read again at the start of every pass, so files added to a folder or NAS share are picked up and a
// share that was down comes back by itself. With state_file set, the file being played is remembered there, and
// after a restart playback starts again with that file (in order mode).
// Qt only (QDir/QFile), so it builds wherever the engine is ported. Used by the decoder thread; the status getters
// are called from the main thread, hence the mutex. Never touched by the audio thread. Header-only, small, kept that way.
#pragma once
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStringList>
#include <QTextStream>
#include <algorithm>
#include <mutex>
#include <random>
#include <string>

class Playlist {
public:
    Playlist(const QString &path, bool shuffle, const QString &stateFile) : path_(path), shuffle_(shuffle), stateFile_(stateFile) {}

    static bool isAudio(const QString &name) {
        static const QStringList ext{"mp3", "flac", "ogg", "oga", "opus", "wav", "m4a", "aac", "mp2", "wma", "aif", "aiff", "ape", "wv"};
        return ext.contains(QFileInfo(name).suffix().toLower());
    }
    std::string desc() const { return "files:" + path_.toStdString() + (shuffle_ ? " (shuffled)" : ""); }

    // Decoder thread: the next file to play ("" = nothing playable here at the moment: missing folder, empty
    // playlist, share not mounted). Each call moves on by one; at the end of the list it is read again.
    std::string next() {
        std::lock_guard<std::mutex> g(m_);
        if (pos_ + 1 >= (int)items_.size()) {   // start of a pass
            QString why; QStringList l = scan(why);
            if (l.isEmpty()) { items_.clear(); pos_ = -1; problem_ = why.toStdString(); return std::string(); }
            problem_.clear();
            if (shuffle_) {
                std::shuffle(l.begin(), l.end(), rng_);
                if (l.size() > 1 && l.first() == current_) std::swap(l.first(), l.last());   // no repeat across passes
            }
            int start = 0;
            if (first_ && !shuffle_ && !stateFile_.isEmpty()) {   // resume after a restart
                QFile f(stateFile_);
                if (f.open(QIODevice::ReadOnly)) { const int i = l.indexOf(QString::fromUtf8(f.readAll()).trimmed()); if (i >= 0) start = i; }
            }
            first_ = false; items_ = l; pos_ = start - 1;
        }
        current_ = items_[++pos_];
        if (!stateFile_.isEmpty()) {
            QSaveFile f(stateFile_);
            if (f.open(QIODevice::WriteOnly)) { f.write(current_.toUtf8() + "\n"); f.commit(); }
        }
        return current_.toStdString();
    }
    int count() { std::lock_guard<std::mutex> g(m_); return items_.size(); }
    int index() { std::lock_guard<std::mutex> g(m_); return pos_; }            // 0-based, -1 before the first
    std::string problem() { std::lock_guard<std::mutex> g(m_); return problem_; }

private:
    QStringList scan(QString &why) const {
        QStringList out; QFileInfo fi(path_);
        if (!fi.exists()) { why = path_ + " not found (not mounted?)"; return out; }
        if (fi.isDir()) {
            QDirIterator it(path_, QDir::Files | QDir::Readable, QDirIterator::Subdirectories | QDirIterator::FollowSymlinks);
            while (it.hasNext()) { const QString f = it.next(); if (isAudio(f)) out << f; }
            std::sort(out.begin(), out.end(), [](const QString &a, const QString &b) { return QString::compare(a, b, Qt::CaseInsensitive) < 0; });
            if (out.isEmpty()) why = "no audio files in " + path_;
            return out;
        }
        const QString sfx = fi.suffix().toLower();
        if (sfx == "m3u" || sfx == "m3u8") {
            QFile f(path_);
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) { why = "cannot read " + path_; return out; }
            QTextStream ts(&f); ts.setCodec("UTF-8");
            const QDir base = fi.absoluteDir();
            while (!ts.atEnd()) {
                QString l = ts.readLine().trimmed();
                if (l.isEmpty() || l.startsWith('#')) continue;
                if (l.startsWith("file://")) l = l.mid(7);
                if (l.contains("://")) { out << l; continue; }   // a URL: FFmpeg opens it like a file
                out << QDir::cleanPath(base.absoluteFilePath(QDir::fromNativeSeparators(l)));
            }
            if (out.isEmpty()) why = "no entries in " + path_;
            return out;
        }
        if (isAudio(path_)) out << path_; else why = path_ + " is not a folder, an .m3u playlist or an audio file";
        return out;
    }
    QString path_; bool shuffle_; QString stateFile_;
    std::mutex m_; QStringList items_; int pos_ = -1; bool first_ = true; QString current_; std::string problem_;
    std::mt19937 rng_{std::random_device{}()};
};

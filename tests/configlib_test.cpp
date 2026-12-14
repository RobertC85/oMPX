// configlib_test.cpp: the saved-configuration library, validation and secret removal, on a scratch directory.
// Run from the repository root. Build/run: g++ -std=c++14 -O2 -fPIC -Isrc $(pkg-config --cflags Qt5Core Qt5Network) tests/configlib_test.cpp -o /tmp/configlib_test $(pkg-config --libs Qt5Core Qt5Network) && /tmp/configlib_test
#include "configlib.h"
#include <cstdio>
#include <QTemporaryDir>
static int fails = 0;
static void check(bool ok, const char *what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }
int main() {
    QTemporaryDir td; const QString active = td.path() + "/ompxd.conf";
    QFile shipped("etc/ompxd.conf");           // run from the repository root: the shipped config is a valid one
    if (!shipped.open(QIODevice::ReadOnly)) { printf("run this from the repository root (needs etc/ompxd.conf)\n"); return 2; }
    const QByteArray good = shipped.readAll();
    const QByteArray secrets = "[monitor]\nenabled=true\nhost=127.0.0.1\nport=8000\nmount=/m.mp3\npassword=hunter2\npassword_file=/etc/ompx/x\n# password=in a comment\n";
    { QFile f(active); f.open(QIODevice::WriteOnly); f.write(good); }
    check(configlib::validate(good).isEmpty(), "a valid config passes validation");
    check(!configlib::validate("[monitor]\nenabled=true\nport=99999\n").isEmpty(), "an invalid config is refused (bad port, no password)");
    check(configlib::list(active)["entries"].toArray().isEmpty(), "the library starts empty");
    check(configlib::save(active, "evening", good).isEmpty(), "save a configuration");
    check(!configlib::save(active, "bad name!", good).isEmpty() && !configlib::save(active, "../x", good).isEmpty(), "bad names refused (no path tricks)");
    check(!configlib::save(active, "broken", "[monitor]\nenabled=true\nport=0\n").isEmpty() && !QFile::exists(configlib::dir(active) + "/broken.conf"), "an invalid config is not stored");
    QJsonArray e = configlib::list(active)["entries"].toArray();
    check(e.size() == 1 && e[0].toObject()["name"] == "evening" && e[0].toObject()["active"].toBool(), "listed, and marked ACTIVE because it equals the active config");
    check(configlib::save(active, "evening-copy", good + "\n").isEmpty(), "duplicate under a new name");
    e = configlib::list(active)["entries"].toArray();
    check(e.size() == 2 && e[0].toObject()["active"].toBool() && e[1].toObject()["active"].toBool(), "trailing whitespace does not make it 'different'");
    { QFile f(active); f.open(QIODevice::WriteOnly); f.write(good + "# changed\n"); }
    e = configlib::list(active)["entries"].toArray();
    check(!e[0].toObject()["active"].toBool(), "after the active config changes, no saved one is marked ACTIVE");
    QByteArray t; check(configlib::get(active, "evening", &t).isEmpty() && t == good, "read it back exactly");
    check(!configlib::get(active, "nope", &t).isEmpty() && !configlib::get(active, "../ompxd", &t).isEmpty(), "unknown and traversal names refused");
    check(configlib::remove(active, "evening").isEmpty() && !configlib::remove(active, "evening").isEmpty(), "delete once, then 'no such'");
    const QString r = configlib::redact(QString::fromUtf8(secrets));
    check(r.contains("password=<removed>") && !r.contains("hunter2"), "redact: the password value is removed");
    check(r.contains("password_file=/etc/ompx/x") && r.contains("# password=in a comment"), "redact: *_file paths and comments are kept");
    printf(fails ? "FAILED: %d\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}

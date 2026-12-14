// Phase 6: the browser UI and kiosk screen, served by ompxd itself (Qt network, no extra packages).
//   /              the station UI (login): status, manual source selection, settings, logs
//   /kiosk         a read-only full-screen status page for the PowerEdge's own display; no login from the addresses
//                  in [web] kiosk_from (127.0.0.1 by default)
//   /api/...       JSON, see WebServer::route() in web.cpp
// Plain HTTP for the station LAN. Users: "admin" is the password file; more users (role admin or operator) are kept in
// web.users beside it and managed from the Account tab by an admin. Operators cannot read or save the config, restart
// the engine or manage users. Logins: a password hash in [web] password_file (ompxd --set-password), session
// cookies (HttpOnly, SameSite=Strict), every POST also needs the header X-OMPX: 1, which a page from another site
// cannot send without a CORS preflight that this server never allows. Five wrong passwords from one address lock it
// out for 60 s.
// This header is the interface main.cpp uses: Api, WebServer, makePwLine. The implementation is in web.cpp. Everything
// runs on the Qt main thread. WebServer is a QObject without Q_OBJECT (it only uses lambdas), so it needs no moc.
//
// Why it is built this way (TECHSPEC section 12):
//  - Hand-written HTTP/1.1 on QTcpServer: no extra packages on a minimal Devuan box; Connection: close keeps it simple.
//  - Plain HTTP on purpose: it is a station-LAN control page. For remote use bind [web] listen to 127.0.0.1 and tunnel.
//  - X-OMPX: 1 on every POST is the CSRF guard (a cross-site page cannot add a custom header without a preflight, and
//    no preflight is ever answered). SameSite=Strict on the cookie is a second layer.
//  - Sessions are saved in <dir of status_file>/web-sessions, which is under /run: a config save restarts the engine
//    and must not log the operator out, while a reboot logging everyone out is fine.
//  - Nothing here may touch the audio thread. Handlers only call the Api callbacks, which run on the same main thread.
#pragma once
#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <QTcpServer>
#include <functional>
#include <vector>
#include <QPointer>
#include <QTimer>

class QTcpSocket;

namespace web {

// ---- password file: "ompx-sha256$<iterations>$<salt hex>$<hash hex>"
QByteArray makePwLine(const QByteArray &pw);   // a new password-file line (with its own random salt), newline included
// true = the password matches the file; err set when the file is missing or unusable
bool checkPw(const QString &file, const QByteArray &pw, QString *err);

struct Request;    // an HTTP request and its reply: defined in web.cpp, used only by the server's own methods
struct Response;

// What the engine provides to the web UI (main thread callbacks)
struct Api {
    std::function<QJsonObject()> status;                                     // the same object as the status file
    std::function<QString(const QString &path, const QString &mode)> setSource;   // main|sca|dsca, auto|primary|backup -> error or ""
    std::function<QByteArray(const QString &which, int lines)> tail;         // events|log
    std::function<QByteArray()> configText;
    std::function<QStringList(const QByteArray &text)> saveConfig;           // validate, keep a copy, save -> errors (empty = saved)
    std::function<void()> restart;
    std::function<QByteArray(const QString &name)> asset;                    // embedded pages
    // Scope and FFT (/api/scope, a WebSocket). scopeTap set: the server itself sends the newest composite samples
    // (copied into dst, n floats, false = none yet), so no sound-card input is needed. Else scopeBridge true: the
    // request is proxied to etc/ompx-scope-bridge.py on 127.0.0.1:8765. Else the scope is off (404).
    std::function<bool(float *dst, int n)> scopeTap;
    std::function<bool(int steps, float *mn, float *mx)> scopeEnv;   // min/max envelope, newest `steps` steps of scopeEnvStepMs, oldest first
    double scopeEnvStepMs = 1.0;
    int scopeRate = 192000;
    // Listen (the [monitor] feed). monitor: its status JSON ({"enabled":false} when off); setMonitorSource: "" or an error.
    // /listen.mp3 is proxied from the Icecast mount monitorHost:monitorPort+monitorMount when monitorProxy is true.
    // Calibration tones (/api/testtone, admins only). testTone: body of the request and who asked -> "" or an error.
    // Exciter feed stop/resume (/api/feed, admins only for POST): feedStatus -> {"outputs":[...]}, setFeed(output id, run, who) -> "" or an error.
    std::function<QJsonObject()> feedStatus;
    std::function<QString(const QString &output, bool run, const QString &who)> setFeed;
    // Saved configurations (/api/configs, admins only): a library of named config files beside the active one.
    std::function<QJsonObject()> configLibrary;                                       // {"active_path","active_modified","entries":[{name,modified,bytes,active}]}
    std::function<QString(const QString &name, QByteArray *text)> configLibraryGet;   // "" or an error
    std::function<QStringList(const QString &name, const QByteArray &text)> configLibrarySave;   // validated; the errors, empty = saved
    std::function<QString(const QString &name)> configLibraryDelete;                  // "" or an error
    std::function<QByteArray()> diagnostics;                                          // /api/diagnostics: a text report for bug reports, secrets removed
    std::function<QJsonObject(const QJsonObject &req)> rdsPreview;                    // /api/rdspreview: how a now-playing text would be parsed (read-only)
    std::function<QJsonObject()> testToneStatus;
    std::function<QString(const QJsonObject &body, const QString &who)> testTone;
    std::function<QJsonObject()> monitor;
    std::function<QString(const QString &source)> setMonitorSource;
    bool monitorProxy = true;
    QString monitorHost, monitorMount, monitorUrl;
    int monitorPort = 0;
    bool scopeBridge = true;
};

class WebServer : public QObject {
public:
    // sessionFile: logins survive an engine restart (saving settings restarts it); kept in /run, so not a reboot
    WebServer(const QString &passwordFile, const QString &sessionFile, const QStringList &kioskFrom, int sessionHours, Api api, QObject *parent = nullptr);
    bool listen(const QString &addr, int port);

private:
    struct Fail { int count = 0; qint64 until = 0; };   // wrong passwords from one address
    struct Session { qint64 until = 0; QString user; };
    struct User { QString role; QByteArray line; };      // role: admin | operator; line: a password-file line
    void loadSessions();
    void saveSessions();
    void loadUsers();
    bool saveUsers();
    QString sessionUser(const Request &r);                // "" = not logged in
    QString roleOf(const QString &user) const;
    void dropSessions(const QString &user);               // log a user out everywhere
    Response manageUsers(const Request &r);
    void startScopeClient(QTcpSocket *s, const QByteArray &wsKey);
    void startListen(QTcpSocket *s, QTimer *connTimeout);
    int listeners_ = 0;
    void scopeTick();
    QTimer scopeTimer_;
    QList<QPointer<QTcpSocket>> scopeClients_;
    std::vector<float> scopeBuf_, envMin_, envMax_;
    QString kioskList() const;
    bool fromKiosk(const QHostAddress &p) const;
    bool loggedIn(const Request &r);
    void accept(QTcpSocket *s);
    void reply(QTcpSocket *s, const Response &r);
    Response route(const Request &r);
    Response login(const Request &r);

    QTcpServer srv_; QString pwFile_, sessFile_; qint64 sessionS_; Api api_; QList<QHostAddress> kiosk_;
    QHash<QByteArray, Session> sessions_; QHash<QString, Fail> fails_;
    QString usersFile_; QMap<QString, User> users_;       // more users beside "admin" (the password file); <dir of password file>/web.users
};

}   // namespace web

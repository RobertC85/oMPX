// web.cpp: the browser UI and kiosk server: see web.h for what it serves, how logins work and why it is built this way.
// Thread: Qt main thread only (every socket handler and every Api callback). Request, Response and the hash helpers are
// private to this file. Limits (header and body size, 15 s per connection, 5 failures / 60 s lock-out) are the k*
// constants below; the status JSON and config text come from main.cpp through Api, never from the audio thread.
#include "web.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>
#include "log.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <QMap>
#include "version.h"

namespace web {

namespace {
// Limits and sizes
constexpr int kPwIter = 20000;         // hash iterations of a NEW password line. checkPw reads the count from the file's own
                                       // line, so existing web.passwd files keep working whatever this is. Kept at 20000
                                       // on purpose: it is the value those files were written with, and a different one
                                       // would only apply to passwords set later (a mixed state nobody can see). The
                                       // scheme is h0 = SHA256(salt+pw), h(i+1) = SHA256(h(i)+salt+pw): a slow-down for a
                                       // stolen file, not a modern KDF; the real protection is the LAN and the lock-out.
constexpr int kSaltBytes = 16;         // random salt of a password line
constexpr int kTokenBytes = 24;        // session token: 24 random bytes = 48 hex characters
constexpr int kConnTimeoutMs = 15000;  // a connection (slow or idle client) is dropped after this long
constexpr int kMaxHeader = 16384;      // request headers: 16 KB
constexpr int kMaxBody = 512 * 1024;   // request body: 512 KB (a whole config file fits)
constexpr int kMaxFails = 5;           // wrong passwords from one address...
constexpr int kLockoutS = 60;          // ...lock that address out for this long
constexpr int kScopePort = 8765;       // etc/ompx-scope-bridge.py listens here on 127.0.0.1 (OMPX_SCOPE_PORT); /api/scope is proxied to it
constexpr qint64 kScopeMaxBacklog = 2 * 1024 * 1024;   // a scope client that is this far behind is dropped, not buffered
constexpr int kMaxListeners = 4;           // /listen.mp3 streams at once
constexpr qint64 kListenMaxBacklog = 1024 * 1024;   // a listener this far behind is dropped
constexpr double kScopeMaxWindowS = 15;      // longest timebase of the scope
constexpr int kScopeEnvCols = 1200;      // columns of an envelope frame at most
constexpr int kScopeFrame = 4096;        // composite samples per scope frame (21 ms at 192 kHz)
constexpr int kScopeTickMs = 66;         // about 15 frames a second
constexpr qint64 kScopeSkipBacklog = 256 * 1024;   // a client this far behind gets no new frame until it catches up
constexpr int kRestartDelayMs = 500;    // a restart asked for from the browser waits this long, so the reply has gone out first
                                        // (the engine exits 0, the supervisor starts it again after 1 s; the carrier is
                                        // unmodulated for those few seconds, so the UI asks before a save)

QByteArray hashPw(const QByteArray &pw, const QByteArray &salt, int iter) {
    QByteArray h = QCryptographicHash::hash(salt + pw, QCryptographicHash::Sha256);
    for (int i = 0; i < iter; i++) h = QCryptographicHash::hash(h + salt + pw, QCryptographicHash::Sha256);
    return h;
}
QByteArray randomBytes(int n) {
    QByteArray b(n, 0);
    for (int i = 0; i < n; i++) b[i] = (char)(QRandomGenerator::system()->generate() & 0xff);
    return b;
}
// One unmasked server-to-client WebSocket frame (FIN set).
QByteArray wsFrame(quint8 opcode, const QByteArray &payload) {
    QByteArray f; f.reserve(payload.size() + 10);
    f.append((char)(0x80 | opcode));
    const quint64 n = (quint64)payload.size();
    if (n < 126) f.append((char)n);
    else if (n <= 0xFFFF) { f.append((char)126); f.append((char)(n >> 8)); f.append((char)(n & 0xFF)); }
    else { f.append((char)127); for (int i = 7; i >= 0; i--) f.append((char)((n >> (8 * i)) & 0xFF)); }
    return f + payload;
}

bool verifyLine(const QByteArray &line, const QByteArray &pw) {
    const QList<QByteArray> p = line.trimmed().split('$');
    if (p.size() != 4 || p[0] != "ompx-sha256") return false;
    const QByteArray want = QByteArray::fromHex(p[3]), got = hashPw(pw, QByteArray::fromHex(p[2]), p[1].toInt());
    if (want.size() != got.size()) return false;
    unsigned char d = 0; for (int i = 0; i < want.size(); i++) d |= (unsigned char)(want[i] ^ got[i]);   // constant time
    return d == 0;
}
bool validUserName(const QString &n) {
    static const QRegularExpression re("^[a-z0-9][a-z0-9._-]{0,31}$");
    return re.match(n).hasMatch();
}
}   // namespace

QByteArray makePwLine(const QByteArray &pw) {
    const QByteArray salt = randomBytes(kSaltBytes);
    return "ompx-sha256$" + QByteArray::number(kPwIter) + "$" + salt.toHex() + "$" + hashPw(pw, salt, kPwIter).toHex() + "\n";
}
bool checkPw(const QString &file, const QByteArray &pw, QString *err) {
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) { *err = "no password set (run: sudo /opt/ompx/bin/ompxd --set-password)"; return false; }
    const QByteArray line = f.readAll().trimmed();
    const QList<QByteArray> p = line.split('$');
    if (p.size() != 4 || p[0] != "ompx-sha256") { *err = "the password file " + file + " is not usable; set the password again"; return false; }
    return verifyLine(line, pw);
}

struct Request {
    QByteArray method, path, body; QUrlQuery query; QHash<QByteArray, QByteArray> headers; QHostAddress peer;
    QByteArray cookie(const QByteArray &name) const {
        for (const QByteArray &c : headers.value("cookie").split(';')) {
            const QByteArray t = c.trimmed(); const int eq = t.indexOf('=');
            if (eq > 0 && t.left(eq) == name) return t.mid(eq + 1);
        }
        return {};
    }
    QJsonObject json() const { return QJsonDocument::fromJson(body).object(); }
};
struct Response {
    int code = 200; QByteArray type = "application/json", body; QList<QByteArray> extraHeaders;
    static Response json(const QJsonObject &o, int code = 200) { Response r; r.code = code; r.body = QJsonDocument(o).toJson(QJsonDocument::Compact); return r; }
    static Response error(int code, const QString &msg) { return json({{"error", msg}}, code); }
    static Response text(const QByteArray &t, const QByteArray &type, int code = 200) { Response r; r.code = code; r.type = type; r.body = t; return r; }
};

namespace {
struct Conn {
    QByteArray buf;
    QByteArray rawHeader;
    Request req;
    int bodyLen = -1;
    QTimer *timeout = nullptr;
    QMetaObject::Connection readyReadConnection;
};

struct ScopeProxy {
    QPointer<QTcpSocket> client;
    QPointer<QTcpSocket> backend;
    QByteArray clientPending;
    QByteArray backendPending;
    bool upgraded = false;
};
}


WebServer::WebServer(const QString &passwordFile, const QString &sessionFile, const QStringList &kioskFrom, int sessionHours, Api api, QObject *parent)
    : QObject(parent), pwFile_(passwordFile), sessFile_(sessionFile), sessionS_(sessionHours * 3600), api_(std::move(api)) {
    for (const QString &a : kioskFrom) kiosk_ << QHostAddress(a);
    usersFile_ = QFileInfo(passwordFile).absolutePath() + "/web.users";
    loadUsers();
    loadSessions();
    scopeBuf_.resize(kScopeFrame);
    envMin_.resize(16000); envMax_.resize(16000);
    scopeTimer_.setInterval(kScopeTickMs);
    connect(&scopeTimer_, &QTimer::timeout, this, [this] { scopeTick(); });
    connect(&srv_, &QTcpServer::newConnection, this, [this] { while (QTcpSocket *s = srv_.nextPendingConnection()) accept(s); });
}

bool WebServer::listen(const QString &addr, int port) {
    if (!srv_.listen(QHostAddress(addr), (quint16)port)) { LOGE("web: cannot listen on %s:%d (%s)", qPrintable(addr), port, qPrintable(srv_.errorString())); return false; }
    LOGI("web: UI on http://%s:%d/ (kiosk page /kiosk for %s), password %s", qPrintable(addr), port,
         qPrintable(kioskList()), (QFile::exists(pwFile_) || !users_.isEmpty()) ? "set" : qPrintable("NOT SET: no login until ompxd --set-password writes " + pwFile_));
    return true;
}

void WebServer::loadSessions() {
    QFile f(sessFile_); if (!f.open(QIODevice::ReadOnly)) return;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const QByteArray &l : f.readAll().split('\n')) {
        const QList<QByteArray> p = l.trimmed().split(' ');
        if ((p.size() == 2 || p.size() == 3) && p[0].size() == 2 * kTokenBytes && p[1].toLongLong() > now)
            sessions_.insert(p[0], Session{p[1].toLongLong(), p.size() == 3 ? QString::fromUtf8(p[2]) : QStringLiteral("admin")});   // no user = a session from before users
    }
}
void WebServer::saveSessions() {
    if (sessFile_.isEmpty()) return;
    QByteArray b; for (auto it = sessions_.begin(); it != sessions_.end(); ++it) b += it.key() + " " + QByteArray::number(it.value().until) + " " + it.value().user.toUtf8() + "\n";
    QSaveFile f(sessFile_); f.setDirectWriteFallback(true);
    if (f.open(QIODevice::WriteOnly)) { f.write(b); f.commit(); QFile::setPermissions(sessFile_, QFile::ReadOwner | QFile::WriteOwner); }
}
void WebServer::dropSessions(const QString &user) {
    for (auto it = sessions_.begin(); it != sessions_.end();) { if (it.value().user == user) it = sessions_.erase(it); else ++it; }
    saveSessions();
}

void WebServer::loadUsers() {
    users_.clear();
    QFile f(usersFile_); if (!f.open(QIODevice::ReadOnly)) return;
    for (const QByteArray &l : f.readAll().split('\n')) {
        const QList<QByteArray> p = l.trimmed().split(' ');
        if (p.size() != 3) continue;
        const QString name = QString::fromUtf8(p[0]), role = QString::fromUtf8(p[1]);
        if (!validUserName(name) || name == "admin" || (role != "admin" && role != "operator")) continue;
        users_.insert(name, User{role, p[2]});
    }
}
bool WebServer::saveUsers() {
    QByteArray b;
    for (auto it = users_.begin(); it != users_.end(); ++it) b += it.key().toUtf8() + " " + it.value().role.toUtf8() + " " + it.value().line + "\n";
    QSaveFile f(usersFile_); f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly) || f.write(b) < 0 || !f.commit()) return false;
    QFile::setPermissions(usersFile_, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::WriteGroup);   // like web.passwd
    return true;
}

QString WebServer::kioskList() const { QStringList l; for (auto &a : kiosk_) l << a.toString(); return l.join(", "); }
bool WebServer::fromKiosk(const QHostAddress &p) const {
    QHostAddress a = p; bool ok; const quint32 v4 = a.toIPv4Address(&ok); if (ok) a = QHostAddress(v4);   // ::ffff:127.0.0.1
    for (const QHostAddress &k : kiosk_) if (k == a) return true;
    return false;
}
QString WebServer::sessionUser(const Request &r) {
    const QByteArray t = r.cookie("ompx_session"); if (t.isEmpty()) return QString();
    auto it = sessions_.find(t); if (it == sessions_.end()) return QString();
    if (QDateTime::currentSecsSinceEpoch() > it.value().until) { sessions_.erase(it); return QString(); }
    const QString u = it.value().user;
    if (u != "admin" && !users_.contains(u)) return QString();     // the user was deleted
    return u;
}
QString WebServer::roleOf(const QString &user) const { return user == "admin" ? QStringLiteral("admin") : users_.value(user).role; }
bool WebServer::loggedIn(const Request &r) { return !sessionUser(r).isEmpty(); }

void WebServer::accept(QTcpSocket *s) {
    auto *c = new Conn;
    QPointer<QTcpSocket> sp(s);

    c->timeout = new QTimer(s);
    c->timeout->setSingleShot(true);
    c->timeout->setInterval(kConnTimeoutMs);
    connect(c->timeout, &QTimer::timeout, s, [sp] {
        if (sp) sp->abort();
    });
    c->timeout->start();

    connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
    connect(s, &QObject::destroyed, [c] { delete c; });

    c->readyReadConnection = connect(s, &QTcpSocket::readyRead, this, [this, s, c] {
        c->buf += s->readAll();

        if (c->bodyLen < 0) {
            const int he = c->buf.indexOf("\r\n\r\n");
            if (he < 0) {
                if (c->buf.size() > kMaxHeader)
                    reply(s, Response::error(431, "headers too large"));
                return;
            }

            // Preserve the original request headers for the upstream WebSocket
            // handshake before removing them from the receive buffer.
            c->rawHeader = c->buf.left(he + 4);

            const QList<QByteArray> lines = c->buf.left(he).split('\n');
            const QList<QByteArray> rl = lines.value(0).trimmed().split(' ');
            if (rl.size() < 3) {
                reply(s, Response::error(400, "bad request"));
                return;
            }

            c->req.method = rl[0];
            const QByteArray target = rl[1];
            const int q = target.indexOf('?');
            c->req.path = q < 0 ? target : target.left(q);
            if (q >= 0)
                c->req.query = QUrlQuery(QString::fromUtf8(target.mid(q + 1)));

            for (int i = 1; i < lines.size(); i++) {
                const int col = lines[i].indexOf(':');
                if (col <= 0) continue;
                c->req.headers.insert(
                    lines[i].left(col).trimmed().toLower(),
                    lines[i].mid(col + 1).trimmed());
            }

            c->req.peer = s->peerAddress();
            c->bodyLen = c->req.headers.value("content-length", "0").toInt();
            if (c->bodyLen < 0 || c->bodyLen > kMaxBody) {
                reply(s, Response::error(413, "request too large"));
                return;
            }

            c->buf = c->buf.mid(he + 4);
        }

        if (c->buf.size() < c->bodyLen) return;
        c->req.body = c->buf.left(c->bodyLen);

        if (c->req.path == "/listen.mp3" && c->req.method == "GET") {
            if (!loggedIn(c->req)) { reply(s, Response::error(401, "log in first")); return; }
            if (!api_.monitor || !api_.monitorProxy || api_.monitorPort <= 0) { reply(s, Response::error(404, "the listen feed is off ([monitor] enabled=true)")); return; }
            if (listeners_ >= kMaxListeners) { reply(s, Response::error(503, "too many listeners")); return; }
            QObject::disconnect(c->readyReadConnection);
            startListen(s, c->timeout);
            return;
        }

        if (c->req.path != "/api/scope") {
            reply(s, route(c->req));
            return;
        }

        // Only accept a bodyless WebSocket GET for this endpoint.
        if (c->req.method != "GET" || c->bodyLen != 0) {
            reply(s, Response::error(400, "WebSocket GET required"));
            return;
        }

        const QByteArray upgrade = c->req.headers.value("upgrade").toLower();
        const QByteArray connection = c->req.headers.value("connection").toLower();
        const QByteArray wsKey = c->req.headers.value("sec-websocket-key");
        const QByteArray wsVersion = c->req.headers.value("sec-websocket-version");

        if (upgrade != "websocket"
            || !connection.contains("upgrade")
            || wsKey.isEmpty()
            || wsVersion != "13") {
            reply(s, Response::error(400, "invalid WebSocket upgrade"));
            return;
        }

        const bool kiosk = fromKiosk(c->req.peer);
        if (!loggedIn(c->req) && !kiosk) {
            reply(s, Response::error(401, "log in first"));
            return;
        }

        if (api_.scopeTap) {                       // the engine's own composite tap: no bridge, no sound card
            QObject::disconnect(c->readyReadConnection);
            if (c->timeout) c->timeout->stop();
            startScopeClient(s, wsKey);
            return;
        }
        if (!api_.scopeBridge) {
            reply(s, Response::error(404, "the scope is off ([web] scope=off)"));
            return;
        }

        // Stop the ordinary HTTP timeout once the WebSocket handshake succeeds.
        // Keep it running during the handshake so a dead bridge cannot hang the request.
        QObject::disconnect(c->readyReadConnection);

        auto state = std::make_shared<ScopeProxy>();
        state->client = s;
        state->clientPending = c->buf.mid(c->bodyLen);

        auto *backend = new QTcpSocket(s);
        state->backend = backend;

        connect(s, &QTcpSocket::disconnected, backend, &QTcpSocket::disconnectFromHost);
        connect(backend, &QTcpSocket::disconnected, s, &QTcpSocket::disconnectFromHost);

        connect(backend, &QTcpSocket::connected, this, [state, c] {
            if (!state->backend) return;
            state->backend->write(c->rawHeader);
        });

        connect(backend, &QTcpSocket::readyRead, this, [state, c] {
            if (!state->backend || !state->client) return;

            const QByteArray incoming = state->backend->readAll();

            if (!state->upgraded) {
                state->backendPending += incoming;
                const int end = state->backendPending.indexOf("\r\n\r\n");
                if (end < 0) {
                    if (state->backendPending.size() > kMaxHeader) {
                        state->client->abort();
                    }
                    return;
                }

                const QByteArray handshake = state->backendPending.left(end + 4);
                if (!handshake.startsWith("HTTP/1.1 101 ")
                    && !handshake.startsWith("HTTP/1.0 101 ")) {
                    state->client->write(
                        "HTTP/1.1 502 Bad Gateway\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n\r\n");
                    state->client->disconnectFromHost();
                    return;
                }

                state->client->write(handshake);
                state->upgraded = true;
                if (c->timeout) c->timeout->stop();

                const QByteArray trailing = state->backendPending.mid(end + 4);
                state->backendPending.clear();
                if (!trailing.isEmpty())
                    state->client->write(trailing);

                if (!state->clientPending.isEmpty()) {
                    state->backend->write(state->clientPending);
                    state->clientPending.clear();
                }
                return;
            }

            if (state->client->bytesToWrite() > kScopeMaxBacklog) { state->client->abort(); return; }
            state->client->write(incoming);
        });

        connect(s, &QTcpSocket::readyRead, this, [state] {
            if (!state->client || !state->backend) return;

            const QByteArray incoming = state->client->readAll();
            if (state->upgraded) {
                state->backend->write(incoming);
            } else {
                state->clientPending += incoming;
                if (state->clientPending.size() > kMaxHeader)
                    state->client->abort();
            }
        });

        connect(backend, &QTcpSocket::errorOccurred, this,
                [state](QAbstractSocket::SocketError) {
            if (!state->client || state->upgraded) return;
            state->client->write(
                "HTTP/1.1 502 Bad Gateway\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n");
            state->client->disconnectFromHost();
        });

        backend->connectToHost(QHostAddress::LocalHost, kScopePort);
    });
}

void WebServer::reply(QTcpSocket *s, const Response &r) {
    static const QHash<int, QByteArray> reason{{200, "OK"}, {400, "Bad Request"}, {401, "Unauthorized"}, {403, "Forbidden"}, {404, "Not Found"},
                                               {405, "Method Not Allowed"}, {409, "Conflict"}, {413, "Payload Too Large"}, {429, "Too Many Requests"},
                                               {431, "Request Header Fields Too Large"}, {500, "Internal Server Error"}};
    QByteArray h = "HTTP/1.1 " + QByteArray::number(r.code) + " " + reason.value(r.code, "Error") + "\r\n"
                   "Content-Type: " + r.type + "\r\nContent-Length: " + QByteArray::number(r.body.size()) + "\r\n"
                   "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n"
                   "Referrer-Policy: no-referrer\r\nConnection: close\r\n";
    for (const QByteArray &x : r.extraHeaders) h += x + "\r\n";
    s->write(h + "\r\n" + r.body);
    s->disconnectFromHost();
}

Response WebServer::route(const Request &r) {
    const QByteArray &p = r.path; const bool get = r.method == "GET", post = r.method == "POST";
    if (!get && !post) return Response::error(405, "GET or POST");
    if (post && r.headers.value("x-ompx") != "1") return Response::error(403, "missing X-OMPX header");
    const bool kiosk = fromKiosk(r.peer);
    const QString user = sessionUser(r); const bool in = !user.isEmpty(), admin = in && roleOf(user) == "admin";

    // pages
    if (get && (p == "/" || p == "/index.html")) return Response::text(api_.asset("index.html"), "text/html; charset=utf-8");
    if (get && p == "/kiosk") {
        if (!kiosk && !in) return Response::text("The kiosk page is shown without a login only on this machine; log in at /", "text/plain; charset=utf-8", 403);
        return Response::text(api_.asset("kiosk.html"), "text/html; charset=utf-8");
    }
    if (get && p == "/scope.js") return Response::text(api_.asset("scope.js"), "application/javascript; charset=utf-8");
    // session
    if (get && p == "/api/session") return Response::json({{"logged_in", in}, {"kiosk", kiosk}, {"password_set", QFile::exists(pwFile_) || !users_.isEmpty()}, {"version", OMPX_VERSION},
                                                                       {"user", user}, {"role", in ? roleOf(user) : QString()}});
    if (post && p == "/api/login") return login(r);
    if (post && p == "/api/logout") {
        sessions_.remove(r.cookie("ompx_session")); saveSessions();
        Response x = Response::json({{"ok", true}}); x.extraHeaders << "Set-Cookie: ompx_session=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict"; return x;
    }
    if (get && p == "/api/status") {
        if (!in && !kiosk) return Response::error(401, "log in first");
        return Response::json(api_.status());
    }
    if (!in) return Response::error(401, "log in first");
    if ((p == "/api/config" || p == "/api/restart" || p == "/api/users" || p == "/api/diagnostics" || p.startsWith("/api/configs")) && !admin) return Response::error(403, "administrators only");

    if (get && (p == "/api/events" || p == "/api/log")) {
        const int n = qBound(1, r.query.queryItemValue("lines").toInt(), 1000);
        return Response::text(api_.tail(p == "/api/events" ? "events" : "log", n ? n : 200), "text/plain; charset=utf-8");
    }
    if (post && p == "/api/source") {
        const QJsonObject o = r.json();
        const QString e = api_.setSource(o["path"].toString(), o["mode"].toString());
        return e.isEmpty() ? Response::json({{"ok", true}}) : Response::error(400, e);
    }
    if (get && p == "/api/config") return Response::text(api_.configText(), "text/plain; charset=utf-8");
    if (post && p == "/api/config") {
        const QStringList errs = api_.saveConfig(r.body);
        if (!errs.isEmpty()) return Response::json({{"ok", false}, {"errors", QJsonArray::fromStringList(errs)}}, 400);
        QTimer::singleShot(kRestartDelayMs, this, [this] { api_.restart(); });   // after the reply has gone out
        return Response::json({{"ok", true}, {"restarting", true}});
    }
    if (post && p == "/api/restart") { QTimer::singleShot(kRestartDelayMs, this, [this] { api_.restart(); }); return Response::json({{"ok", true}}); }
    if (post && p == "/api/rdspreview") {
        if (!api_.rdsPreview) return Response::error(404, "RDS is off");
        const QJsonObject res = api_.rdsPreview(r.json());
        return res.contains("error") ? Response::error(400, res["error"].toString()) : Response::json(res);
    }
    if (get && p == "/api/diagnostics") {
        if (!api_.diagnostics) return Response::error(404, "no diagnostics");
        Response x = Response::text(api_.diagnostics(), "text/plain; charset=utf-8");
        x.extraHeaders << "Content-Disposition: attachment; filename=\"ompx-diagnostics-" + QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss").toUtf8() + ".txt\"";
        LOGI("web: diagnostics downloaded by %s", qPrintable(user));
        return x;
    }
    if (p == "/api/configs" || p.startsWith("/api/configs/")) {
        if (!api_.configLibrary) return Response::error(404, "no configuration library");
        if (get && p == "/api/configs") return Response::json(api_.configLibrary());
        if (get) {
            QByteArray text; const QString err = api_.configLibraryGet(QString::fromUtf8(p.mid(13)), &text);
            return err.isEmpty() ? Response::text(text, "text/plain; charset=utf-8") : Response::error(404, err);
        }
        if (post && p == "/api/configs") {
            const QJsonObject o = r.json(); const QString act = o["action"].toString(), name = o["name"].toString().trimmed();
            if (act == "save") {
                const QStringList errs = api_.configLibrarySave(name, o["text"].toString().toUtf8());
                if (!errs.isEmpty()) return Response::json({{"ok", false}, {"errors", QJsonArray::fromStringList(errs)}}, 400);
                LOGI("web: saved configuration '%s' by %s", qPrintable(name), qPrintable(user));
                return Response::json({{"ok", true}});
            }
            if (act == "duplicate") {
                QByteArray text; QString err = api_.configLibraryGet(o["from"].toString(), &text);
                if (!err.isEmpty()) return Response::error(404, err);
                const QStringList errs = api_.configLibrarySave(name, text);
                if (!errs.isEmpty()) return Response::json({{"ok", false}, {"errors", QJsonArray::fromStringList(errs)}}, 400);
                LOGI("web: configuration '%s' duplicated as '%s' by %s", qPrintable(o["from"].toString()), qPrintable(name), qPrintable(user));
                return Response::json({{"ok", true}});
            }
            if (act == "delete") {
                const QString err = api_.configLibraryDelete(name);
                if (!err.isEmpty()) return Response::error(400, err);
                LOGI("web: saved configuration '%s' deleted by %s", qPrintable(name), qPrintable(user));
                return Response::json({{"ok", true}});
            }
            return Response::error(400, "action: save, duplicate or delete");
        }
    }
    if (get && p == "/api/users") {
        QJsonArray a; a.append(QJsonObject{{"name", "admin"}, {"role", "admin"}, {"primary", true}});
        for (auto it = users_.begin(); it != users_.end(); ++it) a.append(QJsonObject{{"name", it.key()}, {"role", it.value().role}});
        return Response::json({{"users", a}});
    }
    if (post && p == "/api/users") return manageUsers(r);
    if (p == "/api/feed") {
        if (!api_.feedStatus) return Response::error(404, "no feed control");
        if (get) return Response::json(api_.feedStatus());
        if (post) {
            if (!admin) return Response::error(403, "administrators only");
            const QJsonObject o = r.json(); const QString act = o["action"].toString();
            if (act != "stop" && act != "resume") return Response::error(400, "action: stop or resume");
            const QString err = api_.setFeed(o["output"].toString(), act == "resume", user + " from " + r.peer.toString());
            return err.isEmpty() ? Response::json(api_.feedStatus()) : Response::error(400, err);
        }
    }
    if (p == "/api/testtone") {
        if (!api_.testTone) return Response::error(404, "calibration tones are off ([testtone] enabled=true)");
        if (get) return Response::json(api_.testToneStatus());
        if (post) {
            if (!admin) return Response::error(403, "administrators only");
            const QString err = api_.testTone(r.json(), user + " from " + r.peer.toString());
            return err.isEmpty() ? Response::json(api_.testToneStatus()) : Response::error(400, err);
        }
    }
    if (get && p == "/api/monitor") {
        QJsonObject o = api_.monitor ? api_.monitor() : QJsonObject{{"enabled", false}};
        o["listen_url"] = !api_.monitor ? QString() : (api_.monitorProxy ? QStringLiteral("/listen.mp3") : api_.monitorUrl);
        o["sources"] = QJsonArray{"program", "onair", "primary", "backup", "test"};
        return Response::json(o);
    }
    if (post && p == "/api/monitor") {
        if (!api_.setMonitorSource) return Response::error(404, "the listen feed is off ([monitor] enabled=true)");
        const QString err = api_.setMonitorSource(r.json()["source"].toString());
        return err.isEmpty() ? Response::json({{"ok", true}}) : Response::error(400, err);
    }
    if (post && p == "/api/password") {
        const QJsonObject o = r.json(); QString err;
        const QByteArray cur = o["current"].toString().toUtf8(), np = o["new"].toString().toUtf8();
        if (user == "admin") { if (!checkPw(pwFile_, cur, &err)) return Response::error(403, err.isEmpty() ? "the current password is wrong" : err); }
        else if (!verifyLine(users_.value(user).line, cur)) return Response::error(403, "the current password is wrong");
        if (np.size() < 8) return Response::error(400, "the new password needs at least 8 characters");
        if (user == "admin") {
            QSaveFile f(pwFile_); f.setDirectWriteFallback(true);
            if (!f.open(QIODevice::WriteOnly) || f.write(makePwLine(np)) < 0 || !f.commit()) return Response::error(500, "cannot write " + pwFile_);
        } else {
            const auto before = users_; users_[user].line = makePwLine(np).trimmed();
            if (!saveUsers()) { users_ = before; return Response::error(500, "cannot write " + usersFile_); }
        }
        dropSessions(user); LOGI("web: password of %s changed from %s; that user is logged out everywhere", qPrintable(user), qPrintable(r.peer.toString()));
        return Response::json({{"ok", true}});
    }
    return Response::error(404, "not found");
}

// ---- /listen.mp3: the Icecast monitor mount, relayed to a logged-in browser (so Icecast itself need not be reachable)
void WebServer::startListen(QTcpSocket *s, QTimer *connTimeout) {
    if (connTimeout) connTimeout->stop();
    ++listeners_;
    connect(s, &QObject::destroyed, this, [this] { --listeners_; });
    connect(s, &QTcpSocket::readyRead, s, [s] { s->readAll(); });         // a browser sends nothing more that matters

    auto *backend = new QTcpSocket(s);
    auto *wait = new QTimer(backend); wait->setSingleShot(true); wait->setInterval(10000);   // Icecast must answer within 10 s
    auto head = std::make_shared<QByteArray>();
    auto started = std::make_shared<bool>(false);
    auto fail = [s](int code, const QString &why) { if (s->state() == QAbstractSocket::ConnectedState) { s->write(QByteArray("HTTP/1.1 ") + QByteArray::number(code) + " Error\r\nContent-Type: text/plain\r\nContent-Length: " + QByteArray::number(why.toUtf8().size()) + "\r\nConnection: close\r\n\r\n" + why.toUtf8()); s->disconnectFromHost(); } };

    connect(wait, &QTimer::timeout, backend, [backend, started, fail] { if (!*started) { fail(504, "Icecast did not answer"); backend->abort(); } });
    connect(backend, &QTcpSocket::connected, backend, [this, backend, wait] {
        backend->write("GET " + api_.monitorMount.toUtf8() + " HTTP/1.0\r\nHost: " + api_.monitorHost.toUtf8() + ":" + QByteArray::number(api_.monitorPort) +
                       "\r\nUser-Agent: ompxd\r\nAccept: */*\r\nConnection: close\r\n\r\n");
        wait->start();
    });
    connect(backend, &QTcpSocket::readyRead, backend, [s, backend, head, started, wait, fail] {
        QByteArray in = backend->readAll();
        if (*started) {
            if (s->bytesToWrite() > kListenMaxBacklog) { s->abort(); return; }   // too slow to follow a live stream
            s->write(in); return;
        }
        *head += in;
        const int end = head->indexOf("\r\n\r\n");
        if (end < 0) { if (head->size() > kMaxHeader) { fail(502, "bad answer from Icecast"); backend->abort(); } return; }
        wait->stop();
        const QByteArray hdr = head->left(end);
        const QByteArray rest = head->mid(end + 4);
        const QList<QByteArray> lines = hdr.split('\n');
        const QList<QByteArray> st = lines.value(0).trimmed().split(' ');
        if (st.size() < 2 || st[1] != "200") {
            fail(st.size() > 1 && st[1] == "404" ? 404 : 502, st.size() > 1 && st[1] == "404" ? "The monitor stream is not on Icecast yet: is ompxd feeding it? (Listen tab shows the feed state)" : "Icecast answered: " + QString::fromUtf8(lines.value(0).trimmed()));
            backend->abort(); return;
        }
        QByteArray ct = "audio/mpeg";
        for (const QByteArray &l : lines) if (l.toLower().startsWith("content-type:")) ct = l.mid(13).trimmed();
        *started = true;
        s->write("HTTP/1.1 200 OK\r\nContent-Type: " + ct + "\r\nCache-Control: no-store\r\nAccept-Ranges: none\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n" + rest);
    });
    connect(backend, &QTcpSocket::errorOccurred, backend, [backend, started, fail](QAbstractSocket::SocketError) { if (!*started) fail(502, "cannot reach Icecast: " + backend->errorString()); });
    connect(backend, &QTcpSocket::disconnected, s, &QTcpSocket::disconnectFromHost);
    connect(s, &QTcpSocket::disconnected, backend, &QTcpSocket::abort);
    backend->connectToHost(api_.monitorHost, (quint16)api_.monitorPort);
}

// ---- scope WebSocket served by ompxd itself (Api::scopeTap)
void WebServer::startScopeClient(QTcpSocket *s, const QByteArray &wsKey) {
    const QByteArray acc = QCryptographicHash::hash(wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", QCryptographicHash::Sha1).toBase64();
    s->write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + acc + "\r\n\r\n");
    s->write(wsFrame(0x1, "{\"info\":\"engine composite tap, " + QByteArray::number(api_.scopeRate) + " Hz\",\"tap\":true,\"env\":" + (api_.scopeEnv ? "true" : "false") + "}"));
    scopeClients_ << QPointer<QTcpSocket>(s);
    if (!scopeTimer_.isActive()) scopeTimer_.start();

    // What the browser sends: close and ping matter, the rest (the channel selector of the bridge) is ignored.
    auto buf = std::make_shared<QByteArray>();
    connect(s, &QTcpSocket::readyRead, this, [s, buf] {
        *buf += s->readAll();
        if (buf->size() > 65536) { s->abort(); return; }
        for (;;) {
            if (buf->size() < 2) return;
            const quint8 b0 = (quint8)(*buf)[0], b1 = (quint8)(*buf)[1];
            quint64 len = b1 & 0x7F; int hdr = 2;
            if (len == 126) { if (buf->size() < 4) return; len = ((quint64)(quint8)(*buf)[2] << 8) | (quint8)(*buf)[3]; hdr = 4; }
            else if (len == 127) { s->abort(); return; }          // nothing this big is ever sent here
            if (!(b1 & 0x80)) { s->abort(); return; }              // a browser always masks
            if ((quint64)buf->size() < (quint64)hdr + 4 + len) return;
            QByteArray payload = buf->mid(hdr + 4, (int)len);
            for (int i = 0; i < payload.size(); i++) payload[i] = payload[i] ^ (*buf)[hdr + (i & 3)];
            buf->remove(0, hdr + 4 + (int)len);
            const quint8 op = b0 & 0x0F;
            if (op == 0x8) { s->write(wsFrame(0x8, QByteArray())); s->disconnectFromHost(); return; }
            if (op == 0x9) s->write(wsFrame(0xA, payload));
            if (op == 0x1) {                                       // {"window": seconds}: also send the peak envelope of that long (0 = no envelope)
                const QJsonObject o = QJsonDocument::fromJson(payload).object();
                if (o.contains("window")) { double w = o["window"].toDouble(); if (!(w >= 0.05)) w = 0; if (w > kScopeMaxWindowS) w = kScopeMaxWindowS; s->setProperty("scopeWindow", w); }
            }
        }
    });
}

void WebServer::scopeTick() {
    scopeClients_.removeAll(QPointer<QTcpSocket>());       // sockets that have been deleted
    if (scopeClients_.isEmpty()) { scopeTimer_.stop(); return; }
    if (!api_.scopeTap || !api_.scopeTap(scopeBuf_.data(), kScopeFrame)) return;

    QByteArray j = "{\"sample_rate\":" + QByteArray::number(api_.scopeRate) + ",\"scale\":32768,\"samples\":[";
    j.reserve(kScopeFrame * 7 + 100);
    for (int i = 0; i < kScopeFrame; i++) {
        float x = scopeBuf_[i]; if (!(x == x)) x = 0; else if (x > 1) x = 1; else if (x < -1) x = -1;
        char t[16]; int n = 0; int v = (int)lrintf(x * 32767.0f); const bool neg = v < 0; unsigned u = neg ? -v : v;
        do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
        if (i) j.append(',');
        if (neg) j.append('-');
        while (n) j.append(t[--n]);
    }
    j.append("]}");
    const QByteArray frame = wsFrame(0x1, j);
    for (const QPointer<QTcpSocket> &c : qAsConst(scopeClients_)) {
        if (!c || c->state() != QAbstractSocket::ConnectedState) continue;
        if (c->bytesToWrite() > kScopeMaxBacklog) { c->abort(); continue; }
        if (c->bytesToWrite() > kScopeSkipBacklog) continue;    // slow client: drop this frame
        c->write(frame);
    }

    // peak envelope for the clients that asked for a long timebase (one frame per distinct window)
    if (!api_.scopeEnv) return;
    QHash<int, QByteArray> envFrames;
    for (const QPointer<QTcpSocket> &c : qAsConst(scopeClients_)) {
        if (!c || c->state() != QAbstractSocket::ConnectedState) continue;
        const double win = c->property("scopeWindow").toDouble();
        if (win <= 0 || c->bytesToWrite() > kScopeSkipBacklog) continue;
        const int key = (int)qRound(win * 1000);
        if (!envFrames.contains(key)) {
            const int steps = qBound(1, (int)qRound(win * 1000.0 / api_.scopeEnvStepMs), (int)envMin_.size());
            if (!api_.scopeEnv(steps, envMin_.data(), envMax_.data())) { envFrames.insert(key, QByteArray()); continue; }
            const int g = (steps + kScopeEnvCols - 1) / kScopeEnvCols, cols = steps / g, skip = steps - cols * g;   // g steps per column; the oldest few are dropped
            auto num = [](QByteArray &j, float x) { if (!(x == x)) x = 0; else if (x > 1) x = 1; else if (x < -1) x = -1; j.append(QByteArray::number((int)lrintf(x * 32767.0f))); };
            QByteArray mn, mx;
            for (int col = 0; col < cols; col++) {
                float lo = 1e9f, hi = -1e9f;
                for (int k = 0; k < g; k++) { lo = std::min(lo, envMin_[skip + col * g + k]); hi = std::max(hi, envMax_[skip + col * g + k]); }
                if (col) { mn.append(','); mx.append(','); }
                num(mn, lo); num(mx, hi);
            }
            envFrames.insert(key, wsFrame(0x1, "{\"env\":{\"window\":" + QByteArray::number(win, 'g', 6) + ",\"step_ms\":" + QByteArray::number(api_.scopeEnvStepMs * g, 'g', 6) +
                                                 ",\"scale\":32768,\"min\":[" + mn + "],\"max\":[" + mx + "]}}"));
        }
        const QByteArray &f = envFrames[key];
        if (!f.isEmpty()) c->write(f);
    }
}

Response WebServer::manageUsers(const Request &r) {
    const QJsonObject o = r.json();
    const QString act = o["action"].toString(), name = o["name"].toString().trimmed().toLower(), role = o["role"].toString();
    const QByteArray pw = o["password"].toString().toUtf8();
    const auto before = users_;
    auto fail = [&](int code, const QString &msg) { users_ = before; return Response::error(code, msg); };
    auto done = [&](const char *what) {
        if (!saveUsers()) return fail(500, "cannot write " + usersFile_ + " (is /etc/ompx writable by the ompx group? run install.sh)");
        LOGI("web: user %s %s from %s", qPrintable(name), what, qPrintable(r.peer.toString()));
        return Response::json({{"ok", true}});
    };
    if (act == "add") {
        if (!validUserName(name) || name == "admin") return fail(400, "a user name is 1 to 32 characters: a-z, 0-9, dot, dash, underscore (admin is taken)");
        if (users_.contains(name)) return fail(400, "that user already exists");
        if (role != "admin" && role != "operator") return fail(400, "role must be admin or operator");
        if (pw.size() < 8) return fail(400, "the password needs at least 8 characters");
        users_.insert(name, User{role, makePwLine(pw).trimmed()});
        return done("added");
    }
    if (!users_.contains(name))
        return fail(404, name == "admin" ? "the main admin's password is changed under Password, or on the PowerEdge with ompxd --set-password" : "no such user");
    if (act == "delete") { users_.remove(name); const Response x = done("deleted"); if (x.code == 200) dropSessions(name); return x; }
    if (act == "password") {
        if (pw.size() < 8) return fail(400, "the password needs at least 8 characters");
        users_[name].line = makePwLine(pw).trimmed();
        const Response x = done("password reset"); if (x.code == 200) dropSessions(name); return x;
    }
    if (act == "role") {
        if (role != "admin" && role != "operator") return fail(400, "role must be admin or operator");
        users_[name].role = role;
        return done("role changed");
    }
    return fail(400, "unknown action");
}

Response WebServer::login(const Request &r) {
    const QString who = r.peer.toString(); const qint64 now = QDateTime::currentSecsSinceEpoch();
    Fail &f = fails_[who];
    if (f.until > now) return Response::error(429, QString("too many wrong passwords; try again in %1 s").arg(f.until - now));
    const QJsonObject o = r.json();
    QString name = o["username"].toString().trimmed().toLower(); if (name.isEmpty()) name = "admin";   // no name: the admin, as before users existed
    const QByteArray pw = o["password"].toString().toUtf8();
    QString err; bool ok;
    if (name == "admin") ok = checkPw(pwFile_, pw, &err);
    else if (users_.contains(name)) ok = verifyLine(users_.value(name).line, pw);
    else { hashPw(pw, QByteArray(kSaltBytes, 0), kPwIter); ok = false; }   // an unknown name takes as long as a wrong password
    if (!ok) {
        if (!err.isEmpty()) return Response::error(403, err);
        if (++f.count >= kMaxFails) { f.until = now + kLockoutS; f.count = 0; LOGW("web: %d wrong passwords from %s, locked for %d s", kMaxFails, qPrintable(who), kLockoutS); }
        return Response::error(403, "wrong user name or password");
    }
    fails_.remove(who);
    for (auto it = sessions_.begin(); it != sessions_.end();) { if (it.value().until < now) it = sessions_.erase(it); else ++it; }
    const QByteArray t = randomBytes(kTokenBytes).toHex(); sessions_.insert(t, Session{now + sessionS_, name}); saveSessions();
    LOGI("web: login of %s from %s", qPrintable(name), qPrintable(who));
    Response x = Response::json({{"ok", true}, {"user", name}, {"role", roleOf(name)}});
    x.extraHeaders << "Set-Cookie: ompx_session=" + t + "; Path=/; Max-Age=" + QByteArray::number(sessionS_) + "; HttpOnly; SameSite=Strict";
    return x;
}

}   // namespace web

#include "ControlServer.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QRandomGenerator>

#include "app/AppController.hpp"
#include "app/PeerListModel.hpp"

namespace ucd {
namespace {

QJsonObject describe(const PeerRecord& p) {
    return {
        {"id", p.devId},
        {"name", p.name},
        {"host", ControlServer::hostName(p.name)},
        {"os", p.os},
        {"services", QJsonArray::fromStringList(serviceNames(p.services))},
        {"state", p.state},
        {"connected", p.stateCode == int(uconnect::PeerState::Connected)},
        {"relayed", p.relayed},
        {"identity", p.identityState},
        {"fingerprint", p.fingerprint},
        {"key", p.identityKey},
        {"grantedToMe", QJsonArray::fromStringList(p.grantedToMe)},
        {"special", p.special},
    };
}

QString hexOnly(const QString& s) {
    QString out;
    for (const QChar c : s)
        if (!c.isSpace() && c != QLatin1Char(':')) out += c.toLower();
    for (const QChar c : out)
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))))
            return {};
    return out;
}

}  // namespace

ControlServer::ControlServer(AppController* app, QObject* parent) : QObject(parent), app_(app) {
    // The session stopped and took a listener with it: tell the tool that
    // holds it, which would otherwise go on saying it is listening.
    connect(app_, &AppController::forwardListenerClosed, this, [this](int handle) {
        for (auto it = listeners_.begin(); it != listeners_.end(); ++it) {
            if (!it.value().removeAll(handle)) continue;
            QLocalSocket* socket = it.key();
            fail(socket, QStringLiteral("stopped"),
                 tr("uConnect stopped listening: it disconnected from the topic or restarted its connection."));
            socket->disconnectFromServer();
            return;  // the map may have changed
        }
    });
}

QString ControlServer::hostName(const QString& deviceName) {
    QString out;
    for (const QChar c : deviceName.toLower()) {
        const bool keep = (c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('0') && c <= QLatin1Char('9'));
        if (keep) out += c;
        else if (!out.isEmpty() && !out.endsWith(QLatin1Char('-'))) out += QLatin1Char('-');
    }
    while (out.endsWith(QLatin1Char('-'))) out.chop(1);
    return out;
}

const PeerRecord* ControlServer::resolve(const QVector<PeerRecord>& peers, const QString& selector, QString* code) {
    QString sel = selector.trimmed();
    if (sel.endsWith(QLatin1String(".uc"), Qt::CaseInsensitive)) sel.chop(3);
    const auto pick = [&](auto&& matches) -> const PeerRecord* {
        const PeerRecord* found = nullptr;
        for (const PeerRecord& p : peers) {
            if (!matches(p)) continue;
            if (found) {
                *code = QStringLiteral("ambiguous");
                return nullptr;
            }
            found = &p;
        }
        return found;
    };
    code->clear();
    if (sel.isEmpty()) {
        *code = QStringLiteral("no_such_device");
        return nullptr;
    }
    // An exact id first. Then: anything that reads as a fingerprint, key or
    // id (8 or more hex digits) is only ever compared with those, never with
    // a name, because a name is the other device's own claim and could be
    // made to look like someone else's fingerprint.
    if (const auto* p = pick([&](const PeerRecord& r) { return r.devId.compare(sel, Qt::CaseInsensitive) == 0; })) return p;
    if (!code->isEmpty()) return nullptr;
    const QString hex = hexOnly(sel);
    if (hex.size() >= 8) {
        if (const auto* p = pick([&](const PeerRecord& r) {
                return (!r.fingerprint.isEmpty() && hexOnly(r.fingerprint).startsWith(hex)) ||
                       (!r.identityKey.isEmpty() && r.identityKey.startsWith(hex, Qt::CaseInsensitive)) ||
                       r.devId.startsWith(hex, Qt::CaseInsensitive);
            }))
            return p;
        if (code->isEmpty()) *code = QStringLiteral("no_such_device");
        return nullptr;
    }
    // A name picks a device only among those this device has special rules
    // for, that is, whose fingerprint its user compared. Any member of the
    // topic can give its device any name.
    const QString host = hostName(sel);
    const auto named = [&](const PeerRecord& r) {
        return r.hasHello && (r.name == sel || (!host.isEmpty() && hostName(r.name) == host));
    };
    if (const auto* p = pick([&](const PeerRecord& r) { return r.special && r.name == sel && r.hasHello; })) return p;
    if (!code->isEmpty()) return nullptr;
    if (const auto* p = pick([&](const PeerRecord& r) { return r.special && named(r); })) return p;
    if (!code->isEmpty()) return nullptr;
    for (const PeerRecord& r : peers)
        if (named(r)) {
            *code = QStringLiteral("not_trusted");
            return nullptr;
        }
    *code = QStringLiteral("no_such_device");
    return nullptr;
}

void ControlServer::adopt(QLocalSocket* socket, const QByteArray& firstLine) {
    connect(socket, &QLocalSocket::disconnected, this, [this, socket] {
        for (const int handle : listeners_.take(socket)) app_->forwardUnlisten(handle);
    });
    connect(socket, &QLocalSocket::readyRead, this, [this, socket] {
        while (socket->canReadLine()) onLine(socket, socket->readLine().trimmed());
    });
    onLine(socket, firstLine);
    while (socket->canReadLine()) onLine(socket, socket->readLine().trimmed());
}

void ControlServer::reply(QLocalSocket* socket, const QJsonObject& answer) {
    socket->write(QJsonDocument(answer).toJson(QJsonDocument::Compact) + '\n');
    socket->flush();
}

void ControlServer::fail(QLocalSocket* socket, const QString& code, const QString& error) {
    reply(socket, {{"ok", false}, {"code", code}, {"error", error}});
}

void ControlServer::onLine(QLocalSocket* socket, const QByteArray& line) {
    if (line.isEmpty()) return;
    const QJsonObject request = QJsonDocument::fromJson(line).object();
    const QString cmd = request.value("cmd").toString();
    if (cmd.isEmpty()) return fail(socket, QStringLiteral("bad_request"), tr("Not a request."));
    if (!app_->cliEnabled())
        return fail(socket, QStringLiteral("cli_disabled"),
                    tr("The command line is switched off in uConnect: Settings > Services > Port Forwarding."));

    const QVector<PeerRecord>& peers = app_->peers()->peers();
    const auto find = [&](QString* code) { return resolve(peers, request.value("device").toString(), code); };
    const auto noDevice = [&](const QString& code) {
        fail(socket, code,
             code == QLatin1String("ambiguous")
                 ? tr("More than one device matches \"%1\"; use its fingerprint.").arg(request.value("device").toString())
                 : code == QLatin1String("not_trusted")
                 ? tr("A device calls itself \"%1\", but this device has no special rules for it, and anyone in the topic can "
                      "use that name. Use its fingerprint (uconnect devices), or add special rules for it in the app.")
                       .arg(request.value("device").toString())
                 : tr("No device matches \"%1\".").arg(request.value("device").toString()));
    };

    if (cmd == QLatin1String("status")) {
        return reply(socket, {
            {"ok", true},
            {"version", QCoreApplication::applicationVersion()},
            {"status", app_->status()},
            {"serverConnected", app_->serverConnected()},
            {"deviceName", app_->deviceName()},
            {"fingerprint", app_->myFingerprint()},
            {"selfId", app_->selfId()},
            {"topicId", app_->topicId()},
            {"devices", int(peers.size())},
        });
    }
    if (cmd == QLatin1String("devices")) {
        QJsonArray list;
        for (const PeerRecord& p : peers) list.append(describe(p));
        return reply(socket, {{"ok", true}, {"devices", list}});
    }
    if (cmd == QLatin1String("resolve")) {
        QString code;
        const PeerRecord* p = find(&code);
        if (!p) return noDevice(code);
        return reply(socket, {{"ok", true}, {"device", describe(*p)}});
    }
    if (cmd == QLatin1String("forward")) {
        QString code;
        const PeerRecord* p = find(&code);
        if (!p) return noDevice(code);
        const int remotePort = request.value("remotePort").toInt();
        const int localPort  = request.value("localPort").toInt();
        if (remotePort < 1 || remotePort > 65535 || localPort < 0 || localPort > 65535)
            return fail(socket, QStringLiteral("bad_request"), tr("Ports are numbers from 1 to 65535."));
        if (p->stateCode != int(uconnect::PeerState::Connected) || p->identityState != QLatin1String("verified"))
            return fail(socket, QStringLiteral("not_connected"),
                        tr("%1 is not connected, or has not proven its identity.").arg(p->name.isEmpty() ? p->devId : p->name));
        QByteArray token;
        if (request.value("token").toBool()) {
            quint32 words[4];
            QRandomGenerator::system()->fillRange(words);
            token = QByteArray(reinterpret_cast<const char*>(words), sizeof words).toHex();
        }
        const QJsonObject device = describe(*p);
        app_->forwardListen(p->devId, quint16(remotePort), quint16(localPort), token, request.value("oneShot").toBool(),
                            [this, guard = QPointer<QLocalSocket>(socket), token, device](int handle, quint16 port, const QString& error) {
                                if (!guard || guard->state() != QLocalSocket::ConnectedState) {
                                    if (handle) app_->forwardUnlisten(handle);  // the tool left meanwhile
                                    return;
                                }
                                if (!handle) return fail(guard, QStringLiteral("listen"), error);
                                listeners_[guard].append(handle);
                                reply(guard, {{"ok", true}, {"port", port}, {"token", QString::fromLatin1(token)},
                                              {"device", device}});
                            });
        return;
    }
    fail(socket, QStringLiteral("bad_request"), tr("Unknown command \"%1\".").arg(cmd));
}

}  // namespace ucd

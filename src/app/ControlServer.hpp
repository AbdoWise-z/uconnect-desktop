#pragma once
// What the uconnect command-line tool asks the running app, over the local
// socket SingleInstance listens on. Only programs of the same user can reach
// it, and it answers only when the user allowed the command line in Settings.
//
// One JSON object per line each way. Requests carry "cmd":
//   {"cmd":"status"}
//   {"cmd":"devices"}
//   {"cmd":"resolve", "device":"<name, fingerprint or id>"}
//   {"cmd":"forward", "device":..., "remotePort":n, "localPort":n,
//    "token":bool, "oneShot":bool}
// Answers carry "ok": true with the result, or "ok": false with "code" and a
// sentence in "error". A forward lasts as long as the connection that asked
// for it: when the tool exits, the app stops listening.

#include <QHash>
#include <QJsonObject>
#include <QObject>

class QLocalSocket;

namespace ucd {

class AppController;
struct PeerRecord;

class ControlServer : public QObject {
    Q_OBJECT
public:
    explicit ControlServer(AppController* app, QObject* parent = nullptr);

    // A connection whose first line was not "show".
    void adopt(QLocalSocket* socket, const QByteArray& firstLine);

    // The device a person means by `selector`: its id; the start (8 or more
    // hex digits) of its fingerprint, key or id; or, only for a device with
    // special rules here, its name or its name as a host name ("My Laptop"
    // -> my-laptop, with or without ".uc"). Null with `code` set to
    // no_such_device, ambiguous or not_trusted (the name is one a device
    // without special rules gave itself).
    static const PeerRecord* resolve(const QVector<PeerRecord>& peers, const QString& selector, QString* code);
    static QString hostName(const QString& deviceName);

private:
    void onLine(QLocalSocket* socket, const QByteArray& line);
    void reply(QLocalSocket* socket, const QJsonObject& answer);
    void fail(QLocalSocket* socket, const QString& code, const QString& error);

    AppController*                    app_;
    QHash<QLocalSocket*, QList<int>>  listeners_;
};

}  // namespace ucd

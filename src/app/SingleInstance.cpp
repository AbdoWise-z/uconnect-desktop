#include "SingleInstance.hpp"

#include "core/LocalControl.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QLocalServer>
#include <QLocalSocket>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace ucd {
namespace {

QString serverName() {
    return localControlName(QCoreApplication::organizationName(), QCoreApplication::applicationName());
}

}  // namespace

SingleInstance::SingleInstance(QObject* parent) : QObject(parent) {
    const QString name = serverName();
    QLocalSocket running;
    if (localControlIsOurs(name)) running.connectToServer(name);
    if (running.state() != QLocalSocket::UnconnectedState && running.waitForConnected(1000)) {
#ifdef Q_OS_WIN
        // Windows only lets the foreground process raise a window; this
        // launch is it, so hand that on to the running instance.
        AllowSetForegroundWindow(ASFW_ANY);
#endif
        running.write("show\n");
        running.waitForBytesWritten(1000);
        running.disconnectFromServer();
        forwarded_ = true;
        return;
    }
    server_ = new QLocalServer(this);
    server_->setSocketOptions(QLocalServer::UserAccessOption);
    // Nothing answered, so a socket left behind is from an instance that crashed.
    if (!server_->listen(name)) {
        QLocalServer::removeServer(name);
        server_->listen(name);
    }
    connect(server_, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket* socket = server_->nextPendingConnection()) {
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            // A second launch says "show"; the command-line tool sends a
            // request instead. A connection that says nothing is a launch.
            const auto first = [this, socket] {
                if (socket->property("ucdSeen").toBool()) return;
                if (!socket->canReadLine() && socket->state() == QLocalSocket::ConnectedState) return;
                socket->setProperty("ucdSeen", true);
                const QByteArray line = socket->readLine().trimmed();
                socket->disconnect(this);
                if (line.isEmpty() || line == "show") emit activated();
                else emit command(socket, line);
            };
            connect(socket, &QLocalSocket::readyRead, this, first);
            connect(socket, &QLocalSocket::disconnected, this, first);
            first();
        }
    });
}

}  // namespace ucd

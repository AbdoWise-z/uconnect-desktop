#pragma once
// The local socket a running app listens on, one per user and settings
// profile. A second launch uses it to bring the running app forward, and the
// uconnect command-line tool to ask it for things (src/app/ControlServer.hpp).

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QString>

namespace ucd {

inline const QString kOrganizationName = QStringLiteral("uConnect");

// The application name for a profile; settings and this socket follow it.
inline QString applicationNameFor(const QString& profile) {
    return profile.isEmpty() ? QStringLiteral("uConnect Desktop")
                             : QStringLiteral("uConnect Desktop (%1)").arg(profile);
}

// Windows pipe names are machine-wide, hence the home folder; Unix socket
// paths have a length limit, hence the hash.
inline QString localControlName(const QString& organization, const QString& application) {
    const QByteArray id = (organization + QLatin1Char('/') + application + QLatin1Char('/') + QDir::homePath()).toUtf8();
    return QStringLiteral("uconnect-desktop-")
         + QString::fromLatin1(QCryptographicHash::hash(id, QCryptographicHash::Sha256).toHex().left(24));
}

}  // namespace ucd

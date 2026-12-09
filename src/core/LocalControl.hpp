#pragma once
// The local socket a running app listens on, one per user and settings
// profile. A second launch uses it to bring the running app forward, and the
// uconnect command-line tool to ask it for things (src/app/ControlServer.hpp).

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QString>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ucd {

inline const QString kOrganizationName = QStringLiteral("uConnect");

// The application name for a profile; settings and this socket follow it.
inline QString applicationNameFor(const QString& profile) {
    return profile.isEmpty() ? QStringLiteral("uConnect Desktop")
                             : QStringLiteral("uConnect Desktop (%1)").arg(profile);
}

// Where this user's sockets go on Unix. Not QDir::tempPath(): that follows
// TMPDIR, which a terminal, an SSH login and the app do not always share, and
// then the command-line tool would not find the app.
#ifdef Q_OS_UNIX
inline QString localControlFolder() {
#ifdef Q_OS_MACOS
    char buffer[1024];
    const size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, buffer, sizeof buffer);
    if (n > 0 && n <= sizeof buffer) return QDir::cleanPath(QString::fromLocal8Bit(buffer));
#else
    const QString runtime = QStringLiteral("/run/user/%1").arg(getuid());
    struct stat st {};
    if (::stat(runtime.toLocal8Bit().constData(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid())
        return runtime;
#endif
    return QStringLiteral("/tmp");
}

// Whether the socket at `path` was made by this user. /tmp is shared: without
// this, another user could leave a socket under the app's name and answer for it.
inline bool localControlIsOurs(const QString& path) {
    struct stat st {};
    return ::lstat(path.toLocal8Bit().constData(), &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == getuid();
}
#else
inline bool localControlIsOurs(const QString&) { return true; }
#endif

// Windows pipe names are machine-wide, hence the home folder; Unix socket
// paths have a length limit, hence the hash. On Unix this is a full path.
inline QString localControlName(const QString& organization, const QString& application) {
    const QByteArray id = (organization + QLatin1Char('/') + application + QLatin1Char('/') + QDir::homePath()).toUtf8();
    const QString name = QStringLiteral("uconnect-desktop-")
                       + QString::fromLatin1(QCryptographicHash::hash(id, QCryptographicHash::Sha256).toHex().left(24));
#ifdef Q_OS_UNIX
    return localControlFolder() + QLatin1Char('/') + name;
#else
    return name;
#endif
}

}  // namespace ucd

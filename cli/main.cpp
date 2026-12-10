// uconnect: the command-line side of the uConnect desktop app.
//
// It has no node of its own. The running app keeps the device's one identity
// and its connections; this tool asks it for things over the app's local
// socket (src/app/ControlServer.hpp), so scripts and other programs can use
// the devices the app is connected to.
//
//   uconnect status
//   uconnect devices
//   uconnect wait <device> [--timeout s]
//   uconnect connect <device> <port>          stdin/stdout <-> that port
//   uconnect forward <device> <local>:<remote>
//   uconnect ssh-config
//
// Exit codes: 0 done; 1 failed; 2 usage; 3 the app is not running or does not
// allow the command line; 4 no such device; 5 not connected, or timed out;
// 6 the device does not allow it; 7 the port is not exposed or nothing
// listens there. `connect` exits 0 when the far side finished sending and
// all input was handed to the app (as with TCP, not proof of delivery); a
// stream cut before that is exit 1. Every failure is one line on stderr:
//   uconnect: <code>: <text>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QSemaphore>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QElapsedTimer>

#include "core/LocalControl.hpp"
#include "core/forward/RawSocket.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

using ucd::forward::RawSocket;

namespace {

enum Exit { Ok = 0, Failed = 1, Usage = 2, NoApp = 3, NoDevice = 4, NotConnected = 5, Forbidden = 6, NoPort = 7 };

int exitCodeFor(const QString& code) {
    if (code == QLatin1String("app_not_running") || code == QLatin1String("cli_disabled")) return NoApp;
    if (code == QLatin1String("no_such_device") || code == QLatin1String("ambiguous") ||
        code == QLatin1String("not_trusted"))
        return NoDevice;
    if (code == QLatin1String("not_connected") || code == QLatin1String("timeout")) return NotConnected;
    if (code == QLatin1String("forbidden")) return Forbidden;
    if (code == QLatin1String("refused") || code == QLatin1String("not_offered") || code == QLatin1String("not_exposed"))
        return NoPort;
    if (code == QLatin1String("usage")) return Usage;
    return Failed;
}

QString textFor(const QString& code) {
    if (code == QLatin1String("not_connected")) return QStringLiteral("the device is not connected, or has not proven its identity");
    if (code == QLatin1String("timeout")) return QStringLiteral("no answer in time");
    if (code == QLatin1String("forbidden")) return QStringLiteral("the device does not allow this one to connect to its ports");
    if (code == QLatin1String("not_offered")) return QStringLiteral("the device does not offer port forwarding");
    if (code == QLatin1String("not_exposed")) return QStringLiteral("the device does not expose that port");
    if (code == QLatin1String("refused")) return QStringLiteral("nothing listens on that port of the device");
    if (code == QLatin1String("busy")) return QStringLiteral("the device has too many connections open");
    return QStringLiteral("the connection could not be opened");
}

void say(const QString& code, const QString& text) {
    std::fprintf(stderr, "uconnect: %s: %s\n", qPrintable(code), qPrintable(text));
    std::fflush(stderr);
}

[[noreturn]] void leave(int code) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(code);  // a thread may still be blocked reading stdin
}

[[noreturn]] void die(const QString& code, const QString& text) {
    say(code, text);
    leave(exitCodeFor(code));
}

void out(const QString& line) {
    std::fputs(qPrintable(line), stdout);
    std::fputc('\n', stdout);
}

void outJson(const QJsonObject& object) {
    std::fputs(QJsonDocument(object).toJson(QJsonDocument::Compact).constData(), stdout);
    std::fputc('\n', stdout);
}

const char kHelp[] =
    "uconnect: use the devices the uConnect app is connected to.\n"
    "\n"
    "  uconnect status                        is the app running and online\n"
    "  uconnect devices                       the devices it knows\n"
    "  uconnect wait <device>                 until the device is connected\n"
    "  uconnect connect <device> <port>       join stdin and stdout to a port on it\n"
    "  uconnect forward <device> <local>:<remote>\n"
    "                                         listen on 127.0.0.1:<local> (0: any free\n"
    "                                         port) until stopped\n"
    "  uconnect ssh-config                    lines for ~/.ssh/config: then\n"
    "                                         'ssh user@<device>.uc' works\n"
    "\n"
    "  <device> is the start of a device's fingerprint (8 or more hex digits,\n"
    "  as 'uconnect devices' shows it) or its id. A device this one has special\n"
    "  rules for can also be named: by its name, or its name as a host name\n"
    "  (my-laptop or my-laptop.uc). A name alone never picks a device without\n"
    "  special rules: any member of the topic can give its device any name.\n"
    "\n"
    "  --profile <name>   the app's settings profile, as given to the app\n"
    "  --json             machine-readable output\n"
    "  --timeout <s>      for wait (default 30)\n"
    "\n"
    "The app must be running, with the command line allowed in Settings >\n"
    "Services > Port Forwarding. The other device decides which of its ports\n"
    "this one may reach.\n"
    "\n"
    "Exit: 0 done, 1 failed or cut, 2 usage, 3 app not running or command line\n"
    "off, 4 no such device (or several match, or a name without special\n"
    "rules), 5 not connected or timed out, 6 not allowed, 7 port not exposed\n"
    "or nothing listening.\n";

// The connection to the running app: a line out, a line back.
struct App {
    QLocalSocket socket;

    void open() {
        const QString name = ucd::localControlName(QCoreApplication::organizationName(),
                                                   QCoreApplication::applicationName());
        if (ucd::localControlIsOurs(name)) socket.connectToServer(name);
        if (socket.state() == QLocalSocket::UnconnectedState || !socket.waitForConnected(1500))
            die(QStringLiteral("app_not_running"), QStringLiteral("the uConnect app is not running (for this profile)"));
    }
    // The answer; ends the program on a refusal unless `tolerate` lists its code.
    QJsonObject ask(const QJsonObject& request, const QStringList& tolerate = {}) {
        socket.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
        QDeadlineTimer deadline(15000);
        while (!socket.canReadLine()) {
            if (deadline.hasExpired() || socket.state() != QLocalSocket::ConnectedState ||
                !socket.waitForReadyRead(int(deadline.remainingTime())))
                if (!socket.canReadLine())
                    die(QStringLiteral("app_not_running"), QStringLiteral("the uConnect app did not answer"));
        }
        const QJsonObject answer = QJsonDocument::fromJson(socket.readLine()).object();
        if (!answer.value("ok").toBool() && !tolerate.contains(answer.value("code").toString()))
            die(answer.value("code").toString(QStringLiteral("failed")), answer.value("error").toString());
        return answer;
    }
};

bool writeAll(const QByteArray& bytes) {
    qsizetype done = 0;
    while (done < bytes.size()) {
#ifdef _WIN32
        const int n = _write(1, bytes.constData() + done, unsigned(bytes.size() - done));
#else
        const auto n = ::write(1, bytes.constData() + done, size_t(bytes.size() - done));
#endif
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

int parsePort(const QString& text) {
    bool ok = false;
    const int port = text.toInt(&ok);
    return ok && port >= 0 && port <= 65535 ? port : -1;
}

// stdin and stdout joined to a port on the device, through a one-time
// listener in the app that only this process can use.
int runConnect(App& app, const QString& device, int port) {
    const QJsonObject answer = app.ask({{"cmd", "forward"}, {"device", device}, {"remotePort", port},
                                        {"localPort", 0}, {"token", true}, {"oneShot", true}});
    const QByteArray token = answer.value("token").toString().toLatin1();
#ifdef _WIN32
    _setmode(0, _O_BINARY);
    _setmode(1, _O_BINARY);
#endif
    auto* socket = RawSocket::connectLoopback(quint16(answer.value("port").toInt()), qApp);
    // What may be read from stdin and not yet handed to the connection.
    static QSemaphore budget(1 << 20);
    bool open = false;
    bool farDone = false;    // the far side has finished sending
    bool inputDone = false;  // stdin is at its end, or no longer waited for
    QByteArray status;
    const auto cut = [] { die(QStringLiteral("cut"), QStringLiteral("the connection was cut before it finished")); };
    // What the app says on its own on this connection: it stopped listening
    // (its session stopped), which cuts the stream.
    const auto appSaid = [&app] {
        if (!app.socket.canReadLine()) return;
        const QJsonObject note = QJsonDocument::fromJson(app.socket.readLine()).object();
        if (note.value("code").toString() == QLatin1String("stopped"))
            die(QStringLiteral("cut"), QStringLiteral("uConnect disconnected before the connection finished"));
    };
    // Both directions are finished once what was taken from stdin has left.
    // Not yet a success: the end that was read is an ordinary one also when
    // the app died, and a reset that came after it was reported by nothing.
    const auto leaveWhenSent = [&, socket] {
        if (!(farDone && inputDone && socket->pending() == 0)) return;
        if (socket->wasReset()) cut();
        appSaid();
        QObject::disconnect(&app.socket, nullptr, qApp, nullptr);
        app.socket.write("{\"cmd\":\"status\"}\n");
        QDeadlineTimer deadline(15000);
        while (!app.socket.canReadLine()) {
            if (deadline.hasExpired() || app.socket.state() != QLocalSocket::ConnectedState ||
                !app.socket.waitForReadyRead(int(deadline.remainingTime())))
                if (!app.socket.canReadLine())
                    die(QStringLiteral("app_not_running"),
                        QStringLiteral("the uConnect app went away before the connection finished"));
        }
        appSaid();  // any other answer: the app is there, and goes on delivering
        if (socket->wasReset()) cut();
        leave(Ok);
    };
    // After the far side finishes, input that is still coming is sent on;
    // input that stays silent this long is taken to be over (an open
    // terminal, a pipe nobody closes), as socat does. Silent means the tool
    // has been waiting for stdin that long, not that the far side was slow
    // to take what it already has.
    static QElapsedTimer clock;
    clock.start();
    static std::atomic<qint64> waitingSince{-1};  // for stdin; -1: not waiting
    constexpr int kIdleMs = 500;
    auto* idle = new QTimer(qApp);
    idle->setSingleShot(true);
    idle->setInterval(kIdleMs);
    QObject::connect(idle, &QTimer::timeout, qApp, [&, socket, idle] {
        const qint64 since  = waitingSince.load();
        const qint64 silent = since < 0 ? 0 : clock.elapsed() - since;
        // Bytes still on their way out, or a chunk still coming: not silent.
        if (since < 0 || silent < kIdleMs || socket->pending() > 0) {
            idle->start(since < 0 || silent >= kIdleMs ? kIdleMs : int(kIdleMs - silent));
            return;
        }
        inputDone = true;
        socket->shutdownWrite();
        leaveWhenSent();
    });

    QObject::connect(socket, &RawSocket::failed, qApp,
                     [] { die(QStringLiteral("failed"), QStringLiteral("the app's listener went away")); });
    QObject::connect(socket, &RawSocket::broken, qApp, cut);
    QObject::connect(&app.socket, &QLocalSocket::readyRead, qApp, appSaid);
    QObject::connect(&app.socket, &QLocalSocket::disconnected, qApp, [appSaid] {
        appSaid();
        die(QStringLiteral("app_not_running"), QStringLiteral("the uConnect app went away"));
    });
    QObject::connect(socket, &RawSocket::written, qApp, [&](qint64 bytes) {
        if (open) budget.release(int(bytes));
        leaveWhenSent();
    });
    QObject::connect(socket, &RawSocket::connected, qApp, [socket, token] {
        socket->write(token + '\n');
        socket->setReading(true);
    });
    QObject::connect(socket, &RawSocket::readable, qApp, [&, socket] {
        for (;;) {
            QByteArray chunk;
            // The outcome first, one byte at a time so none of the stream is taken with it.
            const auto r = socket->read(open ? 65536 : 1, &chunk);
            if (r == RawSocket::Read::Nothing) return;
            if (r == RawSocket::Read::Error) cut();
            if (r == RawSocket::Read::End) {
                if (!open) die(QStringLiteral("failed"), QStringLiteral("the connection was closed before it opened"));
                // The far side is done: whoever reads our stdout sees the end
                // now, while what stdin still has goes out.
                farDone = true;
                std::fflush(stdout);
#ifdef _WIN32
                _close(1);
#else
                ::close(1);
#endif
                if (!inputDone) idle->start();
                leaveWhenSent();
                return;
            }
            if (open) {
                if (!writeAll(chunk)) die(QStringLiteral("output"), QStringLiteral("could not write to stdout"));
                continue;
            }
            if (chunk != "\n") {
                status += chunk;
                if (status.size() > 64) die(QStringLiteral("failed"), QStringLiteral("unexpected answer from the app"));
                continue;
            }
            if (status != "ok") {
                const QString code = status.startsWith("err ") ? QString::fromLatin1(status.mid(4)) : QStringLiteral("failed");
                die(code, textFor(code));
            }
            open = true;
            // From here on stdin feeds the connection; a thread, because
            // reading stdin blocks and Windows cannot wait on it otherwise.
            std::thread([&, socket, idle] {
                for (;;) {
                    char buffer[32768];
                    waitingSince.store(clock.elapsed());
#ifdef _WIN32
                    const int n = _read(0, buffer, sizeof buffer);
#else
                    const auto n = ::read(0, buffer, sizeof buffer);
#endif
                    waitingSince.store(-1);
                    if (n <= 0) {
                        QMetaObject::invokeMethod(qApp, [&, socket, idle] {
                            idle->stop();
                            inputDone = true;
                            socket->shutdownWrite();
                            leaveWhenSent();
                        }, Qt::QueuedConnection);
                        return;
                    }
                    budget.acquire(int(n));
                    QMetaObject::invokeMethod(qApp, [&, socket, idle, bytes = QByteArray(buffer, n)] {
                        if (inputDone) return;  // taken to be over already
                        if (farDone) idle->start();
                        socket->write(bytes);
                    }, Qt::QueuedConnection);
                }
            }).detach();
        }
    });
    return QCoreApplication::exec();
}

int runForward(App& app, const QString& device, const QString& spec, bool json) {
    const QStringList parts = spec.split(QLatin1Char(':'));
    const int local  = parts.size() == 2 ? parsePort(parts[0]) : -1;
    const int remote = parts.size() == 2 ? parsePort(parts[1]) : -1;
    if (local < 0 || remote < 1) die(QStringLiteral("usage"), QStringLiteral("forward takes <device> <local port>:<remote port>"));
    const QJsonObject answer = app.ask({{"cmd", "forward"}, {"device", device}, {"remotePort", remote},
                                        {"localPort", local}, {"token", false}, {"oneShot", false}});
    const int     port = answer.value("port").toInt();
    const QString name = answer.value("device").toObject().value("name").toString();
    if (json) outJson({{"address", "127.0.0.1"}, {"port", port}, {"device", name}, {"remotePort", remote}});
    else out(QStringLiteral("Listening on 127.0.0.1:%1, forwarding to port %2 on %3. Stop with Ctrl+C.").arg(port).arg(remote).arg(name));
    std::fflush(stdout);
    // The app says so when it stops listening (its session stopped).
    QObject::connect(&app.socket, &QLocalSocket::readyRead, qApp, [&app] {
        if (!app.socket.canReadLine()) return;
        const QJsonObject note = QJsonDocument::fromJson(app.socket.readLine()).object();
        die(note.value("code").toString(QStringLiteral("stopped")), note.value("error").toString());
    });
    QObject::connect(&app.socket, &QLocalSocket::disconnected, qApp,
                     [] { die(QStringLiteral("app_not_running"), QStringLiteral("the uConnect app went away")); });
    return QCoreApplication::exec();
}

int runWait(App& app, const QString& device, int seconds, bool json) {
    QDeadlineTimer deadline(qint64(seconds) * 1000);
    for (;;) {
        // A name nobody trusted bears yet is waited for too: another device
        // with that name may simply have arrived first.
        const QJsonObject answer = app.ask({{"cmd", "resolve"}, {"device", device}},
                                           {QStringLiteral("no_such_device"), QStringLiteral("not_trusted")});
        const QJsonObject d = answer.value("device").toObject();
        if (answer.value("ok").toBool() && d.value("connected").toBool() &&
            d.value("identity").toString() == QLatin1String("verified")) {
            if (json) outJson(d);
            return Ok;
        }
        if (deadline.hasExpired() && answer.value("code").toString() == QLatin1String("not_trusted"))
            die(QStringLiteral("not_trusted"), answer.value("error").toString());
        if (deadline.hasExpired())
            die(QStringLiteral("timeout"), QStringLiteral("%1 did not connect within %2 s").arg(device).arg(seconds));
        QThread::msleep(300);
    }
}

int runDevices(App& app, bool json) {
    const QJsonArray devices = app.ask({{"cmd", "devices"}}).value("devices").toArray();
    if (json) {
        outJson({{"devices", devices}});
        return Ok;
    }
    if (devices.isEmpty()) {
        out(QStringLiteral("No devices."));
        return Ok;
    }
    out(QStringLiteral("%1 %2 %3 %4 %5").arg(QStringLiteral("HOST"), -24).arg(QStringLiteral("STATE"), -12)
            .arg(QStringLiteral("PORTS"), -6).arg(QStringLiteral("FINGERPRINT"), -40).arg(QStringLiteral("NAME")));
    for (const QJsonValue& v : devices) {
        const QJsonObject d = v.toObject();
        // Whether it lets this device connect to its ports at all.
        const bool offered = d.value("services").toArray().contains(QStringLiteral("forward"));
        const bool granted = d.value("grantedToMe").toArray().contains(QStringLiteral("forward.connect"));
        out(QStringLiteral("%1 %2 %3 %4 %5")
                .arg(d.value("host").toString(), -24)
                .arg(d.value("state").toString(), -12)
                .arg(offered && granted ? QStringLiteral("yes") : QStringLiteral("no"), -6)
                .arg(d.value("fingerprint").toString(), -40)
                .arg(d.value("name").toString()));
    }
    return Ok;
}

int runStatus(App& app, bool json) {
    QJsonObject status = app.ask({{"cmd", "status"}});
    status.remove("ok");
    if (json) {
        outJson(status);
        return Ok;
    }
    out(QStringLiteral("uConnect %1: %2").arg(status.value("version").toString(), status.value("status").toString()));
    out(QStringLiteral("Server:      %1").arg(status.value("serverConnected").toBool() ? QStringLiteral("connected") : QStringLiteral("not connected")));
    out(QStringLiteral("This device: %1").arg(status.value("deviceName").toString()));
    out(QStringLiteral("Fingerprint: %1").arg(status.value("fingerprint").toString()));
    out(QStringLiteral("Devices:     %1").arg(status.value("devices").toInt()));
    return Ok;
}

int runSshConfig(const QString& profile) {
    QString command = QLatin1Char('"') + QCoreApplication::applicationFilePath() + QLatin1Char('"');
    if (!profile.isEmpty()) command += QStringLiteral(" --profile \"%1\"").arg(profile);
    out(QStringLiteral("# uConnect devices as SSH hosts: ssh user@<device>.uc"));
    out(QStringLiteral("# (<device> is the name of a device this one has special rules for, as"));
    out(QStringLiteral("# uconnect devices lists it; the device must expose its SSH port)"));
    out(QStringLiteral("Host *.uc"));
    out(QStringLiteral("    ProxyCommand %1 connect %h %p").arg(command));
    return Ok;
}

}  // namespace

int main(int argc, char* argv[]) {
    QCoreApplication qapp(argc, argv);
    QCoreApplication::setOrganizationName(ucd::kOrganizationName);
    QCoreApplication::setApplicationVersion(QStringLiteral(UCD_VERSION));

    QStringList words;
    QString     profile;
    bool        json    = false;
    int         timeout = 30;
    const QStringList args = QCoreApplication::arguments().mid(1);
    for (int i = 0; i < args.size(); ++i) {
        const QString& a = args[i];
        if (a == QLatin1String("--json")) json = true;
        else if (a == QLatin1String("-h") || a == QLatin1String("--help") || a == QLatin1String("help")) {
            std::fputs(kHelp, stdout);
            return Ok;
        } else if (a == QLatin1String("--version")) {
            out(QStringLiteral("uconnect %1").arg(QCoreApplication::applicationVersion()));
            return Ok;
        } else if ((a == QLatin1String("--profile") || a == QLatin1String("--timeout")) && i + 1 < args.size()) {
            if (a == QLatin1String("--profile")) profile = args[++i];
            else {
                bool ok = false;
                timeout = args[++i].toInt(&ok);
                if (!ok || timeout < 0) die(QStringLiteral("usage"), QStringLiteral("--timeout takes seconds"));
            }
        } else if (a.startsWith(QLatin1String("--"))) {
            die(QStringLiteral("usage"), QStringLiteral("unknown option %1; see uconnect --help").arg(a));
        } else words << a;
    }
    QCoreApplication::setApplicationName(ucd::applicationNameFor(profile));
    if (words.isEmpty()) {
        std::fputs(kHelp, stderr);
        return Usage;
    }
    const QString command = words.takeFirst();
    if (command == QLatin1String("ssh-config")) return runSshConfig(profile);

    const auto need = [&](int count, const char* usage) {
        if (words.size() != count) die(QStringLiteral("usage"), QString::fromLatin1(usage));
    };
    App app;
    if (command == QLatin1String("status")) { need(0, "status takes nothing"); app.open(); return runStatus(app, json); }
    if (command == QLatin1String("devices")) { need(0, "devices takes nothing"); app.open(); return runDevices(app, json); }
    if (command == QLatin1String("wait")) { need(1, "wait takes <device>"); app.open(); return runWait(app, words[0], timeout, json); }
    if (command == QLatin1String("forward")) {
        need(2, "forward takes <device> <local port>:<remote port>");
        app.open();
        return runForward(app, words[0], words[1], json);
    }
    if (command == QLatin1String("connect")) {
        need(2, "connect takes <device> <port>");
        const int port = parsePort(words[1]);
        if (port < 1) die(QStringLiteral("usage"), QStringLiteral("connect takes <device> <port>"));
        app.open();
        return runConnect(app, words[0], port);
    }
    die(QStringLiteral("usage"), QStringLiteral("unknown command %1; see uconnect --help").arg(command));
}

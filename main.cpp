#include <QApplication>
#include <QCommandLineParser>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QtQml>

#include "app/AppController.hpp"
#include "app/ControlServer.hpp"
#include "app/QrImage.hpp"
#include "app/SingleInstance.hpp"
#include "app/TrayIcon.hpp"
#include "core/LocalControl.hpp"
#include "core/PrivacyGrants.hpp"
#ifdef UCD_HAS_SCREEN
#include "core/display/DriverSetup.hpp"
#endif

int main(int argc, char* argv[]) {
#ifdef UCD_HAS_SCREEN
    // Run elevated by the app itself to install or remove the display driver.
    if (const int code = ucd::display::handleDriverCommand(argc, argv); code >= 0) return code;
#endif
    // QApplication, not QGuiApplication: the tray's menu is a widget.
    QApplication app(argc, argv);
    QGuiApplication::setOrganizationName(ucd::kOrganizationName);
    QGuiApplication::setApplicationName(ucd::applicationNameFor({}));
    QGuiApplication::setApplicationVersion(QStringLiteral("0.2.0"));

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("Connect your desktop devices over uConnect."));
    cli.addHelpOption();
    cli.addVersionOption();
    const QCommandLineOption serverOpt({"s", "server"}, "Rendezvous server (host:port).", "address");
    const QCommandLineOption topicOpt({"t", "topic"}, "Protected topic link (uconn://...).", "link");
    // Qt's X11 platform takes -name/--name for itself, so Linux needs --device-name.
    const QCommandLineOption nameOpt({"n", "device-name", "name"}, "Name shown to other devices.", "name");
    const QCommandLineOption profileOpt(
        "profile", "Use a separate settings profile, e.g. to run two instances on one machine.", "name");
    const QCommandLineOption connectOpt("connect", "Connect immediately on start.");
    const QCommandLineOption debugOpt("debug", "Open the debug window on start.");
    const QCommandLineOption minimizedOpt("minimized", "Start in the system tray, without opening the window.");
    const QCommandLineOption verboseOpt("verbose", "Verbose uconnect library logging.");
    const QCommandLineOption relayOpt("force-relay",
        "Skip hole punching: connect through the server's relay and send media over TCP.");
    cli.addOptions({serverOpt, topicOpt, nameOpt, profileOpt, connectOpt, debugOpt, minimizedOpt, verboseOpt, relayOpt});
    cli.process(app);

    if (cli.isSet(profileOpt)) {
        QGuiApplication::setApplicationName(ucd::applicationNameFor(cli.value(profileOpt)));
    }

    // Already running (perhaps in the tray): bring that one back instead.
    ucd::SingleInstance instance;
    if (instance.forwarded()) return 0;
#ifdef Q_OS_MACOS
    // An update is a different app to macOS's privacy settings: the grants on
    // record for the build before it can no longer be used, and block being
    // asked again. Forget them before anything needs one.
    if (const QStringList forgotten = ucd::privacy::forgetStaleGrants(); !forgotten.isEmpty()) {
        qInfo().noquote() << "[privacy] This is a different build from the one macOS gave access to; forgot its"
                          << forgotten.join(QStringLiteral(", ")) << "grants so macOS asks again.";
    }
#endif
    // Closing the window leaves the app in the tray; it ends through Exit.
    QGuiApplication::setQuitOnLastWindowClosed(false);

    qRegisterMetaType<ucd::PeerRecord>();
    qRegisterMetaType<QVector<ucd::PeerRecord>>();
    qRegisterMetaType<ucd::NodeSnapshot>();

    ucd::LaunchOptions options;
    options.server      = cli.value(serverOpt);
    options.topicLink   = cli.value(topicOpt);
    options.deviceName  = cli.value(nameOpt);
    options.autoConnect = cli.isSet(connectOpt);
    options.showDebug   = cli.isSet(debugOpt);
    options.verbose     = cli.isSet(verboseOpt);
    options.forceRelay  = cli.isSet(relayOpt);
    options.profile     = cli.value(profileOpt);
    options.minimized   = cli.isSet(minimizedOpt);

    // Basic is the style meant to be restyled; the look comes from qml/Theme.qml.
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    ucd::AppController controller(options);
    qmlRegisterSingletonInstance("UConnect", 1, 0, "App", &controller);
    qmlRegisterType<ucd::QrImage>("UConnect", 1, 0, "QrCode");
    QObject::connect(&instance, &ucd::SingleInstance::activated,
                     static_cast<ucd::TrayIcon*>(controller.tray()), &ucd::TrayIcon::showRequested);

    // The uconnect command-line tool talks to this app over the same socket.
    ucd::ControlServer control(&controller);
    QObject::connect(&instance, &ucd::SingleInstance::command, &control, &ucd::ControlServer::adopt);

    QQmlApplicationEngine engine;
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app,
                     [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.loadFromModule("UConnectDesktop", "Main");

    return QGuiApplication::exec();
}

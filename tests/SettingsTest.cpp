// Apply through the real QML dialog and controller, then reopen both to verify
// the persisted values. Settings and identity use an isolated test profile.
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJSValue>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>
#include <QQuickWindow>

#include <memory>

#include "app/AppController.hpp"
#include "app/ControlServer.hpp"
#include "app/QrImage.hpp"
#include "app/LoginItem.hpp"

#ifdef Q_OS_WIN
#include <windows.h>
#endif

class SettingsTest : public QObject {
    Q_OBJECT
    QTemporaryDir temp_;
    std::unique_ptr<ucd::AppController> controller_;
    std::unique_ptr<QQmlEngine> engine_;
    std::unique_ptr<QObject> dialog_;

    QObject* draft() const {
        for (QObject* child : dialog_->findChildren<QObject*>())
            if (child->metaObject()->indexOfProperty("sharedFolders") >= 0) return child;
        return nullptr;
    }

    bool addFolder(const QString& path) {
        return QMetaObject::invokeMethod(dialog_.get(), "addSharedFolder",
            Q_ARG(QVariant, QVariant(QUrl::fromLocalFile(path))));
    }

private slots:
    void initTestCase() {
        QVERIFY(temp_.isValid());
        QGuiApplication::setOrganizationName(QStringLiteral("uConnect tests"));
        QGuiApplication::setApplicationName(QFileInfo(temp_.path()).fileName());
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, temp_.path());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, temp_.path());
        QStandardPaths::setTestModeEnabled(true);

        const QDir source(QStringLiteral(UCD_QML_DIR));
        QByteArray module;
        for (const QString& name : source.entryList({"*.qml"}, QDir::Files)) {
            QVERIFY(QFile::copy(source.filePath(name), QDir(temp_.path()).filePath(name)));
            const QByteArray type = QFileInfo(name).completeBaseName().toUtf8();
            module += (type == "Theme" ? "singleton " : "") + type + " 1.0 " + name.toUtf8() + '\n';
        }
        QFile qmldir(QDir(temp_.path()).filePath("qmldir"));
        QVERIFY(qmldir.open(QIODevice::WriteOnly));
        QCOMPARE(qmldir.write(module), module.size());
    }

    void init() {
        QQuickStyle::setStyle(QStringLiteral("Basic"));
        QSettings settings;
        settings.clear();
        settings.setValue(QStringLiteral("server"), QStringLiteral("localhost:4433"));
        settings.setValue(QStringLiteral("deviceName"), QStringLiteral("Settings test"));
        settings.sync();
        controller_ = std::make_unique<ucd::AppController>(ucd::LaunchOptions{});
        // A factory allows successive tests to use a fresh isolated controller.
        qmlRegisterSingletonType<ucd::AppController>("UConnect", 1, 0, "App",
            [this](QQmlEngine*, QJSEngine*) -> QObject* {
                QQmlEngine::setObjectOwnership(controller_.get(), QQmlEngine::CppOwnership);
                return controller_.get();
            });
        qmlRegisterType<ucd::QrImage>("UConnect", 1, 0, "QrCode");  // as main.cpp does
        engine_ = std::make_unique<QQmlEngine>();
        QQmlComponent component(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/SettingsWindow.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        dialog_.reset(component.create());
        QVERIFY2(dialog_, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "load"));
    }

    void cleanup() {
        ucd::login::setEnabled(QCoreApplication::applicationName(), false);
        dialog_.reset();
        engine_.reset();
        controller_.reset();
        qmlClearTypeRegistrations();
    }

    void cleanupTestCase() {
        // Remove only the identity created for this test's unique profile.
        const QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QFile::remove(QDir(appData).filePath("identity.json"));
        QDir().rmdir(appData);
    }

    void addedFolderSurvivesApplyAndReload() {
        const QString folder = QDir(temp_.path()).filePath("Shader folder");
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(addFolder(folder));
        QCOMPARE(engine_->newQObject(draft()).property("sharedFolders").toVariant().toStringList(), QStringList{folder});
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QCOMPARE(controller_->sharedFolders(), QStringList{folder});
        QCOMPARE(engine_->newQObject(draft()).property("sharedFolders").toVariant().toStringList(), QStringList{folder});
        QVERIFY(!dialog_->property("modified").toBool());
        QSettings().sync();
        QCOMPARE(QSettings().value("storage/sharedFolders").toStringList(), QStringList{folder});
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "load"));
        QCOMPARE(controller_->sharedFolders(), QStringList{folder});
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.sharedFolders(), QStringList{folder});
    }

    void appliesDownloadFolderAndDefaultPermissions() {
        const QString folder = QDir(temp_.path()).filePath("Downloads");
        QObject* settingsDraft = draft();
        QVERIFY(settingsDraft);
        QVERIFY(settingsDraft->setProperty("downloadFolder", folder));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "setDefaultPermission",
            Q_ARG(QVariant, QVariant(QStringLiteral("storage.upload"))), Q_ARG(QVariant, QVariant(true))));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QCOMPARE(controller_->downloadFolder(), folder);
        QCOMPARE(controller_->defaultPermissions(), QStringList{QStringLiteral("storage.upload")});
        QVERIFY(!dialog_->property("modified").toBool());
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.downloadFolder(), folder);
        QCOMPARE(restarted.defaultPermissions(), QStringList{QStringLiteral("storage.upload")});
    }

    void keepsReadOnlyOnlyForSharedFolders() {
        const QString a = QDir(temp_.path()).filePath("A"), b = QDir(temp_.path()).filePath("B");
        controller_->applySettings({{"sharedFolders", QStringList{a, b}}, {"readOnlyFolders", QStringList{b, "C:/not/shared"}}});
        QCOMPARE(controller_->readOnlyFolders(), QStringList{b});
        controller_->applySettings({{"sharedFolders", QStringList{a}}});  // B no longer shared
        QVERIFY(controller_->readOnlyFolders().isEmpty());
        controller_->applySettings({{"readOnlyFolders", QStringList{a}}});
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.readOnlyFolders(), QStringList{a});
    }

    void anyKnownGrantCanBeADefault() {
        controller_->applySettings({{"defaultPermissions", QStringList{
            "screen.view", "control.direct", "storage.observe", "bogus.grant"}}});
        QCOMPARE(controller_->defaultPermissions(), (QStringList{"control.direct", "screen.view", "storage.observe"}));
        const QString key(64, QLatin1Char('b'));
        controller_->addSpecialRules(key, "Screen peer");
        controller_->setDevicePermission(key, "screen.direct", true);
        const auto devices = controller_->specialDevices();
        QCOMPARE(devices.size(), 1);
        QVERIFY(devices.first().toMap().value("permissions").toStringList().contains("screen.direct"));
        controller_->applySettings({{"defaultPermissions", QStringList{}}});
        QVERIFY(controller_->defaultPermissions().isEmpty());
    }
    void screenSettingsSurviveApplyAndRestart() {
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "setScreenSetting",
            Q_ARG(QVariant, QVariant("maxFps")), Q_ARG(QVariant, QVariant(24))));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "setScreenSetting", Q_ARG(QVariant, QVariant("maxViewers")), Q_ARG(QVariant, QVariant(3))));
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QCOMPARE(controller_->screen()->property("settings").toMap().value("maxViewers").toInt(), 3);
        // The camera has its own source settings (camera/...): screen changes leave it alone.
        QCOMPARE(controller_->camera()->property("settings").toMap().value("maxViewers").toInt(), 1);
        QCOMPARE(controller_->screen()->property("settings").toMap().value("maxFps").toInt(), 24);
        QVERIFY(!dialog_->property("modified").toBool());
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.screen()->property("settings").toMap().value("maxFps").toInt(), 24);
    }
#ifdef UCD_HAS_SCREEN
    void loadsScreenViewerAndSafetyQml() {
        QQmlComponent viewer(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/ScreenView.qml"));
        QVERIFY2(viewer.isReady(), qPrintable(viewer.errorString()));
        std::unique_ptr<QObject> view(viewer.createWithInitialProperties({{"devId", QString(32, 'a')}}));
        QVERIFY2(view, qPrintable(viewer.errorString()));
        QQmlComponent safety(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/ScreenSafety.qml"));
        QVERIFY2(safety.isReady(), qPrintable(safety.errorString()));
        std::unique_ptr<QObject> host(safety.create());
        QVERIFY2(host, qPrintable(safety.errorString()));
    }

    // Shows a page and reports QML warnings and whether a text is on it.
    bool showPage(const QString& page, const QStringList& texts, QStringList* warnings) {
        auto conn = connect(engine_.get(), &QQmlEngine::warnings, this, [&](const QList<QQmlError>& list) {
            for (const QQmlError& e : list) *warnings << e.toString();
        });
        dialog_->setProperty("currentPage", page);
        const auto hasAll = [&] {
            for (const QString& text : texts) {
                bool found = false;
                for (QObject* child : dialog_->findChildren<QObject*>())
                    if (child->property("text").toString() == text) { found = true; break; }
                if (!found) return false;
            }
            return true;
        };
        const bool ok = QTest::qWaitFor(hasAll, 5000);
        disconnect(conn);
        return ok;
    }

    // Settings > Services > Port Forwarding: offering it, the exposed ports,
    // the command line and the live connections; and what is saved of them.
    void forwardPageAndItsSettings() {
        QStringList warnings;
        QVERIFY(showPage("forward", {"Let devices you allow connect to ports on this computer",
                                     "Allow the uconnect command-line tool to use this app", "None."}, &warnings));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QStringLiteral(" | "))));
        dialog_->setProperty("currentPage", "general");
        QVERIFY(!controller_->cliEnabled());  // off until the user allows it
        QVERIFY(controller_->exposedPorts().isEmpty());
        controller_->applySettings({{"exposedPorts", QVariantList{8080, 22, 22, 0, 70000}}, {"cliEnabled", true}});
        QCOMPARE(controller_->exposedPorts(), (QVariantList{22, 8080}));
        QVERIFY(controller_->cliEnabled());
        controller_->applySettings({{"exposedPorts", QVariantList{}}, {"cliEnabled", false}});
        QVERIFY(controller_->exposedPorts().isEmpty());
        QVERIFY(!controller_->cliEnabled());
    }

    // Settings > Watching: the key that gives the keyboard back and the
    // webcam component, both about using other devices.
    void watchingPageHasViewerSettings() {
        QStringList warnings;
        QVERIFY(showPage("watching", {"Release keyboard", "Watched Cameras in Other Apps"}, &warnings));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QStringLiteral(" | "))));
        dialog_->setProperty("currentPage", "general");
    }

    // Settings > Sharing: what camera, screen and display sharing share, with
    // the download of Cisco's OpenH264 binary.
    void sharingPageHasSharedMediaSettings() {
        QStringList warnings;
        QVERIFY(showPage("sharing", {"Stop sharing shortcut", "Enable software fallback"}, &warnings));
        QVERIFY(showPage("sharing", {"Accept and Download"}, &warnings));  // the license prompt
        bool download = false;
        for (QObject* child : dialog_->findChildren<QObject*>()) {
            const QString text = child->property("text").toString();
            download = download || text == "Download from Cisco..." || text == "Download Again...";
        }
        QVERIFY(download);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join(QStringLiteral(" | "))));
        dialog_->setProperty("currentPage", "general");
    }

    // Search finds single settings: the index puts each on its page, results
    // follow their page, and opening one highlights it there.
    void searchFindsAndHighlightsSettings() {
        QTRY_VERIFY(!dialog_->property("settingsIndex").toList().isEmpty());
        QHash<QString, QStringList> pagesOf;
        for (const QVariant& v : dialog_->property("settingsIndex").toList())
            pagesOf[v.toMap().value("text").toString()] << v.toMap().value("page").toString();
        QCOMPARE(pagesOf.value("Stop sharing shortcut"), QStringList{"sharing"});
        QCOMPARE(pagesOf.value("Enable software fallback"), QStringList{"sharing"});
        QCOMPARE(pagesOf.value("Release keyboard"), QStringList{"watching"});
        QVERIFY(pagesOf.value("Maximum bitrate (Mbit/s)").contains("camera"));
        QVERIFY(pagesOf.value("Maximum bitrate (Mbit/s)").contains("screen"));
        QVERIFY(pagesOf.value("Maximum bitrate (Mbit/s)").contains("display"));
        QVERIFY(pagesOf.contains("Server address:"));

        QVERIFY(dialog_->setProperty("query", "bitrate"));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "followSearch"));
        QStringList results;
        for (const QVariant& v : dialog_->property("navEntries").toList())
            if (v.toMap().value("kind") == "setting")
                results << v.toMap().value("page").toMap().value("id").toString();
        QVERIFY2(results == (QStringList{"camera", "screen", "display", "watching"}), qPrintable(results.join(",")));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "openSetting",
                                          Q_ARG(QVariant, QVariant("camera")),
                                          Q_ARG(QVariant, QVariant("Maximum bitrate (Mbit/s)"))));
        QCOMPARE(dialog_->property("currentPage").toString(), QStringLiteral("camera"));
        QTRY_VERIFY(!dialog_->property("highlights").toList().isEmpty());
        bool focused = false;
        for (const QVariant& v : dialog_->property("highlights").toList()) focused = focused || v.toMap().value("focus").toBool();
        QVERIFY(focused);

        dialog_->setProperty("query", "");
        QMetaObject::invokeMethod(dialog_.get(), "followSearch");
        QTRY_VERIFY(dialog_->property("highlights").toList().isEmpty());
        dialog_->setProperty("currentPage", "general");
    }

    // With UCD_SETTINGS_SHOTS=<folder>, pictures of the search and the new
    // pages, for reviewing the layout.
    void picturesForReview() {
        const QString folder = qEnvironmentVariable("UCD_SETTINGS_SHOTS");
        if (folder.isEmpty()) QSKIP("set UCD_SETTINGS_SHOTS to a folder");
        auto* window = qobject_cast<QQuickWindow*>(dialog_.get());
        QVERIFY(window);
        QGuiApplication::setFont(QFont(QStringLiteral("Segoe UI"), 10));  // offscreen has no default
        window->resize(980, 680);
        window->show();
        QVERIFY(QTest::qWaitForWindowExposed(window));
        QTRY_VERIFY(!dialog_->property("settingsIndex").toList().isEmpty());
        const auto shot = [&](const QString& name) {
            QTest::qWait(400);
            window->grabWindow().save(folder + "/" + name + ".png");
        };
        for (const char* page : {"sharing", "watching", "camera", "screen", "forward"}) {
            dialog_->setProperty("currentPage", page);
            shot(QStringLiteral("page-") + page);
        }
        dialog_->setProperty("query", "bitrate");
        QMetaObject::invokeMethod(dialog_.get(), "followSearch");
        QMetaObject::invokeMethod(dialog_.get(), "openSetting", Q_ARG(QVariant, QVariant("screen")),
                                  Q_ARG(QVariant, QVariant("Maximum bitrate (Mbit/s)")));
        QTest::qWait(200);
        shot("search-bitrate");
        dialog_->setProperty("query", "shortcut");
        QMetaObject::invokeMethod(dialog_.get(), "followSearch");
        shot("search-shortcut");
        dialog_->setProperty("query", "");
        QMetaObject::invokeMethod(dialog_.get(), "followSearch");
        window->hide();
    }

    // A camera's viewer window, with the webcam button and its install prompt.
    void loadsCameraViewerWindow() {
        QQmlComponent component(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/ServiceWindow.qml"));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.createWithInitialProperties(
            {{"service", "camera"}, {"devId", QString(32, 'a')}, {"visible", false}}));
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(window->property("vcam").value<QObject*>() != nullptr);
        QVERIFY(!window->property("vcamOn").toBool());
    }

    void loadsExtendedDisplayQml() {
        const QString devId(32, 'a');
        QQmlComponent setup(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/DisplaySetup.qml"));
        QVERIFY2(setup.isReady(), qPrintable(setup.errorString()));
        std::unique_ptr<QObject> window(setup.createWithInitialProperties({{"devId", devId}}));
        QVERIFY2(window, qPrintable(setup.errorString()));
        QQmlComponent safety(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/DisplaySafety.qml"));
        QVERIFY2(safety.isReady(), qPrintable(safety.errorString()));
        std::unique_ptr<QObject> prompts(safety.create());
        QVERIFY2(prompts, qPrintable(safety.errorString()));
        QQmlComponent viewer(engine_.get(), QUrl::fromLocalFile(temp_.path() + "/DisplayView.qml"));
        QVERIFY2(viewer.isReady(), qPrintable(viewer.errorString()));
        std::unique_ptr<QObject> view(viewer.createWithInitialProperties({{"devId", devId}, {"screenIndex", 0}}));
        QVERIFY2(view, qPrintable(viewer.errorString()));
    }

    void displaySettingsSurviveApplyAndRestart() {
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "setDisplaySetting",
            Q_ARG(QVariant, QVariant("maxBitrate")), Q_ARG(QVariant, QVariant(60000000))));
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QCOMPARE(controller_->display()->property("settings").toMap().value("maxBitrate").toInt(), 60000000);
        QVERIFY(!dialog_->property("modified").toBool());
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.display()->property("settings").toMap().value("maxBitrate").toInt(), 60000000);
    }
#endif

    void appliesTheUploadLimit() {
        QObject* settingsDraft = draft();
        QVERIFY(settingsDraft);
        QCOMPARE(controller_->maxUploadMB(), 0);
        QVERIFY(settingsDraft->setProperty("maxUploadMB", 500));
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QCOMPARE(controller_->maxUploadMB(), 500);
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.maxUploadMB(), 500);
        controller_->applySettings({{"maxUploadMB", -3}});
        QCOMPARE(controller_->maxUploadMB(), 0);
    }

    // Download was folded into Read; grants saved before that keep their effect.
    // Saved as a trusted device (before special rules), they become its special rules.
    void migratesSavedDownloadPermissionToRead() {
        const QString key = QString(64, QLatin1Char('a'));
        {
            QSettings settings;
            settings.setValue("permissions/defaults", QStringList{"storage.download", "storage.observe"});
            settings.setValue(QStringLiteral("trust/%1/name").arg(key), "Old device");
            settings.setValue(QStringLiteral("trust/%1/permissions").arg(key), QStringList{"storage.download"});
            settings.sync();
        }
        ucd::AppController restarted(ucd::LaunchOptions{});
        QCOMPARE(restarted.defaultPermissions(), (QStringList{"storage.observe", "storage.read"}));
        const QVariantList special = restarted.specialDevices();
        QCOMPARE(special.size(), 1);
        QCOMPARE(special.first().toMap().value("permissions").toStringList(), QStringList{"storage.read"});
        // It left out a default, which then did not apply to it: still so.
        QVERIFY(special.first().toMap().value("exception").toBool());
        QVERIFY(!QSettings().childGroups().contains("trust"));  // moved, not copied
    }

    // Special rules add to the defaults; an exception applies alone, and
    // starts from what the device had.
    void specialRulesAddUpUnlessAnException() {
        controller_->applySettings({{"defaultPermissions", QStringList{"storage.observe"}}});
        const QString key(64, QLatin1Char('c'));
        controller_->addSpecialRules(key, "Laptop");
        auto entry = [&](const ucd::AppController& c) { return c.specialDevices().first().toMap(); };
        QVERIFY(entry(*controller_).value("permissions").toStringList().isEmpty());
        QVERIFY(!entry(*controller_).value("exception").toBool());
        controller_->setSpecialException(key, true);
        QCOMPARE(entry(*controller_).value("permissions").toStringList(), QStringList{"storage.observe"});
        QVERIFY(entry(*controller_).value("exception").toBool());
        controller_->setDevicePermission(key, "storage.observe", false);
        QSettings().sync();
        {
            ucd::AppController restarted(ucd::LaunchOptions{});
            QVERIFY(entry(restarted).value("exception").toBool());
            QVERIFY(entry(restarted).value("permissions").toStringList().isEmpty());
        }
        controller_->setSpecialException(key, false);
        QVERIFY(!entry(*controller_).value("exception").toBool());
        controller_->removeSpecialRules(key);
        controller_->applySettings({{"defaultPermissions", QStringList{}}});
    }

    // Special rules saved before they added up stay as they were: an
    // exception only where that keeps a default away from the device.
    void savedSpecialRulesKeepTheirEffect() {
        const QString narrow(64, QLatin1Char('d')), wide(64, QLatin1Char('e'));
        {
            QSettings settings;
            settings.setValue("permissions/defaults", QStringList{"storage.observe"});
            settings.setValue(QStringLiteral("special/%1/name").arg(narrow), "Narrow");
            settings.setValue(QStringLiteral("special/%1/permissions").arg(narrow), QStringList{"storage.read"});
            settings.setValue(QStringLiteral("special/%1/name").arg(wide), "Wide");
            settings.setValue(QStringLiteral("special/%1/permissions").arg(wide),
                              QStringList{"storage.observe", "storage.read"});
            settings.sync();
        }
        ucd::AppController restarted(ucd::LaunchOptions{});
        QHash<QString, bool> exception;
        for (const QVariant& d : restarted.specialDevices())
            exception.insert(d.toMap().value("key").toString(), d.toMap().value("exception").toBool());
        QCOMPARE(exception.value(narrow, false), true);
        QCOMPARE(exception.value(wide, true), false);
        QSettings().remove("special");
        QSettings().remove("permissions/defaults");
    }

    // Network rules belong to the topic they were set on.
    void networkRulesArePerTopic() {
        const QString a = "uconn://" + QString(32, QLatin1Char('a')) + "#" + QString(64, QLatin1Char('1'));
        const QString b = "uconn://" + QString(32, QLatin1Char('b')) + "#" + QString(64, QLatin1Char('2'));
        controller_->setTopicLink(a);
        controller_->applySettings({{"networkRules", QVariantList{QVariantMap{
            {"pattern", "m.m.m.x"}, {"label", "Home"}, {"perms", QStringList{"camera.view", "no.such"}}},
            QVariantMap{{"pattern", "not a pattern"}}}}});
        QCOMPARE(controller_->networkRules().size(), 1);  // the invalid one is dropped
        QCOMPARE(controller_->networkRules().first().toMap().value("perms").toStringList(), QStringList{"camera.view"});
        controller_->setTopicLink(b);
        QVERIFY(controller_->networkRules().isEmpty());
        controller_->setTopicLink(a);
        QCOMPARE(controller_->networkRules().size(), 1);
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        restarted.setTopicLink(a);
        QCOMPARE(restarted.networkRules().first().toMap().value("label").toString(), QStringLiteral("Home"));
    }

    void closeToTraySurvivesApplyAndRestart() {
        QVERIFY(controller_->closeToTray());
        QObject* settingsDraft = draft();
        QVERIFY(settingsDraft);
        QVERIFY(settingsDraft->setProperty("closeToTray", false));
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QVERIFY(!controller_->closeToTray());
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QVERIFY(!restarted.closeToTray());
        // No QApplication here, so no tray: the window would simply exit.
        QVERIFY(!restarted.tray()->property("available").toBool());
    }

    void launchAtLoginRegistersWithTheSystem() {
        const QString name = QCoreApplication::applicationName();
        const QString exe = QFileInfo(QCoreApplication::applicationFilePath()).fileName();
        QVERIFY(!controller_->launchAtLogin());
        QObject* settingsDraft = draft();
        QVERIFY(settingsDraft);
        QVERIFY(settingsDraft->setProperty("launchAtLogin", true));
        QTRY_VERIFY(dialog_->property("modified").toBool());
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        QVERIFY(controller_->launchAtLogin());
        QVERIFY(ucd::login::isEnabled(name));
        QVERIFY2(ucd::login::command(name).contains(exe), qPrintable(ucd::login::command(name)));
        QVERIFY(ucd::login::command(name).endsWith("--minimized"));  // hidden by default
#ifdef Q_OS_MACOS
        // launchd skips a LaunchAgent it cannot parse, silently.
        QCOMPARE(QProcess::execute("plutil", {"-lint", ucd::login::location(name)}), 0);
#elif defined(Q_OS_LINUX)
        if (!QStandardPaths::findExecutable("desktop-file-validate").isEmpty())
            QCOMPARE(QProcess::execute("desktop-file-validate", {ucd::login::location(name)}), 0);
#endif
        controller_->applySettings({{"startHidden", false}});
        QVERIFY(!ucd::login::command(name).contains("--minimized"));
        {
            ucd::AppController restarted(ucd::LaunchOptions{});
            QVERIFY(restarted.launchAtLogin());
            QVERIFY(!restarted.startHidden());
        }
#ifdef Q_OS_WIN
        // Turned off in Task Manager's Startup apps: off here too, until turned on again.
        const BYTE off[12] = {3};
        const std::wstring value = name.toStdWString();
        const wchar_t* approved = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
        QCOMPARE(RegSetKeyValueW(HKEY_CURRENT_USER, approved, value.c_str(), REG_BINARY, off, sizeof(off)), ERROR_SUCCESS);
        QVERIFY(!ucd::login::isEnabled(name));
        {
            ucd::AppController restarted(ucd::LaunchOptions{});
            QVERIFY(!restarted.launchAtLogin());
            restarted.applySettings({{"launchAtLogin", true}});
            QVERIFY(ucd::login::isEnabled(name));
        }
#endif
        controller_->applySettings({{"launchAtLogin", false}});
        QVERIFY(!controller_->launchAtLogin());
        QVERIFY(!ucd::login::isEnabled(name));
        QVERIFY(ucd::login::command(name).isEmpty());
    }

    // What `uconnect connect <device>` picks: src/app/ControlServer.hpp.
    void theCommandLinePicksADeviceByKeyOrByATrustedName() {
        const auto peer = [](const QString& id, const QString& name, const QString& key, bool special) {
            ucd::PeerRecord r;
            r.devId       = id;
            r.name        = name;
            r.hasHello    = true;
            r.identityKey = key;
            r.fingerprint = key.left(16).toUpper().replace(QRegularExpression("(.{4})(?!$)"), "\\1 ");
            r.special     = special;
            return r;
        };
        const QString idLaptop = QString(32, 'a'), idPhone = QString(32, 'b'), idGuest = QString(32, 'c');
        const QString keyLaptop = "1122334455667788" + QString(48, '0');
        const QString keyPhone  = "99aabbccddeeff00" + QString(48, '0');
        const QString keyGuest  = "deadbeefcafe0123" + QString(48, '0');
        QVector<ucd::PeerRecord> peers{
            peer(idLaptop, "My Laptop", keyLaptop, true),
            peer(idPhone, "Phone", keyPhone, true),
            peer(idGuest, "Guest", keyGuest, false),
        };
        const auto pick = [&](const QString& selector) {
            QString code;
            const ucd::PeerRecord* r = ucd::ControlServer::resolve(peers, selector, &code);
            return r ? r->devId : code;
        };
        // A trusted device: its name, its name as a host, with or without ".uc".
        QCOMPARE(pick("My Laptop"), idLaptop);
        QCOMPARE(pick("my-laptop"), idLaptop);
        QCOMPARE(pick("my-laptop.uc"), idLaptop);
        QCOMPARE(pick("Phone.UC"), idPhone);
        // Any device: its id, or the start of its key, fingerprint or id.
        QCOMPARE(pick(idGuest), idGuest);
        QCOMPARE(pick("deadbeef"), idGuest);
        QCOMPARE(pick("DEAD BEEF CAFE"), idGuest);
        QCOMPARE(pick("11223344"), idLaptop);
        QCOMPARE(pick(QString(8, 'b')), idPhone);
        // A name alone picks nobody without special rules.
        QCOMPARE(pick("Guest"), QString("not_trusted"));
        QCOMPARE(pick("guest.uc"), QString("not_trusted"));
        QCOMPARE(pick("Nobody"), QString("no_such_device"));
        QCOMPARE(pick(""), QString("no_such_device"));
        QCOMPARE(pick("0000aaaa1111"), QString("no_such_device"));
        // Too short to be a key: read as a name, and no device has it.
        QCOMPARE(pick("deadbee"), QString("no_such_device"));

        // A device that names itself after someone's fingerprint is not
        // picked by it: eight hex digits are never compared with names.
        peers.append(peer(QString(32, 'd'), "11223344", "5555555555555555" + QString(48, '0'), false));
        QCOMPARE(pick("11223344"), idLaptop);
        // Nor does one that copies a trusted device's name get in its way,
        // but two trusted devices with one name are ambiguous.
        peers.append(peer(QString(32, 'e'), "Phone", "6666666666666666" + QString(48, '0'), false));
        QCOMPARE(pick("Phone"), idPhone);
        peers.append(peer(QString(32, 'f'), "phone", "7777777777777777" + QString(48, '0'), true));
        QCOMPARE(pick("Phone"), idPhone);  // the exact name wins
        QCOMPARE(pick("phone.uc"), QString(32, 'f'));
        QCOMPARE(pick("PHONE"), QString("ambiguous"));
        // So is a key prefix two devices share.
        peers.append(peer(QString(32, '1'), "Twin", "deadbeefcafe9999" + QString(48, '0'), false));
        QCOMPARE(pick("deadbeef"), QString("ambiguous"));
        QCOMPARE(pick("deadbeefcafe0"), idGuest);
    }

    void minimizedOpensTheWindowWithoutATray() {
        ucd::LaunchOptions options;
        options.minimized = true;
        ucd::AppController hidden(options);
        QVERIFY(!hidden.startsHidden());  // no QApplication here, so no tray to open it from
    }

    void emptyFolderListRemovesSavedFolders() {
        const QString folder = QDir(temp_.path()).filePath("Shader folder");
        QVERIFY(addFolder(folder));
        QVERIFY(QMetaObject::invokeMethod(dialog_.get(), "apply"));
        controller_->applySettings({{"deviceName", "Renamed device"}});
        QCOMPARE(controller_->sharedFolders(), QStringList{folder});
        controller_->applySettings({{"sharedFolders", QStringList{}}});
        QVERIFY(controller_->sharedFolders().isEmpty());
        QSettings().sync();
        ucd::AppController restarted(ucd::LaunchOptions{});
        QVERIFY(restarted.sharedFolders().isEmpty());
    }
};

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    SettingsTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "SettingsTest.moc"

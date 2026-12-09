#include "AppController.hpp"
#include "ScreenController.hpp"
#include "DisplayController.hpp"
#include "LoginItem.hpp"
#include "TrayIcon.hpp"

#include <algorithm>

#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QProcess>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QSettings>
#include <QStringDecoder>
#include <QUuid>
#include <QStandardPaths>
#include <QSysInfo>
#include <QtDebug>

#ifdef UCD_HAS_DEBUG_UI
#include <QOpenGLContext>

#include "debug/DebugWindow.hpp"
#else
namespace ucd {
class DebugWindow {};
}  // namespace ucd
#endif

namespace ucd {
namespace {

constexpr size_t kMaxLogLines = 1000;

namespace Key {
constexpr auto Server         = "server";
constexpr auto TopicLink      = "topicLink";
constexpr auto DeviceName     = "deviceName";
constexpr auto Services       = "services";
constexpr auto AutoConnect    = "autoConnect";
constexpr auto RememberTopic  = "rememberTopic";
constexpr auto Verbose        = "verboseLogging";
constexpr auto ColorScheme    = "colorScheme";
constexpr auto RelayMode      = "relayMode";
constexpr auto DebugOnStartup = "debugOnStartup";
constexpr auto CloseToTray    = "closeToTray";
constexpr auto StartHidden    = "startHidden";
constexpr auto SharedFolders  = "storage/sharedFolders";
constexpr auto ReadOnly       = "storage/readOnlyFolders";
constexpr auto DownloadFolder = "storage/downloadFolder";
constexpr auto MaxUploadMB    = "storage/maxUploadMB";
constexpr auto ExposedPorts   = "forward/exposedPorts";
constexpr auto CliEnabled     = "forward/commandLine";
constexpr auto DefaultPerms   = "permissions/defaults";
constexpr auto Special        = "special";  // a group per public key with special rules
constexpr auto SyncNotify     = "syncNotifications";
constexpr auto LegacyTrust    = "trust";    // before special rules: trusted devices
}  // namespace Key

constexpr int kMaxBatchFiles = 10000;
constexpr int kMaxActivity   = 1000;
constexpr int kMaxSyncEvents = 200;
constexpr qint64 kBehindAfterMs = 15 * 60 * 1000;  // a device that makes no progress this long is "behind"

// Kept beside the identity, one JSON object per line, oldest first.
QString activityFile() {
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/storage-activity.jsonl");
}

// Where drag-out batches are fetched to before they are dragged out, and
// files opened from another device before they are opened.
QString dragStagingRoot() {
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation) + QStringLiteral("/uconnect-drag");
}
QString openStagingRoot() {
    return QStandardPaths::writableLocation(QStandardPaths::TempLocation) + QStringLiteral("/uconnect-open");
}
QString newStagingFolder(const QString& root, quint32 id) {
    return QStringLiteral("%1/%2-%3").arg(root).arg(QDateTime::currentMSecsSinceEpoch()).arg(id);
}

// Drop targets may still be copying from a staging folder after the drag
// ends, and opened files may still be open, so they are cleared on a later
// start instead.
void removeOldStaging(const QString& root) {
    const QDateTime cutoff = QDateTime::currentDateTime().addDays(-1);
    const QFileInfoList stale = QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo& dir : stale)
        if (dir.lastModified() < cutoff) QDir(dir.absoluteFilePath()).removeRecursively();
}

QString uniqueLocalPath(const QString& folder, const QString& name) {
    const QDir dir(folder);
    QString candidate = dir.filePath(name);
    for (int n = 1; QFileInfo::exists(candidate); ++n) candidate = dir.filePath(QStringLiteral("%1 (%2)").arg(name).arg(n));
    return candidate;
}

QString joinRemote(const QString& folder, const QString& name) {
    return folder.endsWith(QLatin1Char('/')) ? folder + name : folder + QLatin1Char('/') + name;
}

QStringList knownOnly(const QStringList& permissions) {
    QStringList out;
    for (QString p : permissions) {
        // "storage.download" was folded into "storage.read"; saved grants keep working.
        if (p == QLatin1String("storage.download")) p = perm::StorageRead;
        if (isKnownPermission(p) && !out.contains(p)) out << p;
    }
    out.sort();
    return out;
}

}  // namespace

AppController::AppController(const LaunchOptions& options, QObject* parent) : QObject(parent) {
    // Every window's icon (title bars, the taskbar, Alt-Tab), in each size drawn.
    // Not on macOS: there it would replace the bundle's icon in the Dock, which
    // is drawn on Apple's grid to match the icons around it.
#ifndef Q_OS_MACOS
    QIcon icon;
    for (int size : {16, 24, 32, 48, 64, 128, 256}) icon.addFile(QStringLiteral(":/icons/uconnect-%1.png").arg(size), QSize(size, size));
    QGuiApplication::setWindowIcon(icon);
#endif
    QSettings settings;
    firstRun_       = !settings.contains(Key::Server) && options.server.isEmpty();
    serverAddress_  = settings.value(Key::Server).toString();
    deviceName_     = settings.value(Key::DeviceName, QSysInfo::machineHostName()).toString();
    services_       = servicesFromNames(settings.value(Key::Services).toStringList());
    for (const QVariant& v : settings.value(Key::ExposedPorts).toList())
        if (const int port = v.toInt(); port >= 1 && port <= 65535 && !exposedPorts_.contains(port)) exposedPorts_ << port;
    cliEnabled_     = settings.value(Key::CliEnabled, false).toBool();
    autoConnect_    = settings.value(Key::AutoConnect, false).toBool();
    rememberTopic_  = settings.value(Key::RememberTopic, true).toBool();
    verbose_        = settings.value(Key::Verbose, false).toBool() || options.verbose;
    colorScheme_    = settings.value(Key::ColorScheme, QStringLiteral("dark")).toString();
    forceRelay_     = options.forceRelay;
    relayMode_      = std::clamp(settings.value(Key::RelayMode, 0).toInt(), 0, 2);
    // --force-relay overrides the stored mode to "always" for this run.
    if (forceRelay_) relayMode_ = 1;
    debugOnStartup_ = settings.value(Key::DebugOnStartup, false).toBool();
    closeToTray_    = settings.value(Key::CloseToTray, true).toBool();
    syncNotifications_ = settings.value(Key::SyncNotify, true).toBool();
    startHidden_    = settings.value(Key::StartHidden, true).toBool();
    profile_        = options.profile;
    // Registered with the system, not in settings; registering again keeps
    // the command current when the app has moved or been updated.
    launchAtLogin_  = login::isEnabled(QCoreApplication::applicationName());
    if (launchAtLogin_) registerLogin(true);
    sharedFolders_  = settings.value(Key::SharedFolders).toStringList();
    readOnlyFolders_ = settings.value(Key::ReadOnly).toStringList();
    downloadFolder_ = settings.value(Key::DownloadFolder,
                                     QStandardPaths::writableLocation(QStandardPaths::DownloadLocation))
                          .toString();
    maxUploadMB_    = std::max(0, settings.value(Key::MaxUploadMB, 0).toInt());
    // The link carries the topic's secret key, so remembering it stores a
    // credential in plain settings. Opt-out exists in Settings > Security; move
    // it to the OS keychain before shipping.
    if (rememberTopic_) topicLink_ = settings.value(Key::TopicLink).toString();

    if (!options.server.isEmpty()) serverAddress_ = options.server;
    if (!options.topicLink.isEmpty()) topicLink_ = options.topicLink;
    if (!options.deviceName.isEmpty()) deviceName_ = options.deviceName;

    // Per settings profile, like everything else (see --profile).
    QString identityWarning;
    identity_ = Identity::loadOrCreate(
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/identity.json"),
        &identityWarning);
    myFingerprint_ = fingerprint(identity_->publicKey());
    loadSpecialRules();
    loadNetworkRules();
    loadActivity();
    loadSync();
    migrateSyncPermissions();

    session_ = new Session;
    session_->moveToThread(&worker_);
    screen_ = new ScreenController(session_, this);
    camera_ = new ScreenController(session_, this, true);
    openH264_ = new OpenH264Installer(this);
    display_ = new DisplayController(session_, this);
    tray_ = new TrayIcon(this, screen_, camera_, display_);
    // Only where the window can be opened again, and never before setup.
    startsHidden_ = options.minimized && tray_->available() && !firstRun_;
    connect(camera_, &ScreenController::notify, this, &AppController::notify);
    connect(display_, &DisplayController::notify, this, &AppController::notify);
    connect(display_, &DisplayController::rememberPermission, this, [this](const QString& key, const QString& permission) {
        setDevicePermission(key, permission, true);
    });
    auto stopMedia = [this] { screen_->stopHosting(); camera_->stopHosting(); display_->stopAll(); };
    mediaStop_ = std::make_unique<screen::StopShortcut>(stopMedia);
    auto updateMediaShortcut = [this] {
        const bool active = !screen_->hosting().isEmpty() || !camera_->hosting().isEmpty() || !display_->hosting().isEmpty();
        const auto sequence = active ? screen_->settings().value("stopShortcut").toString() : QString();
        if (sequence != mediaShortcutSequence_ || active != mediaShortcutActive_) {
            mediaShortcutSequence_ = sequence; mediaShortcutActive_ = active;
            if (active) mediaShortcutError_ = mediaStop_->enable(sequence);
            else { mediaStop_->disable(); mediaShortcutError_.clear(); }
        }
        screen_->setShortcutError(mediaShortcutError_); camera_->setShortcutError(mediaShortcutError_);
    };
    connect(screen_, &ScreenController::hostingChanged, this, updateMediaShortcut);
    connect(camera_, &ScreenController::hostingChanged, this, updateMediaShortcut);
    connect(display_, &DisplayController::hostingChanged, this, updateMediaShortcut);
    connect(screen_, &ScreenController::settingsChanged, this, updateMediaShortcut);
    connect(screen_, &ScreenController::rememberPermission, this, [this](const QString& key, const QString& permission) {
        setDevicePermission(key, permission, true);
    });
    connect(screen_, &ScreenController::notify, this, &AppController::notify);
    connect(&worker_, &QThread::finished, session_, &QObject::deleteLater);

    connect(session_, &Session::statusChanged, this, [this](Session::Status s, const QString& detail) {
        status_       = s;
        statusDetail_ = detail;
        emit statusChanged();
    });
    connect(session_, &Session::snapshotChanged, this, [this](const NodeSnapshot& s) {
        snapshot_ = s;
        emit snapshotChanged();
    });
    connect(session_, &Session::peersChanged, this, [this](const QVector<PeerRecord>& p) {
        for (const PeerRecord& peer : p)
            if (!peer.identityKey.isEmpty()) identityOf_.insert(peer.devId, peer.identityKey);
        peers_.setPeers(p);
    });
    connect(session_, &Session::networkRulesReceived, this,
            [this](const QString& devId, const QJsonArray& rules, const QString& error) {
        QString name = devId.left(8);
        for (const PeerRecord& peer : peers_.peers())
            if (peer.devId == devId && !peer.name.isEmpty()) name = peer.name;
        emit networkRulesOffered(devId, name, networkRulesToJson(networkRulesFromJson(rules)).toVariantList(), error);
    });
    // This device's addresses, for the rules' "m" parts; they change with the
    // network, so look again now and then.
    refreshLocalAddresses();
    addressTimer_.setInterval(15000);
    connect(&addressTimer_, &QTimer::timeout, this, &AppController::refreshLocalAddresses);
    addressTimer_.start();
    connect(session_, &Session::logMessage, this, &AppController::appendLog);
    SyncService* sync = session_->sync();
    connect(sync, &SyncService::offersChanged, this, [this](const QString& key, const QVariantList& offers) {
        // Shown only from a device granted Receive sync here.
        if (offers.isEmpty() || !mayReceiveSyncFrom(key)) syncOffers_.remove(key);
        else syncOffers_.insert(key, offers);
        emit syncChanged();
    });
    connect(sync, &SyncService::folderChanged, this, [this](const QString& id, const QVariantMap& status) {
        syncStatus_.insert(id, status);
        checkSyncBehind(id, status);
        emit syncChanged();
    });
    connect(sync, &SyncService::event, this, &AppController::addSyncEvent);
    connect(&peers_, &PeerListModel::changed, this, &AppController::syncChanged);  // who is online
    connect(this, &AppController::specialRulesChanged, this, &AppController::syncChanged);
    connect(session_, &Session::forwardListenerClosed, this, &AppController::forwardListenerClosed);
    connect(session_, &Session::forwardStreamsChanged, this, [this](const QVariantList& streams) {
        forwardStreams_.clear();
        for (const QVariant& v : streams) {
            QVariantMap m = v.toMap();
            const QString devId = m.value("peer").toString();
            QString name = shortId(devId);
            for (const PeerRecord& p : peers_.peers())
                if (p.devId == devId && !p.name.isEmpty()) name = p.name;
            m.insert("device", name);
            forwardStreams_ << m;
        }
        emit forwardStreamsChanged();
    });
    // Who reached which of this computer's ports, and who was turned away:
    // in the log, and kept beside the storage activity.
    connect(session_, &Session::forwardActivity, this,
            [this](const QString& devId, const QString& device, const QString& key, const QString& action, int port,
                   const QString& detail) {
                const QString who = device.left(64);
                if (action == QLatin1String("opened")) appendLog(tr("%1 connected to port %2").arg(who).arg(port));
                else if (action == QLatin1String("closed")) appendLog(tr("%1 disconnected from port %2 (%3)").arg(who).arg(port).arg(detail));
                else appendLog(tr("%1 was refused a connection to port %2: %3").arg(who).arg(port).arg(detail));
                const QString path = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                                   + QStringLiteral("/forward-activity.jsonl");
                QDir().mkpath(QFileInfo(path).absolutePath());
                // Kept from growing without end: past 1 MB the file becomes
                // the one older file, replacing the last.
                if (QFileInfo(path).size() > 1024 * 1024) {
                    QFile::remove(path + QStringLiteral(".old"));
                    QFile::rename(path, path + QStringLiteral(".old"));
                }
                QFile file(path);
                if (file.open(QIODevice::Append | QIODevice::Text))
                    file.write(QJsonDocument(QJsonObject{
                        {"time", QDateTime::currentDateTime().toString(Qt::ISODate)},
                        {"devId", devId},
                        {"device", who},
                        {"fingerprint", key.isEmpty() ? QString() : fingerprintOfHex(key)},
                        {"action", action},
                        {"port", port},
                        {"detail", detail},
                    }).toJson(QJsonDocument::Compact) + '\n');
            });
    connect(session_, &Session::storageActivity, this,
            [this](const QString& devId, const QString& device, const QString& key, const QString& action,
                   const QString& path, const QString& detail) {
                addActivity({
                    {"time", QDateTime::currentDateTime().toString(Qt::ISODate)},
                    {"devId", devId},
                    {"device", device.left(64)},
                    {"fingerprint", key.isEmpty() ? QString() : fingerprintOfHex(key)},
                    {"action", action},
                    {"path", path},
                    {"detail", detail},
                });
            });
    connect(session_, &Session::serverReport, this, [this](const QString& text) {
        serverReport_ = text;
    });

    StorageService* storage = session_->storage();
    connect(storage, &StorageService::listFinished, this,
            [this](quint32 id, const QString& path, const QVariantList& entries, const QString& error, bool readOnly) {
                if (batchLists_.contains(id)) onBatchList(id, entries, error);
                else emit storageListed(id, path, entries, error, readOnly);
            });
    connect(storage, &StorageService::downloadProgress, this, [this](quint32 id, qint64 received, qint64 total) {
        transfers_.progress(id, received, total);
    });
    connect(storage, &StorageService::downloadFinished, this,
            [this](quint32 id, const QString& localPath, const QString& error) {
                const bool canceled = canceled_.remove(id);
                transfers_.finish(id, localPath, error, canceled);
                if (batchOfDownload_.contains(id)) return onBatchDownload(id, localPath, error, canceled);
                if (error.isEmpty())
                    emit notify(tr("Downloaded %1").arg(QFileInfo(localPath).fileName()));
                else if (!canceled)
                    emit notify(tr("Download of %1 failed: %2").arg(transfers_.fileName(id), error));
            });
    connect(storage, &StorageService::uploadProgress, this, [this](quint32 id, qint64 sent, qint64 total) {
        transfers_.progress(id, sent, total);
    });
    connect(storage, &StorageService::operationFinished, this,
            [this](quint32 id, const QString& path, const QString& error) {
                const QString devId = operationDevices_.take(id);
                if (batchFolders_.contains(id)) return onBatchFolder(id, path, error);
                if (!error.isEmpty()) emit notify(error);
                emit storageOperationFinished(id, devId, path, error);
            });
    connect(storage, &StorageService::folderChanged, this, &AppController::storageFolderChanged);
    connect(storage, &StorageService::operationProgress, this, [this](quint32 id, qint64 done, qint64 total) {
        emit storageOperationProgress(id, operationDevices_.value(id), done, total);
    });
    connect(storage, &StorageService::uploadFinished, this,
            [this](quint32 id, const QString& remotePath, const QString& error) {
                const bool canceled = canceled_.remove(id);
                const QString devId = transfers_.devId(id);
                transfers_.finish(id, remotePath, error, canceled);
                if (batchOfUpload_.contains(id)) {
                    if (error.isEmpty()) emit storageUploaded(devId, remotePath);
                    return onBatchUpload(id, error, canceled);
                }
                if (error.isEmpty()) {
                    emit notify(tr("Uploaded %1").arg(transfers_.fileName(id)));
                    emit storageUploaded(devId, remotePath);
                } else if (!canceled) {
                    emit notify(tr("Upload of %1 failed: %2").arg(transfers_.fileName(id), error));
                }
            });

    removeOldStaging(dragStagingRoot());
    removeOldStaging(openStagingRoot());

    worker_.setObjectName(QStringLiteral("uconnect-session"));
    worker_.start();
    pushHello();
    pushSharedFolders();
    pushUploadLimit();
    pushExposedPorts();
    onSession([s = session_, id = *identity_] { s->setIdentity(id); });
    onSession([s = session_, key = keyToHex(identity_->publicKey()),
               dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/sync")] {
        s->configureSync(key, dir);
    });
    pushSync();
    pushAccessPolicy();
    if (!identityWarning.isEmpty()) appendLog(identityWarning);

    if (options.showDebug || debugOnStartup_) showDebugWindow();
    if (options.autoConnect || (autoConnect_ && !firstRun_ && topicLinkValid())) connectToTopic();
}

AppController::~AppController() {
    mediaStop_.reset();
    delete tray_; tray_ = nullptr;
    delete screen_; screen_ = nullptr; delete camera_; camera_ = nullptr; delete display_; display_ = nullptr;
    QMetaObject::invokeMethod(session_, [s = session_] { s->stop(); }, Qt::BlockingQueuedConnection);
    worker_.quit();
    worker_.wait();
}

template <class F>
void AppController::onSession(F&& f) {
    QMetaObject::invokeMethod(session_, std::forward<F>(f), Qt::QueuedConnection);
}

// --- settings ----------------------------------------------------------------

void AppController::setServerAddress(const QString& value) {
    const QString trimmed = value.trimmed();
    if (trimmed == serverAddress_) return;
    serverAddress_ = trimmed;
    QSettings().setValue(Key::Server, trimmed);
    emit settingsChanged();
}

void AppController::setDeviceName(const QString& value) {
    const QString trimmed = value.trimmed();
    if (trimmed == deviceName_ || trimmed.isEmpty()) return;
    deviceName_ = trimmed;
    QSettings().setValue(Key::DeviceName, trimmed);
    emit settingsChanged();
    pushHello();
}

void AppController::setServices(uint32_t services) {
    if (services == services_) return;
    services_ = services;
    QSettings().setValue(Key::Services, serviceNames(services_));
    emit settingsChanged();
    pushHello();
}

bool AppController::isValidServer(const QString& address) const {
    const QString s     = address.trimmed();
    const int     colon = static_cast<int>(s.lastIndexOf(QLatin1Char(':')));
    if (colon <= 0) return false;
    bool      ok   = false;
    const int port = s.mid(colon + 1).toInt(&ok);
    if (!ok || port < 1 || port > 65535) return false;
    static const QRegularExpression whitespace(QStringLiteral("\\s"));
    return !s.left(colon).contains(whitespace);
}

void AppController::completeFirstRun(const QString& server, const QString& name) {
    if (!isValidServer(server)) return;
    setServerAddress(server);
    setDeviceName(name);
    // Recorded even if unchanged, so the next start does not ask again.
    QSettings().setValue(Key::Server, serverAddress_);
    firstRun_ = false;
    emit firstRunChanged();
}

void AppController::applySettings(const QVariantMap& values) {
    if (values.contains("screen")) {
        screen_->configure(values.value("screen").toMap());
        display_->refreshCodec();
        camera_->reloadSharedCodec();  // the camera shares the screen's OpenH264 library
    }
    if (values.contains("camera")) camera_->configure(values.value("camera").toMap());
    if (values.contains("display")) display_->configure(values.value("display").toMap());
    QSettings settings;
    if (values.contains(Key::Server) && isValidServer(values.value(Key::Server).toString()))
        setServerAddress(values.value(Key::Server).toString());
    if (values.contains(Key::DeviceName)) setDeviceName(values.value(Key::DeviceName).toString());
    if (values.contains(Key::Services))
        setServices(servicesFromNames(values.value(Key::Services).toStringList()));

    // The dialog uses public field names; Key::* names are the disk schema.
    if (values.contains(QStringLiteral("sharedFolders"))) {
        QStringList folders;
        for (const QString& f : values.value(QStringLiteral("sharedFolders")).toStringList())
            if (!f.trimmed().isEmpty() && !folders.contains(f)) folders << f;
        if (folders != sharedFolders_) {
            sharedFolders_ = folders;
            settings.setValue(Key::SharedFolders, folders);
            emit settingsChanged();
            pushSharedFolders();
        }
    }
    if (values.contains(QStringLiteral("readOnlyFolders")) || values.contains(QStringLiteral("sharedFolders"))) {
        // Only folders still shared; a removed one forgets the setting.
        const QStringList asked = values.contains(QStringLiteral("readOnlyFolders"))
                                      ? values.value(QStringLiteral("readOnlyFolders")).toStringList()
                                      : readOnlyFolders_;
        QStringList readOnly;
        for (const QString& f : asked)
            if (sharedFolders_.contains(f) && !readOnly.contains(f)) readOnly << f;
        if (readOnly != readOnlyFolders_) {
            readOnlyFolders_ = readOnly;
            settings.setValue(Key::ReadOnly, readOnly);
            emit settingsChanged();
            pushSharedFolders();
        }
    }
    if (values.contains(QStringLiteral("downloadFolder"))) {
        const QString folder = values.value(QStringLiteral("downloadFolder")).toString().trimmed();
        if (!folder.isEmpty() && folder != downloadFolder_) {
            downloadFolder_ = folder;
            settings.setValue(Key::DownloadFolder, folder);
            emit settingsChanged();
        }
    }

    if (values.contains(QStringLiteral("exposedPorts"))) {
        QList<int> ports;
        for (const QVariant& v : values.value(QStringLiteral("exposedPorts")).toList())
            if (const int port = v.toInt(); port >= 1 && port <= 65535 && !ports.contains(port)) ports << port;
        std::sort(ports.begin(), ports.end());
        if (ports != exposedPorts_) {
            exposedPorts_ = ports;
            settings.setValue(Key::ExposedPorts, exposedPorts());
            emit settingsChanged();
            pushExposedPorts();
        }
    }
    if (values.contains(QStringLiteral("cliEnabled"))) {
        const bool on = values.value(QStringLiteral("cliEnabled")).toBool();
        if (on != cliEnabled_) {
            cliEnabled_ = on;
            settings.setValue(Key::CliEnabled, on);
            emit settingsChanged();
        }
    }
    if (values.contains(QStringLiteral("maxUploadMB"))) {
        const int mb = std::max(0, values.value(QStringLiteral("maxUploadMB")).toInt());
        if (mb != maxUploadMB_) {
            maxUploadMB_ = mb;
            settings.setValue(Key::MaxUploadMB, mb);
            emit settingsChanged();
            pushUploadLimit();
        }
    }

    bool rulesTouched = false;
    if (values.contains(QStringLiteral("defaultPermissions"))) {
        const QStringList perms = knownOnly(values.value(QStringLiteral("defaultPermissions")).toStringList());
        if (perms != defaultPermissions_) {
            defaultPermissions_ = perms;
            settings.setValue(Key::DefaultPerms, perms);
            rulesTouched = true;
        }
    }
    if (values.contains(QStringLiteral("networkRules"))) {
        const auto rules =
            networkRulesFromJson(QJsonArray::fromVariantList(values.value(QStringLiteral("networkRules")).toList()));
        if (rules != networkRules_) {
            networkRules_ = rules;
            saveNetworkRules();
            emit networkRulesChanged();
            rulesTouched = true;  // pushes the policy below
        }
    }
    for (const QString& key : values.value(QStringLiteral("removeSpecial")).toStringList()) {
        if (special_.remove(key) > 0) {
            settings.remove(QStringLiteral("%1/%2").arg(Key::Special, key));
            rulesTouched = true;
        }
    }
    if (rulesTouched) {
        emit specialRulesChanged();
        pushAccessPolicy();
    }

    auto applyBool = [&](const char* key, bool& field) {
        if (!values.contains(key)) return;
        const bool v = values.value(key).toBool();
        if (v == field) return;
        field = v;
        settings.setValue(key, v);
        emit settingsChanged();
    };
    applyBool(Key::AutoConnect, autoConnect_);
    applyBool(Key::Verbose, verbose_);
    if (values.contains(Key::ColorScheme)) {
        const QString v = values.value(Key::ColorScheme).toString();
        if (!v.isEmpty() && v != colorScheme_) {
            colorScheme_ = v;
            settings.setValue(Key::ColorScheme, v);
            emit settingsChanged();
        }
    }
    if (values.contains(Key::RelayMode)) {
        const int v = std::clamp(values.value(Key::RelayMode).toInt(), 0, 2);
        if (v != relayMode_) {
            relayMode_ = v;
            settings.setValue(Key::RelayMode, v);
            emit settingsChanged();
            // The node is built with this policy; reconnect so it applies now.
            if (active()) connectToTopic();
        }
    }
    applyBool(Key::DebugOnStartup, debugOnStartup_);
    applyBool(Key::CloseToTray, closeToTray_);
    applyBool(Key::SyncNotify, syncNotifications_);

    const bool hiddenBefore = startHidden_;
    applyBool(Key::StartHidden, startHidden_);
    const bool login = values.value(QStringLiteral("launchAtLogin"), launchAtLogin_).toBool();
    if (login != launchAtLogin_ || (login && startHidden_ != hiddenBefore)) {
        if (!registerLogin(login)) {
            emit notify(login ? tr("Could not set uConnect to start when you sign in.")
                              : tr("Could not stop uConnect from starting when you sign in."));
        } else if (login != launchAtLogin_) {
            launchAtLogin_ = login;
            emit settingsChanged();
        }
    }

    const bool rememberBefore = rememberTopic_;
    applyBool(Key::RememberTopic, rememberTopic_);
    if (rememberTopic_ != rememberBefore) {
        if (rememberTopic_) settings.setValue(Key::TopicLink, topicLink_);
        else settings.remove(Key::TopicLink);
    }
}

QObject* AppController::screen() const { return screen_; }
QObject* AppController::camera() const { return camera_; }
QObject* AppController::display() const { return display_; }
QObject* AppController::tray() const { return tray_; }

bool AppController::registerLogin(bool enabled) {
    QStringList arguments;
    if (startHidden_) arguments << QStringLiteral("--minimized");
    if (!profile_.isEmpty()) arguments << QStringLiteral("--profile") << profile_;
    return login::setEnabled(QCoreApplication::applicationName(), enabled, arguments);
}

// --- topic ---------------------------------------------------------------------

void AppController::setTopicLink(const QString& value) {
    const QString trimmed = value.trimmed();
    if (trimmed == topicLink_) return;
    topicLink_ = trimmed;
    if (rememberTopic_) QSettings().setValue(Key::TopicLink, trimmed);
    emit topicLinkChanged();
    loadNetworkRules();
}

bool AppController::topicLinkValid() const {
    const auto creds = uconnect::TopicCreds::parse(topicLink_.toStdString());
    return creds && creds->is_keyed();
}

void AppController::generateTopicLink() {
    setTopicLink(QString::fromStdString(uconnect::TopicCreds::generate_keyed().to_uri()));
    emit notify(tr("New protected topic created. Share its link only with your own devices."));
}

void AppController::pasteTopicLink() {
    setTopicLink(QGuiApplication::clipboard()->text());
}

void AppController::copyTopicLink() {
    copyText(topicLink_);
    emit notify(tr("Invite link copied. It contains the topic key."));
}

void AppController::copyTopicId() {
    copyText(snapshot_.topicId);
    emit notify(tr("Topic ID copied."));
}

void AppController::copyText(const QString& text) const {
    QGuiApplication::clipboard()->setText(text);
}

// --- session -------------------------------------------------------------------

QString AppController::status() const {
    switch (status_) {
    case Session::Status::Offline: return QStringLiteral("offline");
    case Session::Status::Connecting: return QStringLiteral("connecting");
    case Session::Status::Online: return QStringLiteral("online");
    case Session::Status::Reconnecting: return QStringLiteral("reconnecting");
    case Session::Status::Error: return QStringLiteral("error");
    }
    return QStringLiteral("offline");
}

bool AppController::active() const {
    return status_ == Session::Status::Connecting || status_ == Session::Status::Online ||
           status_ == Session::Status::Reconnecting;
}

bool AppController::debugAvailable() const {
#ifdef UCD_HAS_DEBUG_UI
    return true;
#else
    return false;
#endif
}

void AppController::connectToTopic() {
    Session::Options o{serverAddress_, topicLink_, verbose_, forceRelay_, relayMode_};
    // Show progress immediately; the worker may be busy for a moment.
    status_       = Session::Status::Connecting;
    statusDetail_ = tr("Starting...");
    emit statusChanged();
    onSession([s = session_, o] { s->start(o); });
}

void AppController::disconnectFromTopic() {
    onSession([s = session_] { s->stop(); });
}

void AppController::connectPeer(const QString& devId) {
    onSession([s = session_, devId] { s->connectPeer(devId); });
}

void AppController::disconnectPeer(const QString& devId) {
    onSession([s = session_, devId] { s->disconnectPeer(devId); });
}

void AppController::refreshPeers() {
    onSession([s = session_] { s->refreshNow(); });
}

void AppController::showDebugWindow() {
#ifdef UCD_HAS_DEBUG_UI
    // QOpenGLWindow crashes inside Qt when no GL context can be made (headless
    // platforms, some VMs and remote sessions), so check before opening it.
    if (QOpenGLContext probe; !probe.create()) {
        emit notify(tr("The debug window needs OpenGL, which is not available here."));
        appendLog(QStringLiteral("Debug window unavailable: no OpenGL context"));
        return;
    }
    if (!debugWindow_) {
        debugWindow_ = std::make_unique<DebugWindow>(this);
        // A QOpenGLWindow that was closed never repaints when shown again, so
        // each close discards the window and the next open builds a new one.
        connect(debugWindow_.get(), &QWindow::visibleChanged, this, [this](bool visible) {
            if (!visible && debugWindow_) debugWindow_.release()->deleteLater();
        });
    }
    debugWindow_->show();
    debugWindow_->raise();
    debugWindow_->requestActivate();
#endif
}

void AppController::requestServerStats() {
    serverReport_ = tr("Asking the server...");
    onSession([s = session_] { s->requestServerStats(); });
}

void AppController::requestTopicListing() {
    serverReport_ = tr("Asking the server...");
    onSession([s = session_] { s->requestTopicListing(); });
}

quint32 AppController::storageList(const QString& devId, const QString& path) {
    const quint32 id = nextRequestId_++;
    onSession([s = session_, devId, path, id] { s->storageList(devId, path, id); });
    return id;
}

quint32 AppController::storageDownload(const QString& devId, const QString& remotePath) {
    const quint32 id = nextRequestId_++;
    transfers_.add(id, devId, remotePath, {}, false, downloadFolder_);
    onSession([s = session_, devId, remotePath, folder = downloadFolder_, id] {
        s->storageDownload(devId, remotePath, folder, id);
    });
    return id;
}

quint32 AppController::storageWatch(const QString& devId, const QString& path) {
    const quint32 id = nextRequestId_++;
    onSession([s = session_, devId, path, id] { s->storageWatch(devId, path, id); });
    return id;
}

void AppController::storageUnwatch(quint32 watchId) {
    onSession([s = session_, watchId] { s->storageUnwatch(watchId); });
}

void AppController::retryTransfer(quint32 requestId) {
    auto retry = transfers_.retryOf(requestId);
    if (!retry) return;
    // A device that restarted is back under a new id; find it by its identity.
    const auto& peers = peers_.peers();
    auto connected = [](const PeerRecord& p) { return p.stateCode == static_cast<int>(uconnect::PeerState::Connected); };
    const bool stillThere = std::any_of(peers.begin(), peers.end(), [&](const PeerRecord& p) {
        return p.devId == retry->devId && connected(p);
    });
    const QString identity = identityOf_.value(retry->devId);
    if (!stillThere && !identity.isEmpty()) {
        const auto back = std::find_if(peers.begin(), peers.end(), [&](const PeerRecord& p) {
            return p.identityKey == identity && connected(p);
        });
        if (back != peers.end()) retry->devId = back->devId;
    }
    transfers_.remove(requestId);
    const quint32 id = nextRequestId_++;
    transfers_.add(id, retry->devId, retry->upload ? joinRemote(retry->folder, QFileInfo(retry->localPath).fileName())
                                                   : retry->remotePath,
                   retry->localPath, retry->upload, retry->folder, retry->replace);
    if (retry->upload) {
        onSession([s = session_, r = *retry, id] { s->storageUpload(r.devId, r.localPath, r.folder, id, r.replace); });
    } else {
        onSession([s = session_, r = *retry, id] { s->storageDownload(r.devId, r.remotePath, r.folder, id); });
    }
}

void AppController::storageCancel(quint32 requestId) {
    canceled_.insert(requestId);
    onSession([s = session_, requestId] { s->storageCancel(requestId); });
}

// --- batch downloads ---------------------------------------------------------------

quint32 AppController::storageDownloadItems(const QString& devId, const QString& folder, const QVariantList& items) {
    return startBatch(devId, folder, items, downloadFolder_, false);
}

quint32 AppController::prepareDragOut(const QString& devId, const QString& folder, const QVariantList& items) {
    const QString staging = newStagingFolder(dragStagingRoot(), nextRequestId_);
    const quint32 batch = startBatch(devId, folder, items, staging, true);
    if (batches_.contains(batch)) batches_[batch].staging = staging;
    return batch;
}

quint32 AppController::storagePreview(const QString& devId, const QString& folder, const QString& name) {
    const QString staging = newStagingFolder(openStagingRoot(), nextRequestId_);
    const quint32 batch = startBatch(devId, folder, {QVariantMap{{"name", name}, {"dir", false}}}, staging, true);
    if (batches_.contains(batch)) {
        batches_[batch].staging = staging;
        batches_[batch].preview = true;
    }
    return batch;
}

QVariantMap AppController::previewText(const QUrl& url) const {
    constexpr qint64 kLimit = 256 * 1024;
    QFile file(url.toLocalFile());
    if (!file.open(QIODevice::ReadOnly)) return {{"binary", true}};
    const QByteArray bytes = file.read(kLimit);
    const bool truncated = file.size() > kLimit;
    if (bytes.left(8192).contains('\0')) return {{"binary", true}};
    QStringDecoder utf8(QStringDecoder::Utf8);
    QString text = utf8.decode(truncated ? bytes.left(bytes.size() - 4) : bytes);  // a cut may split a character
    if (utf8.hasError()) return {{"binary", true}};
    return {{"text", text}, {"truncated", truncated}, {"binary", false}};
}

quint32 AppController::storageOpen(const QString& devId, const QString& folder, const QString& name) {
    // A folder of its own per open, so the file keeps its name.
    const QString staging = newStagingFolder(openStagingRoot(), nextRequestId_);
    const quint32 batch = startBatch(devId, folder, {QVariantMap{{"name", name}, {"dir", false}}}, staging, true);
    if (batches_.contains(batch)) {
        batches_[batch].staging = staging;
        batches_[batch].open    = true;
    }
    return batch;
}

void AppController::cancelBatch(quint32 batchId) {
    if (!batches_.contains(batchId)) return;
    batches_[batchId].canceled = true;
    for (quint32 id : batches_[batchId].downloads)
        if (batchOfDownload_.contains(id)) storageCancel(id);
    finishBatchIfDone(batchId);
}

quint32 AppController::startBatch(const QString& devId, const QString& folder, const QVariantList& items,
                                  const QString& localFolder, bool quiet) {
    const quint32 batch = nextRequestId_++;
    batches_[batch].devId = devId;
    batches_[batch].quiet = quiet;
    QDir().mkpath(localFolder);
    for (const QVariant& value : items) {
        const QVariantMap item = value.toMap();
        const QString     name = item.value("name").toString();
        if (name.isEmpty() || name.contains(QLatin1Char('/'))) continue;
        const int slot = static_cast<int>(batches_[batch].topLevel.size());
        batches_[batch].topLevel << QString();
        if (item.value("dir").toBool()) {
            // A whole folder: never merged into one that is already there.
            const QString local = uniqueLocalPath(localFolder, safeFileName(name));
            QDir().mkpath(local);
            batches_[batch].topLevel[slot] = local;
            listForBatch(batch, joinRemote(folder, name), local);
        } else {
            downloadForBatch(batch, joinRemote(folder, name), localFolder, slot);
        }
    }
    finishBatchIfDone(batch);
    return batch;
}

void AppController::listForBatch(quint32 batchId, const QString& remoteDir, const QString& localDir) {
    const quint32 id = nextRequestId_++;
    batchLists_.insert(id, {batchId, remoteDir, localDir});
    ++batches_[batchId].pending;
    onSession([s = session_, devId = batches_[batchId].devId, remoteDir, id] { s->storageList(devId, remoteDir, id); });
}

void AppController::downloadForBatch(quint32 batchId, const QString& remotePath, const QString& localDir,
                                     int topSlot) {
    DownloadBatch& batch = batches_[batchId];
    if (batch.filesKnown >= kMaxBatchFiles) {
        ++batch.failed;
        return;
    }
    const quint32 id = nextRequestId_++;
    ++batch.pending;
    ++batch.filesKnown;
    batch.downloads << id;
    batchOfDownload_.insert(id, batchId);
    if (topSlot >= 0) topSlotOfDownload_.insert(id, topSlot);
    transfers_.add(id, batch.devId, remotePath, {}, false, localDir);
    onSession([s = session_, devId = batch.devId, remotePath, localDir, id] {
        s->storageDownload(devId, remotePath, localDir, id);
    });
    emit storageBatchProgress(batchId, batch.filesDone, batch.filesKnown);
}

void AppController::onBatchList(quint32 listId, const QVariantList& entries, const QString& error) {
    const BatchList list = batchLists_.take(listId);
    if (!batches_.contains(list.batch)) return;
    --batches_[list.batch].pending;
    if (!error.isEmpty()) {
        ++batches_[list.batch].failed;
    } else if (!batches_[list.batch].canceled) {
        for (const QVariant& value : entries) {
            const QVariantMap entry = value.toMap();
            const QString     name  = entry.value("name").toString();
            if (name.isEmpty() || name.contains(QLatin1Char('/'))) continue;
            const QString remote = joinRemote(list.remoteDir, name);
            if (entry.value("dir").toBool()) {
                const QString local = QDir(list.localDir).filePath(safeFileName(name));
                QDir().mkpath(local);
                listForBatch(list.batch, remote, local);
            } else {
                downloadForBatch(list.batch, remote, list.localDir, -1);
            }
        }
    }
    finishBatchIfDone(list.batch);
}

void AppController::onBatchDownload(quint32 downloadId, const QString& localPath, const QString& error,
                                    bool canceled) {
    const quint32 batchId = batchOfDownload_.take(downloadId);
    const int     slot    = topSlotOfDownload_.value(downloadId, -1);  // -1: inside a folder
    topSlotOfDownload_.remove(downloadId);
    if (!batches_.contains(batchId)) return;
    DownloadBatch& batch = batches_[batchId];
    --batch.pending;
    ++batch.filesDone;
    if (!error.isEmpty() && !canceled) {
        ++batch.failed;
        if (batch.firstError.isEmpty()) batch.firstError = error;
    }
    if (error.isEmpty() && slot >= 0 && slot < batch.topLevel.size()) batch.topLevel[slot] = localPath;
    emit storageBatchProgress(batchId, batch.filesDone, batch.filesKnown);
    finishBatchIfDone(batchId);
}

void AppController::finishBatchIfDone(quint32 batchId) {
    const auto it = batches_.find(batchId);
    if (it == batches_.end() || it->pending > 0) return;
    const DownloadBatch batch = *it;
    batches_.erase(it);

    QStringList urls;
    for (const QString& path : batch.topLevel)
        if (!path.isEmpty() && QFileInfo::exists(path)) urls << QUrl::fromLocalFile(path).toString();
    if (batch.canceled && !batch.staging.isEmpty()) QDir(batch.staging).removeRecursively();

    if (batch.preview && !batch.canceled)
        emit storagePreviewReady(batchId, urls.value(0), batch.failed == 0 && !urls.isEmpty() ? QString()
                                                         : batch.firstError.isEmpty() ? tr("Could not fetch the file.")
                                                                                      : batch.firstError);

    if (batch.open && !batch.canceled) {
        // A copy: changes made to it stay on this device.
        if (batch.failed == 0 && !urls.isEmpty()) {
            if (!QDesktopServices::openUrl(QUrl(urls.first())))
                emit notify(tr("No app is set up to open %1.").arg(QFileInfo(batch.topLevel.first()).fileName()));
        } else {
            emit notify(tr("Could not open the file: %1").arg(batch.firstError));
        }
    }

    if (!batch.quiet && !batch.canceled) {
        const int ok = batch.filesDone - batch.failed;
        if (batch.failed == 0)
            emit notify(ok == 1 ? tr("Downloaded 1 file") : tr("Downloaded %1 files").arg(ok));
        else
            emit notify(tr("Downloaded %1 of %2 files; %3 failed").arg(ok).arg(batch.filesKnown).arg(batch.failed));
    }
    emit storageBatchFinished(batchId, batch.failed, batch.canceled, urls);
}

quint32 AppController::startOperation(const QString& devId, const QJsonObject& request) {
    const quint32 id = nextRequestId_++;
    operationDevices_.insert(id, devId);
    onSession([s = session_, devId, request, id] { s->storageOperation(devId, request, id); });
    return id;
}

quint32 AppController::storageRename(const QString& devId, const QString& path, const QString& newName) {
    return startOperation(devId, {{"t", "fs.rename"}, {"path", path}, {"name", newName.trimmed()}});
}

int AppController::storageDelete(const QString& devId, const QStringList& paths) {
    for (const QString& path : paths) startOperation(devId, {{"t", "fs.delete"}, {"path", path}});
    return static_cast<int>(paths.size());
}

quint32 AppController::storageMakeFolder(const QString& devId, const QString& folder, const QString& name) {
    return startOperation(devId, {{"t", "fs.mkdir"}, {"path", folder}, {"name", name.trimmed()}});
}

QVariantList AppController::storageMove(const QString& devId, const QStringList& paths, const QString& toFolder) {
    QVariantList ids;
    for (const QString& path : paths)
        ids << startOperation(devId, {{"t", "fs.move"}, {"path", path}, {"to", toFolder}});
    return ids;
}

QVariantList AppController::storageCopy(const QString& devId, const QStringList& paths, const QString& toFolder) {
    QVariantList ids;
    for (const QString& path : paths)
        ids << startOperation(devId, {{"t", "fs.copy"}, {"path", path}, {"to", toFolder}});
    return ids;
}

int AppController::storageUpload(const QString& devId, const QString& remoteFolder, const QList<QUrl>& files,
                                 bool replace) {
    if (remoteFolder == QLatin1String("/")) {
        emit notify(tr("Open a shared folder before uploading."));
        return 0;
    }
    // With folders in the drop, everything goes in one batch with one summary.
    const bool anyFolder = std::any_of(files.begin(), files.end(), [](const QUrl& url) {
        return url.isLocalFile() && QFileInfo(url.toLocalFile()).isDir();
    });
    const quint32 batch = anyFolder ? nextRequestId_++ : 0;
    if (anyFolder) {
        uploadBatches_[batch].devId   = devId;
        uploadBatches_[batch].replace = replace;
    }

    int added = 0;
    int skipped = 0;
    QSet<QString> seen;
    for (const QUrl& url : files) {
        const QFileInfo info(url.toLocalFile());
        if (!url.isLocalFile() || !info.exists() || !info.isReadable()) { ++skipped; continue; }
        if (seen.contains(info.absoluteFilePath())) continue;
        seen.insert(info.absoluteFilePath());
        if (info.isDir()) folderForBatch(batch, remoteFolder, info.absoluteFilePath(), true);
        else uploadFile(devId, info.absoluteFilePath(), remoteFolder, replace, batch);
        ++added;
    }
    if (skipped > 0) emit notify(tr("Skipped %n item(s) that could not be read.", nullptr, skipped));
    if (anyFolder) finishUploadBatchIfDone(batch);
    return added;
}

void AppController::uploadFile(const QString& devId, const QString& localPath, const QString& remoteFolder,
                               bool replace, quint32 batchId) {
    if (batchId != 0) {
        UploadBatch& batch = uploadBatches_[batchId];
        if (batch.files >= kMaxBatchFiles || !QFileInfo(localPath).isReadable()) {
            ++batch.failed;
            if (batch.firstError.isEmpty())
                batch.firstError = batch.files >= kMaxBatchFiles
                                       ? tr("only the first %1 files are uploaded").arg(kMaxBatchFiles)
                                       : tr("could not read %1").arg(QFileInfo(localPath).fileName());
            return;
        }
        ++batch.files;
        ++batch.pending;
    }
    const quint32 id = nextRequestId_++;
    if (batchId != 0) batchOfUpload_.insert(id, batchId);
    transfers_.add(id, devId, joinRemote(remoteFolder, QFileInfo(localPath).fileName()), localPath, true,
                   remoteFolder, replace);
    onSession([s = session_, devId, localPath, remoteFolder, id, replace] {
        s->storageUpload(devId, localPath, remoteFolder, id, replace);
    });
}

// Creates the folder on the device (or, when replacing, reuses one of that
// name), then uploads what is in it; subfolders follow the same way.
void AppController::folderForBatch(quint32 batchId, const QString& remoteParent, const QString& localDir, bool top) {
    UploadBatch& batch = uploadBatches_[batchId];
    ++batch.pending;
    QJsonObject request{{"t", "fs.mkdir"}, {"path", remoteParent},
                        {"name", safeFileName(QFileInfo(localDir).fileName())}};
    if (batch.replace) request.insert("existing", true);
    const quint32 id = startOperation(batch.devId, request);
    batchFolders_.insert(id, {batchId, localDir, top});
}

void AppController::onBatchFolder(quint32 opId, const QString& remotePath, const QString& error) {
    const BatchFolder step = batchFolders_.take(opId);
    if (!uploadBatches_.contains(step.batch)) return;
    UploadBatch& batch = uploadBatches_[step.batch];
    --batch.pending;
    if (!error.isEmpty()) {
        ++batch.failed;
        batch.firstError = batch.firstError.isEmpty() ? error : batch.firstError;
        return finishUploadBatchIfDone(step.batch);
    }
    if (step.top) {
        batch.topFolders << remotePath;
        emit storageOperationFinished(opId, batch.devId, remotePath, {});  // the view shows the new folder
    }
    const QString devId = batch.devId;  // `batch` may move as the hash grows
    const bool    replace = batch.replace;
    const QFileInfoList children = QDir(step.localDir).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDir::DirsFirst | QDir::Name);
    for (const QFileInfo& child : children) {
        if (child.isDir()) {
            // A linked folder could lead back up the tree; it is not followed.
            if (child.isSymLink() || child.isJunction()) continue;
            folderForBatch(step.batch, remotePath, child.absoluteFilePath(), false);
        } else {
            uploadFile(devId, child.absoluteFilePath(), remotePath, replace, step.batch);
        }
    }
    finishUploadBatchIfDone(step.batch);
}

void AppController::onBatchUpload(quint32 uploadId, const QString& error, bool canceled) {
    const quint32 batchId = batchOfUpload_.take(uploadId);
    if (!uploadBatches_.contains(batchId)) return;
    UploadBatch& batch = uploadBatches_[batchId];
    --batch.pending;
    if (error.isEmpty()) {
        ++batch.uploaded;
    } else if (!canceled) {
        ++batch.failed;
        batch.firstError = batch.firstError.isEmpty() ? error : batch.firstError;
    }
    finishUploadBatchIfDone(batchId);
}

void AppController::finishUploadBatchIfDone(quint32 batchId) {
    const auto it = uploadBatches_.find(batchId);
    if (it == uploadBatches_.end() || it->pending > 0) return;
    const UploadBatch batch = *it;
    uploadBatches_.erase(it);
    if (batch.failed == 0)
        emit notify(batch.topFolders.size() == 1
                        ? tr("Uploaded %1 (%n file(s))", nullptr, batch.uploaded)
                              .arg(batch.topFolders.first().section(QLatin1Char('/'), -1))
                        : tr("Uploaded %n file(s)", nullptr, batch.uploaded));
    else
        emit notify(tr("Upload finished with %n problem(s): %1", nullptr, batch.failed).arg(batch.firstError));
}

void AppController::showInFolder(const QString& localPath) const {
    const QFileInfo fi(localPath);
    QDesktopServices::openUrl(QUrl::fromLocalFile(fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath()));
}

QString AppController::localPath(const QUrl& url) const {
    return url.toLocalFile();
}

// --- identity and permissions ------------------------------------------------

QVariantList AppController::permissionDefinitions() const {
    return permissionsForQml();
}

QVariantList AppController::specialDevices() const {
    QVariantList out;
    for (auto it = special_.begin(); it != special_.end(); ++it) {
        out.push_back(QVariantMap{
            {"key", it.key()},
            {"fingerprint", fingerprintOfHex(it.key())},
            {"name", it->name},
            {"permissions", it->permissions},
            {"exception", it->exception},
            {"since", it->since.toString(Qt::ISODate)},
        });
    }
    std::sort(out.begin(), out.end(), [](const QVariant& a, const QVariant& b) {
        return a.toMap().value("name").toString().compare(b.toMap().value("name").toString(), Qt::CaseInsensitive) < 0;
    });
    return out;
}

// What a device with this key may do here right now, as shown for it: what
// an exception starts from.
QStringList AppController::currentPermissionsOf(const QString& key) const {
    for (const PeerRecord& p : peers_.peers())
        if (p.identityKey == key) return p.permissions;
    return defaultPermissions_;
}

QStringList AppController::permissionsOfKey(const QString& key) const {
    for (const PeerRecord& p : peers_.peers())
        if (p.identityKey == key && p.identityState == QLatin1String("verified")) return p.permissions;
    QStringList out = defaultPermissions_;
    if (const auto it = special_.constFind(key); it != special_.constEnd())
        for (const QString& p : it->permissions)
            if (!out.contains(p)) out << p;
    return out;
}

bool AppController::syncsWithKey(const QString& key) const {
    const QStringList perms = permissionsOfKey(key);
    return perms.contains(perm::SyncOffer) || perms.contains(perm::SyncReceive);
}

bool AppController::mayReceiveSyncFrom(const QString& key) const {
    return permissionsOfKey(key).contains(perm::SyncReceive);
}

void AppController::addSpecialRules(const QString& key, const QString& name) {
    if (!keyFromHex(key) || special_.contains(key)) return;
    special_.insert(key, {name.left(64), {}, QDateTime::currentDateTimeUtc()});
    saveSpecialRules(key);
    emit specialRulesChanged();
    pushAccessPolicy();
    emit notify(tr("%1 now has special rules.").arg(name));
}

void AppController::removeSpecialRules(const QString& key) {
    const auto it = special_.find(key);
    if (it == special_.end()) return;
    const QString name = it->name;
    special_.erase(it);
    QSettings().remove(QStringLiteral("%1/%2").arg(Key::Special, key));
    emit specialRulesChanged();
    pushAccessPolicy();
    emit notify(tr("%1's special rules were removed; network rules and defaults apply.").arg(name));
}

void AppController::setDevicePermission(const QString& key, const QString& permission, bool granted) {
    if (!keyFromHex(key) || !isKnownPermission(permission)) return;
    if (!special_.contains(key)) {
        QString name = deviceName(key);
        special_.insert(key, {name.left(64), {}, QDateTime::currentDateTimeUtc()});
    }
    const auto it = special_.find(key);
    QStringList perms = it->permissions;
    perms.removeAll(permission);
    if (granted) perms << permission;
    perms.sort();
    it->permissions = perms;
    saveSpecialRules(key);
    emit specialRulesChanged();
    pushAccessPolicy();
}

void AppController::setSpecialException(const QString& key, bool exception) {
    const auto it = special_.find(key);
    if (it == special_.end() || it->exception == exception) return;
    if (exception) {
        QStringList perms = it->permissions;
        for (const QString& p : knownOnly(currentPermissionsOf(key)))
            if (!perms.contains(p)) perms << p;
        perms.sort();
        it->permissions = perms;
    }
    it->exception = exception;
    saveSpecialRules(key);
    emit specialRulesChanged();
    pushAccessPolicy();
}

void AppController::loadSpecialRules() {
    QSettings settings;
    defaultPermissions_ = knownOnly(settings.value(Key::DefaultPerms).toStringList());
    settings.beginGroup(Key::Special);
    for (const QString& key : settings.childGroups()) {
        if (!keyFromHex(key)) continue;
        settings.beginGroup(key);
        const QStringList perms = knownOnly(settings.value("permissions").toStringList());
        // Before 0.2.0 beta 3 special rules replaced the defaults. One saved
        // then that leaves out a default stays that way, as an exception.
        const bool exception = settings.contains("exception")
            ? settings.value("exception").toBool()
            : std::any_of(defaultPermissions_.begin(), defaultPermissions_.end(),
                          [&](const QString& p) { return !perms.contains(p); });
        special_.insert(key, {settings.value("name").toString(), perms, settings.value("since").toDateTime(), exception});
        settings.endGroup();
    }
    settings.endGroup();
    // Before special rules there was trust: a trusted device had its own
    // permissions, which are exactly special rules. Move them over once.
    settings.beginGroup(Key::LegacyTrust);
    const QStringList legacy = settings.childGroups();
    for (const QString& key : legacy) {
        settings.beginGroup(key);
        const bool own = settings.value("custom", true).toBool();
        if (own && keyFromHex(key) && !special_.contains(key)) {
            const QStringList perms = knownOnly(settings.value("permissions").toStringList());
            const bool exception = std::any_of(defaultPermissions_.begin(), defaultPermissions_.end(),
                                               [&](const QString& p) { return !perms.contains(p); });
            special_.insert(key, {settings.value("name").toString(), perms, settings.value("since").toDateTime(), exception});
        }
        settings.endGroup();
    }
    settings.endGroup();
    if (!legacy.isEmpty()) {
        settings.remove(Key::LegacyTrust);
        for (const QString& key : special_.keys()) saveSpecialRules(key);
    }
}

void AppController::saveSpecialRules(const QString& key) {
    const auto it = special_.constFind(key);
    if (it == special_.constEnd()) return;
    QSettings settings;
    settings.beginGroup(QStringLiteral("%1/%2").arg(Key::Special, key));
    settings.setValue("name", it->name);
    settings.setValue("permissions", it->permissions);
    settings.setValue("since", it->since);
    settings.setValue("exception", it->exception);
}

void AppController::pushAccessPolicy() {
    AccessPolicy policy;
    policy.defaults = PermissionSet(defaultPermissions_.begin(), defaultPermissions_.end());
    for (auto it = special_.begin(); it != special_.end(); ++it) {
        policy.special.insert(it.key(), PermissionSet(it->permissions.begin(), it->permissions.end()));
        if (it->exception) policy.exceptions.insert(it.key());
    }
    policy.rules          = networkRules_;
    policy.localAddresses = localAddresses_;
    onSession([s = session_, policy] { s->setAccessPolicy(policy); });
    // Offers already shown are checked against the new permissions; the
    // session tells sync about every connected peer again.
    bool dropped = false;
    for (auto it = syncOffers_.begin(); it != syncOffers_.end();) {
        if (mayReceiveSyncFrom(it.key())) ++it;
        else { it = syncOffers_.erase(it); dropped = true; }
    }
    if (dropped) emit syncChanged();
}

// --- network rules ------------------------------------------------------------

QString AppController::currentTopicKey() const {
    const auto creds = uconnect::TopicCreds::parse(topicLink_.toStdString());
    if (!creds) return {};
    return topicLink_.mid(8, 32).toLower();  // "uconn://" + 32 hex topic id
}

void AppController::loadNetworkRules() {
    const QString topic = currentTopicKey();
    if (topic == rulesTopic_) return;
    rulesTopic_ = topic;
    networkRules_.clear();
    if (!topic.isEmpty()) {
        QSettings settings;
        settings.beginGroup(QStringLiteral("network/%1").arg(topic));
        networkRules_ = networkRulesFromJson(QJsonDocument::fromJson(settings.value("rules").toByteArray()).array());
    }
    emit networkRulesChanged();
    if (session_) pushAccessPolicy();
}

void AppController::saveNetworkRules() {
    if (rulesTopic_.isEmpty()) return;
    QSettings settings;
    settings.beginGroup(QStringLiteral("network/%1").arg(rulesTopic_));
    settings.setValue("rules", QJsonDocument(networkRulesToJson(networkRules_)).toJson(QJsonDocument::Compact));
}

QVariantList AppController::networkRules() const { return networkRulesToJson(networkRules_).toVariantList(); }

QStringList AppController::localAddresses() const {
    QStringList out;
    for (const QHostAddress& a : localAddresses_) out << a.toString();
    return out;
}

void AppController::refreshLocalAddresses() {
    QList<QHostAddress> now;
    for (const QHostAddress& a : QNetworkInterface::allAddresses())
        if (a.protocol() == QAbstractSocket::IPv4Protocol && !a.isLoopback() && !now.contains(a)) now << a;
    if (now == localAddresses_) return;
    localAddresses_ = now;
    emit networkRulesChanged();
    pushAccessPolicy();
}

QString AppController::networkPatternProblem(const QString& pattern) const {
    return ucd::networkPatternProblem(pattern);
}

void AppController::requestNetworkRules(const QString& devId) {
    onSession([s = session_, devId] { s->requestNetworkRules(devId); });
}

void AppController::importNetworkRules(const QVariantList& rules, bool replace) {
    QVector<NetworkRule> next = replace ? QVector<NetworkRule>{} : networkRules_;
    for (const NetworkRule& r : networkRulesFromJson(QJsonArray::fromVariantList(rules)))
        if (next.size() < kMaxNetworkRules && !next.contains(r)) next << r;
    if (next == networkRules_) return;
    networkRules_ = next;
    saveNetworkRules();
    emit networkRulesChanged();
    pushAccessPolicy();
    emit notify(tr("Network rules updated."));
}


void AppController::pushSharedFolders() {
    onSession([s = session_, folders = sharedFolders_, readOnly = readOnlyFolders_] {
        s->setSharedFolders(folders, readOnly);
    });
}

QVariantList AppController::exposedPorts() const {
    QVariantList out;
    for (const int port : exposedPorts_) out << port;
    return out;
}

void AppController::pushExposedPorts() {
    QSet<quint16> ports;
    for (const int port : exposedPorts_) ports.insert(quint16(port));
    onSession([s = session_, ports] { s->forward()->setExposedPorts(ports); });
}

void AppController::cutForwardStreams() {
    onSession([s = session_] { s->forward()->cutAccepted(); });
}

void AppController::forwardListen(const QString& devId, quint16 remotePort, quint16 localPort, const QByteArray& token,
                                  bool oneShot, ListenDone done) {
    const auto dev = uconnect::from_hex<uconnect::kDevIdLen>(devId.toStdString());
    if (!dev) return done(0, 0, tr("Not a device id."));
    onSession([this, s = session_, dev = *dev, remotePort, localPort, token, oneShot, done = std::move(done)] {
        quint16 port = 0;
        QString error;
        const int handle = s->forward()->listen(dev, remotePort, localPort, token, oneShot, &port, &error);
        QMetaObject::invokeMethod(this, [done, handle, port, error] { done(handle, port, error); }, Qt::QueuedConnection);
    });
}

void AppController::forwardUnlisten(int handle) {
    onSession([s = session_, handle] { s->forward()->unlisten(handle); });
}

void AppController::pushUploadLimit() {
    onSession([s = session_, bytes = qint64(maxUploadMB_) * 1024 * 1024] { s->setUploadLimit(bytes); });
}

void AppController::pushHello() {
    Hello h{deviceName_, localOsName(), services_};
    onSession([s = session_, h] { s->setLocalHello(h); });
}

void AppController::addActivity(const QVariantMap& entry) {
    activity_.prepend(entry);
    while (activity_.size() > kMaxActivity) activity_.removeLast();
    emit storageActivityChanged();
    QDir().mkpath(QFileInfo(activityFile()).absolutePath());
    QFile file(activityFile());
    if (file.open(QIODevice::Append | QIODevice::Text))
        file.write(QJsonDocument(QJsonObject::fromVariantMap(entry)).toJson(QJsonDocument::Compact) + '\n');
}

void AppController::loadActivity() {
    QFile file(activityFile());
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return;
    const QList<QByteArray> lines = file.readAll().split('\n');
    file.close();
    for (const QByteArray& line : lines) {
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (doc.isObject()) activity_.prepend(doc.object().toVariantMap());
    }
    // Keep the file from growing without end.
    if (activity_.size() > kMaxActivity) {
        activity_ = activity_.mid(0, kMaxActivity);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
            for (auto it = activity_.crbegin(); it != activity_.crend(); ++it)
                file.write(QJsonDocument(QJsonObject::fromVariantMap(it->toMap())).toJson(QJsonDocument::Compact) + '\n');
    }
}

void AppController::clearStorageActivity() {
    activity_.clear();
    QFile::remove(activityFile());
    emit storageActivityChanged();
}

// --- folder sync -----------------------------------------------------------------

// Before sync 1.3 a device took part by having special rules; now it needs
// Offer sync or Receive sync. Once: every member of a synced folder that has
// special rules and neither permission gets both, so nothing stops syncing
// on update.
void AppController::migrateSyncPermissions() {
    QSettings settings;
    const auto key = QStringLiteral("syncPermsMigrated");
    if (settings.value(key, false).toBool()) return;
    for (const sync::FolderConfig& c : syncFolders_) {
        for (auto it = c.peers.begin(); it != c.peers.end(); ++it) {
            const auto s = special_.find(it.key());
            if (s == special_.end() || s->permissions.contains(perm::SyncOffer) ||
                s->permissions.contains(perm::SyncReceive))
                continue;
            s->permissions << perm::SyncOffer << perm::SyncReceive;
            s->permissions.sort();
            saveSpecialRules(it.key());
        }
    }
    settings.setValue(key, true);
}

void AppController::loadSync() {
    QSettings settings;
    settings.beginGroup(QStringLiteral("sync"));
    for (const QString& id : settings.childGroups()) {
        if (QByteArray::fromHex(id.toLatin1()).size() != 16) continue;
        settings.beginGroup(id);
        sync::FolderConfig c;
        c.id     = id;
        c.label  = settings.value("label").toString();
        c.path   = settings.value("path").toString();
        c.paused = settings.value("paused", false).toBool();
        const QStringList receive    = settings.value("receive").toStringList();
        const QStringList contribute = settings.value("contribute").toStringList();
        const QStringList pausedPeers = settings.value("pausedPeers").toStringList();
        for (const QString& key : receive) c.peers[key].receive = true;
        for (const QString& key : contribute) c.peers[key].contribute = true;
        for (const QString& key : pausedPeers)
            if (c.peers.contains(key)) c.peers[key].paused = true;
        settings.endGroup();
        if (!c.path.isEmpty()) syncFolders_ << c;
    }
}

void AppController::saveSync() const {
    QSettings settings;
    settings.remove(QStringLiteral("sync"));
    settings.beginGroup(QStringLiteral("sync"));
    for (const sync::FolderConfig& c : syncFolders_) {
        settings.beginGroup(c.id);
        settings.setValue("label", c.label);
        settings.setValue("path", c.path);
        settings.setValue("paused", c.paused);
        QStringList receive, contribute, pausedPeers;
        for (auto it = c.peers.begin(); it != c.peers.end(); ++it) {
            if (it->receive) receive << it.key();
            if (it->contribute) contribute << it.key();
            if (it->paused) pausedPeers << it.key();
        }
        settings.setValue("receive", receive);
        settings.setValue("contribute", contribute);
        settings.setValue("pausedPeers", pausedPeers);
        settings.endGroup();
    }
}

void AppController::pushSync() {
    onSession([s = session_, folders = syncFolders_] { s->setSyncFolders(folders); });
    emit syncChanged();
}

QString AppController::deviceName(const QString& key) const {
    if (const auto t = special_.constFind(key); t != special_.cend() && !t->name.isEmpty()) return t->name;
    for (const PeerRecord& p : peers_.peers())
        if (p.identityKey == key && !p.name.isEmpty()) return p.name;
    return tr("Unknown device");
}

QVariantList AppController::syncFolders() const {
    QSet<QString> online;
    for (const PeerRecord& p : peers_.peers())
        if (!p.identityKey.isEmpty() && p.stateCode == static_cast<int>(uconnect::PeerState::Connected))
            online.insert(p.identityKey);
    QVariantList out;
    for (const sync::FolderConfig& c : syncFolders_) {
        QVariantMap folder = syncStatus_.value(c.id);
        folder.insert("id", c.id);
        folder.insert("label", c.label);
        folder.insert("path", QDir::toNativeSeparators(c.path));
        folder.insert("paused", c.paused);
        if (!folder.contains("state")) folder.insert("state", c.paused ? "paused" : "scanning");
        // Devices granted Offer sync or Receive sync here can be made
        // members, as far as is known (special rules, connected peers);
        // members are listed anyway, as they hold grants.
        QStringList keys;
        for (const QString& key : special_.keys())
            if (syncsWithKey(key)) keys << key;
        for (const PeerRecord& p : peers_.peers())
            if (!p.identityKey.isEmpty() && p.identityState == QLatin1String("verified") &&
                syncsWithKey(p.identityKey) && !keys.contains(p.identityKey))
                keys << p.identityKey;
        for (auto it = c.peers.begin(); it != c.peers.end(); ++it)
            if (!keys.contains(it.key())) keys << it.key();
        QHash<QString, QVariantMap> engine;  // what sync knows of each member
        for (const QVariant& v : folder.value("members").toList()) engine.insert(v.toMap().value("key").toString(), v.toMap());
        QVariantList members;
        for (const QString& key : keys) {
            const sync::Grant g = c.peers.value(key);
            QVariantMap m = engine.value(key);
            for (const char* zero : {"toSendFiles", "toSendBytes", "toSendChanges", "toReceiveFiles", "toReceiveBytes",
                                     "toReceiveChanges", "rate", "sendRate", "skipped", "lastSeen", "lastInSync"})
                if (!m.contains(zero)) m.insert(zero, 0);
            if (!m.contains("eta")) m.insert("eta", -1);
            if (!m.contains("current")) m.insert("current", QString());
            if (!m.contains("sending")) m.insert("sending", false);
            m.insert("key", key);
            m.insert("name", deviceName(key));
            m.insert("fingerprint", fingerprintOfHex(key));
            m.insert("receive", g.receive);
            m.insert("contribute", g.contribute);
            m.insert("paused", g.paused);
            m.insert("syncs", syncsWithKey(key));
            m.insert("online", online.contains(key));
            members << m;
        }
        folder.insert("members", members);
        QVariantList transfers;
        for (const QVariant& v : folder.value("transfers").toList()) {
            QVariantMap t = v.toMap();
            t.insert("device", deviceName(t.value("key").toString()));
            transfers << t;
        }
        folder.insert("transfers", transfers);
        if (!folder.contains("pendingDeletes")) folder.insert("pendingDeletes", QVariantList{});
        if (!folder.contains("pendingDeleteCount")) folder.insert("pendingDeleteCount", 0);
        if (!folder.contains("dirs")) folder.insert("dirs", 0);
        if (!folder.contains("free")) folder.insert("free", -1);
        // Conflicts with device names for the keys.
        QVariantList conflicts;
        for (const QVariant& v : folder.value("conflicts").toList()) {
            QVariantMap conflict = v.toMap();
            conflict.insert("followingName", deviceName(conflict.value("following").toString()));
            QVariantList candidates;
            for (const QVariant& cv : conflict.value("candidates").toList()) {
                QVariantMap candidate = cv.toMap();
                candidate.insert("name", candidate.value("mine").toBool() ? tr("This device")
                                                                          : deviceName(candidate.value("key").toString()));
                candidates << candidate;
            }
            conflict.insert("candidates", candidates);
            conflicts << conflict;
        }
        folder.insert("conflicts", conflicts);
        QVariantList held;
        for (const QVariant& v : folder.value("held").toList()) {
            QVariantMap h = v.toMap();
            h.insert("text", heldText(h.value("path").toString(), h.value("reason").toString()));
            held << h;
        }
        folder.insert("held", held);
        out << folder;
    }
    return out;
}

QVariantList AppController::syncOffers() const {
    QVariantList out;
    for (auto it = syncOffers_.cbegin(); it != syncOffers_.cend(); ++it) {
        if (!mayReceiveSyncFrom(it.key())) continue;
        for (const QVariant& v : *it) {
            const QVariantMap offer = v.toMap();
            const QString     id    = offer.value("id").toString();
            const bool joined = std::any_of(syncFolders_.begin(), syncFolders_.end(),
                                            [&](const sync::FolderConfig& c) { return c.id == id; });
            out << QVariantMap{{"key", it.key()}, {"device", deviceName(it.key())}, {"id", id},
                               {"label", offer.value("label")}, {"joined", joined}};
        }
    }
    return out;
}

QString AppController::createSyncFolder(const QUrl& folder, const QString& label) {
    const QString path = folder.toLocalFile();
    if (path.isEmpty() || !QFileInfo(path).isDir()) return {};
    sync::FolderConfig c;
    c.id    = QString::fromLatin1(QUuid::createUuid().toRfc4122().toHex());
    c.label = label.trimmed().isEmpty() ? QFileInfo(path).fileName() : label.trimmed().left(100);
    c.path  = path;
    syncFolders_ << c;
    saveSync();
    pushSync();
    return c.id;
}

bool AppController::joinSyncFolder(const QString& key, const QString& id, const QString& label, const QUrl& folder) {
    const QString path = folder.toLocalFile();
    // Only from a device granted Receive sync here.
    if (path.isEmpty() || !QFileInfo(path).isDir() || !mayReceiveSyncFrom(key)) return false;
    if (std::any_of(syncFolders_.begin(), syncFolders_.end(), [&](const sync::FolderConfig& c) { return c.id == id; }))
        return false;
    sync::FolderConfig c;
    c.id    = id;
    c.label = label.left(100);
    c.path  = path;
    c.peers.insert(key, {true, true});
    syncFolders_ << c;
    saveSync();
    pushSync();
    emit notify(tr("Joined %1. Files already in the folder are merged with it.").arg(c.label));
    return true;
}

void AppController::leaveSyncFolder(const QString& id) {
    const auto it = std::find_if(syncFolders_.begin(), syncFolders_.end(),
                                 [&](const sync::FolderConfig& c) { return c.id == id; });
    if (it == syncFolders_.end()) return;
    const QString label = it->label;
    syncFolders_.erase(it);
    syncStatus_.remove(id);
    saveSync();
    pushSync();
    emit notify(tr("Stopped syncing %1. Its files stay where they are.").arg(label));
}

void AppController::setSyncMember(const QString& id, const QString& key, bool receive, bool contribute) {
    for (sync::FolderConfig& c : syncFolders_) {
        if (c.id != id) continue;
        if (!receive && !contribute) c.peers.remove(key);
        else c.peers.insert(key, {receive, contribute});
        saveSync();
        pushSync();
        return;
    }
}

void AppController::setSyncMemberPaused(const QString& id, const QString& key, bool paused) {
    for (sync::FolderConfig& c : syncFolders_) {
        if (c.id != id || !c.peers.contains(key) || c.peers[key].paused == paused) continue;
        c.peers[key].paused = paused;
        saveSync();
        pushSync();
        return;
    }
}

QVariantMap AppController::syncTransfers() const {
    QVariantList active;
    qint64       queued = 0;
    QHash<QString, qint64> rates;  // by key: one meter per peer, whatever the folder
    for (const sync::FolderConfig& c : syncFolders_) {
        const QVariantMap status = syncStatus_.value(c.id);
        const QVariantList list = status.value("transfers").toList();
        for (const QVariant& v : list) {
            QVariantMap t = v.toMap();
            t.insert("folder", c.id);
            t.insert("label", c.label);
            t.insert("device", deviceName(t.value("key").toString()));
            active << t;
        }
        queued += std::max<qint64>(0, status.value("needFiles").toLongLong() - list.size());
        for (const QVariant& v : status.value("members").toList()) {
            const QVariantMap m = v.toMap();
            rates[m.value("key").toString()] = std::max(rates.value(m.value("key").toString()), m.value("rate").toLongLong());
        }
    }
    qint64 rate = 0;
    for (qint64 r : rates) rate += r;
    return {{"active", active}, {"queued", queued}, {"rate", rate}};
}

void AppController::loadSyncFiles(const QString& id) {
    onSession([this, s = session_, id] {
        const QVariantList files = s->sync()->files(id);
        QMetaObject::invokeMethod(this, [this, id, files] { emit syncFilesLoaded(id, files); }, Qt::QueuedConnection);
    });
}

void AppController::loadSyncFileInfo(const QString& id, const QString& path) {
    onSession([this, s = session_, id, path] {
        const QVariantMap info = s->sync()->fileInfo(id, path);
        QMetaObject::invokeMethod(this, [this, id, path, info] { emit syncFileInfoLoaded(id, path, info); },
                                  Qt::QueuedConnection);
    });
}

void AppController::loadSyncRules(const QString& id, bool skipFile) {
    onSession([this, s = session_, id, skipFile] {
        const QString text = s->sync()->rulesText(id, skipFile);
        QMetaObject::invokeMethod(this, [this, id, skipFile, text] { emit syncRulesLoaded(id, skipFile, text); },
                                  Qt::QueuedConnection);
    });
}

void AppController::previewSyncRules(const QString& id, bool skipFile, const QString& text, const QString& probe) {
    onSession([this, s = session_, id, skipFile, text, probe] {
        const QVariantMap preview = s->sync()->previewRules(id, skipFile, text, probe);
        QMetaObject::invokeMethod(this, [this, id, skipFile, preview] { emit syncRulesPreviewed(id, skipFile, preview); },
                                  Qt::QueuedConnection);
    });
}

void AppController::saveSyncRules(const QString& id, bool skipFile, const QString& text) {
    onSession([this, s = session_, id, skipFile, text] {
        const bool ok = s->sync()->saveRules(id, skipFile, text);
        QMetaObject::invokeMethod(this, [this, skipFile, ok] {
            emit notify(ok ? (skipFile ? tr("Saved .syncskip. It applies to this device only.")
                                       : tr("Saved .syncignore. It reaches every device in the folder."))
                           : tr("Could not write the rules file."));
        }, Qt::QueuedConnection);
    });
}

void AppController::addSyncRule(const QString& id, bool skipFile, const QString& path) {
    onSession([this, s = session_, id, skipFile, path] {
        const bool ok = s->sync()->addRule(id, skipFile, path);
        QMetaObject::invokeMethod(this, [this, skipFile, path, ok] {
            emit notify(!ok ? tr("Could not write the rules file.")
                        : skipFile ? tr("%1 is skipped on this device from now on. Its copy here stays as it is.").arg(path)
                                   : tr("%1 is ignored everywhere from now on. Copies stay on disk.").arg(path));
        }, Qt::QueuedConnection);
    });
}

void AppController::loadSyncKept(const QString& id) {
    onSession([this, s = session_, id] {
        const QVariantList kept = s->sync()->keptFiles(id);
        QMetaObject::invokeMethod(this, [this, id, kept] { emit syncKeptLoaded(id, kept); }, Qt::QueuedConnection);
    });
}

void AppController::restoreSyncKept(const QString& id, const QString& kept) {
    onSession([this, s = session_, id, kept] {
        const bool ok = s->sync()->restoreKept(id, kept);
        QMetaObject::invokeMethod(this, [this, id, ok] {
            emit notify(ok ? tr("Restored. It syncs to the other devices as a new change.")
                           : tr("Could not restore that file."));
            loadSyncKept(id);
        }, Qt::QueuedConnection);
    });
}

void AppController::discardSyncKept(const QString& id, const QString& kept) {
    onSession([this, s = session_, id, kept] {
        const bool ok = s->sync()->discardKept(id, kept);
        QMetaObject::invokeMethod(this, [this, id, ok] {
            if (!ok) emit notify(tr("Could not remove that file."));
            loadSyncKept(id);
        }, Qt::QueuedConnection);
    });
}

void AppController::confirmSyncDeletes(const QString& id, bool apply) {
    onSession([s = session_, id, apply] { s->sync()->confirmDeletes(id, apply); });
}

void AppController::openSyncPath(const QString& id, const QString& path) const {
    for (const sync::FolderConfig& c : syncFolders_)
        if (c.id == id) QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(c.path).filePath(path)));
}

void AppController::showSyncPath(const QString& id, const QString& path) const {
    for (const sync::FolderConfig& c : syncFolders_) {
        if (c.id != id) continue;
        const QString abs = QDir(c.path).filePath(path);
#if defined(Q_OS_WIN)
        if (QFileInfo::exists(abs)) {
            QProcess::startDetached(QStringLiteral("explorer"), {QStringLiteral("/select,"), QDir::toNativeSeparators(abs)});
            return;
        }
#elif defined(Q_OS_MACOS)
        if (QFileInfo::exists(abs)) {
            QProcess::startDetached(QStringLiteral("open"), {QStringLiteral("-R"), abs});
            return;
        }
#endif
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(abs).isDir() ? abs : QFileInfo(abs).absolutePath()));
    }
}

QString AppController::syncMemberName(const QString& memberId) const {
    if (identity_ && sync::memberIdOf(keyToHex(identity_->publicKey())) == memberId) return tr("This device");
    for (auto it = special_.cbegin(); it != special_.cend(); ++it)
        if (sync::memberIdOf(it.key()) == memberId) return deviceName(it.key());
    for (const sync::FolderConfig& c : syncFolders_)
        for (auto it = c.peers.cbegin(); it != c.peers.cend(); ++it)
            if (sync::memberIdOf(it.key()) == memberId) return deviceName(it.key());
    for (const PeerRecord& p : peers_.peers())
        if (!p.identityKey.isEmpty() && sync::memberIdOf(p.identityKey) == memberId) return deviceName(p.identityKey);
    return tr("Device %1…").arg(memberId.left(8));
}

void AppController::checkSyncBehind(const QString& folderId, const QVariantMap& status) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QString label;
    for (const sync::FolderConfig& c : syncFolders_)
        if (c.id == folderId) label = c.label;
    for (const QVariant& v : status.value("members").toList()) {
        const QVariantMap m    = v.toMap();
        const QString     key  = m.value("key").toString();
        const qint64      left = m.value("toSendBytes").toLongLong() + m.value("toReceiveBytes").toLongLong() +
                            m.value("toSendChanges").toLongLong() + m.value("toReceiveChanges").toLongLong();
        Behind& b = syncBehind_[folderId + QLatin1Char('|') + key];
        if (!m.value("online").toBool() || m.value("paused").toBool() || left == 0) {
            b.left  = -1;
            b.since = now;
            b.told  = false;
            continue;
        }
        if (left != b.left) {
            b.left  = left;
            b.since = now;
            continue;
        }
        if (!b.told && now - b.since >= kBehindAfterMs) {
            b.told = true;
            const QString text = tr("%1 has been behind in %2 for %3 with no progress. Check its connection, "
                                    "or whether it is paused there.")
                                     .arg(deviceName(key), label, tr("%1 min").arg((now - b.since) / 60000));
            syncEvents_.prepend(QVariantMap{{"time", QDateTime::currentDateTime().toString(Qt::ISODate)},
                                            {"folderId", folderId}, {"folder", label}, {"path", QString()},
                                            {"kind", QStringLiteral("behind")}, {"text", text}});
            while (syncEvents_.size() > kMaxSyncEvents) syncEvents_.removeLast();
            emit notify(text);
            if (syncNotifications_) emit trayMessage(label, text);
        }
    }
}

void AppController::setSyncPaused(const QString& id, bool paused) {
    for (sync::FolderConfig& c : syncFolders_) {
        if (c.id != id || c.paused == paused) continue;
        c.paused = paused;
        saveSync();
        pushSync();
        return;
    }
}

void AppController::resolveSyncConflict(const QString& id, const QString& path, const QString& choice,
                                        const QString& key) {
    onSession([s = session_, id, path, choice, key] { s->sync()->resolve(id, path, choice, key); });
}

void AppController::rescanSyncFolder(const QString& id) {
    onSession([s = session_, id] { s->sync()->rescan(id); });
}

void AppController::openSyncFolder(const QString& id) const {
    for (const sync::FolderConfig& c : syncFolders_)
        if (c.id == id) QDesktopServices::openUrl(QUrl::fromLocalFile(c.path));
}

void AppController::openSyncKept(const QString& id) {
    for (const sync::FolderConfig& c : syncFolders_) {
        if (c.id != id) continue;
        const QString kept = QDir(c.path).filePath(QLatin1String(sync::kKeptDir));
        if (QFileInfo(kept).isDir()) QDesktopServices::openUrl(QUrl::fromLocalFile(kept));
        else emit notify(tr("Nothing has been removed from %1 by syncing yet.").arg(c.label));
    }
}

void AppController::clearSyncEvents() {
    syncEvents_.clear();
    emit syncChanged();
}

QString AppController::heldText(const QString& path, const QString& reason) const {
    if (reason.startsWith(QLatin1String("clash:")))
        return tr("Not synced: its name differs only in case from %1, which is older and is synced. "
                  "Devices that ignore case can hold only one; this one syncs once %1 is gone.")
            .arg(reason.mid(6));
    const QString problem = reason.mid(5);  // after "name:"
    QString why;
    if (problem.startsWith(QLatin1String("char:")))
        why = tr("“%1” cannot be used in names on every system").arg(problem.mid(5));
    else if (problem == QLatin1String("control"))
        why = tr("its name holds a control character");
    else if (problem == QLatin1String("trailing"))
        why = tr("its name ends with a dot or a space, which Windows drops");
    else if (problem == QLatin1String("reserved"))
        why = tr("Windows keeps that name for a device");
    else if (problem == QLatin1String("long"))
        why = tr("its name is longer than 255 characters");
    else if (problem == QLatin1String("unicode"))
        why = tr("its name is written in a Unicode form some systems store differently");
    else
        why = tr("its name cannot be used");
    Q_UNUSED(path);
    return tr("Not synced: %1. Rename it to sync it.").arg(why);
}

void AppController::addSyncEvent(const QString& folderId, const QString& path, const QString& kind) {
    QString label;
    for (const sync::FolderConfig& c : syncFolders_)
        if (c.id == folderId) label = c.label;
    QString text;
    if (kind == QLatin1String("conflict"))
        text = tr("Your change to %1 conflicts with another device's. Choose which to keep.").arg(path);
    else if (kind.startsWith(QLatin1String("following:")))
        text = tr("Two other devices changed %1 differently; following %2, connected longest. You can switch.")
                   .arg(path, deviceName(kind.section(QLatin1Char(':'), 1)));
    else if (kind == QLatin1String("kept"))
        text = tr("Other devices changed %1 differently; keeping the version you have. You can switch.").arg(path);
    else if (kind == QLatin1String("waiting"))
        text = tr("Other devices changed %1 differently; waiting for one of them to connect.").arg(path);
    else if (kind == QLatin1String("blocked:changed"))
        text = tr("%1 changed here while it was being synced; looking at it again.").arg(path);
    else if (kind == QLatin1String("blocked:not_empty"))
        text = tr("Did not delete the folder %1: it holds files that are not synced.").arg(path);
    else if (kind == QLatin1String("blocked:in_the_way"))
        text = tr("Could not create %1: something else is in the way.").arg(path);
    else if (kind.startsWith(QLatin1String("held:")))
        text = path + QStringLiteral(" — ") + heldText(path, kind.mid(5));
    else if (kind == QLatin1String("blocked:clash"))
        text = tr("%1 from another device was not written: a file or folder here has the same name in "
                  "another case, and this device can hold only one.").arg(path);
    else if (kind == QLatin1String("blocked:outside"))
        text = tr("Refused %1: it would be outside the synced folder.").arg(path);
    else if (kind.startsWith(QLatin1String("deletes:")))
        text = tr("Another device removed %1 files at once. They are kept here until you choose to delete "
                  "them or keep them everywhere.").arg(kind.mid(8));
    else
        text = tr("Could not write %1.").arg(path);
    syncEvents_.prepend(QVariantMap{{"time", QDateTime::currentDateTime().toString(Qt::ISODate)},
                                    {"folderId", folderId}, {"folder", label}, {"path", path},
                                    {"kind", kind.section(QLatin1Char(':'), 0, 0)}, {"text", text}});
    while (syncEvents_.size() > kMaxSyncEvents) syncEvents_.removeLast();
    const bool problem = kind == QLatin1String("conflict") || kind.startsWith(QLatin1String("held:")) ||
                         kind.startsWith(QLatin1String("deletes:"));
    if (kind == QLatin1String("conflict") || kind.startsWith(QLatin1String("following:")) ||
        kind.startsWith(QLatin1String("deletes:")))
        emit notify(tr("%1: %2").arg(label, text));
    if (problem && syncNotifications_) emit trayMessage(label, text);
    emit syncChanged();
}

void AppController::appendLog(const QString& line) {
    qInfo().noquote() << "[session]" << line;
    log_.push_back(line);
    while (log_.size() > kMaxLogLines) log_.pop_front();
}

}  // namespace ucd


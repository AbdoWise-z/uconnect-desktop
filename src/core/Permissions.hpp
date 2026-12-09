#pragma once
// Permissions this device can grant to others, each with a unique, stable
// name ("<service>.<action>"). The UI is built from this table, so adding a
// permission is one entry here plus the check where the action is served.

#include <vector>

#include <QSet>
#include <QString>
#include <QVariantList>

namespace ucd {

namespace perm {
inline const QString StorageObserve  = QStringLiteral("storage.observe");
inline const QString StorageRead     = QStringLiteral("storage.read");
inline const QString StorageWrite    = QStringLiteral("storage.write");
inline const QString StorageUpload   = QStringLiteral("storage.upload");
inline const QString CameraView      = QStringLiteral("camera.view");
inline const QString CameraDirect    = QStringLiteral("camera.direct");
inline const QString ScreenView      = QStringLiteral("screen.view");
inline const QString ScreenDirect    = QStringLiteral("screen.direct");
inline const QString ControlInput    = QStringLiteral("control.input");
inline const QString ControlDirect   = QStringLiteral("control.direct");
inline const QString DisplayShow     = QStringLiteral("display.show");
inline const QString DisplayDirect   = QStringLiteral("display.direct");
inline const QString ForwardConnect  = QStringLiteral("forward.connect");
inline const QString SyncOffer       = QStringLiteral("sync.offer");
inline const QString SyncReceive     = QStringLiteral("sync.receive");
}  // namespace perm

struct PermissionInfo {
    QString id;
    QString service;      // as in Hello's service names
    QString label;        // short, shown next to a checkbox
    QString description;  // one sentence: what the other device can do
    bool    available;    // false while the action itself does not exist yet
    bool    sensitive = false;  // camera, screen, control, display: warned about when granted widely
    // Granted through a device's special rules only: network rules and the
    // defaults never give it, whatever they list.
    bool    specialOnly = false;
};

const std::vector<PermissionInfo>& permissionTable();
bool                               isKnownPermission(const QString& id);
bool                               isSensitivePermission(const QString& id);
bool                               isSpecialOnlyPermission(const QString& id);

// The table for QML: a list of maps with the fields above.
QVariantList permissionsForQml();

using PermissionSet = QSet<QString>;
// `permissions` without ids this version does not know.
PermissionSet knownPermissions(const PermissionSet& permissions);

}  // namespace ucd

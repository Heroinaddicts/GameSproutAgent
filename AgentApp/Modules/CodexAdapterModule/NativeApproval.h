#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace NativeApproval {
struct Offer {
    QString kind, action, reason;
    QJsonObject permissions;
    QJsonArray availableDecisions;
    QJsonObject reply(QString decision) const;
};

Offer describe(const QString& method, const QJsonObject& params, const QJsonArray& fileChanges);
QString patchTargets(const QJsonArray& changes);
}

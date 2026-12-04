#include "NativeApproval.h"

#include <QJsonDocument>
#include <QStringList>

namespace NativeApproval {
namespace {
QString format(const QJsonObject& object) {
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Indented)).trimmed();
}
}

QString patchTargets(const QJsonArray& changes) {
    QStringList targets;
    for (const auto& value : changes) {
        const auto change = value.toObject();
        const auto kind = change["kind"].toObject();
        const auto type = kind["type"].toString();
        const auto path = change["path"].toString();
        if (path.isEmpty() || (type != "add" && type != "delete" && type != "update")) return {};
        auto line = type + " " + path;
        const auto move = kind["move_path"].toString(kind["movePath"].toString());
        if (!move.isEmpty()) line += QStringLiteral(" → ") + move;
        targets << line;
    }
    return targets.join('\n');
}

Offer describe(const QString& method, const QJsonObject& p, const QJsonArray& fileChanges) {
    Offer offer;
    QStringList details;
    if (const auto reason = p["reason"].toString(); !reason.isEmpty()) details << reason;
    if (method == "item/permissions/requestApproval") {
        offer.kind = "permission";
        const auto requested = p["permissions"].toObject();
        for (auto it = requested.begin(); it != requested.end(); ++it) {
            if (it.key() != "network" && it.key() != "fileSystem") return offer;
            if (it.value().isNull()) continue;
            if (!it.value().isObject()) return offer;
            if (!it.value().toObject().isEmpty()) offer.permissions.insert(it.key(),it.value());
        }
        if (!offer.permissions.isEmpty()) {
            offer.action = QStringLiteral("本回合的附加权限");
            details << format(offer.permissions);
        }
    } else if (method == "item/fileChange/requestApproval") {
        offer.kind = "fileChange";
        offer.action = patchTargets(fileChanges);
        for (const auto& change : fileChanges)
            details << change.toObject()["path"].toString() + "\n" + change.toObject()["diff"].toString();
        if (!p["grantRoot"].toString().isEmpty())
            details << QStringLiteral("请求涉及的目录：") + p["grantRoot"].toString();
    } else {
        const auto network = p["networkApprovalContext"].toObject();
        offer.kind = network.isEmpty() ? "command" : "network";
        const auto kind = p["kind"].toString("command");
        if (kind != "command" && kind != "humanCommand" && kind != "writeStdin") return offer;
        offer.availableDecisions = p["availableDecisions"].toArray();
        if (!p["availableDecisions"].isNull() && p.contains("availableDecisions") &&
            !offer.availableDecisions.contains("accept")) return offer;
        offer.action = p["command"].toString();
        if (!network.isEmpty()) {
            if (network["host"].toString().isEmpty()) { offer.action.clear(); return offer; }
            if (offer.action.isEmpty()) offer.action = QStringLiteral("访问 ") + network["host"].toString();
            details << QStringLiteral("网络目标") + "\n" + format(network);
        }
        if (kind == "writeStdin") details << QStringLiteral("向已有终端发送输入。");
        if (!p["additionalPermissions"].toObject().isEmpty())
            details << QStringLiteral("额外权限") + "\n" + format(p["additionalPermissions"].toObject());
    }
    offer.reason = details.join("\n\n");
    return offer;
}

QJsonObject Offer::reply(QString decision) const {
    if (kind == "permission")
        return {{"permissions", decision == "accept" ? permissions : QJsonObject{}}, {"scope", "turn"}};
    if (decision == "decline" && !availableDecisions.isEmpty() && !availableDecisions.contains("decline"))
        decision = "cancel";
    return {{"decision",decision}};
}
}

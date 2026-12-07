#pragma once

#include "ICollaborationModule.h"
#include "ISessionModule.h"
#include <QJsonObject>

// Bound from the scheduler for one authenticated turn. The request can move on to
// another owner or revision while that turn is still emitting tool calls.
struct DispatchToolScope {
    qint64 number = 0;
    int revision = 0;
    QString kind, turnId;
    int expectedDelivery = 0;
    bool inspected = false;

    void Bind(const AgentCollaborationWork& work, const QList<CollaborationRequest>& requests) {
        number = work.number;
        revision = work.revision;
        kind = work.kind;
        turnId = work.turnId;
        expectedDelivery = 0;
        inspected = false;
        if (kind != "review") return;
        for (const auto& request : requests) {
            if (request.number != number) continue;
            for (const auto& event : request.history) {
                if (event.revision == revision && event.action == "deliver") {
                    expectedDelivery = event.deliveryVersion;
                    return;
                }
            }
        }
    }

    void ObserveDelivery(qint64 request, int version) {
        if (request == number && version > 0 && version == expectedDelivery) inspected = true;
    }

    bool OwnsAction(const QString& action) const {
        return (kind == "execute" && action == "deliver") ||
               (kind == "review" && (action == "return" || action == "sign"));
    }

    struct Target { qint64 number; int revision; };
    Target ResolveTarget(const QString& action, const QJsonObject& arguments) const {
        const bool bound = number > 0 && OwnsAction(action);
        const auto ticket = arguments.value("number");
        const auto version = arguments.value("revision");
        return {bound && ticket.isUndefined() ? number : ticket.toInteger(-1),
                bound && version.isUndefined() ? revision : version.toInt(-1)};
    }

    QString Check(const QString& action, qint64 request, int requestRevision) const {
        if (!number) return {};
        // Create has no target ticket number or revision. The host supplies
        // this executing ticket as its parent after authenticating the caller.
        if (kind == "execute" && action == "create" && request == -1 && requestRevision == -1) return {};
        if (!OwnsAction(action) || request != number || requestRevision != revision)
            return QStringLiteral("本自动回合仅处理工单 #%1 修订 %2，允许操作：%3。可用收件箱查阅其他工单。")
                .arg(number).arg(revision).arg(kind == "execute" ? QStringLiteral("交付或发起依赖工单") : QStringLiteral("签收或退回"));
        if (action == "sign" && !expectedDelivery)
            return QStringLiteral("工单 #%1 的修订 %2 缺少可核对的版本交付记录。").arg(number).arg(revision);
        if (action == "sign" && !inspected)
            return QStringLiteral("签收前请用 collaboration_inbox 查阅工单 #%1 的本次交付 R%2，核对交付说明、文件和验收结果。")
                .arg(number).arg(expectedDelivery);
        return {};
    }
};

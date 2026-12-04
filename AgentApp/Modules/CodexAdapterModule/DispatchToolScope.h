#pragma once

#include "ICollaborationModule.h"
#include "ISessionModule.h"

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

    QString Check(const QString& action, qint64 request, int requestRevision) const {
        if (!number) return {};
        const bool allowed = (kind == "execute" && action == "deliver") ||
                             (kind == "review" && (action == "return" || action == "sign"));
        if (!allowed || request != number || requestRevision != revision)
            return QStringLiteral("本自动回合仅处理工单 #%1 修订 %2，允许操作：%3。可用收件箱查阅其他工单。")
                .arg(number).arg(revision).arg(kind == "execute" ? QStringLiteral("交付") : QStringLiteral("签收或退回"));
        if (action == "sign" && !expectedDelivery)
            return QStringLiteral("工单 #%1 的修订 %2 缺少可核对的版本交付记录。").arg(number).arg(revision);
        if (action == "sign" && !inspected)
            return QStringLiteral("签收前请用 collaboration_inbox 查阅工单 #%1 的本次交付 R%2，核对交付说明、文件和验收结果。")
                .arg(number).arg(expectedDelivery);
        return {};
    }
};

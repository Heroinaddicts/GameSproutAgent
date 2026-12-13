#pragma once

#include "ICollaborationModule.h"
#include "ISessionModule.h"

namespace CollaborationPresentation {
inline QString state(const QString& status) {
    if (status == "open") return QStringLiteral("待接单");
    if (status == "accepted") return QStringLiteral("已接单");
    if (status == "delivered") return QStringLiteral("待签收");
    if (status == "returned") return QStringLiteral("待修订");
    if (status == "signed") return QStringLiteral("已签收");
    if (status == "withdrawn") return QStringLiteral("已撤回");
    return status;
}

inline QString action(const QString& value) {
    if (value == "create") return QStringLiteral("发起");
    if (value == "accept") return QStringLiteral("接单");
    if (value == "deliver") return QStringLiteral("交付");
    if (value == "return") return QStringLiteral("退回");
    if (value == "reopen") return QStringLiteral("签收后返修");
    if (value == "sign") return QStringLiteral("签收");
    if (value == "withdraw") return QStringLiteral("撤回");
    if (value == "ack") return QStringLiteral("确认收到");
    if (value == "resume") return QStringLiteral("复核并解锁调试");
    if (value == "sync") return QStringLiteral("同步规格");
    if (value == "archive") return QStringLiteral("归档变更");
    return value;
}

inline QString direction(const CollaborationRequest& r, const QString& actor) {
    return r.requesterId == actor ? QStringLiteral("发出") : QStringLiteral("收到");
}

inline bool unread(const CollaborationRequest& r, const QString& actor) {
    for (const auto& event : r.history)
        if (event.actorId != actor && !event.received) return true;
    return false;
}

inline QString workLabel(const AgentCollaborationWork& work) {
    const bool review = work.kind == "review";
    if (work.phase == "queued") return review ? QStringLiteral("排队验收") : QStringLiteral("排队执行");
    if (work.phase == "starting") return review ? QStringLiteral("启动验收回合") : QStringLiteral("启动执行回合");
    if (work.phase == "running") return review ? QStringLiteral("正在验收") : QStringLiteral("正在执行");
    if (work.phase == "waiting") return QStringLiteral("等待依赖工单");
    if (work.phase == "blocked") {
        if (work.userStopped) return QStringLiteral("用户已停止");
        if (work.turnId.isEmpty()) return review ? QStringLiteral("验收启动受阻") : QStringLiteral("执行启动受阻");
        return review ? QStringLiteral("验收受阻") : QStringLiteral("执行受阻");
    }
    return work.phase;
}

inline QString requestState(const CollaborationRequest& r, const QList<AgentCollaborationWork>& work) {
    auto label = state(r.status);
    if (r.deliveryVersion) label = QStringLiteral("R%1 %2").arg(r.deliveryVersion).arg(label);
    if (r.status == "signed" || r.status == "withdrawn") return label;
    for (const auto& w : work) {
        if (w.number == r.number && w.revision == r.revision)
            return workLabel(w) + QStringLiteral(" · ") + label;
    }
    return label;
}
}

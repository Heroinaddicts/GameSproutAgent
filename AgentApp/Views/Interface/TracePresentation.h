#pragma once
#include "AgentPresentation.h"
#include "IAgentHistory.h"

namespace TracePresentation {
inline QString state(const QString& status) {
    if (status.isEmpty()) return QStringLiteral("状态未记录");
    if (status == "completed") return QStringLiteral("本轮已结束");
    return AgentPresentation::state(status);
}
struct Overview { QString status, result; qint64 ticket = 0; };
inline Overview overview(const QList<AgentTraceEvent>& events) {
    Overview view;
    QSet<qint64> rejected;
    qint64 assigned = 0;
    for (const auto& e : events) {
        if (e.kind=="state") view.status=e.itemId;
        // An inbox lookup is a reference, not a change of assignment.
        if (e.kind=="state" && e.itemId=="running" && e.ticket) assigned=e.ticket;
        if (e.ticket && !e.action.isEmpty()) view.ticket=e.ticket;
        if (e.kind!="tool-result") continue;
        if (e.outcome=="error" && e.action=="deliver") {
            rejected.insert(e.ticket);
            view.result=QStringLiteral("工单 #%1 交付失败").arg(e.ticket);
        } else if (e.outcome=="delivered") {
            view.result=(rejected.contains(e.ticket) ? QStringLiteral("工单 #%1 修正后交付成功") :
                                                        QStringLiteral("工单 #%1 已交付")).arg(e.ticket);
        }
    }
    if (assigned) view.ticket=assigned;
    return view;
}
}

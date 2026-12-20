#pragma once
#include "AgentPresentation.h"
#include "IAgentHistory.h"
#include "ProjectToolPresentation.h"
#include "SessionErrorText.h"
#include <QJsonDocument>

namespace TracePresentation {
inline QString toolAction(const AgentTraceEvent& start) {
    auto target=start.toolTarget;
    if (start.ticket) target["number"]=start.ticket;
    if (!start.action.isEmpty()) target["action"]=start.action;
    return ProjectToolPresentation::action(start.text,target);
}

inline QString failureReason(const QString& receipt) {
    const int line=receipt.indexOf('\n');
    const QString body=receipt.left(line).endsWith(QStringLiteral(" ×")) ? receipt.mid(line+1).trimmed() : receipt.trimmed();
    const auto json=QJsonDocument::fromJson(body.toUtf8()).object();
    if (json["error"].isObject()) return sessionErrorText(body).simplified().left(160);
    if (json["message"].isString()) return sessionErrorText(json["message"].toString()).simplified().left(160);
    if (json["exit_code"].isDouble()) return QStringLiteral("退出码 %1").arg(json["exit_code"].toInt());
    if (body.startsWith('{') || body.startsWith("[{")) return {};
    return sessionErrorText(body).section('\n',0,0).simplified().left(160);
}
inline QString state(const QString& status) {
    if (status.isEmpty()) return QStringLiteral("状态未记录");
    if (status == "completed") return QStringLiteral("本轮已结束");
    return AgentPresentation::state(status);
}
struct Overview {
    QString status, result;
    qint64 ticket = 0;
    QSet<qint64> rejected;
    bool assigned = false;

    void observe(const AgentTraceEvent& e) {
        if (e.kind=="state") status=e.itemId;
        // An inbox lookup is a reference, not a change of assignment.
        if (e.kind=="state" && e.itemId=="running" && e.ticket) {
            assigned=true;
            ticket=e.ticket;
        } else if (!assigned && e.ticket && !e.action.isEmpty()) ticket=e.ticket;
        if (e.kind!="tool-result") return;
        if (e.outcome=="error" && e.action=="deliver") {
            rejected.insert(e.ticket);
            result=QStringLiteral("工单 #%1 交付失败").arg(e.ticket);
        } else if (e.outcome=="delivered") {
            result=(rejected.contains(e.ticket) ? QStringLiteral("工单 #%1 修正后交付成功") :
                                                   QStringLiteral("工单 #%1 已交付")).arg(e.ticket);
        }
    }
};
inline bool ended(const QString& status) {
    return status=="completed" || status=="failed" || status=="interrupted" || status=="cancelled" || status=="stopped";
}
inline Overview overview(const QList<AgentTraceEvent>& events) {
    Overview view;
    for (const auto& event : events) view.observe(event);
    return view;
}
}

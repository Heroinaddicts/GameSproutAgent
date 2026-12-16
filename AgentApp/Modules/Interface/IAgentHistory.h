#pragma once

#include "ReaViews.h"
#include "../Shared/DocumentLimits.h"
#include <QList>
#include <QHash>
#include <QJsonObject>
#include <QJsonArray>
#include <QString>
#include <QStringList>
#include <QSet>
#include <functional>
#include <algorithm>
#include <optional>

// A main agent has an empty taskId. Child thread/turn IDs are never used as parent IDs.
struct AgentTraceRef {
    QString sessionId, parentThreadId, parentTurnId, taskId;
    bool operator==(const AgentTraceRef&) const = default;
};
struct AgentTraceEvent {
    qint64 sequence = 0, observedMs = 0;
    QString taskId, kind, itemId, text;
    qint64 ticket = 0;
    QString action, outcome;
    QJsonObject toolTarget;
    bool operator==(const AgentTraceEvent&) const = default;
};
// Target metadata for display. File contents and replacement text belong to the tool receipt.
inline QJsonObject AgentToolTarget(const QJsonObject& args) {
    QJsonObject target;
    for (const auto key : {"path","root","cwd","system","mode","query","pattern","next","title","peer","action","start_line","number"}) {
        const auto v=args.value(key);
        if (v.isString()) target.insert(key,v.toString().left(1024));
        else if (v.isDouble()) target.insert(key,v);
    }
    const auto part = args.value("part").toInt();
    if (part >= 1 && part <= DocumentLimits::MaxParts && args.value("final").isBool() &&
        args.value("path").toString().startsWith("@output/")) {
        target["part"] = part;
        target["final"] = args.value("final");
    }
    const auto view=args.value("view").toString();
    if (!view.isEmpty() && !ReaViews::label(view).isEmpty()) {
        target["view"]=view;
        target.remove("query");
        if (ReaViews::needsOther(view) && args.value("other").isString())
            target["other"]=args.value("other").toString().left(1024);
    }
    if (args.value("command").isString()) {
        const auto first=args["command"].toString().simplified().section(' ',0,0);
        if (!first.isEmpty() && first.size()<=80 && std::all_of(first.begin(),first.end(),[](QChar c){
                return c.isLetterOrNumber() || QStringLiteral("./_:-\\").contains(c);
            })) target["program"]=first;
    }
    if (args.value("tasks").isArray()) target["taskCount"]=args["tasks"].toArray().size();
    return target;
}
struct AgentTraceTurn {
    AgentTraceRef root;
    qint64 startedMs = 0;
};
struct AgentTracePage {
    QList<AgentTraceTurn> turns;
    bool hasEarlier = false;
};
struct AgentTraceNode {
    QString taskId, title, status, activity;
};
class IAgentHistory {
public:
    virtual ~IAgentHistory() = default;
    virtual QList<AgentTraceTurn> Turns(const QString& sessionId) const = 0;
    // Only the local, already received projection. Never infer execution or
    // native cursor state from an empty page. The anchor is exclusive.
    // Empty beforeTurnId selects the latest page, returned oldest first.
    virtual AgentTracePage TurnPage(const QString& sessionId, const QString& threadId,
                                    const QString& beforeTurnId = {}, int limit = 50) const = 0;
    virtual std::optional<AgentTraceTurn> FindTurn(const AgentTraceRef& ref) const = 0;
    // Host-only output-limit recovery. At most three public progress items,
    // each bounded to 600 characters, from a loaded native assignment.
    // Missing, conflicting or child identities never supply recovery context.
    virtual QStringList PublicProgress(const AgentTraceRef& root, qint64 ticket) const = 0;
    virtual QList<AgentTraceNode> Agents(const AgentTraceRef& turn, qint64 through = -1) const = 0;
    virtual QList<AgentTraceEvent> Timeline(const AgentTraceRef& actor, qint64 through = -1) const = 0;
    virtual quint64 SubscribeTrace(std::function<void(const AgentTraceRef&)> callback) = 0;
    virtual void UnsubscribeTrace(quint64 id) = 0;

    // Both projections read only already available events. Native page
    // completion signals the view through SubscribeTrace.
    QList<AgentTraceNode> DisplayAgents(const AgentTraceRef& turn, qint64 through = -1) const {
        return Agents(turn, through);
    }
    QList<AgentTraceEvent> DisplayTimeline(const AgentTraceRef& actor, qint64 through = -1) const {
        return Timeline(actor, through);
    }
};
// Producer capability. Views request only IAgentHistory.
class IAgentTraceWriter {
public:
    virtual ~IAgentTraceWriter() = default;
    // Live and recovered native items share one in-memory projection. The
    // native provider owns durable messages, summaries and tool bodies.
    virtual void Observe(const AgentTraceRef& actor, const QString& kind, const QString& itemId,
                         const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1,
                         const QJsonObject& toolTarget={}) = 0;
};

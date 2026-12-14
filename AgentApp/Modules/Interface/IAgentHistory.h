#pragma once

#include "ReaViews.h"
#include <QList>
#include <QHash>
#include <QJsonObject>
#include <QJsonArray>
#include <QString>
#include <QSet>
#include <functional>
#include <algorithm>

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
    if (part >= 1 && part <= 64 && args.value("final").isBool() && args.value("path").toString().startsWith("@output/")) {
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
struct AgentTraceNode {
    QString taskId, title, status, activity;
};
class IAgentHistory {
public:
    virtual ~IAgentHistory() = default;
    virtual QList<AgentTraceTurn> Turns(const QString& sessionId) const = 0;
    virtual QList<AgentTraceNode> Agents(const AgentTraceRef& turn, qint64 through = -1) const = 0;
    virtual QList<AgentTraceEvent> Timeline(const AgentTraceRef& actor, qint64 through = -1) const = 0;
    virtual quint64 SubscribeTrace(std::function<void(const AgentTraceRef&)> callback) = 0;
    virtual void UnsubscribeTrace(quint64 id) = 0;

    // UI projections never open a snapshot on the caller's thread. A cold
    // projection is empty until SubscribeTrace signals the requested actor.
    QList<AgentTraceNode> DisplayAgents(const AgentTraceRef& turn, qint64 through = -1) const {
        return ReadyForDisplay(turn) ? Agents(turn, through) : QList<AgentTraceNode>{};
    }
    QList<AgentTraceEvent> DisplayTimeline(const AgentTraceRef& actor, qint64 through = -1) const {
        return ReadyForDisplay(actor) ? Timeline(actor, through) : QList<AgentTraceEvent>{};
    }
private:
    virtual bool ReadyForDisplay(const AgentTraceRef&) const = 0;
};
// Producer capability. Views request only IAgentHistory.
class IAgentTraceWriter {
public:
    virtual ~IAgentTraceWriter() = default;
    virtual QSet<QString> RestoreRollout(const QString& session, const QString& thread, const QString& path) = 0;
    // The transport can parse a rollout off-thread. Only the owner merges it with live events.
    virtual QSet<QString> ImportRollout(const QString& session, const QString& thread,
                                        const QHash<QString,QList<AgentTraceEvent>>& records) = 0;
    virtual void Observe(const AgentTraceRef& actor, const QString& kind, const QString& itemId,
                         const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1,
                         const QJsonObject& toolTarget={}) = 0;
};

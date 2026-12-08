#pragma once

#include <QList>
#include <QString>
#include <QSet>
#include <functional>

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
    bool operator==(const AgentTraceEvent&) const = default;
};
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
};
// Producer capability. Views request only IAgentHistory.
class IAgentTraceWriter {
public:
    virtual ~IAgentTraceWriter() = default;
    virtual QSet<QString> RestoreRollout(const QString& session, const QString& thread, const QString& path) = 0;
    virtual void Observe(const AgentTraceRef& actor, const QString& kind, const QString& itemId,
                         const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1) = 0;
};

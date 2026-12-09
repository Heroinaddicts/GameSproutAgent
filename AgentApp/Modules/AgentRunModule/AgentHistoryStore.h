#pragma once
#include "IAgentHistory.h"
#include <QHash>
#include <QMap>

class AgentHistoryStore : public IAgentHistory, public IAgentTraceWriter {
public:
    bool OpenHistory(const QString& directory);
    QSet<QString> RestoreRollout(const QString& session, const QString& thread, const QString& path) override;
    void Observe(const AgentTraceRef&, const QString& kind, const QString& itemId, const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1, const QJsonObject& toolTarget={}) override;
    QList<AgentTraceTurn> Turns(const QString& sessionId) const override;
    QList<AgentTraceNode> Agents(const AgentTraceRef&, qint64 through) const override;
    QList<AgentTraceEvent> Timeline(const AgentTraceRef&, qint64 through) const override;
    quint64 SubscribeTrace(std::function<void(const AgentTraceRef&)> callback) override;
    void UnsubscribeTrace(quint64 id) override { observers_.remove(id); }

private:
    struct Turn {
        AgentTraceTurn info;
        QList<AgentTraceEvent> events;
    };
    bool Commit(const QString& id, const Turn& turn, const AgentTraceRef& changed);
    QHash<QString, Turn> turns_;
    QString historyDirectory_;
    QMap<quint64, std::function<void(const AgentTraceRef&)>> observers_;
    quint64 nextObserver_ = 0;
};

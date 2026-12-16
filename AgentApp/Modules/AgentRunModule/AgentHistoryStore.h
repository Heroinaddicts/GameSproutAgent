#pragma once
#include "IAgentHistory.h"
#include <QHash>
#include <QMap>
#include <QSet>

class AgentHistoryStore : public IAgentHistory, public IAgentTraceWriter {
public:
    void ResetHistory();
    void Observe(const AgentTraceRef&, const QString& kind, const QString& itemId, const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1, const QJsonObject& toolTarget={}) override;
    QList<AgentTraceTurn> Turns(const QString& sessionId) const override;
    AgentTracePage TurnPage(const QString&, const QString&, const QString& beforeTurnId = {}, int limit = 50) const override;
    std::optional<AgentTraceTurn> FindTurn(const AgentTraceRef&) const override;
    QStringList PublicProgress(const AgentTraceRef& root, qint64 ticket) const override;
    QList<AgentTraceNode> Agents(const AgentTraceRef&, qint64 through) const override;
    QList<AgentTraceEvent> Timeline(const AgentTraceRef&, qint64 through) const override;
    quint64 SubscribeTrace(std::function<void(const AgentTraceRef&)> callback) override;
    void UnsubscribeTrace(quint64 id) override { observers_.remove(id); }

private:
    using TurnKey = QPair<QString,QPair<QString,QString>>; // session, thread, turn
    using EventKey = QPair<QString,QPair<QString,QString>>; // actor, kind, item
    struct Turn {
        AgentTraceTurn info;
        QList<AgentTraceEvent> events;
        QHash<EventKey,qsizetype> positions;
        bool hasHeader = false;
        bool indexed = false;
        qint64 assignment = 0;
    };
    static TurnKey Key(const AgentTraceRef& ref) {
        return {ref.sessionId,{ref.parentThreadId,ref.parentTurnId}};
    }
    const Turn* Find(const AgentTraceRef& ref) const;
    void Notify(const AgentTraceRef&) const;
    void Commit(Turn& turn, const AgentTraceRef& changed, bool reindex);
    QHash<TurnKey, Turn> turns_;
    using TurnIndex = QMap<QPair<qint64,QString>,TurnKey>; // (start, native turn id) -> identity
    QHash<QString,QHash<QString,TurnIndex>> threadTurns_;
    mutable QHash<QString, QList<AgentTraceTurn>> orderedTurns_;
    QMap<quint64, std::function<void(const AgentTraceRef&)>> observers_;
    quint64 nextObserver_ = 0;
};

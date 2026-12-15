#pragma once
#include "IAgentHistory.h"
#include "AgentHistoryJournal.h"
#include <QHash>
#include <QMap>
#include <QThreadPool>
#include <memory>

class AgentHistoryStore : public IAgentHistory, public IAgentTraceWriter {
public:
    ~AgentHistoryStore() override;
    bool OpenHistory(const QString& directory, bool isolateDamaged = false);
    bool FlushHistory();
    bool CloseHistory();
    QSet<QString> RestoreRollout(const QString& session, const QString& thread, const QString& path) override;
    QSet<QString> ImportRollout(const QString& session, const QString& thread,
                                const QHash<QString,QList<AgentTraceEvent>>& records) override;
    void Observe(const AgentTraceRef&, const QString& kind, const QString& itemId, const QString& text, qint64 ticket=0, const QString& action={}, const QString& outcome={}, qint64 eventMs=-1, const QJsonObject& toolTarget={}) override;
    QList<AgentTraceTurn> Turns(const QString& sessionId) const override;
    QList<AgentTraceNode> Agents(const AgentTraceRef&, qint64 through) const override;
    QList<AgentTraceEvent> Timeline(const AgentTraceRef&, qint64 through) const override;
    quint64 SubscribeTrace(std::function<void(const AgentTraceRef&)> callback) override;
    void UnsubscribeTrace(quint64 id) override { observers_.remove(id); }

protected:
    const HistoryFiles::Isolation& HistoryIssues() const { return historyIssues_; }

private:
    using Turn = AgentHistoryJournal::Turn;
    Turn* Find(const QString& id) const;
    void Quarantine(const QString& id) const;
    bool ReadyForDisplay(const AgentTraceRef&) const override;
    void Notify(const AgentTraceRef&) const;
    void Commit(const QString& id, Turn& turn, const AgentTraceRef& changed, bool snapshot);
    mutable HistoryFiles::Isolation historyIssues_;
    bool isolateDamaged_ = false;
    mutable QHash<QString, Turn> turns_;
    QHash<QString, QSet<QString>> sessionTurns_;
    mutable QHash<QString, QList<AgentTraceTurn>> orderedTurns_;
    mutable QHash<QString, QSet<QString>> displayWaiters_;
    mutable QThreadPool readers_;
    std::unique_ptr<QObject> displayContext_;
    using EventKey = QPair<QString,QPair<QString,QString>>; // actor, kind, item
    QHash<QString,QHash<EventKey,qsizetype>> positions_;
    std::unique_ptr<AgentHistoryJournal> writer_;
    QString historyDirectory_;
    QMap<quint64, std::function<void(const AgentTraceRef&)>> observers_;
    quint64 nextObserver_ = 0;
};

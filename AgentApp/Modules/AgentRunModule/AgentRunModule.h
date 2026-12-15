#pragma once

#include "Header.h"
#include "AgentHistoryStore.h"
#include <QHash>

class IProjectModule;
class IToolRunModule;

class AgentRunModule final : public IAgentRunModule, public AgentHistoryStore, public IAgentTaskRecovery {
private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void Release(AgentApp::AgentModuleApi* api) noexcept override;
    bool Begin(const AgentTaskRecord& task, AgentRunRecord& run, QString& error) override;
    bool Update(const QString& id, const QString& thread, const QString& turn,
                const QString& status, const QString& activity, QString& error) override;
    bool StopFailed(const QString& id, const QString& activity, QString& error) override;
    bool Finish(const QString& id, const QString& status, const QString& result, QString& error,
                const QJsonObject& receipt) override;
    QList<AgentRunRecord> Records(const QString& sessionId) const override;
    QStringList TaskRecoveryWarnings() const override;
    QList<AgentTraceEvent> Timeline(const AgentTraceRef& actor, qint64 through) const override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool Load();
    void RecordHistory(const AgentRunRecord&, const AgentTaskRecord&);
    bool Store(AgentRunRecord record, QString& error, bool restoring = false);
    IProjectModule* projects_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    QString directory_;
    QHash<QString, AgentRunRecord> records_;
    HistoryFiles::Isolation runIssues_;
    QHash<QString, QList<QString>> sessionRuns_;
    mutable QHash<QString, QList<AgentRunRecord>> orderedRuns_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

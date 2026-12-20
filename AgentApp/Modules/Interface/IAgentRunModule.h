#pragma once

#include "IAgentTaskModule.h"

struct AgentRunRecord {
    QString id, taskId, sessionId, parentThreadId, threadId, turnId;
    // For a bound delegation, result is a live presentation reconstructed
    // from the bounded receipt on restart. The receipt is the replay identity.
    QString status, activity, result;
    qint64 startedMs = 0, updatedMs = 0;
    QJsonObject receipt;
    bool AwaitingLaunch() const {
        return status == "queued" && threadId.isEmpty() && turnId.isEmpty() && receipt.isEmpty();
    }
};

class IAgentRunModule : public AgentApp::IAgentModule {
public:
    // Begin returns the original run, including its terminal state, on replay.
    virtual bool Begin(const AgentTaskRecord& task, AgentRunRecord& run, QString& error) = 0;
    // Empty thread / turn keeps the previous binding. A bound identifier cannot change.
    virtual bool Update(const QString& runId, const QString& threadId, const QString& turnId,
                        const QString& status, const QString& activity, QString& error) = 0;
    // The execution backend explicitly rejected an interrupt; ordinary late activity cannot reopen a stop.
    virtual bool StopFailed(const QString& runId, const QString& activity, QString& error) = 0;
    virtual bool Finish(const QString& runId, const QString& status, const QString& result, QString& error,
                        const QJsonObject& receipt = {}) = 0;
    virtual QList<AgentRunRecord> Records(const QString& sessionId) const = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    // Live only, after the first durable Finish and ordinary change notifications.
    // Cold recovery and idempotent replay do not produce a second terminal event.
    virtual quint64 SubscribeTerminal(std::function<void(const AgentRunRecord&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;
};

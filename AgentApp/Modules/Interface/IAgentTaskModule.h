#pragma once

#include "IToolRunModule.h"
#include <QStringList>

// Optional host diagnostics on AgentTaskModule and AgentRunModule. Never expose
// filenames, task input, receipts, or model output through these messages.
class IAgentTaskRecovery {
public:
    virtual ~IAgentTaskRecovery() = default;
    virtual QStringList TaskRecoveryWarnings() const = 0;
};

struct AgentTaskSpec {
    QString title, goal, scope, input, acceptance, kind;
    int budgetTokens = 8192;
    // Host-supplied restriction inherited before queuing. Never grants
    // execution to a read-only child or permits an unrestricted command.
    bool verificationOnly = false;
    bool operator==(const AgentTaskSpec&) const = default;
};

struct AgentTaskRecord {
    QString id, sessionId, parentThreadId, parentTurnId, callId;
    AgentTaskSpec spec;
    QString cwd;
    qint64 createdMs = 0;
};

class IAgentTaskModule : public AgentApp::IAgentModule {
public:
    // The caller supplies a distinct slot in callId for each child of a batched tool call.
    // A duplicate with the original specification returns the same task and created=false.
    virtual bool Create(const ProjectToolCall& owner, const AgentTaskSpec& spec, AgentTaskRecord& task,
                        bool& created, QString& error) = 0;
    virtual QList<AgentTaskRecord> Records(const QString& sessionId) const = 0;
    virtual QStringList SessionIds() const = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;
};

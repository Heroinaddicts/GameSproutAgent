#pragma once
#include "AgentLauncherApi.h"
#include <QJsonObject>
#include <QString>

enum class AgentContextRole { ProjectLead, ComponentLead, Reader, Tester, Guardian };

inline AgentContextRole ChildContextRole(const QString& kind) {
    return kind == "test" ? AgentContextRole::Tester : AgentContextRole::Reader;
}
inline QString GuardianContextId(const QString& agentId) { return "guardian/" + agentId; }

// Absolute task totals from the relay. Separate from the latest context measurement
// and the number of preflight decisions. Missing values must not be reported as zero.
struct AgentTaskUsage {
    qint64 requests = -1;
    qint64 input = -1;
    qint64 cached = -1;
    qint64 output = -1;
    qint64 costNanoCny = -1;
    qint64 dailyCostNanoCny = -1;
    qint64 retries = -1;
    qint64 unknownRequests = 0;
    // Reservations without a confirmed price, separate from reported spending.
    qint64 heldNanoCny = 0;
    qint64 dailyHeldNanoCny = 0;
};

struct ContextBudgetSnapshot {
    int targetTokens = 131072;
    int effectiveTokens = 131072;
    int reserveTokens = 4096;
    // -1 means the latest request has no count. Output is known only from response usage.
    int lastInputTokens = -1;
    int lastOutputTokens = -1;
    QString preflightCountLabel;
    int previousReportedInput = -1;
    int previousReportedOutput = -1;
    int requests = 0;
    bool lastRejected = false;
    bool usesFallbackCapacity = false;
    QString lastDecision;
    AgentTaskUsage taskUsage;
    QString recovery;
    bool recoveryFormatPassed = false; // Prior response validation only, never proof of tool execution.
    bool hasBinding = false; // A role default is not historical task usage.
};

class IContextBudgetModule : public AgentApp::IAgentModule {
public:
    using Ready = std::function<void(const QString& endpoint, const QString& error)>;
    virtual void EnsureEndpoint(Ready ready) = 0;
    virtual void SetDisconnectHandler(std::function<void(const QString&)> handler) = 0;
    // The adapter owns the native connection. Never resolve private evidence via another endpoint.
    using MemoryReply = std::function<void(const QJsonObject&, const QString&)>;
    using MemoryHandler = std::function<void(const QString& agent, const QString& method,
                                             const QJsonObject& params, MemoryReply)>;
    virtual void SetNativeMemoryHandler(MemoryHandler handler) = 0;
    // A primary agent keeps its session's stable ID. Each delegated agent uses its own task ID.
    virtual bool Bind(const QString& agentId, AgentContextRole role, const QString& threadId,
                      QString& error, const QString& reviewerModel = {}, const QString& projectId = {},
                      const QJsonObject& pinnedContext = {}, const QString& modelProfileId = {}) = 0;
    // Only the adapter's native commandExecution lifecycle can register a live process.
    // An empty processId with active=false closes the turn.
    virtual void NativeProcess(const QString& actor, const QString& thread, const QString& turn,
                               const QString& processId, bool active) {}
    // Pass the selected session profile to preview the next turn before a route is bound.
    virtual ContextBudgetSnapshot Snapshot(const QString& agentId, AgentContextRole role = AgentContextRole::ComponentLead,
                                           const QString* selectedProfile = nullptr) const = 0;
    virtual bool SetTarget(const QString& agentId, int tokens, QString& error, AgentContextRole role = AgentContextRole::ComponentLead) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;
    // Host-owned project assignments used by the relay for each inference, including tool continuations.
    virtual bool SetProjectSessions(const QJsonObject& projects, QString& error) = 0;
};

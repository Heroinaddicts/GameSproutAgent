#pragma once
#include "AgentLauncherApi.h"
#include <QString>

struct ContextBudgetSnapshot {
    int targetTokens = 131072;
    int effectiveTokens = 131072;
    int reserveTokens = 4096;
    int lastInputTokens = 0;
    int lastOutputTokens = 0;
    int requests = 0;
    bool lastRejected = false;
    QString lastDecision;
};

class IContextBudgetModule : public AgentApp::IAgentModule {
public:
    using Ready = std::function<void(const QString& endpoint, const QString& error)>;
    virtual void EnsureEndpoint(Ready ready) = 0;
    virtual void SetDisconnectHandler(std::function<void(const QString&)> handler) = 0;
    virtual bool Bind(const QString& sessionId, const QString& threadId, QString& error,
                      const QString& reviewerModel = {}) = 0;
    virtual ContextBudgetSnapshot Snapshot(const QString& sessionId) const = 0;
    virtual bool SetTarget(const QString& sessionId, int tokens, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;
};

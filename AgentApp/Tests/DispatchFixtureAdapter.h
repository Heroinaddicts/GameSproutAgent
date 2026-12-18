#pragma once

#include "ICodexAdapterModule.h"
#include <QJsonArray>

// Test-only Codex transport. Each recorded send represents one actual turn/start call.
class DispatchFixtureAdapter : public ICodexAdapterModule {
public:
    virtual QJsonArray Turns(const QString& session) const = 0;
    virtual void Complete(const QString& session, const QString& summary) = 0;
    virtual void ConfirmInterrupted(const QString& session) = 0;
    virtual void FailNextResume(const QString& session) = 0;
    virtual int ResumeCount(const QString& session) const = 0;
    virtual void DisconnectActive(const QString& session) = 0;
    virtual void AddAssistantReply(const QString& session, const QString& text) = 0;
    virtual void RecordDispatchAttempt(const QString& session, const QString& peer) = 0;
    virtual void FailTurn(const QString& session, const QString& error) = 0;
    virtual void StreamAssistant(const QString& session, const QString& text) = 0;
};

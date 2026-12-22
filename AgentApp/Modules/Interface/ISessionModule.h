#pragma once

#include "AgentLauncherApi.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <functional>

// Qt main thread. All transcript, turn, request and usage data is a projection
// of the connected App Server. Local state contains UI preferences and the
// original input of an unresolved submission, never pending work.
class ISessionModule : public AgentApp::IAgentModule {
public:
    using Reply = std::function<void(QJsonObject, QString)>;
    virtual QJsonObject Snapshot() const = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual void Refresh() = 0;
    virtual void NewThread(const QString& projectId, const QString& profileId, const QString& permission) = 0;
    virtual void SelectThread(const QString& threadId) = 0;
    // Both idle and active threads use automatic native queue admission.
    // A confirmed submission returns its clientUserMessageId. An uncertain
    // result adds recoveryId only after the input is durably held for review.
    virtual void Send(const QString& text, const QJsonArray& skills = {},
                      std::function<void(QJsonObject, QString)> done = {}) = 0;
    virtual void Stop(const QString& threadId, const QString& turnId) = 0;
    virtual void More() = 0;
    virtual void ReadOutput(const QString& turnId, const QString& itemId) = 0;
    virtual void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) = 0;
    virtual void Reconnect() = 0;
    virtual void SetPermission(const QString& permission) = 0;
    virtual void SetProfile(const QString& profileId) = 0;
    virtual void RenameThread(const QString& threadId, const QString& name) = 0;
    virtual void DeleteThread(const QString& threadId) = 0;
    // Transfer one native queue entry to the current turn. If withdrawal or
    // steering is uncertain, done receives {text, skills} and an error.
    // Never automatically resend an uncertain input.
    virtual void SteerQueued(const QString& threadId, const QString& turnId, const QString& id,
                             const QString& entryFingerprint, Reply done) = 0;
    virtual void RemoveQueued(const QString& threadId, const QString& id, const QString& entryFingerprint) = 0;
    virtual void StartQueued(const QString& threadId, const QString& id, const QString& entryFingerprint) = 0;
    virtual void SetPlanMode(bool enabled) = 0;
    // archive/fork/compact/unarchive use a thread ID. archived and search
    // return the native project's matching roots as data: [{id, title}].
    virtual void HistoryAction(const QString& action, const QString& value,
                               std::function<void(QJsonObject, QString)> done) = 0;
    // Snapshot.steerRecovery is {} or {id,text,skills,reason,state} for the
    // selected project and thread. "unknown" includes an unconfirmed delete,
    // "withdrawn" confirms deletion only, "direct" has no queue entry,
    // "submission" awaits native queue or userMessage evidence.
    // During steerConfirming no input is offered for recovery.
    virtual bool DismissSteerRecovery(const QString& id) = 0;
    // Once for the currently active turn. The caller must recheck the turn
    // after any dialog. No queue changes. Failure returns
    // {text,skills} with a safe error. Only an uncertain, durably saved
    // submission adds recoveryId, transferring ownership of that draft.
    // Acceptance still awaits userMessage.
    virtual void SteerNow(const QString& text, const QJsonArray& skills,
                          std::function<void(QJsonObject, QString)> done) = 0;
    // Explicit native UI operations only. Never forwards arbitrary RPCs.
    virtual void NativeAction(const QString& action, QJsonObject params, Reply done) = 0;
};

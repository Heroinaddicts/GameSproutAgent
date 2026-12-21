#pragma once

#include "AgentLauncherApi.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <functional>

// Qt main thread. All transcript, turn, request and usage data is a projection
// of the connected App Server. Only UI selections and the read-only restriction persist here.
class ISessionModule : public AgentApp::IAgentModule {
public:
    virtual QJsonObject Snapshot() const = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual void Refresh() = 0;
    virtual void NewThread(const QString& projectId, const QString& profileId, const QString& permission) = 0;
    virtual void SelectThread(const QString& threadId) = 0;
    virtual void Send(const QString& text, const QJsonArray& skills = {}) = 0;
    virtual void Stop() = 0;
    virtual void More() = 0;
    virtual void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) = 0;
    virtual void Reconnect() = 0;
    virtual void SetPermission(const QString& permission) = 0;
    virtual void SetProfile(const QString& profileId) = 0;
    virtual void RenameThread(const QString& threadId, const QString& name) = 0;
    virtual void DeleteThread(const QString& threadId) = 0;
    // Transfer one native queue entry to the current turn. If deletion was
    // confirmed but steering wasn't, done receives {text, skills} and an
    // error. Never automatically resend an uncertain input.
    virtual void SteerQueued(const QString& id, std::function<void(QJsonObject, QString)> done) = 0;
    virtual void Enqueue(const QString& text, const QJsonArray& skills = {}) = 0;
    virtual void RemoveQueued(const QString& id) = 0;
    virtual void SetPlanMode(bool enabled) = 0;
    // archive/fork/compact/unarchive use a thread ID. archived and search
    // return the native project's matching roots as data: [{id, title}].
    virtual void HistoryAction(const QString& action, const QString& value,
                               std::function<void(QJsonObject, QString)> done) = 0;
};

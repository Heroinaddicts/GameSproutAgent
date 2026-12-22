#pragma once

#include "AgentLauncherApi.h"
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <functional>

// The module and all callbacks run on the Qt application thread. Requests
// require a ready connection and are never replayed across a disconnect.
class ICodexAdapterModule : public AgentApp::IAgentModule {
public:
    using Reply = std::function<void(QJsonObject result, QString error)>;
    // Notifications carry Undefined. Server requests retain the native
    // string or numeric id and must be answered once via Respond.
    using Listener = std::function<void(QString method, QJsonObject params, QJsonValue requestId)>;

    // _projectId and _profileId are client selections. Only thread/start
    // assigns projectId. Resume and fork must confirm the native project and
    // provider. Fork uses the source threadId, never a client rollout path.
    // A hot resume marked _needsPermissionUpdate cannot accept input. Apply
    // the narrower thread settings and confirm them with another resume.
    // A settings recheck uses only {threadId, excludeTurns:true}. Only the
    // owner of a loaded, persisted idle thread with a verified empty queue
    // may request it. Before persistence wait for thread/settings/updated.
    // The adapter must not add credentials, provider or permission overrides.
    virtual void Request(const QString& method, QJsonObject params, Reply reply) = 0;
    virtual void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) = 0;
    virtual quint64 Subscribe(Listener listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual void Reconnect() = 0;
    virtual bool Ready() const = 0;
    virtual QString LastError() const = 0;
    // Unverified threads report unknown. client/mcpStatus publishes the same safe
    // {threadId,status,tools,message} snapshot on the application thread.
    virtual QJsonObject McpStatus(const QString& threadId) const = 0;
};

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

    // thread/start and thread/resume include host-only _projectId and
    // _profileId. The adapter removes them before sending native parameters.
    virtual void Request(const QString& method, QJsonObject params, Reply reply) = 0;
    virtual void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) = 0;
    virtual quint64 Subscribe(Listener listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual void Reconnect() = 0;
    virtual bool Ready() const = 0;
    virtual QString LastError() const = 0;
};

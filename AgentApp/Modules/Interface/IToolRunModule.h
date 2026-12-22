#pragma once

#include "AgentLauncherApi.h"
#include "IReaPreview.h"

class IToolRunModule : public AgentApp::IAgentModule, public IReaPreview {
public:
    virtual QJsonObject Definition() const = 0;

    // App Server DynamicToolCallResult, returned on the host thread.
    using NativeCompletion = std::function<void(QJsonObject)>;
    virtual void InspectNative(const QString& projectId, const QJsonObject& args,
                               std::shared_ptr<std::atomic_bool> cancelled, NativeCompletion done,
                               const QString& sessionId) = 0;
    static QJsonObject NativeError(const QString& message) {
        return {{"success",false},{"errorMessage",message}};
    }
};

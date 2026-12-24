#pragma once

#include "AgentLauncherApi.h"
#include "IReaPreview.h"

class IToolRunModule : public AgentApp::IAgentModule, public IReaPreview {
public:
    virtual QJsonObject Definition() const = 0;

    // Host thread only. A grant is scoped to this desktop service and project.
    // Pass pipe and grant only to the trusted MCP frontend. Never persist them.
    // Verified Node/package may be used independently. Pipe/grant must both
    // be present for REA. An unverified project/runtime returns four empties.
    using ServiceCompletion = std::function<void(QString node, QString package, QString pipe, QString grant)>;
    virtual void ResolveReaService(const QString& projectId, ServiceCompletion done) = 0;
    virtual void RevokeReaService(const QString& grant) = 0;
    virtual bool ReaServiceActive(const QString& grant) const = 0;
};

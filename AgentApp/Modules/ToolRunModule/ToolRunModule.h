#pragma once

#include "Header.h"

class ToolRunModule final : public IToolRunModule {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;

    QJsonObject Definition() const override;
    void ResolveReaService(const QString& projectId, ServiceCompletion done) override;
    void RevokeReaService(const QString& grant) override;
    bool ReaServiceActive(const QString& grant) const override;
    void InspectLocal(const QString& projectId, const QJsonObject& args,
                      std::shared_ptr<std::atomic_bool> cancelled, Completion done,
                      const QString& sessionId) override;

    struct Client;
    std::shared_ptr<Client> client_;
};

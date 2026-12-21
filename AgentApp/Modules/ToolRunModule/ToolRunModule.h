#pragma once

#include "Header.h"
#include <QList>
#include <QThreadPool>

class IProjectModule;

class ToolRunModule final : public IToolRunModule {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;

    QJsonObject Definition() const override;
    void InspectLocal(const QString& projectId, const QJsonObject& args,
                      std::shared_ptr<std::atomic_bool> cancelled, Completion done) override;

    struct Inspection;
    IProjectModule* projects_ = nullptr;
    quint64 subscription_ = 0;
    QThreadPool pool_;
    QList<std::shared_ptr<Inspection>> inspections_;
};

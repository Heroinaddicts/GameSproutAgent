#pragma once

#include "Header.h"
#include <QList>

class IProjectModule;
namespace ReaInspect { struct Result; }

class ToolRunModule final : public IToolRunModule {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;

    QJsonObject Definition() const override;
    void InspectLocal(const QString& projectId, const QJsonObject& args,
                      std::shared_ptr<std::atomic_bool> cancelled, Completion done,
                      const QString& sessionId) override;
    void InspectNative(const QString& projectId, const QJsonObject& args,
                       std::shared_ptr<std::atomic_bool> cancelled, NativeCompletion done,
                       const QString& sessionId) override;

    using InspectionCompletion = std::function<void(const ReaInspect::Result&)>;
    void inspect(const QString& projectId, const QJsonObject& args,
                 std::shared_ptr<std::atomic_bool> cancelled, InspectionCompletion done,
                 const QString& sessionId);
    struct Inspection;
    struct Worker;
    IProjectModule* projects_ = nullptr;
    quint64 subscription_ = 0;
    QList<std::shared_ptr<Worker>> workers_;
    QList<std::shared_ptr<Inspection>> inspections_;
};

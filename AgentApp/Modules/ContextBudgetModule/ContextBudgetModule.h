#pragma once
#include "Header.h"
#include <QHash>
#include <QJsonObject>
#include <QProcess>
#include "../Shared/ManagedProcess.h"

class IProjectModule;
class IModelSettings;
class IAgentRunModule;
struct AgentRunRecord;
struct AgentModelProfile;
class ContextBudgetModule final : public IContextBudgetModule {
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void LaunchFinished(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    void EnsureEndpoint(Ready ready) override;
    void SetDisconnectHandler(std::function<void(const QString&)> fn) override { disconnected_ = std::move(fn); }
    void SetNativeMemoryHandler(MemoryHandler handler) override { memoryHandler_ = std::move(handler); }
    void NativeMemory(const QJsonObject& event, const QJsonObject& row);
    bool Bind(const QString&, AgentContextRole, const QString&, QString&, const QString& reviewerModel,
              const QString& projectId, const QJsonObject& pinnedContext, const QString& modelProfileId) override;
    void NativeProcess(const QString& actor, const QString& thread, const QString& turn,
                       const QString& processId, bool active) override;
    ContextBudgetSnapshot Snapshot(const QString&, AgentContextRole, const QString*) const override;
    bool SetTarget(const QString&, int, QString&, AgentContextRole) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    bool SetProjectSessions(const QJsonObject& projects, QString& error) override;
    void Receive(const QJsonObject&);
    QJsonObject ExecutionPolicy() const;
    bool EnsureExecutionPolicy(QString& error);
    bool Save(QString& error, bool revoking = false);
    void Notify(const QString&);
    void CompleteStartup(const QString& error);
    void ConfigureRelay();
    void StopRelay(int gracefulMs);
    bool stopping_ = false;
    QString cleanupError_;
    enum class Provider { Remote, Strata, Basalt };
    struct Route {
        QString profileId;
        Provider provider = Provider::Remote;
        int window = 0;
        int capacity = 0;
        bool deepseek = false;
        bool priced = false;
        QJsonObject config;
    };
    static Route MakeRoute(const AgentModelProfile& profile);
    static int InitialCapacity(const Route& route);
    const Route& BoundRoute(const QJsonObject& row) const;
    static int DefaultTarget(AgentContextRole role, const Route& route);
    void ApplyDefaultTarget(QJsonObject& row, AgentContextRole role) const;
    bool SelectRoute(QJsonObject& row, const QString& profileId, QString& error, const QString& parentToken = {});
    void InvalidatePersistedRoutes();
    bool PublishRoutes(QString& error);
    void PruneRoutes();
    bool IsFinishedBinding(const AgentRunRecord& run) const;
    bool PublishPruned(QString& error);
    IAgentRunModule* runs_ = nullptr;
    quint64 runSubscription_ = 0;
    const IModelSettings* settings_ = nullptr;
    Route defaultRoute_;
    QHash<QString,Route> routes_;
    IProjectModule* projects_ = nullptr;
    quint64 projectSubscription_ = 0;
    QJsonObject publishedExecutionPolicy_;
    QString policyStopError_;
    QJsonObject agents_;
    QJsonObject projectSessions_;
    QHash<quint64,std::function<void(const QString&)>> listeners_;
    QList<Ready> waiting_;
    std::function<void(const QString&)> disconnected_;
    MemoryHandler memoryHandler_;
    ManagedProcess::Writer writer_;
    QProcess& process_ = writer_.process();
    quint64 nextId_ = 0;
    QString directory_, policy_, endpoint_, diagnostics_, startupError_;
    QByteArray relayStartup_;
    QByteArray buffer_;
};

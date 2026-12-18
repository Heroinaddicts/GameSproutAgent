#pragma once

#include "Header.h"
#include "IProjectRequirements.h"
#include "../Shared/BackgroundQueue.h"
#include <QHash>
#include <QSet>
#include <memory>

class ICollaborationModule;
class IChangeSetModule;
class IProjectExecutionModule;
class IProjectModule;
class ISessionRoster;
struct RequirementIndex;
struct RequirementGroup;

class AgentTaskModule final : public IAgentTaskModule, public IProjectRequirements, public IAgentTaskRecovery {
private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void Release(AgentApp::AgentModuleApi* api) noexcept override;
    bool Create(const ProjectToolCall& owner, const AgentTaskSpec& spec, AgentTaskRecord& task,
                bool& created, QString& error) override;
    QList<AgentTaskRecord> Records(const QString& sessionId) const override;
    QStringList SessionIds() const override;
    QStringList TaskRecoveryWarnings() const override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool RequirementPage(const QString&, int, int, QJsonObject&, QString&) const override;
    bool Requirement(const QString&, const QString&, QJsonObject&, QString&) const override;
    void CheckWorkspace(const QString&, const QString&, const QString&, const QJsonArray&, bool, WorkspaceCallback) override;
    bool ConfirmCriteria(const QString&, const QString&, const QString&, const QJsonArray&, QString&) override;
    bool ProjectSpec(const QString&, QJsonObject&, QString&) const override;
    bool SaveProjectSpec(const QString&, int, const QJsonObject&, QJsonObject&, QString&) override;
    std::shared_ptr<const RequirementIndex> Requirements(const QString&, QString&) const;
    std::shared_ptr<const RequirementGroup> FindRequirement(const QString&, const QString&, QString&) const;
    AgentApp::BackgroundQueue workspaceChecks_;
    QHash<QStringList,QList<WorkspaceCallback>> workspacePreviews_;
    ICollaborationModule* collaboration_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    ISessionRoster* roster_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    quint64 factsSubscription_ = 0;
    mutable QHash<QString, std::shared_ptr<const RequirementIndex>> requirements_;

    IProjectModule* projects_ = nullptr;
    QString directory_;
    QHash<QString, AgentTaskRecord> records_;
    QSet<QString> reservedIds_;
    qsizetype damagedTasks_ = 0;
    QStringList taskExamples_;
    QHash<QString, QList<AgentTaskRecord>> bySession_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

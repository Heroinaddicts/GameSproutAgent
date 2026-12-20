#pragma once

#include "Header.h"
#include "IProjectSetup.h"
#include "IProjectRemoval.h"
#include "IModelSettings.h"
#include <QHash>
#include <QSet>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <QFile>
#else
#include <QLockFile>
#endif
#include "../Shared/BackgroundQueue.h"
#include <memory>

class ProjectModule final : public IProjectModule, public IProjectSetup, public IModelSettings, public IProjectRemoval,
                            public IProjectRemovalGuard {
private:
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override { return true; }
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentProject> Projects() const override { return projects_; }
    QString ActiveProjectId() const override { return activeId_; }
    QString DataDirectory() const override { return dataDirectory_; }
    bool OpenProject(const QString& path, QString& error) override;
    bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) override;
    bool BindProjectDirectory(const QString& projectId, const QString& directory,
                              AgentProject& project, QString& error) override;
    bool SelectProject(const QString& id, QString& error) override;
    bool RemoveProject(const QString& id, QString& error) override;
    bool IsRemoved(const QString& id) const override { return removedIds_.contains(id); }
    QSet<QString> removedIds_;
    bool RegisterRemovalCheck(const std::shared_ptr<const Check>& check) override;
    std::weak_ptr<const Check> removalCheck_;
    quint64 Subscribe(std::function<void()> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    ProjectCollaborationMode ExecutionMode() const override;
    bool SetExecutionMode(ProjectCollaborationMode mode, QString& error) override;
    bool CreateProject(const ProjectSetup& setup, QString& error) override;
    bool SetOutputDirectory(const QString& projectId, const QString& directory, QString& error) override;
    bool UpdateProject(const QString& projectId, const QString& name, const QString& directory, QString& error) override;
    void SubmitProject(const QString& projectId, ProjectSetup setup, QObject* request,
                       std::function<void(QString)> finished) override;
    AgentProject FindProject(const QString& id) const;
    bool CommitCreation(const ProjectSetup& setup, AgentProject checked, QString& error);
    bool CommitEdit(const AgentProject& before, const AgentProject& checked, QString& error);
    AgentApp::BackgroundQueue validation_;
    QList<InitialChildSession> InitialChildren(const QString& id) const override { return initialChildren_.value(id); }
    QHash<QString, QList<InitialChildSession>> initialChildren_;
    bool Save(QString& error) const;
    void Notify();

    void LoadModelSettings();
    AgentModelSettings ModelSettings() const override { return modelSettings_; }
    AgentModelProfile ActiveModel() const override { return activeModel_; }
    QString ModelSettingsLoadError() const override { return modelSettingsError_; }
    bool SaveModelSettings(const AgentModelSettings& settings, QString& error) override;
    bool ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const override;
    quint64 SubscribeModelSettings(std::function<void()> listener) override;
    void UnsubscribeModelSettings(quint64 token) override { modelListeners_.remove(token); }
    QHash<quint64, std::function<void()>> modelListeners_;
    AgentModelSettings modelSettings_;
    AgentModelProfile activeModel_;
    QString modelCredentialFile_;
    bool modelSettingsNewer_ = false;
    QString modelSettingsError_;
    QString modelCatalogError_;

    QString dataDirectory_, activeId_, statePath_;
    bool AcquireProfileLock(const QString& path);
#ifdef Q_OS_WIN
    std::unique_ptr<void, decltype(&::CloseHandle)> lock_{nullptr, &::CloseHandle};
#elif defined(Q_OS_MACOS)
    std::unique_ptr<QFile> lock_;
#else
    std::unique_ptr<QLockFile> lock_;
#endif
    QList<AgentProject> projects_;
    ProjectCollaborationMode mode_ = ProjectCollaborationMode::Serial;
    QHash<quint64, std::function<void()>> listeners_;
    quint64 nextToken_ = 0;
};

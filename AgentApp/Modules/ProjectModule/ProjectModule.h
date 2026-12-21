#pragma once

#include "Header.h"
#include "IModelSettings.h"
#include <QHash>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <QFile>
#else
#include <QLockFile>
#endif
#include <memory>

class ProjectModule final : public IProjectModule, public IModelSettings {
private:
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override { return true; }
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentProject> Projects() const override { return projects_; }
    QString ActiveProjectId() const override { return activeId_; }
    QString DataDirectory() const override { return dataDirectory_; }
    bool OpenProject(const QString& path, QString& error) override;
    bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) override;
    bool SelectProject(const QString& id, QString& error) override;
    bool RenameProject(const QString& id, const QString& name, QString& error) override;
    bool RemoveProject(const QString& id, QString& error) override;
    quint64 Subscribe(std::function<void()> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    qsizetype FindProject(const QString& id, QString& error) const;
    bool Commit(QList<AgentProject> projects, QString activeId, QString& error);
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
    QHash<quint64, std::function<void()>> listeners_;
    quint64 nextToken_ = 0;
};

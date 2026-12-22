#pragma once

#include "Header.h"
#include "IModelSettings.h"
#include <QHash>
#include <QJsonObject>
#include <QObject>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#elif defined(Q_OS_MACOS)
#include <QFile>
#else
#include <QLockFile>
#endif
#include <memory>

class NativeCatalog;
class ICodexAdapterModule;

class ProjectModule final : public IProjectModule, public IModelSettings {
private:
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentProject> Projects() const override { return projects_; }
    QString ActiveProjectId() const override { return activeId_; }
    QString DataDirectory() const override { return dataDirectory_; }
    void OpenProject(const QString& path, const QString& name, Completion done) override;
    bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) override;
    bool SelectProject(const QString& id, QString& error) override;
    void RenameProject(const QString& id, const QString& name, Completion done) override;
    void RemoveProject(const QString& id, Completion done) override;
    bool ProjectsReady() const override { return ready_; }
    QString ProjectError() const override;
    void SetNamedEmptyHints(const QStringList& ids) override;
    quint64 Subscribe(std::function<void()> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    qsizetype FindProject(const QString& id, QString& error) const;
    struct Listing;
    struct Change;
    void Connection(bool ready, const QString& error);
    void Refresh();
    void ListPage(const QString& cursor = {});
    void Publish(QList<AgentProject> projects, const QString& selection);
    void SaveSelection(const QString& id);
    bool Begin(Completion done);
    void ListUnassigned(bool archived = false, const QString& cursor = {});
    void ConfirmThreads();
    void CreateProject();
    void Write(const QString& method, QJsonObject params);
    void Complete(QString error = {});
    void Post(Completion done, QString error);
    void Notify();

    void SetCatalogConnection(ICodexAdapterModule* adapter);
    std::shared_ptr<NativeCatalog> nativeCatalog_;
    void LoadModelSettings();
    AgentModelSettings ModelSettings() const override;
    QString ModelSettingsLoadError() const override { return modelSettingsError_; }
    bool SaveModelSettings(const AgentModelSettings& settings, QString& error, Completion done) override;
    bool PublishModelSettings(AgentModelSettings next, QString& error);
    void CatalogConfirmed(QString error);
    bool ResolveModelProfile(const QString& id, AgentModelProfile& profile, QString& error) const override;
    void ListModels(const QString& profileId, std::function<void(QJsonObject, QString)> done) override;
    quint64 SubscribeModelSettings(std::function<void()> listener) override;
    void UnsubscribeModelSettings(quint64 token) override { modelListeners_.remove(token); }
    QHash<quint64, std::function<void()>> modelListeners_;
    AgentModelSettings modelSettings_;
    AgentModelSettings pendingModels_;
    Completion modelSave_;
    QString modelCredentialFile_;
    bool modelSettingsNewer_ = false;
    QString modelSettingsError_;
    QString modelCatalogError_;

    QString dataDirectory_, activeId_, statePath_;
    QString projectError_, selection_;
    QString selectionWarning_, listWarning_;
    QStringList namedEmpty_;
    ICodexAdapterModule* adapter_ = nullptr;
    quint64 subscription_ = 0;
    std::shared_ptr<Listing> listing_;
    std::shared_ptr<Change> change_;
    std::unique_ptr<QObject> context_;
    bool ready_ = false, dirty_ = false, notifyPosted_ = false;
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

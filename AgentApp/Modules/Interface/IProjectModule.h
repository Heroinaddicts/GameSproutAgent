#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>

struct AgentProject {
    QString id;
    QString name;
    QString path;
    QString rootDriveIdentity; // Empty for a local volume, mapped share identity otherwise.
    bool operator==(const AgentProject&) const = default;
};

class IProjectModule : public AgentApp::IAgentModule {
public:
    using Completion = std::function<void(QString error)>;
    virtual QList<AgentProject> Projects() const = 0;
    virtual QString ActiveProjectId() const = 0;
    virtual QString DataDirectory() const = 0;
    virtual void OpenProject(const QString& path, const QString& name, Completion done) = 0;
    virtual bool SelectProject(const QString& projectId, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) = 0;
    // Removing a native project unassigns its threads and leaves all files intact.
    virtual void RenameProject(const QString& id, const QString& name, Completion done) = 0;
    virtual void RemoveProject(const QString& id, Completion done) = 0;
    virtual bool ProjectsReady() const = 0;
    virtual QString ProjectError() const = 0;
    virtual void SetNamedEmptyHints(const QStringList& ids) = 0;
};

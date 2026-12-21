#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QString>
#include <functional>

struct AgentProject {
    QString id;
    QString name;
    QString path;
    QString rootDriveIdentity; // Empty for a local volume, mapped share identity otherwise.
};

class IProjectModule : public AgentApp::IAgentModule {
public:
    virtual QList<AgentProject> Projects() const = 0;
    virtual QString ActiveProjectId() const = 0;
    virtual QString DataDirectory() const = 0;
    virtual bool OpenProject(const QString& path, QString& error) = 0;
    virtual bool SelectProject(const QString& projectId, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual bool CheckProjectRoot(const QString& projectId, AgentProject& project, QString& error) = 0;
    // Rename and removal affect only the desktop project list.
    virtual bool RenameProject(const QString& id, const QString& name, QString& error) = 0;
    virtual bool RemoveProject(const QString& id, QString& error) = 0;
};

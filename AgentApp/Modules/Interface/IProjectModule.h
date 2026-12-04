#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QString>

enum class ProjectCollaborationMode { Serial, Parallel };

struct AgentProject {
    QString id;
    QString name;
    QString path;
};

class IProjectModule : public AgentApp::IAgentModule {
public:
    virtual QList<AgentProject> Projects() const = 0;
    virtual QString ActiveProjectId() const = 0;
    virtual QString DataDirectory() const = 0;
    // Opens the existing workspace directory and selects its persistent project identity.
    virtual bool OpenProject(const QString& path, QString& error) = 0;
    virtual bool SelectProject(const QString& projectId, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void()> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    virtual ProjectCollaborationMode CollaborationMode(const QString& projectId) const = 0;
    virtual bool SetCollaborationMode(const QString& projectId, ProjectCollaborationMode mode, QString& error) = 0;
};

#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QString>
#include <QStringList>

enum class ProjectCollaborationMode { Serial, Parallel };

struct AgentProject {
    QString id;
    QString name;
    QString path;
    QString initialMainModelProfileId;
    QString outputDirectory; // Absolute path, including Windows mapped drives. Created on first output.
    QStringList additionalDirectories; // Explicit project lead workspaces. Never implied by outputDirectory.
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
    virtual ProjectCollaborationMode ExecutionMode() const = 0;
    virtual bool SetExecutionMode(ProjectCollaborationMode mode, QString& error) = 0;
};

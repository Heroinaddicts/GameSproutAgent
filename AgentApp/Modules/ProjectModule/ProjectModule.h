#pragma once

#include "Header.h"
#include "IProjectSetup.h"
#include <QHash>
#include <QSet>
#include <QLockFile>
#include <memory>

class ProjectModule final : public IProjectModule, public IProjectSetup {
private:
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override { return true; }
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentProject> Projects() const override { return projects_; }
    QString ActiveProjectId() const override { return activeId_; }
    QString DataDirectory() const override { return dataDirectory_; }
    bool OpenProject(const QString& path, QString& error) override;
    bool SelectProject(const QString& id, QString& error) override;
    quint64 Subscribe(std::function<void()> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    ProjectCollaborationMode ExecutionMode() const override;
    bool SetExecutionMode(ProjectCollaborationMode mode, QString& error) override;
    bool CreateProject(const ProjectSetup& setup, QString& error) override;
    QList<InitialChildSession> InitialChildren(const QString& id) const override { return initialChildren_.value(id); }
    QHash<QString, QList<InitialChildSession>> initialChildren_;
    bool Save(QString& error) const;
    void Notify();

    QString dataDirectory_, activeId_, statePath_;
    std::unique_ptr<QLockFile> lock_;
    QList<AgentProject> projects_;
    ProjectCollaborationMode mode_ = ProjectCollaborationMode::Serial;
    QHash<quint64, std::function<void()>> listeners_;
    quint64 nextToken_ = 0;
};

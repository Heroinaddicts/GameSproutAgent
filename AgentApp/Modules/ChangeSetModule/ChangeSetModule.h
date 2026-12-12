#pragma once

#include "Header.h"

class IProjectModule;
class ChangeSetModule final : public IChangeSetModule, public IWorkspaceSnapshotWriter {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override { return true; }
    void Release(AgentApp::AgentModuleApi*) override { projects_ = nullptr; }
    bool Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) override;
    bool CaptureWorkspace(const QString& projectId, const QString& rootPath, const QStringList& paths,
                          const Validator& validate, QString& snapshotId, QString& error) override;
    QList<ChangeSetFile> Files(const QString& projectId, const QString& snapshotId, QString& error) const override;
    QString Root(const QString& projectId) const;
    QString Directory(const QString& projectId) const;
    IProjectModule* projects_ = nullptr;
};

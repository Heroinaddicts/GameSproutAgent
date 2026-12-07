#pragma once

#include "AgentLauncherApi.h"
#include <QByteArray>
#include <QList>
#include <QStringList>

struct ChangeSetFile {
    QString path, sha256;
    QByteArray content;
};

// Internal archive entry point for host-created workspaces. No model-provided absolute path enters here.
class IWorkspaceSnapshotWriter {
public:
    virtual ~IWorkspaceSnapshotWriter() = default;
    virtual bool CaptureWorkspace(const QString& projectId, const QString& root, const QStringList& paths,
                                  QString& snapshotId, QString& error) = 0;
};

class IChangeSetModule : public AgentApp::IAgentModule {
public:
    // Capture the exact bytes of the named workspace files. The id is scoped to the project.
    virtual bool Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) = 0;
    virtual QList<ChangeSetFile> Files(const QString& projectId, const QString& snapshotId, QString& error) const = 0;
};

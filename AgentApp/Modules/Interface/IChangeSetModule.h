#pragma once

#include "AgentLauncherApi.h"
#include <QByteArray>
#include <QList>
#include <QMap>
#include <QStringList>
#include <functional>

namespace ProjectFileAccess { class DriveBinding; }

struct ChangeSetFile {
    QString path, sha256;
    QByteArray content;
    bool utf8Text = false;
};

// Internal archive entry point for host-created workspaces. No model-provided absolute path enters here.
class IWorkspaceSnapshotWriter {
public:
    // Exact logical paths and content digests from authenticated publication receipts.
    struct PublishedOutput {
        QString directory, driveIdentity;
        QMap<QString,QString> versions;
    };
    // Runs synchronously on the captured bytes before writing or reusing an archive.
    using Validator = std::function<bool(const QList<ChangeSetFile>&, QString&)>;
    virtual ~IWorkspaceSnapshotWriter() = default;
    virtual bool CaptureWorkspace(const QString& projectId, const QString& root, const QStringList& paths,
                                  const Validator& validate, QString& snapshotId, QString& error,
                                  const ProjectFileAccess::DriveBinding* drive = nullptr,
                                  const PublishedOutput* output = nullptr) = 0;
};

class IChangeSetModule : public AgentApp::IAgentModule {
public:
    // Capture the exact bytes of the named workspace files. The id is scoped to the project.
    virtual bool Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) = 0;
    virtual QList<ChangeSetFile> Files(const QString& projectId, const QString& snapshotId, QString& error) const = 0;
    using ReadReply = std::function<void(const QList<ChangeSetFile>&, const QString&)>;
    virtual void ReadAsync(const QString& projectId, const QString& snapshotId, ReadReply reply) = 0;
};

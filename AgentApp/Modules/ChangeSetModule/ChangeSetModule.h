#pragma once

#include "Header.h"
#include "../Shared/BackgroundQueue.h"
#include <QCache>
#include <QMutex>

class IProjectModule;
class ChangeSetModule final : public IChangeSetModule, public IWorkspaceSnapshotWriter {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override { reads_.Close(); projects_ = nullptr; }
    bool Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) override;
    bool CaptureWorkspace(const QString& projectId, const QString& rootPath, const QStringList& paths,
                          const Validator& validate, QString& snapshotId, QString& error,
                          const ProjectFileAccess::DriveBinding* drive, const PublishedOutput* output) override;
    QList<ChangeSetFile> Files(const QString& projectId, const QString& snapshotId, QString& error) const override;
    void ReadAsync(const QString& projectId, const QString& id, ReadReply reply) override;
    struct Verified { QByteArray bytes; QList<ChangeSetFile> files; };
    QString ArchivePath(const QString& projectId, const QString& id) const;
    QList<ChangeSetFile> ReadArchive(const QString& path, const QString& id, QString& error) const;
    QString Root(const QString& projectId) const;
    QString Directory(const QString& projectId) const;
    IProjectModule* projects_ = nullptr;
    QString dataDirectory_;
    mutable QMutex mutex_;
    mutable QCache<QString,Verified> verified_{24 * 1024 * 1024};
    AgentApp::BackgroundQueue reads_;
};

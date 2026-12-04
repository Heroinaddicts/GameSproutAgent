#pragma once

#include "AgentLauncherApi.h"
#include <QByteArray>
#include <QList>
#include <QStringList>

struct ChangeSetFile {
    QString path, sha256;
    QByteArray content;
};

class IChangeSetModule : public AgentApp::IAgentModule {
public:
    // Capture the exact bytes of the named workspace files. The id is scoped to the project.
    virtual bool Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) = 0;
    virtual QList<ChangeSetFile> Files(const QString& projectId, const QString& snapshotId, QString& error) const = 0;
};

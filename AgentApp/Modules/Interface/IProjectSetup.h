#pragma once

#include "IProjectModule.h"
#include <QStringList>

struct ProjectChildSetup {
    QString name;
    QString responsibility;
    QStringList directories;
    QString modelProfileId;
};

struct ProjectSetup {
    QString root;
    QString name;
    QList<ProjectChildSetup> children;
    QString mainModelProfileId;
};

struct InitialChildSession {
    QString id;
    ProjectChildSetup assignment;
};

// The project and its initial roster share one durable commit. SessionModule uses
// the stable IDs to materialize the roster before the first conversation opens.
class IProjectSetup {
public:
    virtual ~IProjectSetup() = default;
    virtual bool CreateProject(const ProjectSetup& setup, QString& error) = 0;
    virtual QList<InitialChildSession> InitialChildren(const QString& projectId) const = 0;
};

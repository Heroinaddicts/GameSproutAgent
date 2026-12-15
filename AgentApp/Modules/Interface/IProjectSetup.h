#pragma once

#include "IProjectModule.h"
#include <QStringList>
class QObject;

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
    QString outputDirectory; // Empty selects <root>/Output. Relative paths stay under root.
    QStringList additionalDirectories;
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
    virtual bool SetOutputDirectory(const QString& projectId, const QString& directory, QString& error) = 0;
    virtual bool UpdateProject(const QString& projectId, const QString& name, const QString& directory, QString& error) = 0;
    // Empty id creates a project. Edits preserve the primary root and sessions. I/O is
    // checked off the UI thread. Destroying request before completion cancels the save.
    virtual void SubmitProject(const QString& projectId, ProjectSetup setup, QObject* request,
                               std::function<void(QString)> finished) = 0;
};

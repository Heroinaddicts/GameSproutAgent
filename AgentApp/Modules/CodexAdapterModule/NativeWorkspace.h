#pragma once

#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QHash>
#include <QJsonObject>

// Only the worker opens directories. The protocol retains their approved spellings,
// never a service-provided path or an open share handle.
struct NativeWorkspace {
    AgentProject project;
    QStringList roots;
    QStringList driveIdentities;
    QString ticketPrefix;
    QString error;

    static NativeWorkspace check(const AgentProject& project, const AgentSession& owner, bool includeAdditional,
                                 const QString& ticketOutput = {});
    bool current(const IProjectModule& projects, const AgentSession& owner) const;
    bool grantsExternalOutput(const QString& directory) const;
    bool mapped() const { return !aliases_.isEmpty(); }
    QString logical(const QString& path, bool allowChild = false) const;
    bool normalize(QJsonObject& settings, const QString& sandboxKey, bool isolated) const;

private:
    QString ownerId_, parentId_;
    QStringList directories_;
    QHash<QString,QString> aliases_;
};

#pragma once

#include <QStringList>

class IProjectRemoval {
public:
    virtual ~IProjectRemoval() = default;
    virtual bool RemoveProject(const QString& projectId, QString& error) = 0;
    // The registry commit wins even if the app exits before dependent indexes are saved.
    virtual bool IsRemoved(const QString& projectOrSessionId) const = 0;
};

class IProjectRemovalRoster {
public:
    virtual ~IProjectRemovalRoster() = default;
    virtual bool CollectIdleSessions(const QString& projectId, QStringList& ids, QString& error) const = 0;
};

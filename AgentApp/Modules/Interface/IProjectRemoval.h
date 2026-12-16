#pragma once

#include <QStringList>
#include <functional>
#include <memory>

class IProjectRemoval {
public:
    virtual ~IProjectRemoval() = default;
    virtual bool RemoveProject(const QString& projectId, QString& error) = 0;
    // The registry commit wins even if the app exits before dependent indexes are saved.
    virtual bool IsRemoved(const QString& projectOrSessionId) const = 0;
};

// The owner keeps the check alive only while its execution state is available.
// A project cannot be removed before registration or after the owner stops.
class IProjectRemovalGuard {
public:
    using Check = std::function<bool(const QString& projectId, QStringList& ids, QString& error)>;
    virtual ~IProjectRemovalGuard() = default;
    virtual bool RegisterRemovalCheck(const std::shared_ptr<const Check>& check) = 0;
};

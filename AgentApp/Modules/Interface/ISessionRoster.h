#pragma once

#include <QString>
#include <QStringList>
#include <optional>

struct SessionRosterEntry {
    QString parentSessionId;
    QString threadId;
    QStringList relativeDirectories;
};

// A snapshot of one project member. Missing and foreign sessions both return nullopt.
class ISessionRoster {
public:
    virtual ~ISessionRoster() = default;
    virtual std::optional<SessionRosterEntry> FindSession(const QString& projectId, const QString& sessionId) const = 0;
};

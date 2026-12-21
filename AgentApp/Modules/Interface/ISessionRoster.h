#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <optional>

class ISessionWorkClaims {
public:
    virtual ~ISessionWorkClaims() = default;
    virtual QJsonObject PendingSessionWork(const QString& actor, const QString& thread,
                                           const QString& submission) const = 0;
};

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

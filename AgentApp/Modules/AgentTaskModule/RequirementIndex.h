#pragma once

#include "ICollaborationModule.h"
#include <QHash>
#include <QSet>

// A projection of authoritative facts. No separate lifecycle or dispatch state.
struct RequirementGroup {
    QString id, sessionId, threadId, turnId, title;
    qint64 createdMs = 0;
    QJsonObject work;
    QList<CollaborationRequest> tickets;
    QSet<qint64> withdrawn;
    bool handedOff() const { return work.value("handedOff").toBool(); }
    int specRevision() const;
};

struct RequirementIndex {
    QList<RequirementGroup> groups;
    QHash<QString, qsizetype> positions;

    bool Build(const ICollaborationFacts& facts, const QString& project, QString& error);
};

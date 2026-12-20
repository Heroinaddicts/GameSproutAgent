#include "RequirementIndex.h"
#include "../Shared/IntegrationAcceptance.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <algorithm>
#include <utility>

namespace {
QString identity(const QJsonArray& key) {
    const auto bytes = QJsonDocument(key).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
}

int RequirementGroup::specRevision() const {
    if (!work.isEmpty() && !handedOff()) return work["workflow"].toObject()["specRevision"].toInt(-1);
    for (const auto& ticket : tickets)
        if (!withdrawn.contains(ticket.number)) return ticket.workflow["specRevision"].toInt(-1);
    // History only. No withdrawn branch can require a live specification or authorize acceptance.
    return 0;
}

bool RequirementIndex::Build(const ICollaborationFacts& facts, const QString& project, QString& error) {
    QList<CollaborationRequest> tickets;
    QList<QJsonObject> works;
    if (!facts.RequirementFacts(project, tickets, works, error)) return false;
    const auto invalid = [&] {
        error = QStringLiteral("需求来源、工作编号或工单依赖与项目记录不一致。");
        return false;
    };

    // A direct task exists before turn/start. Its id must not change when the
    // first native turn is recorded, or on a continuation in another turn.
    QHash<QStringList, qsizetype> byTurn;
    QSet<qint64> keys;
    for (const auto& work : std::as_const(works)) {
        const auto number = work["number"].toInteger();
        const auto actor = work["actor"].toString(), thread = work["thread"].toString();
        const auto turn = work["turnId"].toString(), title = work["userRequest"].toString();
        if (work["project"] != project || actor.isEmpty() || thread.isEmpty() || title.trimmed().isEmpty() ||
            number <= 0 || keys.contains(number) || !work["completed"].isBool()) return invalid();
        keys.insert(number);
        if (!turn.isEmpty()) {
            const QStringList source{actor, thread, turn};
            if (byTurn.contains(source)) return invalid();
            byTurn.insert(source, groups.size());
        }
        groups.append(RequirementGroup{identity({"work",project,actor,thread,number}), actor, thread, turn,
                                        title, work["createdMs"].toInteger(), work, {}, {}});
    }

    // Numbering is monotonic but the provider's project index need not be ordered.
    std::sort(tickets.begin(), tickets.end(), [](const auto& a, const auto& b) { return a.number < b.number; });
    struct Parent { qsizetype group; QString responder; int revision; };
    QHash<qint64,Parent> parents;
    for (const auto& ticket : std::as_const(tickets)) {
        if (ticket.projectId != project || ticket.requesterId.isEmpty() || ticket.responderId.isEmpty() ||
            ticket.number <= 0 || parents.contains(ticket.number) || ticket.history.isEmpty()) return invalid();
        qsizetype group;
        if (ticket.parentNumber) {
            const auto parent = parents.constFind(ticket.parentNumber);
            if (parent == parents.cend() || parent->responder != ticket.requesterId ||
                ticket.parentRevision <= 0 || ticket.parentRevision > parent->revision) return invalid();
            group = parent->group;
        } else {
            const auto& origin = ticket.origin;
            if (origin.turnId.isEmpty() != origin.threadId.isEmpty()) return invalid();
            const QStringList source{ticket.requesterId, origin.threadId, origin.turnId};
            const bool manual = origin.turnId.isEmpty();
            group = manual ? -1 : byTurn.value(source, -1);
            if (group < 0) {
                group = groups.size();
                if (!manual) byTurn.insert(source, group);
                const auto id = manual ? identity({"ticket",project,ticket.number})
                                       : identity({"turn",project,ticket.requesterId,origin.threadId,origin.turnId});
                const auto title = manual ? ticket.title : origin.userRequest;
                if (title.trimmed().isEmpty()) return invalid();
                groups.append(RequirementGroup{id, ticket.requesterId, origin.threadId, origin.turnId, title,
                                               ticket.history.first().createdMs, {}, {}, {}});
            }
        }
        // Match the sign gate: withdrawing a parent excludes its branch, even
        // when an individual child had already been signed.
        auto& target = groups[group];
        if (IntegrationAcceptance::withdrawn(ticket,target.withdrawn))
            target.withdrawn.insert(ticket.number);
        target.tickets.append(ticket);
        parents.insert(ticket.number, Parent{group, ticket.responderId, ticket.revision});
    }
    std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) {
        return a.createdMs != b.createdMs ? a.createdMs > b.createdMs : a.id < b.id;
    });
    for (qsizetype i = 0; i < groups.size(); ++i) positions.insert(groups.at(i).id, i);
    return true;
}

#include "CollaborationModule.h"
#include "../Shared/IntegrationAcceptance.h"

#include <QDebug>
#include <algorithm>
#include <utility>

namespace {
constexpr int MaxRevalidations = 3;

QString candidate(const CollaborationRequest& ticket) {
    const auto build = ticket.workflow.value("build").toObject();
    return WorkflowRules::detail::fresh(build,build["callId"].toString(),true)
        ? build["candidate_version"].toString() : QString{};
}

bool tested(const CollaborationRequest& verifier, const QString& version, const QString& directory, QString& error) {
    // A newer run may have started without its result reaching the journal.
    const auto execution = IntegrationAcceptance::executionRevision(verifier);
    return WorkflowRules::independentTests(verifier.workflow,execution,version) &&
        TicketBuildEvidence::settled(directory,execution,error);
}
}

// Group order is local to the authenticated request. Two deliveries can have
// the same timestamp, and a lower numbered ticket may be the last to deliver.
void CollaborationModule::PrepareCandidate(CollaborationRequest& delivery) const {
    int sequence = 0;
    QJsonArray checks;
    // A redelivery cannot silently drop a verifier lost during recovery.
    for (const auto& prior : delivery.workflow.value("verificationTickets").toArray())
        if (!records_.contains(prior.toInteger())) checks.append(prior);
    for (const auto number : groups_.value(roots_.value(delivery.number))) {
        if (withdrawn_.contains(number)) continue;
        const auto& peer = records_.constFind(number).value();
        sequence = std::max(sequence,peer.workflow.value("candidateSequence").toInt());
        if (peer.workflow.value("verificationOnly").toBool())
            checks.append(number);
    }
    delivery.workflow["candidateSequence"] = sequence + 1;
    delivery.workflow["verificationTickets"] = checks;
}

const CollaborationRequest* CollaborationModule::LatestDelivery(const QList<qint64>& members) const {
    const CollaborationRequest* latest = nullptr;
    for (const auto number : members) {
        if (withdrawn_.contains(number)) continue;
        const auto& peer = records_.constFind(number).value();
        if ((peer.status == "delivered" || peer.status == "signed") && IntegrationAcceptance::developer(peer)
            && (!latest || peer.workflow.value("candidateSequence").toInt() > latest->workflow.value("candidateSequence").toInt()))
            latest = &peer;
    }
    return latest;
}

void CollaborationModule::LaunchFinished(AgentApp::AgentModuleApi*) {
    // The roster and recovered ticket groups are complete. Reconcile the gap
    // between the two saves before SessionModule holds unsubmitted retries.
    for (const auto& members : std::as_const(groups_)) {
        if (members.size() < 2) continue;
        const auto* latest = LatestDelivery(members);
        if (!latest || latest->status != "delivered" || latest->workflow.value("candidateSequence").toInt() <= 0 ||
            latest->workflow.value("verificationTickets").toArray().isEmpty() ||
            !InProject(latest->projectId,latest->requesterId) || !InProject(latest->projectId,latest->responderId)) continue;
        // A later return or withdrawal must not revive a superseded candidate.
        const auto sequence = latest->workflow.value("candidateSequence").toInt();
        if (std::any_of(members.cbegin(),members.cend(),[&](qint64 number) {
            return !withdrawn_.contains(number) && records_.constFind(number)->workflow.value("candidateSequence").toInt() > sequence;
        })) continue;
        // Saving a peer may detach the ledger from a reader's snapshot.
        const auto delivery = *latest;
        ScheduleRevalidation(delivery);
    }
}

bool CollaborationModule::VerificationReady(const CollaborationRequest& ticket, QString& error) const {
    const bool independent = ticket.workflow.value("verificationOnly").toBool();
    const auto root = roots_.value(ticket.number);
    const auto members = groups_.value(root);
    // On sign-off, follow the durable references before enumerating surviving
    // peers. Missing and quarantined records are absent from the group index.
    if (ticket.status == "delivered") {
        for (const auto owner : members) {
            if (withdrawn_.contains(owner)) continue;
            const auto& delivery = records_.constFind(owner).value();
            if ((delivery.status != "delivered" && delivery.status != "signed") ||
                !IntegrationAcceptance::developer(delivery)) continue;
            const auto required = delivery.workflow.value("verificationTickets");
            if (!required.isUndefined() && !required.isArray()) {
                error = QStringLiteral("工单 #%1 的独立验证清单损坏，无法签收。").arg(owner);
                return false;
            }
            for (const auto& id : required.toArray()) {
                const auto number = id.toInteger();
                const auto peer = records_.constFind(number);
                if (peer != records_.cend() && peer->projectId == ticket.projectId && roots_.value(number) == root &&
                    peer->workflow.value("verificationOnly").toBool()) continue;
                error = QStringLiteral("工单 #%1 登记的独立验证单 #%2 缺失或归属不符，无法签收。")
                            .arg(owner).arg(number);
                return false;
            }
        }
    }
    if (!independent && !IntegrationAcceptance::developer(ticket)) return true;
    const auto* latest = LatestDelivery(members);
    // A parent must have its dependencies signed before it can deliver.
    // A sibling's older candidate cannot bind a test of that pending revision.
    for (auto child = &ticket; independent && latest && child->parentNumber; ) {
        const auto parent = records_.constFind(child->parentNumber);
        if (parent == records_.cend() || parent->revision != child->parentRevision ||
            (parent->status != "accepted" && parent->status != "returned")) break;
        if (IntegrationAcceptance::developer(*parent)) latest = nullptr;
        child = &parent.value();
    }
    if (!latest) {
        // An independent test can run before implementation delivery. It still
        // needs a complete result on the current sources, including at sign-off.
        if (!independent) return true;
        const auto directory = TicketDirectory(ticket.projectId,ticket.number);
        const auto checks = ticket.workflow.value("integrationChecks").toArray();
        if (!checks.isEmpty() && tested(ticket,checks.last().toObject()["candidate_version"].toString(),directory,error))
            return true;
        if (!error.isEmpty()) return false;
        error = QStringLiteral("工单 #%1 的独立测试尚未全部通过。请在同一候选版本上%2。")
                    .arg(ticket.number).arg(WorkflowRules::verificationInstruction(ticket.workflow));
        return false;
    }
    const auto version = candidate(*latest);
    for (const auto number : members) {
        if (withdrawn_.contains(number)) continue;
        const auto& peer = records_.constFind(number).value();
        if (!peer.workflow.value("verificationOnly").toBool() || (independent && number != ticket.number)) continue;
        if (peer.responderId != latest->responderId && (independent || peer.status == "signed") &&
            tested(peer,version,TicketDirectory(peer.projectId,peer.number),error))
            continue;
        if (!error.isEmpty()) return false;
        error = QStringLiteral("当前集成版本仍需工单 #%1 独立复验。请%2，通过后交付并签收验证单。")
                    .arg(number).arg(WorkflowRules::verificationInstruction(peer.workflow));
        return false;
    }
    return true;
}

void CollaborationModule::ScheduleRevalidation(const CollaborationRequest& delivery) {
    const auto version = candidate(delivery);
    const auto root = roots_.value(delivery.number);
    if (!root || version.isEmpty()) return;
    for (const auto& value : delivery.workflow.value("verificationTickets").toArray()) {
        auto peer = records_.value(value.toInteger());
        if (withdrawn_.contains(peer.number) || peer.projectId != delivery.projectId || roots_.value(peer.number) != root ||
            !peer.workflow.value("verificationOnly").toBool() || peer.responderId == delivery.responderId ||
            !InProject(peer.projectId,peer.requesterId) || !InProject(peer.projectId,peer.responderId)) continue;
        const bool signedOff = peer.status == "signed";
        const auto prior = peer.workflow.value("revalidation").toObject();
        // Pending, exhausted and already completed attempts on this candidate
        // are durable. Recovery must not spend another attempt or rewrite them.
        QString reason;
        if (prior["candidate_version"] == version ||
            tested(peer,version,TicketDirectory(peer.projectId,peer.number),reason)) continue;
        // Several implementations can finish before a pending verifier runs.
        // Retarget that same execution, without another event or retry.
        const bool pending = peer.status == "returned" && prior["state"] == "pending";
        if (!pending && !signedOff && peer.status != "delivered") continue;
        const auto attempts = prior["attempt"].toInt();
        const bool exhausted = !pending && attempts >= MaxRevalidations;
        QJsonObject next{{"sourceNumber",delivery.number},{"sourceRevision",delivery.revision},
            {"deliveryVersion",delivery.deliveryVersion},{"candidate_version",version},
            {"attempt",pending || exhausted ? attempts : attempts+1},{"state",exhausted ? "blocked" : "pending"}};
        QString error;
        if (pending || exhausted) {
            peer.workflow["revalidation"] = next;
            if (Save(peer,error)) Notify(peer.projectId,peer.number);
        } else {
            const auto operation = QStringLiteral("integration:%1:%2:%3:%4")
                .arg(delivery.number).arg(delivery.revision).arg(peer.number).arg(peer.revision);
            const auto note = QStringLiteral("工单 #%1 的交付 R%2 需要独立复验。请在当前源码上%3，通过后重新交付。")
                .arg(delivery.number).arg(delivery.deliveryVersion).arg(WorkflowRules::verificationInstruction(peer.workflow));
            CollaborationRequest result;
            ApplyAction(peer.projectId,peer.requesterId,peer.number,peer.revision,signedOff ? "reopen" : "return",
                        note,{},operation,result,error,false,signedOff ? peer.deliveryVersion : 0,{},nullptr,{},nullptr,nullptr,next);
        }
        // The implementation delivery is already durable. Its sign gate also
        // checks the actual receipts if publishing the second record failed.
        if (!error.isEmpty()) qWarning().noquote() << "Cannot schedule independent verification:" << error;
    }
}

#include "SessionModule.h"
#include "ModelServiceError.h"
#include "AgentStateFile.h"
#include "../Shared/TicketDeliveryScope.h"
#include "../Shared/IntegrationAcceptance.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>
#include <QUuid>
#include <algorithm>

namespace {
QString hashPrompt(const QString& text) {
    return QString::fromLatin1(QCryptographicHash::hash(text.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QList<qint64> ticketNumbers(const QString& name, bool multiple) {
    QStringList flags;
    for (const auto& arg : QCoreApplication::arguments())
        if (arg.startsWith(name)) flags.append(arg);
    if (flags.isEmpty()) return {};
    if (flags.size() != 1 || !flags.first().startsWith(name + '=')) {
        qWarning().noquote() << QStringLiteral("忽略无效或重复的 %1=<正整数工单号>").arg(name);
        return {};
    }
    const auto values = flags.first().mid(name.size()+1).split(',');
    if (!multiple && values.size() != 1) {
        qWarning().noquote() << name << "只接受一个工单号";
        return {};
    }
    QList<qint64> numbers;
    for (const auto& value : values) {
        bool ok = false;
        const auto number = value.toLongLong(&ok);
        if (!ok || number <= 0 || QString::number(number) != value) {
            qWarning().noquote() << name << "忽略无效工单号" << value;
            continue;
        }
        if (!numbers.contains(number)) numbers.append(number);
    }
    return numbers;
}
qint64 ticketArgument(const QString& name) {
    return ticketNumbers(name, false).value(0);
}

// A host ledger lookup does not pass through an actor's inbox. Check both
// participants against the same session roster as the dispatch planner.
bool hasParticipants(const CollaborationRequest& request, const QHash<QString,AgentSession>& members) {
    const auto from = members.constFind(request.requesterId), to = members.constFind(request.responderId);
    return from != members.cend() && to != members.cend() && !to->parentSessionId.isEmpty() &&
           from->projectId == request.projectId && to->projectId == request.projectId;
}

bool withdrawnBranch(const QMap<qint64,CollaborationRequest>& ledger, qint64 number) {
    while (number > 0) {
        const auto ticket = ledger.constFind(number);
        if (ticket == ledger.cend()) return false;
        if (ticket->status == "withdrawn") return true;
        if (ticket->parentNumber >= number) return false;
        number = ticket->parentNumber;
    }
    return false;
}

std::optional<qint64> pendingVerifier(const QMap<qint64,CollaborationRequest>& ledger,
                                      const CollaborationRequest& request, const QSet<qint64>* excluded = nullptr) {
    if (request.status != "delivered") return {};
    for (const auto value : request.workflow.value("verificationTickets").toArray()) {
        const auto number = value.toInteger();
        const auto peer = ledger.constFind(number);
        if (peer == ledger.cend() || peer->projectId != request.projectId) return number;
        if (excluded ? excluded->contains(number) : withdrawnBranch(ledger,number)) continue;
        if (peer->status != "signed" || peer->workflow.value("revalidation").toObject()["state"] == "blocked")
            return number;
    }
    return {};
}

struct Dependencies {
    qint64 latest = 0;
    qint64 readyMs = 0;
    QStringList pending;
    QJsonArray pendingNumbers;
};

// A returned parent has a new execution revision; earlier signed dependencies
// must not wake that revision or cause another turn after restart.
Dependencies dependenciesSince(const QList<CollaborationRequest>& inbox, qint64 parent, int revision, qint64 cursor) {
    Dependencies result;
    for (const auto& dependency : inbox) {
        if (dependency.parentNumber != parent || dependency.parentRevision != revision || dependency.number <= cursor) continue;
        result.latest = std::max(result.latest, dependency.number);
        if (dependency.status != "signed" && dependency.status != "withdrawn") {
            result.pending << QStringLiteral("#%1").arg(dependency.number);
            result.pendingNumbers.append(dependency.number);
        } else {
            result.readyMs = std::max(result.readyMs, dependency.history.last().createdMs);
        }
    }
    return result;
}
}

SessionModule::GuardianGrant SessionModule::EligibleGuardianGrant(qint64 number) const {
    if (number <= 0) return {};
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    const auto r = ledger.value(number);
    if (r.number != number || withdrawnBranch(ledger,number) || !hasParticipants(r,sessions_) ||
        sessions_.value(r.responderId).approvalMode != AgentApprovalMode::Ask ||
        (r.status != "open" && r.status != "accepted" && r.status != "returned" && r.status != "delivered")) return {};
    return {number, r.projectId, r.responderId};
}

void SessionModule::ReadGuardianGrant() {
    const auto saved = guardianGrant_;
    // Persisted explicit consent is bound to the original recipient. A historic turn's
    // effective policy only describes that turn and cannot authorize another one.
    if (saved != EligibleGuardianGrant(saved.number)) guardianGrant_ = {};
    const auto requested = ticketArgument(QStringLiteral("--review-with-guardian"));
    if (requested) {
        const auto eligible = EligibleGuardianGrant(requested);
        if (eligible.number) guardianGrant_ = eligible;
        else qWarning().noquote() << QStringLiteral("忽略 #%1 的自动审查授权：未找到符合条件的 Ask 工单").arg(requested);
    }
    if (saved != guardianGrant_) {
        QString error;
        if (!Save(error)) {
            guardianGrant_ = {};
            qWarning().noquote() << "Cannot persist collaboration review grant:" << error;
            return;
        }
    }
    if (!guardianGrant_.number) return;
    auto job = dispatches_.find(guardianGrant_.number);
    if (job != dispatches_.end() && IsGuardianDispatch(*job) && !job->guardianApplied &&
        !job->guardianRecoveryUsed && !job->work.turnId.isEmpty() && job->userStoppedTurn != job->work.turnId) {
        recoveringAskTurn_ = job->work.turnId;
        if (job->work.phase == "blocked") {
            job->work.phase = "starting";
            job->work.blockerCode.clear();
            job->work.detail = QStringLiteral("恢复原回合，核对已执行的工作");
        }
    }
    qInfo().noquote() << QStringLiteral("工单 #%1 保留执行方自动审查授权，至签收、撤回或修改审批模式结束").arg(guardianGrant_.number);
}

void SessionModule::ReadContinuation() {
    for (const auto number : ticketNumbers(QStringLiteral("--continue-collaboration"), true))
        ReadContinuation(number);
}

bool SessionModule::MatchesRequest(const Dispatch& job, const CollaborationRequest& request) const {
    const auto& work = job.work;
    if (request.number != work.number || request.revision != work.revision || !hasParticipants(request,sessions_)) return false;
    if (work.kind == "review")
        return request.requesterId == job.owner && request.status == "delivered" &&
               request.deliveryVersion > 0 && request.deliveryVersion == job.deliveryVersion;
    return request.responderId == job.owner && (request.status == "accepted" || request.status == "returned");
}

bool SessionModule::AwaitingWorkflowReview(const Dispatch& job) const {
    if (job.work.kind != "execute" || !dispatchLedger_) return false;
    const auto order = dispatchLedger_->DispatchSnapshot().value(job.work.number);
    return MatchesRequest(job,order) && order.workflow.value("stage") == "escalated";
}

bool SessionModule::CheckDeliveryScope(const Dispatch& job, QString& error) const {
    if (job.work.kind != "execute") return true;
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    const auto ticket = ledger.constFind(job.work.number);
    if (ticket == ledger.cend() || withdrawnBranch(ledger,job.work.number) || !MatchesRequest(job,*ticket)) {
        error = QStringLiteral("工单或执行修订已变化，请核对最新工单。");
        return false;
    }
    const auto owner = sessions_.value(job.owner);
    for (const auto& project : projects_->Projects())
        if (project.id == owner.projectId)
            return TicketDeliveryScope::check(ledger,*ticket,project,owner.relativeDirectories,error,this);
    error = QStringLiteral("未找到工单所属项目。");
    return false;
}

void SessionModule::ReadContinuation(qint64 number, bool checkedNow) {
    if (withdrawnBranch(dispatchLedger_->DispatchSnapshot(),number)) return;
    auto job = dispatches_.find(number);
    if (job != dispatches_.end() && (job->userStoppedTurn.isEmpty() || job->userStoppedTurn != job->work.turnId)) {
        const auto session = sessions_.value(job->owner);
        for (const auto& r : collaboration_->Requests(session.projectId, session.id)) {
            if (!MatchesRequest(*job, r)) continue;
            if (r.workflow.value("stage") == "escalated") break;
            const bool review = job->work.kind == "review";
            // A failed review may only retry the exact delivered version, on explicit request.
            // Reconcile its native result before admitting a new turn, regardless of the error text.
            if (review && (job->work.phase != "blocked" ||
                           (job->work.turnId.isEmpty() && !job->awaitingAdmission))) break;
            // A UI request has just passed CanContinue in this same call. Startup
            // requests have no such decision and must check the current scope here.
            if (!checkedNow && job->work.phase == "blocked") {
                QString reason;
                const bool replacement = job->work.turnId.isEmpty() && !job->missingThreadId.isEmpty() &&
                                         !session.threadId.isEmpty();
                if (replacement ? !CanContinue(*job) : !CheckDeliveryScope(*job,reason)) break;
            }
            if (job->work.phase == "blocked" && job->work.turnId.isEmpty()) {
                if (!job->awaitingAdmission || !job->userStoppedTurn.isEmpty()) break;
                if (!job->missingThreadId.isEmpty() && !session.threadId.isEmpty()) {
                    // Keep the durable job blocked until this replacement's own probe completes.
                    job->replacementCheck = session.threadId;
                    return;
                }
                // The durable admission marker proves turn/start has not been sent.
                job->awaitingAdmission = false;
                job->work.phase = "queued";
                job->work.blockerCode.clear();
                job->work.detail = job->title;
                SaveDispatches();
            } else if (job->work.phase == "queued" && job->work.turnId.isEmpty()) {
                // The durable intent changes to starting *before* submitting a turn.
                if (!job->resumedFrom.isEmpty()) return; // The preceding resume is already queued.
                job->resumedFrom = QStringLiteral("queued");
                job->receiptOnly = true;
                job->work.detail = QStringLiteral("继续已排队工作");
                SaveDispatches();
            } else if (!session.threadId.isEmpty() && !job->continuedTurns.contains(job->work.turnId) &&
                       (!job->work.turnId.isEmpty() || job->work.phase == "starting")) {
                continuations_.insert(number, {number, r.revision, session.id, session.threadId, job->work.turnId, review});
                if (job->work.phase == "blocked") {
                    job->work.phase = "starting";
                    job->work.blockerCode.clear();
                    job->work.detail = QStringLiteral("核对原回合终态后接续");
                }
            } else break;
            qInfo().noquote() << QStringLiteral("本次启动核对 #%1 修订 %2 的原执行回合；空闲且有终态依据后仅接续一次")
                                     .arg(number).arg(r.revision);
            return;
        }
    }
    qInfo().noquote() << QStringLiteral("忽略 #%1 的升级接续：无匹配的待执行记录或该来源回合已接续").arg(number);
}

bool SessionModule::HasPendingModelWork(const AgentSession& session, qint64 resumeReview) const {
    const auto state = states_.constFind(session.id);
    if (state != states_.cend() && (state->opening || state->chat.busy || !state->turnId.isEmpty() ||
                                    !state->queuedText.isEmpty())) return true;
    if (unfinishedOwners_.contains(session.id) || reconnectPending_.contains(session.id) ||
        isolatedActiveOwners_.contains(session.id)) return true;
    if (execution_) {
        for (const auto& work : execution_->Work(session.projectId))
            if (work.owner == session.id || work.actor == session.id) return true;
    }
    // A dispatch may be waiting for a dependency or a slot before the adapter sees it.
    const auto ledger = resumeReview ? dispatchLedger_->DispatchSnapshot() : QMap<qint64,CollaborationRequest>{};
    for (const auto& job : dispatches_) {
        if (job.owner != session.id || (job.work.phase == "blocked" && job.replacementCheck.isEmpty())) continue;
        if (resumeReview && job.work.phase == "waiting") continue;
        if (resumeReview && job.work.phase == "queued" && job.work.kind == "review" && job.work.turnId.isEmpty()) {
            // Any review parked behind an unfinished verifier has no runnable
            // turn, including when it belongs to a second group of this reviewer.
            const auto request = ledger.constFind(job.work.number);
            if (request != ledger.cend() && MatchesRequest(job,*request) && pendingVerifier(ledger,*request)) continue;
        }
        return true;
    }
    return false;
}

bool SessionModule::CanContinue(const Dispatch& job, QString* refusal) const {
    if (refusal) refusal->clear();
    const auto& work = job.work;
    if (work.phase != "blocked" || !dispatchStorageError_.isEmpty() ||
        (!job.userStoppedTurn.isEmpty() && (work.turnId.isEmpty() || job.userStoppedTurn == work.turnId))) return false;
    const auto owner = sessions_.value(job.owner);
    const bool review = work.kind == "review";
    // A suspended parent may itself be waiting for this review, without occupying a turn.
    if (HasPendingModelWork(owner, review ? work.number : 0)) return false;
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    const auto request = ledger.value(work.number);
    if (!MatchesRequest(job,request) || withdrawnBranch(ledger,work.number) ||
        (review ? pendingVerifier(ledger,request).has_value() : request.workflow.value("stage") == "escalated")) return false;
    QString reason;
    if (!CheckDeliveryScope(job,reason)) {
        if (refusal) *refusal = reason;
        return false;
    }
    if (work.turnId.isEmpty()) {
        if (!job.awaitingAdmission) return false;
        if (job.missingThreadId.isEmpty() || owner.threadId.isEmpty()) return true;
        const auto state = states_.constFind(job.owner);
        const QUuid previous(job.missingThreadId), replacement(owner.threadId);
        return job.resumedFrom.isEmpty() && provisionalThreads_.contains(job.owner) &&
               !lastDispatchTurn_.contains(job.owner) && !previous.isNull() && !replacement.isNull() && previous != replacement &&
               (state == states_.cend() || (!state->opened && state->pendingTasks.isEmpty()));
    }
    if (owner.threadId.isEmpty() || job.continuedTurns.contains(work.turnId)) return false;
    const auto state = states_.constFind(job.owner);
    // A cold worker is opened for reconciliation only. Its snapshot must confirm
    // the end of this exact turn before a new turn can be admitted.
    return state == states_.cend() || !state->opened ||
           (job.terminalTurn == work.turnId && (!review || job.terminalStatus == "failed"));
}

QList<AgentOutgoingDispatch> SessionModule::OutgoingDispatches(const QString& requester) const {
    QList<AgentOutgoingDispatch> result;
    const auto actor = sessions_.value(requester);
    if (actor.id.isEmpty() || !actor.parentSessionId.isEmpty() || !collaboration_) return result;
    for (const auto& r : collaboration_->Requests(actor.projectId, requester)) {
        if (r.requesterId != requester || (r.status != "accepted" && r.status != "returned")) continue;
        const auto job = dispatches_.constFind(r.number);
        if (job == dispatches_.cend() || job->owner != r.responderId || job->work.kind != "execute" ||
            job->work.revision != r.revision) continue;
        const auto peer = sessions_.value(job->owner);
        if (peer.projectId != actor.projectId) continue;
        const auto goal = r.origin.threadId == actor.threadId && !r.origin.turnId.isEmpty()
            ? r.origin.userRequest.trimmed() : QString{};
        auto work = job->work;
        work.userStopped = work.phase == "blocked" && !work.turnId.isEmpty() && work.turnId == job->userStoppedTurn;
        const bool allowed = CanContinue(*job,&work.continueBlockReason);
        result.append({work, peer.id, peer.name, r.title, goal, allowed});
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.work.number > b.work.number; });
    return result;
}

AgentCollaborationWork SessionModule::RecoverableDispatch(const QString& owner) const {
    return OwnerContinuation(owner);
}

AgentCollaborationWork SessionModule::OwnerContinuation(const QString& owner, const Dispatch* checked) const {
    if (!dispatchStorageError_.isEmpty()) return {};
    const auto eligible = [&](const Dispatch& job) { return &job == checked || CanContinue(job); };
    // A reviewer can have several paused approvals after restart. Offer the
    // earliest eligible review by its exact number, without resuming the rest.
    const Dispatch* review = nullptr;
    AgentCollaborationWork unsubmitted;
    bool ambiguous = false;
    for (const auto& job : dispatches_) {
        if (job.owner != owner || !job.awaitingAdmission || !job.work.turnId.isEmpty() || !eligible(job)) continue;
        if (job.work.kind == "review") {
            if (!review || job.readyMs < review->readyMs ||
                (job.readyMs == review->readyMs && job.work.number < review->work.number)) review = &job;
        } else if (unsubmitted.number) ambiguous = true;
        else unsubmitted = job.work;
    }
    if (review) return review->work;
    if (ambiguous) return {};
    if (unsubmitted.number) return unsubmitted;
    const auto state = states_.constFind(owner);
    if (state == states_.cend() || !state->opened || state->chat.lastTurnId.isEmpty()) return {};
    const auto source = CollaborationTurn(owner, state->chat.lastTurnId);
    const auto job = dispatches_.constFind(source.number);
    if (!source.number || job == dispatches_.cend() || job->owner != owner || job->work.kind != source.kind ||
        job->work.revision != source.revision || job->work.turnId != source.turnId || !eligible(*job)) return {};
    return job->work;
}

bool SessionModule::ContinueDispatch(const QString& actor, const AgentCollaborationWork& expected, QString& error) {
    error.clear();
    QString owner;
    // Only the exact owner or its requesting project lead may learn the live
    // refusal. Never trust the display field or probe unrelated assignments.
    const auto current = dispatches_.constFind(expected.number);
    if (current != dispatches_.cend() && current->work == expected) {
        const auto caller = sessions_.value(actor);
        const auto request = dispatchLedger_->DispatchSnapshot().value(expected.number);
        const bool own = current->owner == actor;
        const bool lead = current->work.kind == "execute" && !caller.id.isEmpty() && caller.parentSessionId.isEmpty() &&
                          request.requesterId == actor && request.projectId == caller.projectId;
        const bool specificReview = own && expected.kind == "review" && expected.turnId.isEmpty();
        if ((own || lead) && CanContinue(*current,&error) &&
            (!own || specificReview || OwnerContinuation(actor,&*current) == expected))
            owner = current->owner;
    }
    if (owner.isEmpty()) {
        if (error.isEmpty()) error = QStringLiteral("工单或会话状态已变化，未重复启动。");
        return false;
    }
    // Both entry points use the same revision checks and one-shot receipt.
    ReadContinuation(expected.number,true);
    auto& job = dispatches_[expected.number];
    if (expected.turnId.isEmpty() && (job.work.phase == "queued" || !job.replacementCheck.isEmpty())) {
        if (!dispatchStorageError_.isEmpty()) {
            error = dispatchStorageError_;
            return false;
        }
        Notify(owner);
        ScheduleDispatch();
        return true;
    }
    if (!MatchesContinuation(job) || job.work.phase != "starting") {
        error = QStringLiteral("工单已变更或不再由当前会话执行，未启动。");
        return false;
    }
    auto& state = states_[owner];
    if (!state.opened) {
        continuations_[expected.number].requireTerminal = true;
        Notify(owner);
        ScheduleDispatch();
        return true;
    }
    FinishDispatch(job, job.terminalStatus, expected.detail);
    if (!SaveDispatches()) {
        error = dispatchStorageError_;
        return false;
    }
    if (state.chat.lastTurnId == expected.turnId) {
        state.chat.error.clear();
        state.chat.interrupted = false;
    }
    Notify(owner);
    ScheduleDispatch();
    return true;
}

bool SessionModule::MatchesContinuation(const Dispatch& job) const {
    const auto grant = continuations_.constFind(job.work.number);
    return grant != continuations_.cend() && grant->revision == job.work.revision && grant->owner == job.owner &&
           grant->thread == sessions_.value(job.owner).threadId &&
           !job.continuedTurns.contains(job.work.turnId);
}

bool SessionModule::IsGuardianDispatch(const Dispatch& job) const {
    if (guardianGrant_.number <= 0 || job.work.number != guardianGrant_.number || job.owner != guardianGrant_.originalOwner ||
        job.work.kind != "execute" || sessions_.value(job.owner).approvalMode != AgentApprovalMode::Ask) return false;
    const auto request = dispatchLedger_->DispatchSnapshot().value(job.work.number);
    return request.projectId == guardianGrant_.project && MatchesRequest(job,request);
}

AgentApprovalMode SessionModule::DispatchMode(const AgentSession& session, qint64 number) const {
    const auto job = dispatches_.constFind(number);
    if (job != dispatches_.cend() && job->owner == session.id && IsGuardianDispatch(*job))
        return AgentApprovalMode::AutoReview;
    return session.approvalMode;
}

AgentCollaborationWork SessionModule::CollaborationTurn(const QString& owner, const QString& turnId) const {
    const auto known = lastDispatchTurn_.constFind(owner);
    if (turnId.isEmpty() || known == lastDispatchTurn_.cend() || known->turnId != turnId) return {};
    return {known->number, known->revision, known->kind, {}, known->turnId, {}};
}

QList<AgentCollaborationWork> SessionModule::CollaborationWork(const QString& owner) const {
    QList<AgentCollaborationWork> result;
    qint64 queuedTicket = 0;
    if (execution_) {
        const auto candidate = submitting_.value(owner,preparedDispatch_.value(owner));
        if (candidate) {
            for (const auto& slot : execution_->Work(sessions_.value(owner).projectId)) {
                if (slot.actor == owner && slot.owner == owner && slot.phase == "queued") {
                    queuedTicket = candidate;
                    break;
                }
            }
        }
    }
    for (const auto& job : dispatches_) {
        if (job.owner != owner) continue;
        auto work = job.work;
        work.userStopped = work.phase == "blocked" && !work.turnId.isEmpty() && work.turnId == job.userStoppedTurn;
        if (!dispatchStorageError_.isEmpty()) {
            work.phase = "blocked";
            work.blockerCode = QStringLiteral("dispatch_storage_failed");
            work.detail = dispatchStorageError_;
        } else if (work.phase == "blocked" && !work.userStopped) {
            CanContinue(job,&work.continueBlockReason);
        } else if (work.number == queuedTicket && (work.phase == "starting" || work.phase == "queued")) {
            work.phase = "queued";
        } else if (openingDispatch_.value(owner) == work.number && work.phase == "queued") {
            work.phase = "starting";
        }
        result.append(work);
    }
    return result;
}

bool SessionModule::LoadDispatches(QString& error) {
    QJsonObject index;
    if (!AgentApp::StateFile::Load(dispatchPath_, index, error)) return false;
    if (index.isEmpty()) return true;
    if (index["version"].toInt() != 1 || !index["jobs"].isArray() ||
        !index["turns"].isArray()) return false;
    const auto* recovery = dynamic_cast<const ICollaborationRecovery*>(collaboration_);
    for (const auto value : index["turns"].toArray()) {
        const auto row = value.toObject();
        const auto owner = row["owner"].toString();
        if (removal_ && removal_->IsRemoved(owner)) continue;
        if (!row.value("unfinished").isBool()) {
            error = QStringLiteral("协作回合缺少有效的终态标记。");
            return false;
        }
        if (recovery && recovery->IsQuarantined(row["number"].toInteger())) {
            isolatedTurns_.append(row);
            if (row["unfinished"].toBool()) isolatedActiveOwners_.insert(owner);
            continue;
        }
        AgentCollaborationWork identity{row["number"].toInteger(), row["revision"].toInt(), row["kind"].toString(),
                                        {}, row["turn"].toString(), {}};
        if (!sessions_.contains(owner) || lastDispatchTurn_.contains(owner) || identity.number <= 0 ||
            identity.revision < 1 || identity.turnId.isEmpty() ||
            (identity.kind != "execute" && identity.kind != "review")) {
            error = QStringLiteral("协作回合身份索引无效");
            return false;
        }
        lastDispatchTurn_.insert(owner, identity);
        lastDispatchEventId_.insert(owner, row["eventId"].toString());
        if (row["unfinished"].toBool()) unfinishedOwners_.insert(owner);
    }
    for (const auto value : index["jobs"].toArray()) {
        const auto row = value.toObject();
        Dispatch job;
        job.work = {row["number"].toInteger(), row["revision"].toInt(), row["kind"].toString(),
                    row["phase"].toString(), row["turn"].toString(), row["detail"].toString()};
        job.work.blockerCode = row["blockerCode"].toString();
        job.owner = row["owner"].toString();
        if (removal_ && removal_->IsRemoved(job.owner)) continue;
        if (recovery && recovery->IsQuarantined(job.work.number)) {
            // A malformed ticket is not proof of cancellation. Preserve admission
            // markers exactly, without opening or resubmitting this work.
            isolatedJobs_.append(row);
            if (job.work.phase == "running" || (job.work.phase == "starting" && !row["awaitingAdmission"].toBool()))
                isolatedActiveOwners_.insert(job.owner);
            continue;
        }
        job.title = row["title"].toString();
        job.promptHash = row["promptHash"].toString();
        job.eventId = row["eventId"].toString();
        job.missingThreadId = row["missingThreadId"].toString();
        job.deliveryVersion = row["deliveryVersion"].toInt();
        job.readyMs = row["readyMs"].toInteger();
        job.resumedThroughDependency = row["resumedThroughDependency"].toInteger();
        if (job.work.phase == "waiting") {
            job.waitingFor = row["waitingFor"].toArray();
            if (recovery) {
                const auto session = sessions_.value(job.owner);
                job.unresolvedDependencies = job.waitingFor.isEmpty() &&
                    recovery->HasUnreadableTickets(session.projectId,{},{},{},0);
                for (const auto child : std::as_const(job.waitingFor))
                    if (recovery->IsQuarantined(child.toInteger())) job.unresolvedDependencies = true;
            }
        }
        job.receiptOnly = row["receiptOnly"].toBool();
        if (row["awaitingAdmission"].toBool() && job.work.phase == "starting" && job.work.turnId.isEmpty()) {
            job.work.phase = "queued";
            job.work.detail = job.title;
        }
        job.awaitingAdmission = row["awaitingAdmission"].toBool() && job.work.phase == "blocked" && job.work.turnId.isEmpty();
        job.admissionCancelled = row["admissionCancelled"] == true && row["awaitingAdmission"] == false &&
                                 job.work.phase == "blocked" && job.work.turnId.isEmpty();
        job.guardianApplied = row["guardianApplied"].toBool();
        job.guardianRecoveryUsed = row["guardianRecoveryUsed"].toBool();
        job.outputLimitRecoveryTurn = row["outputLimitRecoveryTurn"].toString();
        job.resumedFrom = row["resumedFrom"].toString();
        for (const auto source : row["continuedTurns"].toArray()) {
            const auto turn = source.toString();
            if (turn.trimmed().isEmpty() || job.continuedTurns.contains(turn)) {
                error = QStringLiteral("工单 #%1 的接续回合为空或重复。").arg(job.work.number);
                return false;
            }
            job.continuedTurns.append(turn);
        }
        if ((row.contains("continuedTurns") && !row["continuedTurns"].isArray()) ||
            (row.contains("resumedFrom") && !row["resumedFrom"].isString()) ||
            (!job.resumedFrom.isEmpty() && job.resumedFrom != "queued" && !job.continuedTurns.contains(job.resumedFrom)) ||
            (!job.outputLimitRecoveryTurn.isEmpty() && !job.continuedTurns.contains(job.outputLimitRecoveryTurn))) {
            error = QStringLiteral("工单 #%1 的接续来源与已接续回合记录不符。").arg(job.work.number);
            return false;
        }
        job.userStoppedTurn = row["userStoppedTurn"].toString();
        job.closingTurn = row["closingTurn"].toString();
        if (job.work.number <= 0 || job.work.revision < 1 || !sessions_.contains(job.owner) || job.resumedThroughDependency < 0 ||
            (row.contains("blockerCode") && (!row["blockerCode"].isString() ||
             (!job.work.blockerCode.isEmpty() && job.work.phase != "blocked"))) ||
            (row.contains("missingThreadId") && job.missingThreadId.trimmed().isEmpty()) ||
            (job.work.phase == "waiting" && (job.work.kind != "execute" || !job.work.turnId.isEmpty())) ||
            dispatches_.contains(job.work.number) || (job.work.kind != "execute" && job.work.kind != "review") ||
            !QStringList{"starting","running","blocked","queued","waiting"}.contains(job.work.phase)) {
            error = QStringLiteral("协作派发索引含无效记录");
            return false;
        }
        dispatches_.insert(job.work.number, job);
        if (!job.work.turnId.isEmpty() && lastDispatchTurn_.value(job.owner).turnId == job.work.turnId)
            lastDispatchEventId_.insert(job.owner, job.eventId);
    }
    return true;
}

bool SessionModule::SaveDispatches() {
    QJsonArray jobs = isolatedJobs_;
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    for (const auto& job : std::as_const(dispatches_)) {
        const auto& w = job.work;
        const auto ticket = ledger.constFind(w.number);
        if (ticket != ledger.cend() && ticket->status == "signed") continue;
        QJsonObject row{{"number",w.number},{"revision",w.revision},{"kind",w.kind},{"phase",w.phase},
            {"turn",w.turnId},{"detail",w.detail},{"owner",job.owner},{"title",job.title},{"promptHash",job.promptHash},{"eventId",job.eventId},
            {"deliveryVersion",job.deliveryVersion},{"readyMs",job.readyMs},{"receiptOnly",job.receiptOnly},
            {"resumedThroughDependency",job.resumedThroughDependency},
            {"guardianApplied",job.guardianApplied},{"guardianRecoveryUsed",job.guardianRecoveryUsed},{"resumedFrom",job.resumedFrom},
            {"outputLimitRecoveryTurn",job.outputLimitRecoveryTurn},
            {"continuedTurns",QJsonArray::fromStringList(job.continuedTurns)},{"userStoppedTurn",job.userStoppedTurn},
            {"closingTurn", job.closingTurn},{"awaitingAdmission",job.awaitingAdmission}};
        if (!job.missingThreadId.isEmpty()) row["missingThreadId"] = job.missingThreadId;
        if (!w.blockerCode.isEmpty()) row["blockerCode"] = w.blockerCode;
        if (job.admissionCancelled) row["admissionCancelled"] = true;
        if (w.phase == "waiting" && !job.waitingFor.isEmpty()) row["waitingFor"] = job.waitingFor;
        jobs.append(row);
    }
    QString error;
    QJsonArray turns;
    // The last-turn index has one row per owner. A completed isolated turn
    // may be superseded by new work, while an unfinished one holds its owner.
    for (const auto value : std::as_const(isolatedTurns_))
        if (!lastDispatchTurn_.contains(value.toObject()["owner"].toString())) turns.append(value);
    for (auto it = lastDispatchTurn_.cbegin(); it != lastDispatchTurn_.cend(); ++it) {
        const auto& w = it.value();
        turns.append(QJsonObject{{"owner",it.key()},{"turn",w.turnId},{"kind",w.kind},{"eventId",lastDispatchEventId_.value(it.key())},{"unfinished",unfinishedOwners_.contains(it.key())},
                                 {"number",w.number},{"revision",w.revision}});
    }
    if (AgentApp::StateFile::Save(dispatchPath_, {{"version",1},{"jobs",jobs},{"turns",turns}}, error)) return true;
    dispatchStorageError_ = QStringLiteral("无法保存协作调度记录：%1").arg(error);
    // Dispatch is suspended for every owner. Another cold open can still be
    // waiting for its thread and will no longer reach AdvanceQueue. Return
    // only reservations the scheduler confirms have not crossed admission.
    if (execution_) {
        for (auto it = preparedDispatch_.begin(); it != preparedDispatch_.end();) {
            if (execution_->ReleasePrepared(it.key())) it = preparedDispatch_.erase(it);
            else ++it;
        }
    }
    qCritical().noquote() << dispatchStorageError_;
    Notify({});
    return false;
}

QString SessionModule::DispatchEnvelope(const Dispatch& job) const {
    const auto& w = job.work;
    const auto requests = collaboration_->Requests(sessions_.value(job.owner).projectId, job.owner);
    QJsonArray dependencies;
    QJsonObject event;
    for (const auto& request : requests) {
        if (job.resumedThroughDependency && request.parentNumber == w.number &&
            request.parentRevision == w.revision && request.requesterId == job.owner)
            dependencies.append(QJsonObject{{"number",request.number},{"status",request.status},{"delivery_version",request.deliveryVersion}});
        if (request.number == w.number && request.revision == w.revision)
            event = {{"version",1},{"event_id",job.eventId},{"number",w.number},{"revision",w.revision},{"kind",w.kind},
                     {"project",request.projectId},{"requester",request.requesterId},{"responder",request.responderId},
                     {"delivery_version",job.deliveryVersion}};
    }
    if (event.isEmpty()) return {};
    if (!dependencies.isEmpty()) event.insert("dependencies",dependencies);
    if (!job.resumedFrom.isEmpty()) event.insert("resumed_from",job.resumedFrom);
    if (job.receiptOnly) event.insert("reconcile",true);
    return QString::fromUtf8(QJsonDocument(event).toJson(QJsonDocument::Compact));
}

QString SessionModule::PendingCollaborationReceipt(const QString& owner) const {
    for (const auto& job : dispatches_)
        if (job.owner == owner && !job.eventId.isEmpty() && job.work.phase == "starting" &&
            job.work.turnId.isEmpty() && !job.awaitingAdmission) return job.promptHash;
    return {};
}

QStringList SessionModule::PendingCollaborationTurns(const QString& owner, const QString& thread) const {
    const auto session = sessions_.constFind(owner);
    if (thread.isEmpty() || session == sessions_.cend() || session->threadId != thread ||
        !dispatchLedger_ || !dispatchStorageError_.isEmpty()) return {};
    QSet<QString> turns;
    // A delivery or withdrawal can outlive the job but still own an execution slot.
    if (unfinishedOwners_.contains(owner)) turns.insert(lastDispatchTurn_.value(owner).turnId);
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    for (const auto& job : dispatches_) {
        const auto& work = job.work;
        if (job.owner != owner || work.turnId.isEmpty() ||
            (work.phase != "blocked" && work.phase != "starting" && work.phase != "running")) continue;
        if (MatchesRequest(job,ledger.value(work.number))) turns.insert(work.turnId);
    }
    turns.remove(QString{});
    return turns.values();
}

SessionModule::Dispatch SessionModule::NewDispatch(const CollaborationRequest& request) {
    const bool review = request.status == "delivered";
    Dispatch job;
    job.owner = review ? request.requesterId : request.responderId;
    job.title = request.title;
    job.work = {request.number,request.revision,review ? "review" : "execute","queued",{},request.title};
    job.readyMs = request.history.last().createdMs;
    job.deliveryVersion = request.deliveryVersion;
    return job;
}

void SessionModule::HoldRestoredVerifications() {
    // Publishing a return and writing its dispatch are separate durable steps.
    // Startup can recover either side without initiating a new verification turn.
    if (!dispatchStorageError_.isEmpty()) return;
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    bool changed = false;
    QSet<qint64> excluded;
    for (const auto& request : ledger) {
        if (IntegrationAcceptance::withdrawn(request,excluded)) {
            excluded.insert(request.number);
            continue;
        }
        if ((request.status != "returned" && request.status != "delivered") ||
            !request.workflow.value("verificationOnly").toBool() ||
            request.workflow.value("revalidation").toObject().isEmpty() || !hasParticipants(request,sessions_)) continue;
        auto& job = dispatches_[request.number];
        if (job.work.revision != request.revision) job = NewDispatch(request);
        if (job.work.phase != "queued" || !job.work.turnId.isEmpty()) continue;
        job.awaitingAdmission = true;
        Block(job,QStringLiteral("独立复验已暂停，请确认后继续原单。"));
        changed = true;
    }
    if (changed) SaveDispatches();
}

void SessionModule::ScheduleDispatch() {
    if (!dispatchContext_ || !dispatchStorageError_.isEmpty()) return;
    if (dispatchScheduled_) { dispatchDirty_ = true; return; }
    dispatchScheduled_ = true;
    QTimer::singleShot(0, dispatchContext_, [this] {
        dispatchDirty_ = false;
        // Qt containers share immutable storage. Never dereference a live module
        // from the planner or keep an iterator into records_ across a callback.
        const auto ledger = dispatchLedger_->DispatchSnapshot();
        dispatchPlanner_.Post([ledger,members=sessions_,jobs=dispatches_,grant=guardianGrant_.number] {
            DispatchPlan plan;
            for (const auto& request : ledger)
                if (IntegrationAcceptance::withdrawn(request,plan.withdrawnParents))
                    plan.withdrawnParents.insert(request.number);
            for (const auto& request : ledger) {
                if (!hasParticipants(request,members)) continue;
                if (request.parentNumber)
                    plan.dependencies[request.parentNumber].append(request);
                // Keep withdrawn ancestors for cascading cancellation. Finished
                // signed records only participate in dependency/guardian cleanup.
                if (request.status=="signed" && request.number!=grant) continue;
                if (request.status=="withdrawn" && !jobs.contains(request.number) &&
                    request.number!=grant)
                    continue;
                if (const auto verifier = pendingVerifier(ledger,request,&plan.withdrawnParents))
                    plan.pendingVerification.insert(request.number,*verifier);
                plan.tickets.append(request);
            }
            return plan;
        },[this](const DispatchPlan& plan) {
            dispatchScheduled_ = false;
            if (dispatchDirty_) { ScheduleDispatch(); return; }
            if (dispatchStorageError_.isEmpty()) PumpDispatch(plan);
        });
    });
}

void SessionModule::Block(Dispatch& job, const QString& reason, const QString& code) {
    job.replacementCheck.clear();
    job.work.phase = "blocked";
    job.work.blockerCode = code;
    job.work.detail = turnFailureText(reason);
}

void SessionModule::CancelAdmission(Dispatch& job) {
    // A queued reservation can be cancelled either before Open replies or after
    // an envelope was staged. Neither an empty turn nor a diagnostic proves it.
    job.admissionCancelled = job.awaitingAdmission && job.work.turnId.isEmpty();
    job.awaitingAdmission = false;
    if (job.admissionCancelled) job.missingThreadId.clear();
    Block(job, QStringLiteral("工单排队已取消，未启动回合"),QStringLiteral("admission_cancelled"));
}

QString SessionModule::ActiveDispatchDetail(const Dispatch& job) {
    if (!job.resumedFrom.isEmpty() && job.resumedFrom == job.outputLimitRecoveryTurn)
        return QStringLiteral("输出未完整返回，接续 · %1").arg(job.title);
    if (!job.resumedFrom.isEmpty() || job.guardianRecoveryUsed) return QStringLiteral("接续 · %1").arg(job.title);
    if (job.receiptOnly) return QStringLiteral("核对回执 · %1").arg(job.title);
    return job.title;
}

void SessionModule::PumpDispatch(const DispatchPlan& plan) {
    waitingForExecution_.clear(); // Recomputed from current heads, excluding withdrawn and superseded jobs.
    QSet<qint64> live;
    QSet<QString> changed;
    QHash<QString, QString> withdrawnTurns;
    auto withdrawn = plan.withdrawnParents;
    for (auto request : plan.tickets) {
        if (request.status != "signed" && request.status != "withdrawn" && withdrawn.contains(request.parentNumber)) {
            CollaborationRequest cancelled;
            QString error;
            const auto operation = QStringLiteral("scheduler:withdraw:%1:%2:%3")
                                       .arg(request.parentNumber).arg(request.number).arg(request.revision);
            const auto note = QStringLiteral("上游工单 #%1 已撤回").arg(request.parentNumber);
            if (collaboration_->Apply(request.projectId, request.requesterId, request.number, request.revision,
                                      "withdraw", note, {}, operation, cancelled, error)) {
                request = cancelled;
            } else {
                // The durable parent's withdrawal wins even if recording the child's
                // event failed. Stop work and retry persistence on the next scan.
                request.status = "withdrawn";
                qWarning().noquote() << "Cannot record dependent ticket withdrawal:" << request.number << error;
            }
        }
        if (request.number == guardianGrant_.number && request.projectId == guardianGrant_.project && request.responderId == guardianGrant_.originalOwner &&
            (request.status == "signed" || request.status == "withdrawn")) {
            guardianGrant_ = {};
            recoveringAskTurn_.clear();
            QString error;
            if (!Save(error)) qWarning().noquote() << "Cannot clear finished review grant:" << error;
        }
        if (request.status == "withdrawn") {
            withdrawn.insert(request.number);
            const auto prior = dispatches_.constFind(request.number);
            if (prior != dispatches_.cend()) {
                // Retain submitted turns until their terminal receipt. On restart the
                // original thread is resumed and interrupted before it can do more work.
                if (prior->work.phase == "running") {
                    live.insert(request.number);
                    withdrawnTurns.insert(prior->owner, prior->work.turnId);
                } else if (prior->work.phase == "starting") {
                    if (!prior->awaitingAdmission) live.insert(request.number);
                    if (submitting_.value(prior->owner) == request.number &&
                        (!execution_ || !execution_->CancelQueued(prior->owner))) stopPendingTurns_.insert(prior->owner);
                }
            }
            continue;
        }
        if (request.status == "signed") continue;
        live.insert(request.number);
        auto existing = dispatches_.find(request.number);
        if (existing != dispatches_.end() && existing->work.revision == request.revision) continue;

        QString error;
        if (request.status == "open") {
            CollaborationRequest accepted;
            const auto operation = QStringLiteral("scheduler:accept:%1:%2").arg(request.number).arg(request.revision);
            if (collaboration_->Apply(request.projectId, request.responderId, request.number, request.revision, "accept",
                                      {}, {}, operation, accepted, error)) request = accepted;
        }
        auto job = NewDispatch(request);
        if (request.workflow.value("stage") == "escalated")
            Block(job, QStringLiteral("三次修复验证失败，等待发起方复核方案并解锁调试。"));
        if (!error.isEmpty()) Block(job, error);
        if (existing != dispatches_.end()) changed.insert(existing->owner);
        dispatches_.insert(request.number, job);
        changed.insert(job.owner);
    }
    for (auto it = dispatches_.begin(); it != dispatches_.end();) {
        if (live.contains(it.key())) { ++it; continue; }
        const auto owner = it->owner;
        if (execution_ && (preparedDispatch_.value(owner) == it.key() ||
            (it->awaitingAdmission && submitting_.value(owner) == it.key()))) execution_->CancelQueued(owner);
        if (preparedDispatch_.value(owner) == it.key()) preparedDispatch_.remove(owner);
        changed.insert(it->owner);
        it = dispatches_.erase(it);
    }
    for (auto it = withdrawnTurns.cbegin(); it != withdrawnTurns.cend(); ++it) {
        const auto state = states_.constFind(it.key());
        if (state == states_.cend() || state->turnId != it.value() || !state->chat.canInterrupt || reconnectPending_.contains(it.key())) continue;
        QString error;
        if (!InterruptTurn(it.key(), error, false)) qWarning().noquote() << error;
    }
    for (auto& job : dispatches_) {
        if (job.work.phase == "queued" && job.work.kind == "review" && job.resumedFrom.isEmpty()) {
            const auto number = plan.pendingVerification.value(job.work.number);
            const auto detail = number ? QStringLiteral("等待独立复验工单 #%1 签收").arg(number) : job.title;
            if (detail != job.work.detail) {
                job.work.detail = detail;
                changed.insert(job.owner);
            }
        }
        if (job.work.phase != "waiting") continue;
        if (job.unresolvedDependencies) {
            job.work.detail = QStringLiteral("依赖工单记录不完整，请修复隔离记录后重启。");
            continue;
        }
        const auto dependencies = dependenciesSince(plan.dependencies.value(job.work.number),
            job.work.number, job.work.revision, job.resumedThroughDependency);
        if (!dependencies.pending.isEmpty()) {
            const auto detail = QStringLiteral("等待依赖工单 %1").arg(dependencies.pending.join(", "));
            if (detail != job.work.detail || job.waitingFor != dependencies.pendingNumbers) {
                job.work.detail = detail;
                job.waitingFor = dependencies.pendingNumbers;
                changed.insert(job.owner);
            }
            continue;
        }
        if (!dependencies.latest) {
            Block(job, QStringLiteral("无法核对依赖工单记录"));
        } else {
            job.resumedThroughDependency = dependencies.latest;
            job.readyMs = dependencies.readyMs;
            job.work.phase = "queued";
            job.work.detail = QStringLiteral("依赖工单已结束，继续原单");
        }
        changed.insert(job.owner);
    }
    if (!changed.isEmpty()) {
        const bool saved = SaveDispatches();
        for (const auto& owner : changed) Notify(owner);
        if (!saved) return;
    }

    // Resume an already submitted turn before taking newer work. Within each lane use
    // the time its current revision became eligible, including a returned delivery.
    QMap<QString, qint64> heads;
    for (const auto& job : dispatches_) {
        if ((job.work.phase == "blocked" && job.replacementCheck.isEmpty()) ||
            job.work.phase == "waiting" || isolatedActiveOwners_.contains(job.owner)) continue;
        if (job.work.phase == "queued" && plan.pendingVerification.contains(job.work.number)) continue;
        const auto prior = dispatches_.constFind(heads.value(job.owner));
        const bool active = job.work.phase != "queued";
        if (prior == dispatches_.cend() || (active && prior->work.phase == "queued") ||
            (active == (prior->work.phase != "queued") && job.readyMs < prior->readyMs))
            heads.insert(job.owner, job.work.number);
    }
    QList<qint64> ready;
    QSet<QString> occupied, restoringProjects;
    const bool serial = projects_->ExecutionMode() == ProjectCollaborationMode::Serial;
    for (auto it = heads.cbegin(); it != heads.cend() && dispatchStorageError_.isEmpty(); ++it) {
        const auto number = it.value();
        if (dispatches_[number].work.phase == "queued") {
            ready.append(number);
        }
        else {
            const auto project = sessions_.value(it.key()).projectId;
            const auto& job = dispatches_[number];
            if (!states_[it.key()].opened && ((!job.closingTurn.isEmpty() && job.closingTurn == job.work.turnId) ||
                                            MatchesContinuation(job)))
                restoringProjects.insert(project);
            occupied.insert(project);
            AdvanceQueue(it.key(), number); // Reconcile all outstanding turns, even after switching to serial.
        }
    }
    if (ready.isEmpty()) return;
    for (const auto& owner : openingDispatch_.keys()) occupied.insert(sessions_.value(owner).projectId);
    for (const auto& owner : submitting_.keys()) occupied.insert(sessions_.value(owner).projectId);
    // A successful deliver/sign may move or remove a job before its model turn ends.
    // Other sessions can start only after that exact turn has actually settled.
    const auto tails = unfinishedOwners_.values();
    for (const auto& owner : tails) {
        const auto session = sessions_.value(owner);
        occupied.insert(session.projectId);
        const auto state = states_.constFind(owner);
        if (serial &&
            !tailRestoreAttempted_.contains(owner) && !reconnectPending_.contains(owner) &&
            (state == states_.cend() || (!state->opened && !state->opening))) {
            tailRestoreAttempted_.insert(owner);
            Open(session);
            const auto after = states_.constFind(owner);
            if (after != states_.cend() && !after->opened && !after->opening) RetryTailRestore(owner);
        }
    }
    std::sort(ready.begin(), ready.end(), [this](qint64 left, qint64 right) {
        const auto l = dispatches_.constFind(left)->readyMs, r = dispatches_.constFind(right)->readyMs;
        return l == r ? left < right : l < r;
    });
    for (const auto number : ready) {
        if (!dispatchStorageError_.isEmpty()) return;
        const auto owner = dispatches_[number].owner;
        const auto project = sessions_.value(owner).projectId;
        // The native transport admits manual, automatic and child turns through the same project FIFO.
        // A terminal snapshot can requeue the previously admitted order. Give it a
        // chance to reclaim its position before staging a newer order in the native FIFO.
        if (serial && (!restoringProjects.isEmpty() ||
            (!adapter_->UsesProjectExecution() && !occupied.isEmpty()))) continue;
        if (AdvanceQueue(owner, number)) occupied.insert(project);
    }
}

bool SessionModule::RecoveringExecution(const AgentSession& session) const {
    if (!execution_ || !adapter_->UsesProjectExecution()) return false;
    // A provisional thread can disappear after Submitting and before the dispatch
    // journal advances. The reservation belongs to the actor, even on its old thread.
    for (const auto& work : execution_->Work(session.projectId))
        if (work.actor == session.id && work.owner == session.id && work.projectId == session.projectId &&
            work.phase == "recovering" && !work.ephemeral) return true;
    return false;
}

bool SessionModule::AdvanceQueue(const QString& owner, qint64 number) {
    auto& state = states_[owner];
    auto& job = dispatches_[number];
    if (state.opening || state.chat.busy || reconnectPending_.contains(owner)) return false;
    const auto session = sessions_.value(owner);
    const bool recovering = job.work.phase == "queued" && RecoveringExecution(session);
    if (job.work.phase == "queued" && !recovering) {
        QString reason;
        if (!CheckDeliveryScope(job,reason)) {
            job.awaitingAdmission = true;
            Block(job,reason,QStringLiteral("delivery_scope_unavailable"));
            if (preparedDispatch_.value(owner) == number) {
                preparedDispatch_.remove(owner);
                if (execution_) execution_->ReleasePrepared(owner);
            }
            SaveDispatches();
            Notify(owner);
            ScheduleDispatch();
            return false;
        }
    }
    if (!state.opened) {
        if (tailRetryForTurn_.contains(owner)) return false;
        if (job.work.phase == "queued") {
            // A cold open can fail before a thread even exists. Only queued work is
            // provably unsent; a starting job with a lost reply still needs its receipt.
            job.awaitingAdmission = job.work.turnId.isEmpty();
            if (!recovering) PrepareExecution(session,number);
        }
        openingDispatch_[owner] = number;
        // Keep the foreground open available for reconciliation. Opening alone
        // grants neither a new execution slot nor permission to submit a turn.
        Open(session, number);
        // Directory validation can fail before the adapter receives an open request.
        if (openingDispatch_.contains(owner) && !state.opening && !state.opened) {
            openingDispatch_.remove(owner);
            preparedDispatch_.remove(owner);
            if (execution_) execution_->ReleasePrepared(owner);
            Block(job, state.chat.error);
            SaveDispatches();
            Notify(owner);
            ScheduleDispatch();
        }
        return true;
    }
    if (job.work.phase != "queued") return false;
    if (recovering) {
        waitingForExecution_.insert(owner);
        return false;
    }
    job.work.phase = "starting";
    job.missingThreadId.clear();
    job.awaitingAdmission = adapter_->UsesProjectExecution();
    job.work.turnId.clear();
    job.guardianApplied = IsGuardianDispatch(job);
    job.work.detail = ActiveDispatchDetail(job);
    // A receipt follow-up can have the same ticket, revision, and semantics as a prior
    // turn. Bind this specific send to its native rollout before crossing the RPC boundary.
    job.eventId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto prompt = DispatchEnvelope(job);
    if (prompt.isEmpty()) {
        preparedDispatch_.remove(owner);
        if (execution_) execution_->ReleasePrepared(owner);
        Block(job,QStringLiteral("工单修订已变化，未生成提交凭据。"));
        SaveDispatches();
        Notify(owner);
        ScheduleDispatch();
        return false;
    }
    job.promptHash = hashPrompt(prompt);
    if (!SaveDispatches()) {
        Notify(owner);
        return false;
    }
    submitting_[owner] = number;
    preparedDispatch_.remove(owner);
    QString error;
    if (!SendText(owner, prompt, error, number)) {
        submitting_.remove(owner);
        if (execution_) execution_->ReleasePrepared(owner);
        Block(job, error);
        SaveDispatches();
        Notify(owner);
        ScheduleDispatch();
    }
    return true;
}

bool SessionModule::RecordProjectTurnSubmission(const QString& owner,const QString& text,
                                                 const QString& queuedSubmissionId,const QString& sourceTurn) {
    const auto number = submitting_.value(owner);
    if (!number) {
        auto state = states_.find(owner);
        if (queuedSubmissionId.trimmed().isEmpty() || state == states_.end() || !state->chat.busy ||
            !state->opened || sessions_.value(owner).threadId.isEmpty()) return false;
        const auto thread = sessions_.value(owner).threadId;
        const auto task = TaskIdentity(owner,thread,sourceTurn);
        if (task.isEmpty() || state->pendingTasks.contains(queuedSubmissionId)) return false;
        const bool resume = state->resumingRequirement;
        auto& drafts = state->chat.drafts;
        auto draft = std::find_if(drafts.begin(),drafts.end(),[&](const auto& item) {
            return item.id == state->sendingDraft;
        });
        if (!resume) {
            if (draft == drafts.end() || !draft->submissionId.isEmpty() ||
                (!draft->threadId.isEmpty() && draft->threadId != thread)) return false;
            draft->threadId = thread;
            draft->submissionId = queuedSubmissionId;
        }
        if (const auto* flow = dynamic_cast<const ISessionWorkflow*>(collaboration_)) {
            auto work = flow->PreparedSessionWork(owner,thread);
            if (!work.isEmpty()) {
                work["submission"] = queuedSubmissionId;
                state->pendingWork.insert(queuedSubmissionId,work);
            }
        }
        state->pendingTasks.insert(queuedSubmissionId,task);
        QString error;
        if (Save(error)) {
            state->resumingRequirement = false;
            return true;
        }
        state->pendingTasks.remove(queuedSubmissionId);
        state->pendingWork.remove(queuedSubmissionId);
        if (!resume) draft->submissionId.clear();
        return false;
    }
    auto job = dispatches_.find(number);
    if (!queuedSubmissionId.isEmpty() || job == dispatches_.end() || job->owner != owner ||
        job->eventId.isEmpty() || job->work.phase != "starting" ||
        !job->awaitingAdmission || job->promptHash != hashPrompt(text)) return false;
    QString reason;
    if (!CheckDeliveryScope(*job,reason)) {
        Block(*job,reason,QStringLiteral("delivery_scope_unavailable"));
        SaveDispatches();
        Notify(owner);
        return false;
    }
    job->awaitingAdmission = false;
    return SaveDispatches();
}

void SessionModule::RetryDispatchConnection(const QString& owner) {
    if (reconnectPending_.contains(owner)) return;
    const int delay = nextReconnectDelay_.value(owner,500);
    nextReconnectDelay_[owner] = std::min(30000, 2 * delay);
    reconnectPending_.insert(owner);
    QTimer::singleShot(delay,dispatchContext_,[this,owner] {
        if (reconnectPending_.remove(owner)) ScheduleDispatch();
    });
}

void SessionModule::RetryTailRestore(const QString& owner) {
    if (!dispatchContext_ || !unfinishedOwners_.contains(owner)) return;
    const auto turn = lastDispatchTurn_.value(owner).turnId;
    if (turn.isEmpty() || tailRetryForTurn_.value(owner) == turn) return;
    const int delay = tailRetryDelayMs_.value(owner, 250);
    tailRetryDelayMs_[owner] = std::min(30000, 2 * delay);
    tailRetryForTurn_[owner] = turn;
    tailRestoreAttempted_.insert(owner);
    QTimer::singleShot(delay, dispatchContext_, [this,owner,turn] {
        if (tailRetryForTurn_.value(owner) != turn) return;
        tailRetryForTurn_.remove(owner);
        if (!unfinishedOwners_.contains(owner) || lastDispatchTurn_.value(owner).turnId != turn) return;
        tailRestoreAttempted_.remove(owner);
        ScheduleDispatch();
    });
}

void SessionModule::FinishDispatch(Dispatch& job, const QString& status, const QString& error, CodexRecovery recovery) {
    const auto& turn = job.work.turnId;
    job.RecordTerminal(status);
    if (AwaitingWorkflowReview(job) && turn != job.userStoppedTurn) {
        continuations_.remove(job.work.number);
        job.closingTurn.clear();
        Block(job, QStringLiteral("三次修复验证失败，等待发起方复核方案并解锁调试。"));
        return;
    }
    const auto grant = continuations_.value(job.work.number);
    const bool explicitTurn = !turn.isEmpty() && turn == grant.turn && MatchesContinuation(job);
    const bool review = job.work.kind == "review";
    if (explicitTurn && grant.requireTerminal && (job.terminalTurn.isEmpty() || (review && status != "failed"))) {
        continuations_.remove(job.work.number);
        Block(job, review ? QStringLiteral("无法确认原验收回合失败，已保留交付，未重复验收。")
                          : QStringLiteral("无法确认原回合已结束，已保留现场，未重复执行。"));
        return;
    }
    const bool closedWithApp = status == "interrupted" && job.outputLimitRecoveryTurn.isEmpty() &&
                               !turn.isEmpty() && job.closingTurn == turn &&
                               job.userStoppedTurn != turn && !job.continuedTurns.contains(turn);
    job.closingTurn.clear();
    const bool requested = explicitTurn && !job.terminalTurn.isEmpty() && turn != job.userStoppedTurn;
    const bool recoverOutput = !requested && status == "failed" && !turn.isEmpty() && turn != job.userStoppedTurn &&
        !job.continuedTurns.contains(turn) &&
        (recovery == CodexRecovery::OutputLimit || recovery == CodexRecovery::NoUsableOutput);
    if (recoverOutput || requested || closedWithApp) {
        const auto owner = sessions_.value(job.owner);
        const auto orders = collaboration_->Requests(owner.projectId, owner.id);
        const auto order = std::find_if(orders.cbegin(), orders.cend(), [&](const auto& r){ return r.number == job.work.number; });
        if (order == orders.cend()) {
            Block(job, QStringLiteral("无法核对原工单回执，已停止自动接续。"));
            return;
        }
        // A committed delivery / signature / return wins even if the final model
        // message failed. PumpDispatch will consume the new revision once.
        if (order->revision != job.work.revision) return;
        if (!MatchesRequest(job, *order)) {
            Block(job, QStringLiteral("工单状态与当前回合不匹配，已停止自动接续。"));
            return;
        }
    }
    if (recoverOutput) {
        if (!job.outputLimitRecoveryTurn.isEmpty()) {
            Block(job, QStringLiteral("输出未完整返回。本修订已自动接续一次，可手动继续原单。"),
                  QStringLiteral("execution_failed"));
            return;
        }
        job.outputLimitRecoveryTurn = turn;
    }
    if (job.work.kind == "execute" && (closedWithApp || requested || recoverOutput || (status == "completed" && turn != job.userStoppedTurn))) {
        const auto owner = sessions_.value(job.owner);
        const auto dependencies = dependenciesSince(collaboration_->Requests(owner.projectId, owner.id),
                                                   job.work.number, job.work.revision, job.resumedThroughDependency);
        if (dependencies.latest) {
            if (requested) continuations_.remove(job.work.number);
            job.receiptOnly = recoverOutput;
            if (recoverOutput) {
                job.resumedFrom = turn;
                job.continuedTurns.append(turn);
            }
            job.work.turnId.clear();
            job.work.phase = "waiting";
            job.work.detail = QStringLiteral("等待依赖工单");
            job.waitingFor = dependencies.pendingNumbers;
            return;
        }
    }
    if (closedWithApp || requested || recoverOutput) {
        job.resumedFrom = job.work.turnId;
        job.continuedTurns.append(job.work.turnId);
        continuations_.remove(job.work.number);
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = recoverOutput ? QStringLiteral("输出未完整返回，依据已有回执自动接续一次") :
                                         QStringLiteral("已核对原回合终态，接续未完成工作");
    } else if (!job.work.turnId.isEmpty() && job.work.turnId == job.userStoppedTurn) {
        Block(job, QStringLiteral("用户已停止 · %1").arg(job.title),QStringLiteral("user_stopped"));
    } else if ((status == "interrupted" || status == "failed") && !modelPaymentRequired(error) && IsGuardianDispatch(job) &&
        job.outputLimitRecoveryTurn.isEmpty() && !job.guardianApplied && !job.guardianRecoveryUsed && !recoveringAskTurn_.isEmpty() &&
        job.work.turnId == recoveringAskTurn_) {
        recoveringAskTurn_.clear();
        job.guardianRecoveryUsed = true;
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = QStringLiteral("原回合已结束，核对既有结果后继续");
    } else if (status == "completed" && !job.receiptOnly) {
        // An explicit tool response may have changed the request before turn/completed.
        // PumpDispatch reconciles that revision before this bounded follow-up can run.
        job.receiptOnly = true;
        job.work.phase = "queued";
        job.work.turnId.clear();
        job.work.detail = QStringLiteral("等待核对上轮协作回执");
    } else {
        if (status == "completed")
            Block(job,QStringLiteral("回合结束但尚无交付或验收回执，详见会话"),QStringLiteral("missing_receipt"));
        else if (status == "failed")
            Block(job,QStringLiteral("工单执行失败。%1").arg(turnFailureText(error)),QStringLiteral("execution_failed"));
        else
            Block(job,QStringLiteral("协作回合已中断，详见会话"),QStringLiteral("execution_interrupted"));
    }
}

void SessionModule::DispatchEvent(const CodexChatEvent& event, bool clearedProvisionalThread) {
    if (!dispatchContext_ || !dispatchStorageError_.isEmpty()) return;
    if (event.kind == CodexChatEvent::AssistantMessage || event.kind == CodexChatEvent::UserMessage) return;
    const auto& owner = event.sessionId;
    const qint64 pending = submitting_.value(owner);
    const qint64 opening = openingDispatch_.value(owner);
    if (event.kind == CodexChatEvent::Snapshot) {
        reconnectPending_.remove(owner);
        nextReconnectDelay_.remove(owner);
    }
    if (event.kind == CodexChatEvent::InterruptFailed && event.turnId == lastDispatchTurn_.value(owner).turnId) {
        const auto number = lastDispatchTurn_.value(owner).number;
        for (const auto& r : collaboration_->Requests(sessions_.value(owner).projectId, owner)) {
            if (r.number == number && r.status == "withdrawn") RetryDispatchConnection(owner);
        }
    }
    if (event.kind == CodexChatEvent::TurnStarted && stopPendingTurns_.remove(owner)) {
        QString error;
        if (!InterruptTurn(owner, error, false)) qWarning().noquote() << error;
    }
    bool changed = false;
    if (unfinishedOwners_.contains(owner)) {
        const auto original = lastDispatchTurn_.value(owner).turnId;
        const bool terminal = event.kind == CodexChatEvent::TurnFinished ||
                              (event.kind == CodexChatEvent::Failure && event.lastTurnStatus == "failed");
        const bool lastEnded = event.lastTurnId == original &&
                               (event.lastTurnStatus == "completed" || event.lastTurnStatus == "interrupted" ||
                                event.lastTurnStatus == "failed");
        const bool restored = event.kind == CodexChatEvent::Snapshot && event.turnId != original &&
                              (lastEnded || states_[owner].restoredTurnResults.contains(original));
        if ((terminal && original == event.turnId) || restored) {
            unfinishedOwners_.remove(owner);
            tailRestoreAttempted_.remove(owner);
            tailRetryDelayMs_.remove(owner);
            tailRetryForTurn_.remove(owner);
            changed = true;
        } else if (event.kind == CodexChatEvent::Failure && event.needsReopen) {
            RetryTailRestore(owner);
        } else if (event.kind == CodexChatEvent::Snapshot && event.turnId == original) {
            tailRetryDelayMs_.remove(owner);
            tailRetryForTurn_.remove(owner);
        }
    }
    for (auto& job : dispatches_) {
        auto& w = job.work;
        if (job.owner != owner) continue;
        if (w.phase == "blocked") {
            if (!job.replacementCheck.isEmpty() &&
                (event.kind == CodexChatEvent::Failure || event.kind == CodexChatEvent::Snapshot)) {
                const auto replacement = std::exchange(job.replacementCheck, QString{});
                if (clearedProvisionalThread && replacement == event.threadId && job.awaitingAdmission &&
                    w.turnId.isEmpty() && MatchesRequest(job,dispatchLedger_->DispatchSnapshot().value(w.number))) {
                    w.phase = "queued";
                    w.blockerCode.clear();
                    w.detail = job.title;
                    job.receiptOnly = true;
                    job.resumedFrom = "queued";
                    job.missingThreadId.clear();
                    states_[owner].chat.error.clear();
                } else {
                    Block(job, event.kind == CodexChatEvent::Snapshot
                                   ? QStringLiteral("替代线程已有原生历史，保留原单等待核对") : event.text);
                }
                changed = true;
                continue;
            }
            if (event.kind == CodexChatEvent::Snapshot && !w.turnId.isEmpty()) {
                const auto status = w.turnId == event.lastTurnId ? event.lastTurnStatus
                    : states_[owner].restoredTurnResults.value(w.turnId).status;
                job.RecordTerminal(status);
            }
            continue;
        }
        if (event.kind == CodexChatEvent::Snapshot && (w.phase == "starting" || w.phase == "running")) {
            // If turn/started was lost, reconcile the exact submitted input with native history.
            if (w.turnId.isEmpty()) {
                if (!job.eventId.isEmpty() && !job.promptHash.isEmpty() && !job.awaitingAdmission)
                    w.turnId = event.collaborationReceipts.value(job.promptHash);
                if (IsGuardianDispatch(job) && !job.guardianApplied && !job.guardianRecoveryUsed)
                    recoveringAskTurn_ = w.turnId;
                if (MatchesContinuation(job) && continuations_[w.number].turn.isEmpty())
                    continuations_[w.number].turn = w.turnId;
            }
            if (w.turnId.isEmpty()) {
                Block(job, QStringLiteral("重启后未找到已派发回合的回执，已暂停以避免重复执行"));
            } else if (w.turnId == event.turnId) {
                if (continuations_.value(w.number).requireTerminal) continuations_.remove(w.number);
                job.closingTurn.clear(); // The transport retained the original turn; it still owns its side effects.
                w.phase = "running";
                w.detail = ActiveDispatchDetail(job);
                lastDispatchTurn_.insert(owner, w);
                lastDispatchEventId_.insert(owner, job.eventId);
                unfinishedOwners_.insert(owner);
            } else if (w.turnId == event.lastTurnId) {
                FinishDispatch(job, event.lastTurnStatus, event.lastTurnError, event.recovery);
            } else {
                const auto& history = states_[owner].restoredTurnResults;
                const auto prior = history.constFind(w.turnId);
                if (prior != history.cend()) FinishDispatch(job, prior->status, prior->error, prior->recovery);
                else Block(job, QStringLiteral("未取得原协作回合的终态，等待核对已有成果"));
            }
            changed = true;
        } else if (event.kind == CodexChatEvent::QueueCancelled && pending == w.number && w.phase == "starting") {
            CancelAdmission(job);
            changed = true;
        } else if (event.kind == CodexChatEvent::TurnStarted && pending == w.number && w.phase == "starting") {
            w.turnId = event.turnId;
            w.phase = "running";
            if (!w.turnId.isEmpty()) {
                lastDispatchTurn_.insert(owner, w);
                lastDispatchEventId_.insert(owner, job.eventId);
                unfinishedOwners_.insert(owner);
            }
            changed = true;
        } else if (event.kind == CodexChatEvent::InterruptFailed && job.userStoppedTurn == event.turnId && !event.turnId.isEmpty()) {
            job.userStoppedTurn.clear();
            changed = true;
        } else if (event.kind == CodexChatEvent::TurnFinished && !w.turnId.isEmpty() && w.turnId == event.turnId) {
            FinishDispatch(job, event.text, {});
            changed = true;
        } else if (event.kind == CodexChatEvent::Failure &&
                   (opening == w.number || pending == w.number ||
                    (!w.turnId.isEmpty() && w.turnId == event.turnId))) {
            if (clearedProvisionalThread && opening == w.number && w.phase == "queued" && w.turnId.isEmpty()) {
                // Only a never-submitted dispatch may open a fresh thread for the same ticket.
                // LoadDispatches already reconciled the durable pre-admission marker on restart.
                job.missingThreadId = event.threadId;
                states_[owner].chat.error.clear();
            } else if (event.needsReopen && (event.lastTurnStatus == "disconnected" || nextReconnectDelay_.contains(owner))) {
                // Only unsubmitted work may return to the queue. Otherwise resume the same thread
                // and match the original turn or input, including the interval before turn/started.
                if (job.awaitingAdmission) {
                    job.awaitingAdmission = false;
                    w.phase = "queued";
                }
                w.detail = QStringLiteral("连接中断，等待恢复原会话：%1").arg(job.title);
                RetryDispatchConnection(owner);
            } else if (event.lastTurnStatus == "failed" && !w.turnId.isEmpty() && event.turnId == w.turnId)
                FinishDispatch(job, "failed", event.text,
                    !event.needsReopen && !event.threadMissing && !event.threadId.isEmpty() &&
                    event.threadId == sessions_.value(owner).threadId ? event.recovery : CodexRecovery::None);
            else {
                QString reason;
                if (job.awaitingAdmission && w.turnId.isEmpty() && !CheckDeliveryScope(job,reason))
                    Block(job,reason,QStringLiteral("delivery_scope_unavailable"));
                else
                    Block(job,event.text,job.awaitingAdmission ? QStringLiteral("admission_failed")
                                                              : QStringLiteral("execution_failed"));
            }
            changed = true;
        }
    }
    if (event.kind == CodexChatEvent::Snapshot || event.kind == CodexChatEvent::Failure)
        openingDispatch_.remove(owner);
    if (event.kind == CodexChatEvent::Failure) preparedDispatch_.remove(owner);
    if (event.kind == CodexChatEvent::TurnFinished || event.kind == CodexChatEvent::Failure ||
        event.kind == CodexChatEvent::QueueCancelled) {
        submitting_.remove(owner);
        stopPendingTurns_.remove(owner);
    }
    if (changed) SaveDispatches();
    ScheduleDispatch();
}

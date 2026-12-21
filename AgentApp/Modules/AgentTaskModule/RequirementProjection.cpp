#include "RequirementProjection.h"
#include "RequirementIndex.h"
#include "../Shared/IntegrationAcceptance.h"
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QSet>
#include <algorithm>
#include <utility>

namespace {
QString displayedCall(const QJsonObject& check) {
    const auto call = check["callId"].toString();
    const auto execution = check["_host_execution"].toString();
    return TicketBuildEvidence::digest(execution)
        ? QStringLiteral("%1（执行 %2）").arg(call,execution.left(12)) : call;
}

// A raw call ID may recur in another native turn. Match the host observation
// for this exact execution revision before adopting its successful build.
bool observedBuild(const QJsonObject& state, int revision) {
    const auto build = state["build"].toObject();
    const auto call = build["callId"].toString();
    const auto checks = state["integrationChecks"].toArray();
    if (checks.isEmpty() || !WorkflowRules::detail::fresh(build,call,true) ||
        !state["observedCalls"].toArray().contains(call)) return false;
    const auto check = checks.last().toObject();
    const auto key = WorkflowRules::detail::executionKey(check,call);
    const auto observations = state["verificationReceipts"].toObject().value(key).toArray();
    return !key.isEmpty() && check["revision"] == revision && check["callId"] == call &&
        check["candidate_version"] == build["candidate_version"] && WorkflowRules::detail::sameTarget(check,build) &&
        observations.size() == 1 && observations.first() == WorkflowRules::detail::testObservation(build,revision,call,0);
}

struct Review {
    QJsonArray evidence, criteria, terms, plan, tickets, inputs;
    QString blocked, pending, verifying;
    const CollaborationRequest* latest = nullptr;
    QSet<qint64> independent;
    QHash<qint64,const CollaborationRequest*> members;
    QMap<qint64,QJsonObject> accepted;
    bool workspaceRequired = false;
    bool hasFiles = false;
    bool hasVerification = false, hasOtherWork = false;

    void workflow(const QJsonObject& state, const QString& owner) {
        const auto mode = state["mode"];
        if (!state["verificationOnly"].isBool()) {
            blocked = owner + QStringLiteral(" 缺少可核对的验证范围。");
            return;
        }
        if (mode == "change" || mode == "debug" || mode == "spec" || WorkflowRules::verificationOnly(state)
            || WorkflowRules::requiresBuild(state))
            workspaceRequired = true;
        if (WorkflowRules::verificationOnly(state)) {
            hasVerification = true;
            evidence.append(owner + QStringLiteral(" · 仅验证，可查阅和隔离运行已有测试，不允许修改源码或发布文件。"));
        } else hasOtherWork = true;
        if (state["stage"] == "escalated") blocked = QStringLiteral("任务已暂停，等待复核和新的排查方向。");
        const auto calls = state["observedCalls"].toArray();
        if (!calls.isEmpty()) evidence.append(QStringLiteral("%1 · 已登记 %2 次工具调用，最近一次 %3")
            .arg(owner).arg(calls.size()).arg(calls.last().toString()));
        const auto failure = state["failure"].toObject();
        if (WorkflowRules::detail::fresh(failure, failure["callId"].toString(), false))
            evidence.append(QStringLiteral("%1 · 已复现失败 · 调用 %2 · 退出码 %3")
                .arg(owner,failure["callId"].toString()).arg(failure["exit_code"].toInt()));
        for (const auto& value : state["items"].toArray()) {
            const auto item = value.toObject();
            const auto task = item["task"].toString();
            if (!task.isEmpty()) plan.append(owner + QStringLiteral(" · ") + task);
            const auto criterion = item["requirement"].toString();
            if (!criterion.isEmpty()) criteria.append(owner + QStringLiteral(" · ") + criterion);
        }
    }

    void direct(const RequirementGroup& group, bool current, bool busy) {
        const auto& work = group.work;
        const auto state = work["workflow"].toObject();
        workflow(state, QStringLiteral("直接任务"));
        inputs.append(QJsonArray{work["number"], work["createdMs"], work["completed"], state});
        const auto attempts = work["continuationTurns"].toArray();
        const auto latest = attempts.isEmpty() ? group.turnId : attempts.last().toString();
        const auto refusal = work["acceptanceFailures"].toObject().value(latest).toString();
        if (!refusal.isEmpty()) {
            // A failed check rules out acceptance. The owner can still
            // explicitly resume the current, idle task from Requirements.
            if (current && !work["completed"].toBool()) pending = refusal;
            else blocked = refusal;
            evidence.append(QStringLiteral("宿主核验未通过 · 回合 %1 · %2").arg(latest,refusal));
            return;
        }
        if (work.contains("verifyingTurn")) {
            if (latest.isEmpty() || work["verifyingTurn"] != latest || work["completed"].toBool())
                blocked = QStringLiteral("无法核对宿主验收回合，请检查任务记录。");
            else verifying = QStringLiteral("宿主正在核对回合 %1 的验收依据。").arg(latest);
            return;
        }
        if (!work["completed"].toBool()) {
            if (!current && group.tickets.isEmpty()) blocked = QStringLiteral("此任务已不在原线程的活动位置，不能继续。");
            else if (busy) pending = QStringLiteral("所属会话正在执行或等待调度。");
            else if (state["stage"] == "ready") verifying = QStringLiteral("等待宿主核对当前任务的验证结果。");
            else pending = work["workflowSummary"].toObject().value("next").toString();
            if (pending.isEmpty() && verifying.isEmpty()) pending = QStringLiteral("直接任务尚未结束。");
            return;
        }
        if (group.turnId.isEmpty() || work["workflowSummary"].toObject().value("completed") != true) {
            blocked = QStringLiteral("无法核对直接任务的原始回合或结束记录。");
            return;
        }
        const bool verification = WorkflowRules::verificationOnly(state);
        if (work["workflowSummary"].toObject().value("verificationOnly") != verification ||
            (verification && state["mode"] != "standard")) {
            blocked = QStringLiteral("直接任务的验证范围与结束记录不一致。");
            return;
        }
        if (state["mode"] == "explore" && state["stage"] == "explore" && !state.contains("build")) {
            evidence.append(QStringLiteral("宿主已核对并结束只读任务。"));
            return;
        }
        const auto proof = state["build"].toObject();
        // The persisted finish and its summary attest the historical acceptance.
        // The live manifest belongs to the separate selected-workspace check.
        if (!workspaceRequired || state["stage"] != "ready" || !WorkflowRules::canDeliverWorkflow(state).isEmpty() ||
            work["workflowSummary"].toObject().value("build").toObject() != proof ||
            !observedBuild(state,1)) {
            verifying = QStringLiteral("直接任务缺少有效的实际构建回执。");
            return;
        }
        const auto checks = state["integrationChecks"].toArray();
        const auto last = checks.isEmpty() ? QJsonObject{} : checks.last().toObject();
        if (verification && (proof["mode"] != "test" || proof["source_read_only"] != true ||
            !WorkflowRules::independentTests(state,1,proof["candidate_version"].toString()) ||
            last["callId"] != proof["callId"] || !WorkflowRules::detail::sameTarget(last,proof))) {
            verifying = QStringLiteral("直接验证任务缺少与当前候选和执行身份一致的隔离测试证明。");
            return;
        }
        evidence.append(QStringLiteral("直接任务 · %1/%2 · 调用 %3 · 候选 %4")
            .arg(proof["system"].toString(), proof["mode"].toString(), displayedCall(verification ? last : proof),
                 proof["candidate_version"].toString()));
    }

    void ticket(const CollaborationRequest& t, const RequirementGroup& group, int revision) {
        const auto label = QStringLiteral("工单 #%1").arg(t.number);
        if (group.withdrawn.contains(t.number)) {
            evidence.append(label + QStringLiteral(" 所在的任务已撤回，不计入当前签收。"));
            return;
        }
        tickets.append(t.number);
        if (!t.parentNumber && !group.turnId.isEmpty() && (t.requesterId != group.sessionId ||
            t.origin.threadId != group.threadId || t.origin.turnId != group.turnId || t.origin.userRequest != group.title)) {
            blocked = label + QStringLiteral(" 的原始用户目标与所属回合不一致。");
            return;
        }
        if (t.parentNumber)
            evidence.append(QStringLiteral("#%1 依赖 #%2（父修订 %3）").arg(t.parentNumber).arg(t.number).arg(t.parentRevision));
        if (t.workflow.value("specRevision").toInt(-1) != revision || t.revision != t.history.size()) {
            blocked = label + QStringLiteral(" 的立项规格或修订链不一致。");
            return;
        }
        plan.append(label + QStringLiteral(" · ") + t.title);
        if (t.acceptance.trimmed().isEmpty() || !WorkflowRules::validStage(t.workflow)) {
            blocked = label + QStringLiteral(" 缺少验收条件或有效的工作流。");
            return;
        }
        terms.append(label + QStringLiteral(" · ") + t.acceptance);
        workflow(t.workflow, label);
        if (t.status != "signed") {
            const auto retry = t.workflow.value("revalidation").toObject();
            if (retry["state"] == "blocked") blocked = label + QStringLiteral(" 自动复验已暂停，需要人工复核。");
            else if (retry["state"] == "pending") verifying = label + QStringLiteral(" 等待独立复验当前候选。");
            else if (t.status == "returned") blocked = label + QStringLiteral(" 已退回，等待重新交付和验证。");
            else if (t.status == "delivered") verifying = label + QStringLiteral(" 已交付，等待发起方验收。");
            else pending = label + QStringLiteral(" 尚未交付签收。");
            return;
        }
        if (t.history.size() < 2 || t.deliveryVersion < 1) {
            blocked = label + QStringLiteral(" 缺少交付记录。");
            return;
        }
        const auto& sign = t.history.last();
        const auto& delivery = t.history.at(t.history.size() - 2);
        if (sign.action != "sign" || sign.actorId != t.requesterId || sign.revision != t.revision ||
            delivery.action != "deliver" || delivery.actorId != t.responderId || delivery.revision + 1 != t.revision ||
            sign.deliveryVersion != t.deliveryVersion || delivery.deliveryVersion != t.deliveryVersion ||
            delivery.operationId.isEmpty() || sign.operationId.isEmpty() || delivery.note.trimmed().isEmpty()) {
            blocked = label + QStringLiteral(" 的交付版本或签收身份不匹配。");
            return;
        }
        if (delivery.paths.isEmpty() != delivery.snapshotId.isEmpty() ||
            (!delivery.paths.isEmpty() && !TicketBuildEvidence::digest(delivery.snapshotId))) {
            blocked = label + QStringLiteral(" 的交付快照与附件记录不一致。");
            return;
        }
        hasFiles |= !delivery.paths.isEmpty();
        evidence.append(QStringLiteral("%1 · 交付 R%2 · 修订 %3 已签收").arg(label).arg(t.deliveryVersion).arg(t.revision));
        if (!delivery.paths.isEmpty())
            evidence.append(QStringLiteral("%1 · 快照 %2 · %3").arg(label,delivery.snapshotId,delivery.paths.join(QStringLiteral("、"))));
        auto facts = t.workflow;
        // Publishing an already accepted specification does not change its delivery.
        facts.remove("synced");
        facts.remove("archived");
        inputs.append(QJsonArray{t.number, t.requesterId, t.responderId, t.parentNumber, t.parentRevision,
            t.history.first().operationId, t.revision, t.deliveryVersion, t.title, t.acceptance,
            delivery.snapshotId, delivery.operationId, delivery.note, sign.operationId, sign.note,
            QJsonArray::fromStringList(delivery.paths), facts});
        const auto missing = WorkflowRules::canDeliver(t.workflow, delivery.paths);
        if (!missing.isEmpty()) {
            verifying = label + QStringLiteral(" · ") + missing;
            return;
        }
        members.insert(t.number, &t);
        if (IntegrationAcceptance::developer(t)) {
            if (delivery.snapshotId.isEmpty()) blocked = label + QStringLiteral(" 的交付快照缺失。");
            if (!observedBuild(t.workflow,IntegrationAcceptance::executionRevision(t))) {
                verifying = label + QStringLiteral(" 缺少与本次交付修订和候选一致的真实构建回执。");
                return;
            }
            const int seq = t.workflow.value("candidateSequence").toInt();
            if (!latest || seq > latest->workflow.value("candidateSequence").toInt()) latest = &t;
        }
        if (WorkflowRules::verificationOnly(t.workflow)) independent.insert(t.number);
    }

    // A previous sign-off may remain in the journal after a repair. Match
    // every active member and its signed revision before trusting this proof.
    bool matches(const QJsonObject& proof) const {
        const auto rows = proof["members"].toArray();
        if (rows.size() != members.size()) return false;
        QSet<qint64> seen;
        for (const auto& value : rows) {
            const auto row = value.toObject();
            const auto number = row["number"].toInteger();
            const auto* ticket = members.value(number);
            if (!ticket || seen.contains(number) || row["revision"] != ticket->revision ||
                row["deliveryVersion"] != ticket->deliveryVersion) return false;
            seen.insert(number);
        }
        return true;
    }

    bool integrated(const QJsonObject& proof, const RequirementGroup& group) {
        const auto candidate = proof["candidate_version"].toString();
        const auto checks = proof["checks"].toArray();
        if (!TicketBuildEvidence::digest(candidate) || checks.isEmpty()) return false;
        QSet<qint64> tested;
        QSet<QPair<qint64,QString>> calls;
        QMap<qint64,QJsonObject> adopted;
        QStringList results;
        for (const auto& value : checks) {
            auto check = value.toObject();
            const auto number = check.take("ticket").toInteger();
            const auto* ticket = members.value(number);
            const auto call = check.value("callId").toString();
            const QPair<qint64,QString> key{number,WorkflowRules::detail::executionKey(check,call)};
            if (!ticket || check["candidate_version"] != candidate || key.second.isEmpty() || calls.contains(key) ||
                check["revision"] != ticket->revision - 2 ||
                !ticket->workflow.value("observedCalls").toArray().contains(call) ||
                !ticket->workflow.value("integrationChecks").toArray().contains(check)) return false;
            calls.insert(key);
            // The sign gate emits checks in execution order per ticket. Only
            // the final adopted call owns that revision's input manifest.
            adopted.insert(number,check);
            if (independent.contains(number) && check["mode"] == "test") tested.insert(number);
            results.append(QStringLiteral("#%1 · %2 · %3/%4 · 调用 %5").arg(number)
                .arg(independent.contains(number) ? QStringLiteral("独立验证") : QStringLiteral("执行验证"),
                     check["system"].toString(), check["mode"].toString(), displayedCall(check)));
        }
        if (tested != independent) return false;
        for (const auto* member : std::as_const(members)) {
            const auto last = adopted.constFind(member->number);
            // observedBuild binds the last recorded execution to this signed
            // revision. A contract requires that exact execution on the final
            // candidate, even if another member built the same target.
            const bool contracted = WorkflowRules::requiresBuild(member->workflow);
            if (contracted && last == adopted.cend()) return false;
            if (last != adopted.cend()) {
                const auto recorded = member->workflow.value("integrationChecks").toArray();
                if (recorded.isEmpty() || recorded.last().toObject() != *last) return false;
            }
            if (contracted || !IntegrationAcceptance::developer(*member)) continue;
            const auto target = member->workflow.value("build").toObject();
            // An earlier build may be superseded, but its required target
            // must still be covered by a check on the final candidate.
            if (std::none_of(checks.cbegin(),checks.cend(),[&](const auto& entry) {
                    return IntegrationAcceptance::detail::covers(entry.toObject(),target);
                })) return false;
        }
        for (auto number : std::as_const(independent)) {
            const auto* peer = members.value(number);
            if (!WorkflowRules::independentTests(peer->workflow,peer->revision - 2,candidate)) return false;
        }
        for (const auto& number : latest->workflow.value("verificationTickets").toArray())
            if (!group.withdrawn.contains(number.toInteger()) && !tested.contains(number.toInteger())) return false;
        accepted = std::move(adopted);
        evidence.append(QStringLiteral("集成验收候选 · ") + candidate);
        for (const auto& result : std::as_const(results)) evidence.append(result);
        return true;
    }

    void verify(const RequirementGroup& group) {
        if (!blocked.isEmpty()) return;
        if (!group.tickets.isEmpty() && group.withdrawn.size() == group.tickets.size()) {
            blocked = QStringLiteral("相关工单已撤回，未形成有效签收。");
            return;
        }
        if (group.handedOff() && group.tickets.isEmpty()) {
            blocked = QStringLiteral("直接任务已交接，尚未找到对应的职责工单。");
            return;
        }
        if (!pending.isEmpty() || !verifying.isEmpty()) return;
        if (latest && members.size() > 1) {
            // The sign gate has already checked the live inputs and every target.
            // An earlier implementation can legitimately have a different build.
            for (const auto& ticket : group.tickets) {
                if (!members.contains(ticket.number)) continue;
                const auto proof = ticket.workflow.value("integrationProof").toObject();
                if (matches(proof) && integrated(proof,group)) return;
            }
            verifying = QStringLiteral("缺少覆盖当前全部签收修订和交付版本的集成验收证明。");
            return;
        }
        for (const auto* member : std::as_const(members)) {
            if (member->workflow.contains("integrationProof")) {
                blocked = QStringLiteral("已签收的集成证明与当前工单成员不匹配。");
                return;
            }
        }
        if (latest) {
            const auto receipt = latest->workflow.value("build").toObject();
            for (const auto& number : latest->workflow.value("verificationTickets").toArray())
                if (!group.withdrawn.contains(number.toInteger())) {
                    blocked = QStringLiteral("缺少当前交付要求的独立验证工单。");
                    return;
                }
            accepted.insert(latest->number,receipt);
            evidence.append(QStringLiteral("#%1 · 构建调用 %2 · 候选 %3").arg(latest->number)
                .arg(receipt["callId"].toString(),receipt["candidate_version"].toString()));
        }
        QSet<QString> candidates;
        QStringList verified;
        if (!group.handedOff()) {
            const auto build = group.work["workflow"].toObject().value("build").toObject();
            if (!build.isEmpty()) {
                candidates.insert(build["candidate_version"].toString());
                verified.append(QStringLiteral("直接任务"));
            }
        }
        for (const auto& member : group.tickets) {
            const auto number = member.number;
            if (!independent.contains(number)) continue;
            const auto* ticket = members.value(number);
            const auto checks = ticket->workflow.value("integrationChecks").toArray();
            const auto candidate = checks.isEmpty() ? QString{} : checks.last().toObject().value("candidate_version").toString();
            if (!TicketBuildEvidence::digest(candidate) ||
                !WorkflowRules::independentTests(ticket->workflow,ticket->revision - 2,candidate)) {
                verifying = QStringLiteral("工单 #%1 缺少有效的独立测试回执。").arg(number);
                return;
            }
            candidates.insert(candidate);
            verified.append(QStringLiteral("工单 #%1").arg(number));
            accepted.insert(number,checks.last().toObject());
            evidence.append(QStringLiteral("#%1 · 独立验证候选 %2 · 调用 %3")
                .arg(number).arg(candidate,displayedCall(checks.last().toObject())));
        }
        if (candidates.size() > 1) {
            accepted.clear();
            verifying = QStringLiteral("%1 的候选版本不一致，请在同一候选上重新验证。").arg(verified.join(QStringLiteral("、")));
        }
    }
};
}

QJsonObject ProjectRequirement(const RequirementGroup& group, const QString& project, const QJsonObject& spec,
                               bool current, bool busy, const ICollaborationModule* collaboration,
                               QMap<qint64,QJsonObject>* acceptedChecks) {
    const auto& work = group.work;
    const int revision = group.specRevision();
    Review review;
    review.inputs = {project, group.id, group.sessionId, group.title, group.threadId, group.turnId, revision, spec};
    if (!group.turnId.isEmpty()) review.evidence.append(QStringLiteral("原始回合 · ") + group.turnId);
    if (group.handedOff()) {
        current = false;
        review.evidence.append(QStringLiteral("直接任务 #%1 已交接，原执行仅作历史记录。").arg(work["number"].toInteger()));
    } else if (!work.isEmpty()) review.direct(group, current, busy);
    for (const auto& ticket : group.tickets) review.ticket(ticket, group, revision);
    if (revision < 0 || (revision > 0 && spec["revision"] != revision))
        review.blocked = QStringLiteral("无法核对立项规格修订。");
    const auto* recovery = dynamic_cast<const ICollaborationRecovery*>(collaboration);
    // A direct task can outlive every ticket under its original turn.
    // An empty list is not proof that the source never had any members.
    const auto root = group.tickets.isEmpty() ? 0 : group.tickets.first().number;
    if (recovery && (root || !group.turnId.isEmpty()) &&
        recovery->HasUnreadableTickets(project,group.sessionId,group.threadId,group.turnId,root))
        review.blocked = QStringLiteral("存在缺失或无法辨认来源的工单，尚不能确认所有依赖。");
    review.verify(group);
    if (acceptedChecks) *acceptedChecks = std::move(review.accepted);
    auto required = spec["criteria"].toArray();
    if (!group.turnId.isEmpty()) required.append(group.title);
    // An unbound, text-only enquiry has no native user goal to attest.
    const bool requireTerms = !required.isEmpty() || review.hasFiles || review.workspaceRequired;
    auto criteria = required;
    for (const auto& term : std::as_const(review.terms)) {
        criteria.append(term);
        if (requireTerms) required.append(term);
    }
    QString status, reason, candidateId;
    bool confirm = false;
    if (!review.blocked.isEmpty()) {
        status = "blocked";
        reason = review.blocked;
    } else if (!review.pending.isEmpty()) {
        status = "active";
        reason = review.pending;
    } else if (!review.verifying.isEmpty()) {
        status = "verifying";
        reason = review.verifying;
    } else {
        review.inputs.append(required);
        const auto bytes = QJsonDocument(review.inputs).toJson(QJsonDocument::Compact);
        candidateId = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        confirm = !required.isEmpty();
        status = confirm ? "verifying" : "completed";
        if (confirm) reason = QStringLiteral("已有验收依据，请核对最终交付并逐项确认验收条件。");
    }
    for (const auto& entry : std::as_const(review.criteria)) criteria.append(entry);
    auto plan = spec["plan"].toArray();
    for (const auto& entry : std::as_const(review.plan)) plan.append(entry);
    return {{"id",group.id},{"title",group.title},{"sessionId",group.sessionId},{"threadId",group.threadId},
            {"turnId",group.turnId},{"number",work["number"].toInteger()},{"specRevision",qMax(revision,0)},
            {"tickets",review.tickets},{"criteria",criteria},{"specCriteria",required},
            {"plan",plan},{"evidence",review.evidence},{"status",status},{"reason",reason},
            {"canResume",current && !busy && !work.contains("verifyingTurn") && review.blocked.isEmpty()},
            {"verificationOnly",review.hasVerification && !review.hasOtherWork},
            {"workspaceRequired",review.workspaceRequired},{"needsConfirmation",confirm},{"candidateId",candidateId}};
}

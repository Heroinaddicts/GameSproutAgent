#include "RequirementProjection.h"
#include "RequirementIndex.h"
#include "IDispatchWorkspace.h"
#include "../Shared/IntegrationAcceptance.h"
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QSet>
#include <utility>

namespace {
struct Review {
    QJsonArray evidence, criteria, plan, tickets, inputs;
    QString blocked, pending, verifying;
    const CollaborationRequest* latest = nullptr;
    QSet<qint64> independent;
    QHash<qint64,const CollaborationRequest*> members;

    void workflow(const QJsonObject& state, const QString& owner) {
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
        if (state["mode"] == "explore" && state["stage"] == "explore") {
            evidence.append(QStringLiteral("宿主已核对并结束只读任务。"));
            return;
        }
        const auto proof = state["build"].toObject();
        if (state["stage"] != "ready" || !WorkflowRules::detail::fresh(proof, proof["callId"].toString(), true)) {
            verifying = QStringLiteral("直接任务缺少有效的实际构建回执。");
            return;
        }
        evidence.append(QStringLiteral("直接任务 · %1/%2 · 调用 %3 · 候选 %4")
            .arg(proof["system"].toString(), proof["mode"].toString(), proof["callId"].toString(),
                 proof["candidate_version"].toString()));
    }

    void ticket(const CollaborationRequest& t, int revision) {
        tickets.append(t.number);
        const auto label = QStringLiteral("工单 #%1").arg(t.number);
        plan.append(label + QStringLiteral(" · ") + t.title);
        if (!t.acceptance.isEmpty()) criteria.append(label + QStringLiteral(" · ") + t.acceptance);
        if (t.parentNumber)
            evidence.append(QStringLiteral("#%1 依赖 #%2（父修订 %3）").arg(t.parentNumber).arg(t.number).arg(t.parentRevision));
        if (t.workflow.value("specRevision").toInt(-1) != revision || t.revision != t.history.size()) {
            blocked = label + QStringLiteral(" 的立项规格或修订链不一致。");
            return;
        }
        if (t.status == "withdrawn") {
            evidence.append(label + QStringLiteral(" 已撤回，不计入当前签收。"));
            return;
        }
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
            sign.deliveryVersion != t.deliveryVersion || delivery.deliveryVersion != t.deliveryVersion) {
            blocked = label + QStringLiteral(" 的交付版本或签收身份不匹配。");
            return;
        }
        evidence.append(QStringLiteral("%1 · 交付 R%2 · 修订 %3 已签收").arg(label).arg(t.deliveryVersion).arg(t.revision));
        auto facts = t.workflow;
        // Publishing an already accepted specification does not change its delivery.
        facts.remove("synced");
        facts.remove("archived");
        inputs.append(QJsonArray{t.number, t.requesterId, t.responderId, t.parentNumber, t.parentRevision, t.revision,
            t.deliveryVersion, t.title, t.acceptance, delivery.snapshotId, delivery.operationId, sign.operationId,
            QJsonArray::fromStringList(delivery.paths), facts});
        const auto missing = WorkflowRules::canDeliver(t.workflow, delivery.paths);
        if (!missing.isEmpty()) {
            verifying = label + QStringLiteral(" · ") + missing;
            return;
        }
        members.insert(t.number, &t);
        if (IntegrationAcceptance::developer(t)) {
            if (delivery.snapshotId.isEmpty()) blocked = label + QStringLiteral(" 的交付快照缺失。");
            const int seq = t.workflow.value("candidateSequence").toInt();
            if (!latest || seq > latest->workflow.value("candidateSequence").toInt()) latest = &t;
        }
        if (t.workflow.value("verificationOnly").toBool()) independent.insert(t.number);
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

    bool integrated(const QJsonObject& proof) {
        const auto candidate = proof["candidate_version"].toString();
        const auto checks = proof["checks"].toArray();
        if (!TicketBuildEvidence::digest(candidate) || checks.isEmpty()) return false;
        QSet<qint64> tested;
        QSet<QPair<qint64,QString>> calls;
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
            if (independent.contains(number) && check["mode"] == "test") tested.insert(number);
            results.append(QStringLiteral("#%1 · %2 · %3/%4 · 调用 %5").arg(number)
                .arg(independent.contains(number) ? QStringLiteral("独立验证") : QStringLiteral("执行验证"),
                     check["system"].toString(), check["mode"].toString(), check["callId"].toString()));
        }
        if (tested != independent) return false;
        for (auto number : std::as_const(independent)) {
            const auto* peer = members.value(number);
            if (!WorkflowRules::independentTests(peer->workflow,peer->revision - 2,candidate)) return false;
        }
        for (const auto& number : latest->workflow.value("verificationTickets").toArray())
            if (!tested.contains(number.toInteger())) return false;
        evidence.append(QStringLiteral("集成验收候选 · ") + candidate);
        for (const auto& result : std::as_const(results)) evidence.append(result);
        return true;
    }

    void verify(const RequirementGroup& group, const QString& project, const QString& root,
                const IDispatchWorkspace* workspace) {
        if (!blocked.isEmpty() || !pending.isEmpty() || !verifying.isEmpty()) return;
        if (!group.tickets.isEmpty() && members.isEmpty()) {
            blocked = QStringLiteral("相关工单已撤回，未形成有效签收。");
            return;
        }
        const auto direct = group.work.value("workflow").toObject();
        const auto build = direct.value("build").toObject();
        if (!build.isEmpty()) {
            CollaborationRequest execution;
            execution.number = group.work.value("number").toInteger();
            execution.projectId = project;
            execution.responderId = group.sessionId;
            execution.revision = 1;
            QJsonObject record;
            bool live = false;
            QString error;
            if (!workspace || root.isEmpty() ||
                !TicketBuildEvidence::load(workspace->TicketDirectory(project,execution.number),root,execution,
                    build["callId"].toString(),build["candidate_version"].toString(),record,live,error) ||
                !live || !WorkflowRules::detail::sameTarget(build,record) ||
                !WorkflowRules::canDeliver(direct,record.value("files").toObject().keys()).isEmpty()) {
                verifying = QStringLiteral("直接任务的候选与实际执行证据不一致。");
                return;
            }
        }

        if (latest && members.size() > 1) {
            // The sign gate has already checked the live inputs and every target.
            // An earlier implementation can legitimately have a different build.
            for (const auto& ticket : group.tickets) {
                if (!members.contains(ticket.number)) continue;
                const auto proof = ticket.workflow.value("integrationProof").toObject();
                if (matches(proof) && integrated(proof)) return;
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
            if (!latest->workflow.value("verificationTickets").toArray().isEmpty()) {
                blocked = QStringLiteral("缺少当前交付要求的独立验证工单。");
                return;
            }
            evidence.append(QStringLiteral("#%1 · 构建调用 %2 · 候选 %3").arg(latest->number)
                .arg(receipt["callId"].toString(),receipt["candidate_version"].toString()));
        }
        for (const auto number : std::as_const(independent)) {
            const auto* ticket = members.value(number);
            const auto checks = ticket->workflow.value("integrationChecks").toArray();
            const auto candidate = checks.isEmpty() ? QString{} : checks.last().toObject().value("candidate_version").toString();
            if (!TicketBuildEvidence::digest(candidate) ||
                !WorkflowRules::independentTests(ticket->workflow,ticket->revision - 2,candidate)) {
                verifying = QStringLiteral("工单 #%1 缺少有效的独立测试回执。").arg(number);
                return;
            }
            evidence.append(QStringLiteral("#%1 · 独立验证候选 %2").arg(number).arg(candidate));
        }
    }
};
}

QJsonObject ProjectRequirement(const RequirementGroup& group, const QString& project, const QJsonObject& spec,
                               bool current, bool busy, const ICollaborationModule* collaboration, const QString& root) {
    const auto& work = group.work;
    const auto state = work.isEmpty() ? group.tickets.first().workflow : work["workflow"].toObject();
    const int revision = state["specRevision"].toInt(-1);
    Review review;
    review.inputs = {project, group.id, group.title, group.threadId, group.turnId, revision, spec};
    if (!group.turnId.isEmpty()) review.evidence.append(QStringLiteral("原始回合 · ") + group.turnId);
    if (!work.isEmpty()) review.direct(group, current, busy);
    for (const auto& ticket : group.tickets) review.ticket(ticket, revision);
    if (revision < 0 || (revision > 0 && spec["revision"] != revision))
        review.blocked = QStringLiteral("无法核对立项规格修订。");
    const auto* recovery = dynamic_cast<const ICollaborationRecovery*>(collaboration);
    if (!group.tickets.isEmpty() && recovery && recovery->HasUnreadableTickets())
        review.blocked = QStringLiteral("存在无法辨认来源的工单，尚不能确认所有依赖。");
    review.verify(group, project, root, dynamic_cast<const IDispatchWorkspace*>(collaboration));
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
        const auto bytes = QJsonDocument(review.inputs).toJson(QJsonDocument::Compact);
        candidateId = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
        confirm = !spec["criteria"].toArray().isEmpty();
        status = confirm ? "verifying" : "completed";
        if (confirm) reason = QStringLiteral("宿主验证已通过，请逐项核对立项时的验收条件。");
    }
    auto criteria = spec["criteria"].toArray();
    for (const auto& entry : std::as_const(review.criteria)) criteria.append(entry);
    auto plan = spec["plan"].toArray();
    for (const auto& entry : std::as_const(review.plan)) plan.append(entry);
    return {{"id",group.id},{"title",group.title},{"sessionId",group.sessionId},{"threadId",group.threadId},
            {"turnId",group.turnId},{"number",work["number"].toInteger()},{"specRevision",qMax(revision,0)},
            {"tickets",review.tickets},{"criteria",criteria},{"specCriteria",spec["criteria"].toArray()},
            {"plan",plan},{"evidence",review.evidence},{"status",status},{"reason",reason},
            {"canResume",current && !busy && review.blocked.isEmpty()},
            {"needsConfirmation",confirm},{"candidateId",candidateId}};
}

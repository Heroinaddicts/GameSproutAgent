#include "CollaborationModule.h"
#include "../Shared/IntegrationAcceptance.h"
#include "../Shared/WorkflowRules.h"
#include <QDateTime>

namespace {
bool executing(const CollaborationRequest& r) {
    return r.status == "accepted" || r.status == "returned";
}

bool reject(QString& error, const QString& reason) {
    error = reason;
    return false;
}

// Sync and archive are indexed by the signed immutable delivery. A repair can
// invalidate the live evidence without rewriting a published specification.
QString publish(CollaborationRequest& r, bool archive) {
    if (r.status != "signed" || r.workflow.value("mode") != "spec" || r.workflow.value("stage") != "ready" ||
        r.history.size() < 2 || r.history.last().action != "sign")
        return QStringLiteral("只有验收签收后的规格工单可以同步或归档。");
    const auto& delivery = r.history.at(r.history.size()-2);
    if (delivery.action != "deliver" || delivery.snapshotId.isEmpty() || delivery.deliveryVersion != r.deliveryVersion)
        return QStringLiteral("找不到签收时的交付快照。");
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (archive) {
        if (!r.workflow.value("synced").toBool() || r.publishedSpecs.isEmpty() ||
            r.publishedSpecs.last().value("snapshotId") != delivery.snapshotId ||
            r.publishedSpecs.last().value("deliveryVersion").toInt() != r.deliveryVersion)
            return QStringLiteral("请先同步当前已签收版本的规格。");
        if (!r.workflow.value("archived").toBool()) {
            r.publishedSpecs.last()["archivedMs"] = now;
            r.workflow["archived"] = true;
        }
    } else if (!r.workflow.value("synced").toBool()) {
        QJsonObject spec{{"snapshotId",delivery.snapshotId},{"deliveryVersion",r.deliveryVersion},
                         {"reviewer",r.requesterId},{"decision",r.history.last().note},{"syncedMs",now}};
        for (auto field : {"version","proposal","design","items","build"})
            spec.insert(field,r.workflow.value(field));
        r.publishedSpecs.append(spec);
        r.workflow["synced"] = true;
    }
    return {};
}
}

bool CollaborationModule::AdvanceWorkflow(const QString& project, const QString& actor, qint64 number,
                                           int revision, const QString& action, const QJsonObject& data,
                                           CollaborationRequest& result, QString& error) {
    error.clear();
    const auto found = records_.constFind(number);
    if (found == records_.cend() || found->projectId != project || !InProject(project,actor) ||
        found->revision != revision)
        return reject(error,QStringLiteral("开发流程与当前项目或工单修订不符。"));
    auto request = *found;
    if (action == "sync" || action == "archive") {
        if (actor != request.requesterId || !data.isEmpty())
            return reject(error,QStringLiteral("仅发起会话可同步或归档已签收的规格，不接受自填证据。"));
        error = publish(request,action == "archive");
    } else {
        const bool review = action == "resume";
        if (!executing(request) || actor != (review ? request.requesterId : request.responderId))
            return reject(error,QStringLiteral("当前工单状态或操作人无权推进这个步骤。"));
        error = WorkflowRules::advance(request.workflow,action,data);
    }
    if (!error.isEmpty()) return false;
    if (request.workflow != found->workflow) {
        if (!Save(request,error)) return false;
        Notify(project,number);
    }
    result = request;
    return true;
}

bool CollaborationModule::ObserveWorkflow(const QString& project, const QString& actor, qint64 number,
                                           int revision, const QString& tool, const QString& callId,
                                           bool ok, const QJsonObject& receipt, QString& error) {
    error.clear();
    const auto found = records_.constFind(number);
    auto local = sessionWork_.value(actor);
    const bool direct = found == records_.cend() && number > 0 && revision == 1 &&
        local["project"] == project && local["number"].toInteger() == number && !local["completed"].toBool();
    if (callId.isEmpty() || (!direct && (found == records_.cend() || found->projectId != project ||
        found->responderId != actor || found->revision != revision || !executing(*found))))
        return reject(error,QStringLiteral("工具结果不属于当前执行修订，未更新验证状态。"));
    const auto prior = direct ? local["workflow"].toObject() : found->workflow;
    auto state = prior;
    if (state.value("mode") == "explore" ||
        (state.value("mode") == "standard" && (direct || tool != "ticket_build"))) return true;
    // A cancelled call, a restored response and a joined RPC must not count as a second attempt.
    auto calls = state.value("observedCalls").toArray();
    const bool ticketBuild = !direct && tool == "ticket_build";
    if (calls.contains(callId) && !(ticketBuild && state.value("verificationOnly").toBool())) return true;
    WorkflowRules::observe(state,tool,callId,ok,receipt);
    bool consistent = true;
    if (ticketBuild) {
        consistent = IntegrationAcceptance::observe(state,revision,callId,ok,receipt);
    } else {
        if (state == prior && tool != "ticket_build") return true;
        calls.append(callId);
        state["observedCalls"] = calls;
    }
    if (direct) {
        local["workflow"] = state;
        return SaveSessionWork(local,error);
    }
    // Commit the failed obligation before reporting an identity conflict.
    if (state != prior) {
        auto request = *found;
        request.workflow = state;
        if (!Save(request,error)) return false;
        Notify(project,number);
    }
    return consistent || reject(error,QStringLiteral("独立验证回执的执行身份冲突，请使用新调用重新验证。"));
}

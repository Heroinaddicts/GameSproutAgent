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
    if (found == records_.cend() || withdrawn_.contains(number) || found->projectId != project || !InProject(project,actor) ||
        found->revision != revision)
        return reject(error,QStringLiteral("开发流程与当前项目或工单修订不符。"));
    auto request = *found;
    if (WorkflowRules::verificationOnly(request.workflow))
        return reject(error,QStringLiteral("验证工单不能变更开发流程或发布规格。"));
    if (action == "sync" || action == "archive") {
        if (actor != request.requesterId || !data.isEmpty())
            return reject(error,QStringLiteral("仅发起会话可同步或归档已签收的规格，不接受自填证据。"));
        error = publish(request,action == "archive");
    } else {
        const bool review = action == "resume";
        if (!executing(request) || actor != (review ? request.requesterId : request.responderId))
            return reject(error,QStringLiteral("当前工单状态或操作人无权推进这个步骤。"));
        const auto policy = WorkflowRules::ticketSummary(request.workflow,request.revision,request.status);
        if (!policy[review ? "actions" : "workflow_actions"].toArray().contains(action))
            return reject(error,QStringLiteral("当前工单阶段不允许此操作。"));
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
    if (callId.isEmpty() || withdrawn_.contains(number) || (!direct && (found == records_.cend() || found->projectId != project ||
        found->responderId != actor || found->revision != revision || !executing(*found))))
        return reject(error,QStringLiteral("工具结果不属于当前执行修订，未更新验证状态。"));
    const auto prior = direct ? local["workflow"].toObject() : found->workflow;
    const bool verification = WorkflowRules::verificationOnly(prior);
    const auto handler = TicketCapabilities::handler(tool);
    const bool build = handler == TicketCapabilities::Handler::Build;
    if (verification && !build)
        return reject(error,QStringLiteral("验证任务仅接受受管测试回执。"));
    if (handler == TicketCapabilities::Handler::Unknown)
        return reject(error,QStringLiteral("未登记的工具不能更新验证状态。"));
    if ((!TicketCapabilities::isProcess(handler) && handler != TicketCapabilities::Handler::Edit) ||
        prior.value("mode") == "explore" ||
        (prior.value("mode") == "standard" && !WorkflowRules::requiresBuild(prior) && !build))
        return true;
    auto state = prior;
    bool consistent = true;
    if (build) {
        consistent = IntegrationAcceptance::observe(state,revision,callId,ok,receipt);
    } else {
        using WorkflowRules::detail::Observation;
        const auto key = WorkflowRules::detail::executionKey(receipt,callId);
        const auto digest = WorkflowRules::detail::fingerprint({revision,callId,tool,ok,receipt});
        const auto result = WorkflowRules::detail::remember(state,callId,key,digest);
        consistent = result == Observation::New || result == Observation::Replay;
        if (result == Observation::Conflict)
            IntegrationAcceptance::observe(state,revision,{},false,{});
    }
    // Decide replay before advancing a debug attempt or invalidating a newer proof.
    if (state != prior) {
        if (!consistent) WorkflowRules::detail::invalidate(state);
        else if (direct && verification) {
            if (ok && WorkflowRules::independentTests(state,revision,receipt["candidate_version"].toString())) {
                state["build"] = WorkflowRules::detail::buildProof(receipt,callId);
                state["stage"] = "ready";
            } else WorkflowRules::detail::invalidate(state);
        } else WorkflowRules::observe(state,tool,callId,ok,receipt);
        if (direct) {
            local["workflow"] = state;
            if (!SaveSessionWork(local,error)) return false;
        } else {
            auto request = *found;
            request.workflow = state;
            if (!Save(request,error)) return false;
            Notify(project,number);
        }
    }
    if (!consistent) return reject(error,QStringLiteral("工具回执的执行身份冲突，请核对后重新验证。"));
    if (verification && ok && (receipt["mode"] != "test" || receipt["source_read_only"] != true ||
        !WorkflowRules::detail::fresh(receipt,callId,ok)))
        return reject(error,QStringLiteral("缺少隔离副本实际执行已有测试的有效回执。"));
    return true;
}

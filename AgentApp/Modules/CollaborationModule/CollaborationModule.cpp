#include "CollaborationModule.h"
#include "../Shared/DeliveryContract.h"
#include "../Shared/IntegrationAcceptance.h"
#include "../Shared/ProjectSpecification.h"
#include "../Shared/WorkflowRules.h"
#include "../Shared/TaskIntent.h"
#include "../Shared/TicketDeliveryScope.h"
#include "AgentStateFile.h"
#include "IAgentTaskModule.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "ISessionRoster.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

namespace {
QString nextStatus(const CollaborationRequest& request, const QString& action, const QString& actor) {
    if (actor == request.requesterId) {
        if (action == "create" && request.revision == 0) return "open";
        if (action == "withdraw" && request.revision > 0 && request.status != "withdrawn" && request.status != "signed")
            return "withdrawn";
        if (request.status == "delivered" && action == "return") return "returned";
        if (request.status == "signed" && action == "reopen") return "returned";
        if (request.status == "delivered" && action == "sign") return "signed";
    } else if (actor == request.responderId) {
        if (request.status == "open" && action == "accept") return "accepted";
        if ((request.status == "accepted" || request.status == "returned") && action == "deliver") return "delivered";
    }
    return {};
}

bool validDetail(const QString& action, const QString& note, const QStringList& paths) {
    if (action != "deliver" && !paths.isEmpty()) return false;
    return (action != "deliver" && action != "return" && action != "reopen") || !note.trimmed().isEmpty();
}

void appendEvent(CollaborationRequest& request, CollaborationEvent event, const QString& status) {
    request.status = status;
    request.revision = event.revision;
    request.deliveryVersion = event.deliveryVersion;
    request.history.append(std::move(event));
}

QJsonObject encode(const CollaborationRequest& request) {
    QJsonArray events;
    for (const auto& event : request.history) {
        QJsonObject row{{"action",event.action},{"actor",event.actorId},{"note",event.note},
            {"paths",QJsonArray::fromStringList(event.paths)},{"snapshot",event.snapshotId},
            {"operation",event.operationId},{"createdMs",event.createdMs},{"received",event.received}};
        if (event.action == "reopen") row["signedDeliveryVersion"] = event.deliveryVersion;
        events.append(row);
    }
    QJsonObject data{{"number",request.number},{"project",request.projectId},{"requester",request.requesterId},
            {"responder",request.responderId},{"title",request.title},{"acceptance",request.acceptance},
            {"task",request.taskId},{"parentNumber",request.parentNumber},{"parentRevision",request.parentRevision},{"events",events}};
    // Keep the model-facing projection separate from private replay identities and previous versions.
    data["workflow"] = request.workflow;
    data["workflowSummary"] = WorkflowRules::ticketSummary(request.workflow,request.revision,request.status);
    if (!request.publishedSpecs.isEmpty()) {
        QJsonArray versions;
        for (const auto& entry : request.publishedSpecs) versions.append(entry);
        data["publishedSpecs"] = versions;
    }
    if (!request.origin.turnId.isEmpty())
        data["origin"] = QJsonObject{{"thread",request.origin.threadId},{"turn",request.origin.turnId},
                                     {"userRequest",request.origin.userRequest}};
    return data;
}

bool reject(QString& error, const QString& message) {
    error = message;
    return false;
}
}

bool CollaborationModule::DecodeRecord(const QJsonObject& object, CollaborationRequest& request) {
    request.workflow = object.value("workflow").toObject();
    if (!WorkflowRules::validStage(request.workflow) ||
        request.workflow.value("specRevision").toInt(-1) < 0 ||
        !request.workflow.value("verificationOnly").isBool()) return false;
    for (const auto& publication : object.value("publishedSpecs").toArray()) {
        if (!publication.isObject()) return false;
        request.publishedSpecs.append(publication.toObject());
    }
    request.number = object["number"].toInteger();
    request.projectId = object["project"].toString();
    request.requesterId = object["requester"].toString();
    request.responderId = object["responder"].toString();
    request.title = object["title"].toString();
    request.acceptance = object["acceptance"].toString();
    request.taskId = object["task"].toString();
    request.parentNumber = object.value("parentNumber").toInteger(object.contains("parentNumber") ? -1 : 0);
    request.parentRevision = object.value("parentRevision").toInt(object.contains("parentRevision") ? -1 : 0);
    if (object.contains("origin")) {
        const auto origin = object.value("origin").toObject();
        request.origin = {origin["thread"].toString(),origin["turn"].toString(),origin["userRequest"].toString()};
        if (request.origin.threadId.isEmpty() || request.origin.turnId.isEmpty() ||
            request.origin.userRequest.trimmed().isEmpty() || request.parentNumber) return false;
    }
    if (request.parentNumber < 0 || request.parentRevision < 0 || request.parentNumber >= request.number
        || (request.parentNumber == 0) != (request.parentRevision == 0)) return false;
    if (request.number < 1 || request.projectId.isEmpty() || request.requesterId.isEmpty() ||
        request.responderId.isEmpty() || request.requesterId == request.responderId ||
        request.title.trimmed().isEmpty() || request.acceptance.trimmed().isEmpty()) return false;
    for (const auto value : object["events"].toArray()) {
        const auto row = value.toObject();
        CollaborationEvent e;
        e.action = row["action"].toString();
        e.actorId = row["actor"].toString();
        e.note = row["note"].toString();
        e.snapshotId = row["snapshot"].toString();
        if (!row["paths"].isArray() || !row["received"].isBool() ||
            (WorkflowRules::verificationOnly(request.workflow) && !row["paths"].toArray().isEmpty())) return false;
        for (const auto path : row["paths"].toArray()) {
            if (!path.isString() || path.toString().isEmpty()) return false;
            e.paths << path.toString();
        }
        e.operationId = row["operation"].toString();
        e.received = row["received"].toBool();
        e.createdMs = row["createdMs"].toInteger();
        const auto status = nextStatus(request,e.action,e.actorId);
        if (e.action == "reopen" && row["signedDeliveryVersion"].toInt(-1) != request.deliveryVersion)
            return false;
        if (status.isEmpty() || e.operationId.isEmpty() || e.createdMs <= 0 ||
            !validDetail(e.action,e.note,e.paths) || e.snapshotId.isEmpty() != e.paths.isEmpty()) return false;
        if (e.action == "deliver" && !DeliveryContract::check(request.workflow,e.paths).isEmpty()) return false;
        e.revision = request.revision + 1;
        e.deliveryVersion = request.deliveryVersion + (e.action == "deliver");
        appendEvent(request,std::move(e),status);
    }
    return request.revision > 0 && (!object.contains("workflowSummary") ||
        WorkflowRules::samePolicy(object["workflowSummary"].toObject(),
            WorkflowRules::ticketSummary(request.workflow,request.revision,request.status)));
}

bool CollaborationModule::Initialize(AgentApp::AgentModuleApi* api) {
    roster_ = api->GetAgentModule<ISessionRoster>("SessionModule");
    tools_ = api->GetAgentModule<IToolRunModule>("ToolRunModule");
    return roster_ && AgentGetModule(api,projects_,ProjectModule) &&
        AgentGetModule(api,tasks_,AgentTaskModule) && AgentGetModule(api,changes_,ChangeSetModule);
}

bool CollaborationModule::InProject(const QString& projectId, const QString& sessionId) const {
    return roster_->FindSession(projectId,sessionId).has_value();
}

void CollaborationModule::IndexTicket(const CollaborationRequest& r) {
    byProject_[r.projectId].append(r.number);
    auto& project = inboxes_[r.projectId];
    project[r.requesterId].append(r.number);
    project[r.responderId].append(r.number);
    auto root = r.number;
    if (r.parentNumber) root = roots_.value(r.parentNumber);
    else if (!r.origin.turnId.isEmpty()) {
        auto& first = originRoots_[{r.projectId,r.requesterId,r.origin.threadId,r.origin.turnId}];
        if (!first) first = r.number;
        root = first;
    }
    roots_.insert(r.number,root);
    groups_[root].append(r.number);
    if (IntegrationAcceptance::withdrawn(r,withdrawn_)) withdrawn_.insert(r.number);
}

QList<CollaborationRequest> CollaborationModule::Requests(const QString& projectId, const QString& sessionId) const {
    QList<CollaborationRequest> rows;
    if (!InProject(projectId,sessionId)) return rows;
    const auto ids = inboxes_.value(projectId).value(sessionId);
    rows.reserve(ids.size());
    for (const auto id : ids) rows.append(records_.constFind(id).value());
    return rows;
}

bool CollaborationModule::CoordinatorOwnsTurn(const QString& projectId, const QString& requesterId,
                                             const CollaborationOrigin& origin) const {
    if (origin.threadId.isEmpty() || origin.turnId.isEmpty() || origin.userRequest.trimmed().isEmpty()) return false;
    const auto session = roster_->FindSession(projectId,requesterId);
    return session && session->parentSessionId.isEmpty() && session->threadId == origin.threadId;
}

bool CollaborationModule::Save(const CollaborationRequest& request, QString& error, const QJsonObject& repairTurn) {
    const auto prior = records_.constFind(request.number);
    if (prior != records_.cend() && prior->workflow.value("deliveryContract") != request.workflow.value("deliveryContract"))
        return reject(error,QStringLiteral("工单的交付要求已在派单时固定，不能变更。"));
    const auto path = QDir(directory_).filePath(QString::number(request.number) + ".json");
    if (!records_.contains(request.number) && QFileInfo::exists(path))
        return reject(error,QStringLiteral("工单 #%1 已有本地文件，请重启核对工单记录。").arg(request.number));
    auto data = encode(request);
    auto turns = repairTurns_.value(request.number);
    if (!repairTurn.isEmpty()) turns.append(repairTurn);
    if (!turns.isEmpty()) data["repairTurns"] = turns;
    // Publish prospective membership first. Until the new ticket exists, a
    // reader cannot validate the set. A failed save restores the previous set.
    const bool newRoot = !records_.contains(request.number) && !request.parentNumber && !request.origin.turnId.isEmpty();
    const QStringList origin{request.projectId,request.requesterId,request.origin.threadId,request.origin.turnId};
    if (newRoot && !PublishOrigin(origin,request.number,error)) return false;
    if (!AgentApp::StateFile::Save(path,data,error)) {
        QString restoreError;
        if (newRoot && !PublishOrigin(origin,0,restoreError)) error += restoreError;
        return false;
    }
    if (!repairTurn.isEmpty()) repairTurns_.insert(request.number,turns);
    if (!records_.contains(request.number)) IndexTicket(request);
    records_.insert(request.number,request);
    if (newRoot) {
        QString reason;
        if (!PublishOrigin(origin,0,reason)) {
            // The ticket is already durable. Preserve its number and receipt,
            // but block acceptance until recovery closes the creation intent.
            damagedTickets_.append(Damage{origin[0],origin[1],origin[2],origin[3]});
            recoveryWarnings_.append(reason);
            qCritical().noquote() << reason;
        }
    }
    if (request.status == "withdrawn") {
        // Numbers increase along every dependency. Propagate to signed children
        // too, while retaining the original records for history and audit.
        for (const auto number : groups_.value(roots_.value(request.number)))
            if (IntegrationAcceptance::withdrawn(*records_.constFind(number),withdrawn_)) withdrawn_.insert(number);
    }
    lastNumber_ = std::max(lastNumber_,request.number);
    const auto& event = request.history.last();
    operations_[event.actorId].insert(event.operationId,request.number);
    return true;
}

bool CollaborationModule::Create(const QString& projectId, const QString& requesterId, const QString& responderId,
                                const QString& title, const QString& acceptance, const QString& taskId,
                                const QString& operationId, CollaborationRequest& result, QString& error,
                                qint64 parentNumber, int parentRevision, const CollaborationOrigin& dispatchOrigin,
                                int frozenSpecRevision, const QJsonObject& deliveryContract, QString* reuseReason) {
    error.clear();
    if (reuseReason) reuseReason->clear();
    if (frozenSpecRevision < -1) return reject(error,QStringLiteral("提交时绑定的项目规格修订无效。"));
    if (!deliveryContract.isEmpty()) {
        error = DeliveryContract::validate(deliveryContract);
        if (!error.isEmpty()) return false;
    }
    auto origin = dispatchOrigin;
    // A lead can become a coordinator after a failed direct attempt. The
    // current native turn has a new ID, but only its durable task binding can
    // link it to that exact earlier request. Equal text alone proves nothing.
    if (!parentNumber && !origin.turnId.isEmpty()) {
        const auto* sessions = dynamic_cast<const ISessionModule*>(roster_);
        const auto task = sessions ? sessions->TaskIdentity(requesterId,origin.threadId,origin.turnId) : QString{};
        if (!task.isEmpty()) {
            const auto works = workByProject_.value(projectId);
            for (const auto& work : works) {
                const auto sourceTurn = work["turnId"].toString();
                if (work["actor"] != requesterId || work["thread"] != origin.threadId || sourceTurn.isEmpty() ||
                    sessions->TaskIdentity(requesterId,origin.threadId,sourceTurn) != task) continue;
                if (work["userRequest"] != dispatchOrigin.userRequest || work["completed"] != false ||
                    currentWork_.value(work["id"].toString()) != work["number"].toInteger() ||
                    (origin.turnId != dispatchOrigin.turnId && sourceTurn != origin.turnId))
                    return reject(error,QStringLiteral("原任务的目标、状态或交接身份不一致，未派单。"));
                origin.turnId = sourceTurn;
            }
        }
    }
    auto [workflowMode,verificationOnly] = TaskIntent::assignment(origin.userRequest,title,acceptance);
    if (withdrawn_.contains(parentNumber))
        return reject(error,QStringLiteral("上游工单已撤回，不能新增依赖。"));
    const auto sourceTicket = records_.constFind(parentNumber);
    if (sourceTicket != records_.cend()) verificationOnly |= WorkflowRules::verificationOnly(sourceTicket->workflow);
    if (!taskId.isEmpty()) {
        const auto tasks = tasks_->Records(requesterId);
        const auto source = std::find_if(tasks.cbegin(),tasks.cend(),[&](const auto& task){ return task.id == taskId; });
        if (source == tasks.cend()) return reject(error,QStringLiteral("关联任务不属于发起会话。"));
        verificationOnly |= source->spec.verificationOnly ||
                            TaskIntent::verificationOnly(source->spec.goal,source->spec.acceptance);
    }
    if (verificationOnly && workflowMode == "explore")
        return reject(error,QStringLiteral("只读调查不能通过关联任务扩大为测试执行。"));
    if (verificationOnly) workflowMode = QStringLiteral("standard");
    auto workflow = WorkflowRules::initial(workflowMode);
    if (workflow.isEmpty()) return reject(error,QStringLiteral("无法识别本次任务的执行规则。"));
    workflow["verificationOnly"] = verificationOnly;
    const auto responder = roster_->FindSession(projectId,responderId);
    if (requesterId == responderId || !InProject(projectId,requesterId) || !responder)
        return reject(error,QStringLiteral("请在同一项目中选择两个不同的会话。"));
    if (responder->parentSessionId.isEmpty())
        return reject(error,QStringLiteral("项目主会话负责协调和验收，请选择职责子会话接单。"));
    if (operationId.trimmed().isEmpty() || title.trimmed().isEmpty() || acceptance.trimmed().isEmpty())
        return reject(error,QStringLiteral("请求需要目标、验收条件和操作标识。"));
    const bool fromCoordinator = origin != CollaborationOrigin{};
    if (fromCoordinator && (origin.threadId.isEmpty() || origin.turnId.isEmpty() ||
                            origin.userRequest.trimmed().isEmpty() || parentNumber || parentRevision))
        return reject(error,QStringLiteral("派单缺少此次用户回合的确切来源。"));
    if (fromCoordinator && !CoordinatorOwnsTurn(projectId,requesterId,origin))
        return reject(error,QStringLiteral("用户需求来源不属于当前项目主会话的线程。"));
    if (isolatedOperations_.contains({requesterId,operationId}))
        return reject(error,QStringLiteral("此操作涉及已隔离的工单，请先恢复工单记录。"));
    const qint64 prior = operations_.value(requesterId).value(operationId);
    const auto existing = [&](const CollaborationRequest& request, bool repair = false) {
        if (request.workflow.value("deliveryContract").toObject() != deliveryContract)
            return reject(error,QStringLiteral("重复派单的交付要求与原单不一致，请核对原工单。"));
        result = request;
        if (reuseReason) *reuseReason = repair ? QStringLiteral("original_assignment_for_repair") : QStringLiteral("idempotent");
        return true;
    };
    if (prior) {
        const auto& request = records_.constFind(prior).value();
        if (request.history.first().operationId != operationId || request.requesterId != requesterId ||
            request.projectId != projectId || request.responderId != responderId || request.title != title.trimmed() ||
            request.acceptance != acceptance.trimmed() || request.taskId != taskId ||
            request.parentNumber != parentNumber || request.parentRevision != parentRevision || request.origin != origin ||
            request.workflow.value("mode") != workflowMode || WorkflowRules::verificationOnly(request.workflow) != verificationOnly)
            return reject(error,QStringLiteral("此操作标识已用于不同的协作操作。"));
        return existing(request);
    }
    if (fromCoordinator) {
        if (HasUnreadableTickets(projectId,requesterId,origin.threadId,origin.turnId,0))
            return reject(error,QStringLiteral("同源工单记录不完整，请先恢复原件再派单。"));
        if (isolatedAssignments_.contains({projectId,requesterId,origin.threadId,origin.turnId,responderId}))
            return reject(error,QStringLiteral("本回合给该会话的工单已隔离，请先恢复工单记录。"));
        qint64 original = 0;
        for (auto it = repairTurns_.cbegin(); it != repairTurns_.cend(); ++it) {
            auto& source = records_.find(it.key()).value();
            if (source.projectId != projectId || source.requesterId != requesterId) continue;
            for (const auto& entry : it.value()) {
                const auto repair = entry.toObject();
                if (repair["thread"] != origin.threadId || repair["turn"] != origin.turnId) continue;
                if (repair["userRequest"] != origin.userRequest)
                    return reject(error,QStringLiteral("当前回合与返修时登记的用户反馈不符。"));
                const auto candidate = repair["owners"].toObject().value(responderId).toInteger();
                if (!candidate) continue;
                if (original && original != candidate)
                    return reject(error,QStringLiteral("本回合返修了多个目标，该会话有多张相关原单。请按工单编号查阅。"));
                original = candidate;
            }
        }
        if (original) return existing(records_.constFind(original).value(),true);
        // A provider can retry the same assignment with a new call ID and different wording.
        // Keep the one durable receipt per owner for this human request, including terminal receipts.
        const auto root = originRoots_.value({projectId,requesterId,origin.threadId,origin.turnId});
        for (const auto peer : groups_.value(root)) {
            const auto& priorRequest = records_.constFind(peer).value();
            if (priorRequest.projectId != projectId || priorRequest.requesterId != requesterId ||
                priorRequest.origin.threadId != origin.threadId || priorRequest.origin.turnId != origin.turnId) continue;
            if (priorRequest.origin.userRequest != origin.userRequest)
                return reject(error,QStringLiteral("当前回合与已登记的用户需求原文不符。"));
            if (priorRequest.workflow.value("specRevision") != records_.constFind(root)->workflow.value("specRevision"))
                return reject(error,QStringLiteral("同一用户回合的工单规格修订不一致。"));
            if (priorRequest.responderId == responderId) return existing(priorRequest);
        }
    }
    if (parentNumber || parentRevision) {
        auto parent = records_.constFind(parentNumber);
        if (parent == records_.cend() || parent->projectId != projectId || parent->responderId != requesterId
            || parent->revision != parentRevision || (parent->status != "accepted" && parent->status != "returned"))
            return reject(error,QStringLiteral("只能从当前由本会话执行的工单修订派生协作请求。"));
        if (parent->workflow.value("stage") == "escalated")
            return reject(error,QStringLiteral("调试工单等待发起方复核，不能派发新的依赖。"));
        if (!WorkflowRules::verificationOnly(parent->workflow) && workflowMode != "explore" &&
            !WorkflowRules::canDelegateEdits(parent->workflow))
            return reject(error,QStringLiteral("当前阶段只允许派生只读调研工单。"));
        // A caller can serve a separate task while waiting. Only reject recursion
        // into the same assignment, not a distinct request to an earlier participant.
        while (parent != records_.cend()) {
            if (parent->responderId == responderId && parent->title == title.trimmed() && parent->acceptance == acceptance.trimmed())
                return reject(error,QStringLiteral("同一任务已在本工单的依赖链中。"));
            parent = records_.constFind(parent->parentNumber);
        }
    }
    if (lastNumber_ == std::numeric_limits<qint64>::max())
        return reject(error,QStringLiteral("协作编号已用尽。"));
    if (!deliveryContract.isEmpty()) {
        if (verificationOnly || workflowMode == "explore")
            return reject(error,QStringLiteral("只读或仅验证任务不能承接文件交付要求。"));
        for (const auto& path : deliveryContract.value("files").toArray())
            if (!ProjectOutputPath::isReserved(path.toString()) &&
                !TicketPaths::inScope(responder->relativeDirectories,path.toString()))
                return reject(error,QStringLiteral("指定交付文件不在接单会话的职责目录内。"));
        workflow["deliveryContract"] = deliveryContract;
    }
    const QStringList turn{projectId,requesterId,origin.threadId,origin.turnId};
    const auto source = parentNumber ? parentNumber : originRoots_.value(turn);
    int revision = frozenSpecRevision;
    if (source) {
        revision = records_.constFind(source)->workflow.value("specRevision").toInt(-1);
        if (revision < 0) return reject(error,QStringLiteral("来源工单的项目规格修订无效。"));
    }
    const auto direct = directByTurn_.value(turn);
    if (direct) {
        const auto work = workByProject_.value(projectId).value(direct);
        const auto originalWorkflow = work["workflow"].toObject();
        const int original = originalWorkflow["specRevision"].toInt(-1);
        if ((originalWorkflow["mode"] == "explore" && workflowMode != "explore") ||
            (WorkflowRules::verificationOnly(originalWorkflow) && !verificationOnly && workflowMode != "explore"))
            return reject(error,QStringLiteral("转交不能扩大原任务的只读或验证权限。"));
        if (work["completed"] != false || original < 0 || work["project"] != projectId || work["actor"] != requesterId ||
            work["thread"] != origin.threadId || work["turnId"] != origin.turnId ||
            work["userRequest"] != origin.userRequest || (source && revision != original))
            return reject(error,QStringLiteral("原会话任务与派单来源或规格修订不一致。"));
        revision = original;
        // Keep evidence on the source task. The new responder starts with
        // their own workflow, receipts, workspace identity and approvals.
        workflow["handoff"] = QJsonObject{{"number",direct},{"sourceTurn",origin.turnId},
                                          {"dispatchTurn",dispatchOrigin.turnId}};
    }
    if (fromCoordinator && revision < 0)
        return reject(error,QStringLiteral("无法确认原始用户回合提交时的项目规格修订，未创建工单。"));
    AgentProject project;
    if (!projects_->CheckProjectRoot(projectId, project, error)) return false;
    for (const auto& file : deliveryContract.value("files").toArray()) {
        if (ProjectOutputPath::isReserved(file.toString()) &&
            (project.outputDirectory.isEmpty() || ProjectFileAccess::within(project.path,project.outputDirectory)))
            return reject(error,QStringLiteral("此交付约定需要项目已配置的外部输出目录。"));
    }
    QJsonObject spec;
    if (!AgentApp::ProjectSpecification::Load(*projects_,projectId,spec,error,revision)) return false;
    workflow["specRevision"] = spec.value("revision");
    CollaborationRequest request;
    request.workflow = workflow;
    request.number = lastNumber_ + 1;
    request.projectId = projectId;
    request.requesterId = requesterId;
    request.responderId = responderId;
    request.title = title.trimmed();
    request.acceptance = acceptance.trimmed();
    request.taskId = taskId;
    request.parentNumber = parentNumber;
    request.parentRevision = parentRevision;
    request.origin = origin;
    CollaborationEvent event;
    event.revision = 1;
    event.action = "create";
    event.actorId = requesterId;
    event.operationId = operationId;
    event.createdMs = QDateTime::currentMSecsSinceEpoch();
    appendEvent(request,std::move(event),"open");
    if (!Save(request,error)) return false;
    // Retain the source ledger for audit and replay, but revoke its live
    // authorization before any listener can act on the new assignment.
    if (direct && sessionWork_.value(requesterId)["number"].toInteger() == direct)
        sessionWork_.remove(requesterId);
    result = request;
    Notify(projectId,request.number);
    return true;
}

bool CollaborationModule::Apply(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
                                const QString& action, const QString& note, const QStringList& paths,
                                const QString& operationId, CollaborationRequest& result, QString& error) {
    return ApplyAction(projectId,actorId,number,expectedRevision,action,note,paths,operationId,result,error,false);
}

bool CollaborationModule::DeliverWorkspace(const QString& projectId, const QString& actorId, qint64 number, int revision,
                                            const QString& note, const QStringList& paths, const QString& operationId,
                                            CollaborationRequest& result, QString& error) {
    return ApplyAction(projectId,actorId,number,revision,"deliver",note,paths,operationId,result,error,true);
}

void CollaborationModule::DeliverAsync(const QString& project, const QString& actor, qint64 number, int revision,
                                        const QString& note, const QStringList& paths, const QString& operation,
                                        std::function<bool()> stillCurrent, DeliveryReply reply) {
    if (paths.isEmpty())
        return VerifyAsync(project,actor,number,revision,"deliver",note,operation,std::move(stillCurrent),std::move(reply));
    Capture capture;
    CollaborationRequest result;
    QString error;
    const bool ok=ApplyAction(project,actor,number,revision,"deliver",note,paths,operation,result,error,true,0,{},&capture);
    if (!ok || !capture) { reply(ok,result,error); return; }
    const auto workflow = records_.value(number).workflow;
    archives_.Post(std::move(capture),[this,project,actor,number,revision,note,paths,operation,workflow,
                                     stillCurrent=std::move(stillCurrent),reply=std::move(reply)](Archive archive) {
        if (!stillCurrent()) {
            reply(false,{},QStringLiteral("归档时回合已停止，未提交交付。"));
            return;
        }
        if (archive.id.isEmpty()) { reply(false,{},archive.error); return; }
        if (records_.value(number).workflow != workflow) {
            reply(false,{},QStringLiteral("归档期间开发步骤或验证证据已变化，请核对后重新交付。"));
            return;
        }
        // Recheck actor, operation identity, revision and dependencies after I/O.
        CollaborationRequest saved;
        QString reason;
        if (!CurrentOutput(project,number,archive,reason)) {
            reply(false,{},reason);
            return;
        }
        const bool committed=ApplyAction(project,actor,number,revision,"deliver",note,paths,operation,
                                         saved,reason,true,0,{},nullptr,archive.id);
        reply(committed,saved,reason);
    });
}

void CollaborationModule::SignAsync(const QString& project, const QString& actor, qint64 number, int revision,
                                    const QString& note, const QString& operation,
                                    std::function<bool()> stillCurrent, DeliveryReply reply) {
    VerifyAsync(project,actor,number,revision,"sign",note,operation,std::move(stillCurrent),std::move(reply));
}

void CollaborationModule::VerifyAsync(const QString& project, const QString& actor, qint64 number, int revision,
                                      const QString& action, const QString& note, const QString& operation,
                                      std::function<bool()> stillCurrent, DeliveryReply reply) {
    if (!stillCurrent()) { reply(false,{},QStringLiteral("回合已结束，未变更工单。")); return; }
    Verification verify;
    CollaborationRequest result;
    QString error;
    const bool ok = ApplyAction(project,actor,number,revision,action,note,{},operation,result,error,
                                action == "deliver",0,{},nullptr,{},&verify);
    if (!ok || !verify) { reply(ok,result,error); return; }

    // Compare the relevant deliveries and proofs again after I/O. Reading a
    // notification or advancing a different project does not invalidate them.
    auto snapshot = [this,project,number] {
        QString root, identity;
        for (const auto& item : projects_->Projects())
            if (item.id == project) {
                root = item.path;
                identity = item.rootDriveIdentity;
                break;
            }
        QMap<qint64, QPair<int, QJsonObject>> proofs;
        const auto subject = records_.value(number);
        proofs.insert(number,{subject.revision,subject.workflow});
        const auto tickets = IntegrationAcceptance::group(records_,subject);
        for (const auto& ticket : tickets)
            proofs.insert(ticket.number,{ticket.revision,ticket.workflow});
        return std::make_tuple(root,identity,proofs);
    };
    struct Checked { QJsonObject proof; QString reason; bool passed; };
    archives_.Post([verify=std::move(verify)] {
        Checked result{};
        result.passed = verify(result.proof,result.reason);
        return result;
    }, [this,project,actor,number,revision,action,note,operation,snapshot,before=snapshot(),
        stillCurrent=std::move(stillCurrent),reply=std::move(reply)](const auto& checked) {
        if (!stillCurrent()) { reply(false,{},QStringLiteral("核验时回合已停止，未变更工单。")); return; }
        if (!checked.passed) { reply(false,{},checked.reason); return; }
        if (before != snapshot()) {
            reply(false,{},QStringLiteral("核验期间项目或相关交付已变化，请核对最新版本后重试。"));
            return;
        }
        CollaborationRequest saved;
        QString reason;
        const bool committed = ApplyAction(project,actor,number,revision,action,note,{},operation,
                                            saved,reason,action == "deliver",0,{},nullptr,{},nullptr,&checked.proof);
        reply(committed,saved,reason);
    });
}

bool CollaborationModule::Reopen(const QString& projectId, const QString& requesterId, qint64 number, int signedRevision,
                                 int deliveryVersion, const QString& evidence, const QString& operationId,
                                 CollaborationRequest& result, QString& error) {
    return ApplyAction(projectId,requesterId,number,signedRevision,"reopen",evidence,{},operationId,result,error,false,deliveryVersion);
}

bool CollaborationModule::ReopenFromTurn(const QString& projectId, const QString& requesterId, qint64 number, int signedRevision,
                                         int deliveryVersion, const QString& evidence, const QString& operationId,
                                         const CollaborationOrigin& feedback, CollaborationRequest& result, QString& error) {
    if (!CoordinatorOwnsTurn(projectId,requesterId,feedback))
        return reject(error,QStringLiteral("签收返修的反馈来源不属于当前项目协调回合。"));
    return ApplyAction(projectId,requesterId,number,signedRevision,"reopen",evidence,{},operationId,result,error,false,deliveryVersion,feedback);
}

bool CollaborationModule::ApplyAction(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
                                      const QString& action, const QString& note, const QStringList& paths,
                                      const QString& operationId, CollaborationRequest& result, QString& error,
                                      bool fromWorkOrder, int signedVersion, const CollaborationOrigin& feedback,
                                      Capture* prepare, const QString& captured, Verification* pending, const QJsonObject* checked,
                                      const QJsonObject& revalidation) {
    error.clear();
    auto found = records_.constFind(number);
    const auto actor = roster_->FindSession(projectId,actorId);
    if (found == records_.cend() || found->projectId != projectId || !actor ||
        (found->requesterId != actorId && found->responderId != actorId))
        return reject(error,QStringLiteral("当前会话无权操作此协作请求。"));
    if (operationId.trimmed().isEmpty() || action == "create")
        return reject(error,QStringLiteral("协作操作或标识无效。"));
    if (action == "reopen" && (signedVersion < 1 || found->requesterId != actorId || note.trimmed().isEmpty()))
        return reject(error,QStringLiteral("签收后返修需要原发单会话指定已签收的交付版本，并说明观察到的缺陷。"));
    if (isolatedOperations_.contains({actorId,operationId}))
        return reject(error,QStringLiteral("此操作涉及已隔离的工单，请先恢复工单记录。"));
    const auto prior = operations_.value(actorId).value(operationId);
    if (prior) {
        if (prior == number && expectedRevision >= 1 && expectedRevision < found->revision) {
            const auto& old = found->history.at(expectedRevision);
            if (old.actorId == actorId && old.operationId == operationId && old.action == action &&
                old.note == note.trimmed() && old.paths == paths && (action != "reopen" || signedVersion == old.deliveryVersion)) {
                result = *found;
                return true;
            }
        }
        return reject(error,QStringLiteral("此操作标识已用于不同的协作操作。"));
    }
    if (expectedRevision != found->revision)
        return reject(error,QStringLiteral("请求 #%1 已更新至修订 %2，请刷新后重试。").arg(number).arg(found->revision));
    if (action == "reopen" && signedVersion != found->deliveryVersion)
        return reject(error,QStringLiteral("返修所指的版本与工单 #%1 当前的交付 R%2 不一致。").arg(number).arg(found->deliveryVersion));
    if (action != "withdraw" && withdrawn_.contains(number))
        return reject(error,QStringLiteral("该工单所属分支已撤回，不能继续执行或签收。"));
    if (action == "sign") {
        const auto root = records_.constFind(roots_.value(number));
        if (root == records_.cend() || HasUnreadableTickets(projectId,root->requesterId,root->origin.threadId,
                                                           root->origin.turnId,root->number))
            return reject(error,QStringLiteral("相关工单来源或依赖不完整，无法签收。请检查工单隔离记录后重启。"));
    }
    const auto status = nextStatus(*found,action,actorId);
    if (status.isEmpty()) return reject(error,QStringLiteral("当前会话或请求状态不允许这项操作。"));
    if (actorId == found->responderId && actor->parentSessionId.isEmpty())
        return reject(error,QStringLiteral("项目主会话不能接单或交付执行结果。"));
    // Scoped deliveries check the root together with the actor's directories
    // in PrepareWorkspace. Manual reports and post-archive commits skip it.
    const bool output = DeliveryContract::hasOutput(paths);
    const bool scoped = fromWorkOrder || output || found->workflow.value("mode") != "standard" || found->workflow.contains("deliveryContract");
    if (action == "accept" || action == "sign" || (action == "deliver" && (!scoped || !captured.isEmpty()))) {
        AgentProject project;
        if (!projects_->CheckProjectRoot(projectId, project, error)) return false;
    }
    if (action == "sign" && found->workflow.value("mode") != "standard" && note.trimmed().isEmpty())
        return reject(error,QStringLiteral("请说明核对了哪些验收条件和证据，再签收本次交付。"));
    QJsonObject deliveryHashes;
    if (action == "sign" && (found->workflow.contains("deliveryContract") ||
                             DeliveryContract::hasOutput(found->history.constLast().paths))) {
        const auto& delivery = found->history.constLast();
        if (delivery.action != "deliver" || delivery.actorId != found->responderId ||
            delivery.revision != expectedRevision || delivery.deliveryVersion != found->deliveryVersion ||
            delivery.snapshotId.isEmpty())
            return reject(error,QStringLiteral("找不到当前交付版本的附件快照，不能签收。"));
        error = WorkflowRules::canDeliver(found->workflow,delivery.paths);
        if (!error.isEmpty()) return false;
        // Resolve the snapshot on the host, including at commit after an async source scan.
        const auto files = changes_->Files(found->projectId,delivery.snapshotId,error);
        if (!error.isEmpty()) return false;
        error = DeliveryContract::checkSnapshot(found->workflow,delivery.paths,files);
        if (!error.isEmpty()) return false;
        if (!checked && WorkflowRules::requiresBuild(found->workflow))
            for (const auto& file : files)
                if (!ProjectOutputPath::isReserved(file.path)) deliveryHashes.insert(file.path,file.sha256);
    }
    if ((action == "sign" || (action == "deliver" && found->workflow.value("verificationOnly").toBool()))
        && !VerificationReady(*found,error)) return false;
    if (action == "deliver") {
        // Both the initial request and the post-archive commit pass here.
        // A repeated operation was already answered from its immutable receipt.
        AgentProject source;
        TicketDeliveryScope::Target target;
        if (!SessionDirectories::boundProject(*projects_,projectId,source,error) ||
            !TicketDeliveryScope::check(records_,*found,source,actor->relativeDirectories,error,roster_,&paths,&target)) return false;
        if (output) {
            if (source.outputDirectory.isEmpty() || ProjectFileAccess::within(source.path,source.outputDirectory) ||
                !ProjectOutputPath::isReserved(target.prefix))
                return reject(error,QStringLiteral("未获准使用项目外部输出目录。"));
            for (const auto& path : paths)
                if (ProjectOutputPath::isReserved(path) && !target.matches(path))
                    return reject(error,QStringLiteral("附件超出本工单获准的输出范围。"));
        }
        if (WorkflowRules::verificationOnly(found->workflow) && !paths.isEmpty())
            return reject(error,QStringLiteral("验证工单仅可交付测试结果，不能发布文件。"));
        const auto missing = WorkflowRules::canDeliver(found->workflow,paths);
        if (!missing.isEmpty()) return reject(error,missing);
        for (const auto& child : std::as_const(records_)) {
            if (child.parentNumber == number && child.parentRevision == expectedRevision &&
                child.status != "signed" && child.status != "withdrawn")
                return reject(error,QStringLiteral("请等待依赖工单 #%1 完成验收，再交付本单。").arg(child.number));
        }
    }
    if (!validDetail(action,note,paths))
        return reject(error,QStringLiteral("交付时请填写交付说明，退回时请填写理由。仅交付可附带文件。"));
    QJsonObject proof;
    if (checked) proof = *checked;
    else if (action == "sign" || (action == "deliver" && WorkflowRules::verificationOnly(found->workflow))) {
        Verification verify;
        if (!PrepareIntegration(*found,deliveryHashes,verify,error)) return false;
        if (verify && pending) { *pending=std::move(verify); return true; }
        if (verify && !verify(proof,error)) return false;
    }
    auto request = *found;
    if (action == "sign" && !proof.isEmpty()) request.workflow["integrationProof"] = proof;
    if (action == "return" || action == "reopen") {
        const auto priorProof = request.workflow.take("integrationProof").toObject();
        if (!priorProof.isEmpty()) {
            auto history = request.workflow.value("integrationHistory").toArray();
            history.append(QJsonObject{{"revision",request.revision},{"deliveryVersion",request.deliveryVersion},
                                       {"proof",priorProof}});
            request.workflow["integrationHistory"] = history;
        }
        if (request.workflow.value("verificationOnly").toBool()) {
            auto history = request.workflow.value("verificationHistory").toArray();
            history.append(QJsonObject{{"revision",request.revision},{"deliveryVersion",request.deliveryVersion},
                {"status",request.status},{"checks",request.workflow.value("integrationChecks").toArray()},
                {"revalidation",request.workflow.value("revalidation").toObject()}});
            request.workflow["verificationHistory"] = history;
            // Keep the test targets but retire the proof of the earlier execution.
            IntegrationAcceptance::observe(request.workflow,request.revision,{},false,{});
            if (!revalidation.isEmpty()) request.workflow["revalidation"] = revalidation;
            else request.workflow.remove("revalidation");
        }
        WorkflowRules::returned(request.workflow);
        request.workflow.remove("synced");
        request.workflow.remove("archived");
        request.workflow.remove("observedCalls");
        request.workflow.remove("verificationReceipts");
    }
    CollaborationEvent event;
    if (action == "deliver") {
        event.snapshotId=captured;
        if (captured.isEmpty()) {
            Capture capture;
            if (!CaptureDelivery(request,paths,scoped,capture,error)) return false;
            if (capture && prepare) { *prepare=std::move(capture); return true; }
            if (capture) {
                auto archive=capture();
                if (archive.id.isEmpty()) return reject(error,archive.error);
                if (!CurrentOutput(projectId,number,archive,error)) return false;
                event.snapshotId=archive.id;
            }
        }
    }
    event.revision = request.revision + 1;
    event.deliveryVersion = request.deliveryVersion + (action == "deliver");
    event.action = action;
    event.actorId = actorId;
    event.note = note.trimmed();
    event.paths = paths;
    event.operationId = operationId;
    event.createdMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject repairTurn;
    if (!feedback.turnId.isEmpty() && !request.origin.turnId.isEmpty()) {
        event.sourceThread = feedback.threadId;
        event.sourceTurn = feedback.turnId;
        // Freeze the owner bindings at the successful reopen. A peer may finish
        // while the model is emitting its next call or while the app is restarting.
        QJsonObject owners{{request.responderId,request.number}};
        for (const auto& peer : std::as_const(records_)) {
            if (peer.projectId == projectId && peer.requesterId == actorId && !peer.parentNumber &&
                peer.origin == request.origin && peer.status != "signed" && peer.status != "withdrawn")
                owners[peer.responderId] = peer.number;
        }
        repairTurn = {{"revision",event.revision},{"thread",feedback.threadId},{"turn",feedback.turnId},
                      {"userRequest",feedback.userRequest},{"owners",owners}};
    }
    // Acting on a specific revision proves receipt of the other party's earlier events.
    for (auto& earlier : request.history)
        if (earlier.actorId != actorId) earlier.received = true;
    appendEvent(request,std::move(event),status);
    if ((action == "sign" || action == "deliver") && request.workflow.contains("revalidation")) {
        auto retry = request.workflow.value("revalidation").toObject();
        retry["state"] = action == "sign" ? "passed" : "delivered";
        request.workflow["revalidation"] = retry;
    }
    if (action == "deliver" && IntegrationAcceptance::developer(request)) PrepareCandidate(request);
    if (!Save(request,error,repairTurn)) return false;
    result = request;
    if (action == "deliver" && IntegrationAcceptance::developer(request)) ScheduleRevalidation(request);
    Notify(projectId,number);
    return true;
}

bool CollaborationModule::Acknowledge(const QString& projectId, const QString& recipientId, qint64 number,
                                     int revision, QString& error) {
    error.clear();
    const auto found = records_.constFind(number);
    if (found == records_.cend() || found->projectId != projectId || !InProject(projectId,recipientId) ||
        revision < 1 || revision > found->revision || (found->requesterId != recipientId && found->responderId != recipientId) ||
        found->history.at(revision - 1).actorId == recipientId)
        return reject(error,QStringLiteral("此通知不属于当前会话，或修订号无效。"));
    if (found->history.at(revision - 1).received) return true;
    auto request = *found;
    request.history[revision - 1].received = true;
    if (!Save(request,error)) return false;
    Notify(projectId,number);
    return true;
}

quint64 CollaborationModule::Subscribe(std::function<void(const QString&,qint64)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_,std::move(listener));
    return nextToken_;
}

void CollaborationModule::Notify(const QString& projectId, qint64 number) {
    for (const auto token : listeners_.keys()) {
        const auto callback = listeners_.value(token);
        if (callback) callback(projectId,number);
    }
}

void CollaborationModule::Release(AgentApp::AgentModuleApi*) {
    archives_.Close();
    roster_ = nullptr;
    preparingWork_.clear();
    sessionWork_.clear();
    restoredFailureProjects_.clear();
    workByProject_.clear();
    directByTurn_.clear();
    currentWork_.clear();
    byProject_.clear();
    inboxes_.clear();
    originRoots_.clear();
    roots_.clear();
    groups_.clear();
    repairTurns_.clear();
    listeners_.clear();
    records_.clear();
    operations_.clear();
    isolatedOperations_.clear();
    isolatedAssignments_.clear();
    quarantined_.clear();
    recoveryWarnings_.clear();
    lastNumber_ = 0;
    damagedTickets_.clear();
    damagedOrigins_.clear();
    withdrawn_.clear();
}

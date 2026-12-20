#include "CollaborationTools.h"
#include "IDispatchWorkspace.h"
#include "IIsolatedCommand.h"
#include "CodexAdapterModule.h"
#include "CodexApprovalPolicy.h"
#include "NativeTurnOutcome.h"
#include "../Shared/DeliveryContract.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketPaths.h"
#include "../Shared/TaskIntent.h"
#include "../Shared/WorkflowRules.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QSysInfo>
#include <algorithm>

namespace {
constexpr int pageSize = 8;

// Grouping metadata only. The relay still intersects with the current menu,
// and each actual call must pass the normal host authorization checks.
QJsonObject ticketCallPolicy(const QJsonArray& registered) {
    const auto declared = IIsolatedCommand::TicketCapabilities();
    QJsonObject policy;
    for (const auto& tool : registered) {
        const auto name = tool.toObject().value("name").toString();
        if (!declared.contains(name) && !CollaborationTools::IsTool(name)) continue;
        policy.insert(name, declared.value(name).toString(QStringLiteral("exclusive")));
    }
    return policy;
}

QJsonObject schema(const QString& name, const QString& description, const QJsonObject& fields, QJsonArray required = {}) {
    return {{"name",name},{"description",description},
            {"inputSchema",QJsonObject{{"type","object"},{"properties",fields},
                                       {"required",required},{"additionalProperties",false}}}};
}

QString json(const QJsonObject& object) {
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

bool allowed(const QJsonObject& args, const QStringList& names) {
    for (auto it = args.cbegin(); it != args.cend(); ++it) if (!names.contains(it.key())) return false;
    return true;
}

QStringList requestFields(const QString& action) {
    QStringList names{"action","number","revision"};
    if (action == "create") names = {"action","peer","title","acceptance","task_id","delivery_contract"};
    else if (action == "deliver") names.append({"note","paths","path_base","root"});
    else if (action == "reopen") names.append({"delivery_version","note"});
    else if (action == "return" || action == "sign" || action == "withdraw" || action == "resume") names.append("note");
    else if (action != "ack" && action != "sync" && action != "archive") return {};
    return names;
}

QString requestFieldsError(const QJsonObject& args, const QString& action, const QStringList& names) {
    if (names.isEmpty())
        return QStringLiteral("可调用的操作为 create、deliver、return、sign、reopen、withdraw、ack、resume、sync、archive。接单由项目调度器自动完成。");
    QStringList extra;
    for (auto it = args.cbegin(); it != args.cend(); ++it)
        if (!names.contains(it.key())) extra.append(it.key());
    if (extra.isEmpty()) return {};
    return QStringLiteral("%1 不接受字段 %2。请移除这些字段再重试。%1 可用字段为 %3。")
        .arg(action, extra.join(", "), names.join(", "));
}

bool attachmentPaths(const QJsonObject& args, const QStringList& directories, QStringList& paths, QString& error) {
    const auto base = args.value("path_base");
    const bool useSession = base.isUndefined() || base == "session";
    if (!useSession && base != "project") {
        error = QStringLiteral("path_base 可选 session（默认，当前会话工作目录）或 project（项目根目录）。");
        return false;
    }
    QString directory = directories.value(0);
    if (args.contains("root")) {
        directory = args.value("root").toString();
        if (!useSession || !directories.contains(directory)) {
            error = QStringLiteral("root 仅用于 path_base=session，且必须是本会话已绑定的完整目录名。可选目录：%1")
                .arg(directories.join(", "));
            return false;
        }
    }
    if (args.contains("paths") && !args["paths"].isArray()) {
        error = QStringLiteral("paths 需要相对文件路径组成的数组。");
        return false;
    }
    for (const auto& value : args["paths"].toArray()) {
        QString path = value.toString();
        if (!ProjectFileAccess::validRelative(path)) {
            error = QStringLiteral("附件必须是有效的相对文件路径，不能含上级目录或绝对路径：%1").arg(path);
            return false;
        }
        // Validate before normalizing. Do not collapse parent hops or choose a base by probing files.
        const auto normalized = QDir::cleanPath(QString(path).replace('\\','/'));
        if (ProjectOutputPath::isReserved(normalized)) {
            if (args.contains("root") || DeliveryContract::outputFile(path).isEmpty()) {
                error = QStringLiteral("输出附件须使用回执中的完整 @output/ 相对路径，不能另选 root。");
                return false;
            }
        } else {
            path = normalized;
            if (useSession && directory != ".") path.prepend(directory + '/');
            if (ProjectOutputPath::isReserved(path)) {
                error = QStringLiteral("不能将职责目录用作输出路径前缀。");
                return false;
            }
        }
        paths.append(path);
    }
    return true;
}

QJsonObject sessionAssignment(const AgentSession& session) {
    return {{"id", session.id}, {"name", session.name},
            {"role", session.parentSessionId.isEmpty() ? "project_main" : "component"},
            {"parent_session_id", session.parentSessionId}, {"responsibility", session.responsibility},
            {"relative_directory", session.relativeDirectory},
            {"relative_directories", QJsonArray::fromStringList(session.relativeDirectories)}};
}

QJsonObject summary(const CollaborationRequest& r) {
    QJsonObject row{{"number",r.number},{"revision",r.revision},{"delivery_version",r.deliveryVersion},
            {"workflow",r.workflow.value("mode")},{"stage",r.workflow.value("stage")},
            {"status",r.status},{"title",r.title},{"requester",r.requesterId},{"responder",r.responderId}};
    row.insert("delivery_contract",r.workflow.value("deliveryContract"));
    return row;
}

QJsonObject inboxSummary(const CollaborationRequest& r, const ISessionModule& sessions) {
    auto row = summary(r);
    const bool review = r.status == "delivered";
    if (!review && r.status != "accepted" && r.status != "returned") return row;
    // Acceptance is durable. Runtime progress belongs to the matching scheduler
    // revision only. Do not disclose the worker's raw error, paths or turn IDs.
    for (const auto& work : sessions.CollaborationWork(review ? r.requesterId : r.responderId)) {
        if (work.number != r.number || work.revision != r.revision || work.kind != (review ? "review" : "execute")) continue;
        row["execution_kind"] = work.kind;
        row["execution_phase"] = work.userStopped ? QStringLiteral("stopped") : work.phase;
        if (!review && !work.userStopped && work.phase == "blocked" && !work.blockerCode.isEmpty()) {
            row["execution_blocker"] = QJsonObject{{"code",work.blockerCode},
                {"message",QStringLiteral("执行受阻。请核对执行方可用工具、写入范围与交付要求，在原工单协调，避免重复派单。")}};
        }
        break;
    }
    return row;
}

QJsonObject details(const CollaborationRequest& r, int offset, const ISessionModule& sessions) {
    auto row = inboxSummary(r, sessions);
    row["acceptance"] = r.acceptance;
    row["workflow_state"] = WorkflowRules::ticketSummary(r.workflow,r.revision,r.status);
    if (r.workflow.value("mode") == "spec") {
        row["spec_synced"] = r.workflow.value("synced").toBool();
        row["archived"] = r.workflow.value("archived").toBool();
        for (auto field : {"proposal","design","items"}) row[field] = r.workflow.value(field);
        if (!r.publishedSpecs.isEmpty()) row["published_spec"] = r.publishedSpecs.last();
    }
    if (!r.origin.userRequest.isEmpty()) row["original_user_request"] = r.origin.userRequest;
    if (r.parentNumber) {
        row["parent_number"] = r.parentNumber;
        row["parent_revision"] = r.parentRevision;
    }
    if (!r.taskId.isEmpty()) row["task_id"] = r.taskId;
    QJsonArray history;
    for (qsizetype i=r.history.size()-1-offset; i>=0 && history.size()<pageSize; --i) {
        const auto& e = r.history[i];
        QJsonObject event{{"revision",e.revision},{"delivery_version",e.deliveryVersion},{"action",e.action},
                          {"actor",e.actorId},{"note",e.note},{"received",e.received}};
        if (!e.snapshotId.isEmpty()) event["snapshot"] = e.snapshotId;
        if (!e.paths.isEmpty()) event["paths"] = QJsonArray::fromStringList(e.paths);
        history.append(event);
    }
    row["events_newest_first"] = history;
    row["more_events"] = offset + history.size() < r.history.size();
    return row;
}

void formatDelivery(qint64 number, const QJsonValue& contract, const CollaborationEvent& event, const QList<ChangeSetFile>& files,
                    const QString& path, int offset, const IToolRunModule::Completion& done) {
    const int version = event.deliveryVersion;
    QJsonObject result{{"number",number},{"delivery_version",version},{"snapshot",event.snapshotId},
                       {"note",event.note}};
    result.insert("delivery_contract",contract);
    QJsonArray manifest;
    for (const auto& file : files) {
        QJsonObject entry{{"path",file.path},{"bytes",file.content.size()},{"sha256",file.sha256}};
        if (path.isEmpty()) { manifest.append(entry); continue; }
        if (file.path != path) continue;
        const auto& bytes = file.content;
        const bool text = file.utf8Text;
        entry["format"] = text ? "utf8" : "binary";
        if (text) {
            auto continuation = [&](qsizetype pos) { return pos < bytes.size() && (bytes.at(pos) & 0xc0) == 0x80; };
            if (offset > bytes.size() || continuation(offset)) {
                done(false,QStringLiteral("文本偏移无效，请使用上一页的 next_offset。")); return;
            }
            qsizetype end = std::min<qsizetype>(bytes.size(),qsizetype(offset)+2048);
            while (continuation(end)) --end;
            entry["text"] = QString::fromUtf8(bytes.constData()+offset,end-offset);
            if (end < bytes.size()) entry["next_offset"] = end;
        }
        result["file"] = entry;
        done(true,json(result)); return;
    }
    if (!path.isEmpty()) {
        QStringList available;
        for (const auto& file : files) available.append(file.path);
        done(false,QStringLiteral("交付 R%1 不含 %2。请使用该版本清单里的完整项目相对路径。可选文件：%3")
            .arg(version).arg(path, available.join(", ")));
        return;
    }
    result["files"] = manifest;
    if (!manifest.isEmpty()) {
        const auto firstPath = manifest.first().toObject().value("path");
        result["read_file_with"] = QJsonObject{{"tool","collaboration_inbox"},
            {"arguments",QJsonObject{{"number",number},{"delivery_version",version},{"path",firstPath}}}};
    }
    done(true,json(result));
}

void readDelivery(IChangeSetModule* changes, const CollaborationRequest& request, int version,
                  const QString& path, int offset, IToolRunModule::Completion done) {
    const auto event = std::find_if(request.history.cbegin(),request.history.cend(),[&](const CollaborationEvent& e) {
        return e.action == "deliver" && e.deliveryVersion == version;
    });
    if (event == request.history.cend()) { done(false,QStringLiteral("找不到该版本的交付。")); return; }
    const auto contract = request.workflow.value("deliveryContract");
    if (event->snapshotId.isEmpty()) { formatDelivery(request.number,contract,*event,{},path,offset,done); return; }
    changes->ReadAsync(request.projectId,event->snapshotId,
        [number=request.number,contract,event=*event,path,offset,done=std::move(done)](const auto& files, const QString& error) {
            if (!error.isEmpty()) { done(false,error); return; }
            formatDelivery(number,contract,event,files,path,offset,done);
        });
}
}

QJsonArray CollaborationTools::Definitions() {
    const QJsonObject str{{"type","string"}}, positive{{"type","integer"},{"minimum",1}};
    return {
        schema("ticket_workflow",
               "Advance the host-bound execution step from work_state.workflow.workflow_actions. "
               "debug: compare(reference,difference), hypothesize(cause,experiment). "
               "spec: propose(proposal,design,items), update(reason,proposal,design,items) with the full plan, "
               "apply(), task(id,result), verify(id,callId,evidence) using the current host build or test callId. "
               "No self-certified result, ticket selector or permission change is accepted.",
               {{"action",QJsonObject{{"type","string"},{"enum",QJsonArray{"compare","hypothesize","propose","update","apply","task","verify"}}}},
                {"reference",str},{"difference",str},{"cause",str},{"experiment",str},{"proposal",str},{"design",str},
                {"reason",str},{"id",str},{"result",str},{"callId",str},{"evidence",str},
                {"items",QJsonObject{{"type","array"},{"items",QJsonObject{{"type","object"},{"additionalProperties",false},
                    {"required",QJsonArray{"id","requirement","task"}},
                    {"properties",QJsonObject{{"id",str},{"requirement",str},{"task",str},
                        {"check",QJsonObject{{"type","string"},{"enum",QJsonArray{"build","test"}}}}}}}}}}},
               {"action"}),
        schema("collaboration_inbox",
               "List project sessions with their role, responsibility and ordered project-relative working directories. "
               "The session and peers entries are the source of truth for configured responsibility and relative_directories. "
               "Use them to answer questions about project assignments. Also lists your incoming and outgoing requests. "
               "status=accepted acknowledges receipt only. Check execution_phase for progress and execution_blocker "
               "for constraints. Resolve them on the original ticket. Do not dispatch a duplicate. "
               "A host gamesprout_collaboration_event arrives as tool output JSON with kind, number, revision, requester, "
               "responder and delivery_version. On kind=execute read inbox(number) for your assignment and acceptance criteria. "
               "original_user_request is the user's original goal for context; implement your assigned part. "
               "On kind=review read inbox(number, delivery_version) to inspect the exact delivery. If reconcile or dependencies "
               "is present, check the recorded deliveries and prior work before continuing. "
               "Recheck the frozen delivery_contract and every goal criterion on resumption and review. "
               "A successful step alone does not establish delivery. "
               "offset paginates summaries or events in groups of 8. With number and delivery_version list the immutable "
               "delivered files. Copy the exact listed path, including @output/ where present, to read archived UTF-8 text "
               "(next_offset in bytes) or binary metadata. "
               "Reading does not sign or accept work.",
               {{"number",positive},{"offset",QJsonObject{{"type","integer"},{"minimum",0}}},
                {"delivery_version",positive},{"path",str}}),
        schema("collaboration_request",
               "Dispatch work to a configured peer whose responsibility covers the goal. Select peer from "
               "agent_runtime_context.callable_sessions. Route the peer-owned part before inspecting implementation details: "
               "that peer's team uses its own project tools. Check the inbox for an existing request for this goal. "
               "To create, send action=create, peer, title and verifiable acceptance criteria. The host determines the caller "
               "and selects the workflow from the requested work and acceptance criteria. "
               "For required file deliverables set delivery_contract at creation only. Attach every required file. "
               "A note or report cannot substitute for a required file or verification. "
               "Use sign with a note after reading the delivered attachments. Only the requester can resume an escalated "
               "debug ticket with a decision in note, or sync then archive a signed specification. "
               "The host returns the ticket number and queues the recipient. When the remaining work depends "
               "on a delivery, finish the current turn so the recipient can run. The host schedules review in the requesting session. "
               "On a gamesprout_collaboration_event the host has accepted the work. For kind=execute, implement and verify "
               "the ticket read from collaboration_inbox, then call action=deliver with evidence. For kind=review inspect the "
               "delivered version with collaboration_inbox and call action=sign or action=return. "
               "For deliver, sign or return in the assigned event, omitted number and revision come from the host. "
               "Explicit values must match that event. Outside an assigned event use the latest number and revision from the inbox. "
               "Responder delivers with a note; paths default to the first session directory. For another assigned directory, "
               "supply its exact relative_directories label in root and paths relative to that directory. "
               "Set path_base=project for project-relative paths such as Runtime/api.h and for @output/ attachments. "
               "Keep @output/ attachment paths exactly as issued by the ticket tool, without root or a session prefix. "
               "Requester verifies the exact delivered version, then signs or returns with a specific reason. "
               "In an ordinary requester turn, if evidence identifies a defect in a signed delivery, call reopen "
               "on the original ticket with number, latest signed revision, delivery_version and note describing "
               "the observed failure. This schedules the original responder for repair. "
               "ack is for an incoming event only; do not ack your own operation.",
               {{"action",QJsonObject{{"type","string"},{"enum",QJsonArray{"create","deliver","return","sign","reopen","withdraw","ack","resume","sync","archive"}}}},
                {"number",positive},{"revision",positive},{"delivery_version",positive},
                {"peer",QJsonObject{{"type","string"},{"description","Use the ID of the selected entry in agent_runtime_context.callable_sessions."}}},
                {"title",str},{"acceptance",str},
                {"delivery_contract",QJsonObject{{"type","object"},{"additionalProperties",false},
                    {"required",QJsonArray{"files","verification"}},
                    {"properties",QJsonObject{
                        {"files",QJsonObject{{"type","array"},{"minItems",1},{"maxItems",DeliveryContract::MaxFiles},{"items",str},
                            {"description","Exact required project-relative paths or authorized @output/ files. External files require verification=none."}}},
                        {"verification",QJsonObject{{"type","string"},{"enum",QJsonArray{"none","build","test"}},
                            {"description","Require fresh successful verification on the delivered candidate. Test also satisfies build. Cached results do not count."}}}
                    }}}},
                {"task_id",QJsonObject{{"type","string"},{"description","Optional existing local task ID owned by the caller. Omit for ordinary session dispatch."}}},
                {"note",str},{"root",str},{"paths",QJsonObject{{"type","array"},{"items",str}}},
                {"path_base",QJsonObject{{"type","string"},{"enum",QJsonArray{"session","project"}}}}}, {"action"})
    };
}

AgentSession CodexAdapterModule::ProductSession(const QString& sessionId) const {
    for (const auto& project : projects_->Projects()) {
        for (const auto& session : productSessions_->Sessions(project.id)) {
            if (session.id == sessionId) return session;
        }
    }
    return {};
}

qint64 DispatchToolScope::TraceNumber(const QString& turn, const QString& action, Target target, bool isolated) const {
    if (target.number <= 0 || target.revision <= 0 || !requestFields(action).contains("number")) return 0;
    if (!number) return isolated ? 0 : target.number;
    return turnId == turn && OwnsAction(action) && target.number == number && target.revision == revision
        ? number : 0;
}

bool CodexAdapterModule::CoordinatesProject(const QString& actor) const {
    const auto owner = ProductSession(ExecutionOwner(actor));
    if (owner.id.isEmpty() || !owner.parentSessionId.isEmpty()) return false;
    const auto members = productSessions_->Sessions(owner.projectId);
    return std::any_of(members.cbegin(), members.cend(), [&](const AgentSession& s) {
        return s.parentSessionId == owner.id;
    });
}

bool CodexAdapterModule::RefreshSessionDirectory(QString& error) {
    QJsonObject registry;
    for (const auto& project : projects_->Projects()) {
        QJsonArray members;
        for (const auto& session : productSessions_->Sessions(project.id))
            members.append(sessionAssignment(session));
        registry.insert(project.id, members);
    }
    return budgets_->SetProjectSessions(registry, error);
}

std::optional<DocumentOutput::Policy> CodexAdapterModule::ResolveOutput(
        const QString& actor, const Session& session, const QString& text, CodexInputKind kind,
        int ticketRevision, QString& error) const {
    const auto owner = ProductSession(ExecutionOwner(actor));
    const auto child = children_.constFind(actor);
    if (child != children_.cend()) {
        const auto parent = sessions_.constFind(owner.id);
        if (parent == sessions_.cend() || parent->threadId != child->task.parentThreadId ||
            parent->turnId != child->task.parentTurnId || parent->output.turnId != parent->turnId ||
            parent->output.projectId != owner.projectId || parent->output.guarded) {
            error = QStringLiteral("父回合未授权临时子任务。");
            return std::nullopt;
        }
        auto output = parent->output;
        output.turnId.clear();
        output.userRequest.clear();
        if (child->task.spec.verificationOnly || TaskIntent::verificationOnly(child->task.spec.goal,child->task.spec.acceptance))
            output.restrictToVerification();
        return output;
    }
    bool verification = false;
    QString request = kind == CodexInputKind::User ? text : QString{};
    if (kind != CodexInputKind::User) {
        // Follow authenticated dependencies to the coordinator. Never treat a ticket title,
        // acceptance criterion, model reply or host event body as a user-selected destination.
        auto number = session.activeTicket;
        auto participant = actor;
        QSet<qint64> visited;
        while (number > 0 && !visited.contains(number)) {
            const auto tickets = collaboration_->Requests(owner.projectId, participant);
            const auto found = std::find_if(tickets.cbegin(), tickets.cend(), [&](const auto& ticket) {
                return ticket.number == number && ticket.projectId == owner.projectId;
            });
            if (found == tickets.cend() || (visited.isEmpty() &&
                (ticketRevision <= 0 || found->revision != ticketRevision ||
                 (session.isolatedExecutor ? found->responderId : found->requesterId) != actor)) ||
                (!visited.isEmpty() && found->responderId != participant)) break;
            visited.insert(number);
            verification |= WorkflowRules::verificationOnly(found->workflow);
            if (!found->parentNumber) {
                const auto& origin = found->origin;
                if (origin != CollaborationOrigin{}) {
                    const auto source = ProductSession(found->requesterId);
                    if (source.projectId != owner.projectId || source.threadId != origin.threadId ||
                        origin.threadId.isEmpty() || origin.turnId.isEmpty() || origin.userRequest.isEmpty()) break;
                    request = origin.userRequest;
                }
                number = 0;
                break;
            }
            participant = found->requesterId;
            number = found->parentNumber;
        }
        if (number || visited.isEmpty()) {
            error = QStringLiteral("无法核对本轮工单的原始用户请求。");
            return std::nullopt;
        }
    }
    for (const auto& project : projects_->Projects()) {
        if (project.id != owner.projectId) continue;
        if (session.resume) {
            // A different user message may have followed the interrupted work.
            // Never let that message supply a destination or a workflow on resume.
            const auto& selected = *session.resume;
            auto output = DocumentOutput::History{}.plan(project,selected.request,true,error);
            if (!output) return std::nullopt;
            if (selected.project != project.id || output->guarded) {
                error = QStringLiteral("原任务不属于当前项目的直接开发流程，未执行。");
                return std::nullopt;
            }
            output->sourceTurn = selected.firstTurn;
            output->continuation = true;
            return output;
        }
        auto topic = session.documents;
        if (kind == CodexInputKind::User && TaskIntent::continuation(request) && !topic.lastAttemptTurn.isEmpty()) {
            // A redirected attempt has its own native input. Only the direct
            // work ledger can associate that input with an earlier objective.
            const auto* ledger = dynamic_cast<const ICollaborationFacts*>(collaboration_);
            QList<CollaborationRequest> tickets;
            QList<QJsonObject> work;
            if (!ledger || !ledger->RequirementFacts(project.id,tickets,work,error)) {
                if (error.isEmpty()) error = QStringLiteral("无法核对续作回合的任务归属。");
                return std::nullopt;
            }
            bool matched = false;
            for (const auto& row : work) {
                if (row["project"] != project.id || row["actor"] != actor || row["thread"] != session.threadId ||
                    !row["continuationTurns"].toArray().contains(topic.lastAttemptTurn)) continue;
                const auto source = row["turnId"].toString(), original = row["userRequest"].toString();
                if (matched || row["current"] != true || row["completed"] != false ||
                    source.isEmpty() || original.isEmpty() || row["handedOff"] == true) {
                    error = QStringLiteral("续作回合所属的任务已变化或结束，未启动新任务。");
                    return std::nullopt;
                }
                matched = true;
                // A newly appointed coordinator retains the original objective
                // and task ID. Only the coordinator's dispatch tools are granted.
                topic.lastUserTurn = source;
                topic.lastUserRequest = original;
            }
        }
        auto output = topic.plan(project,request,kind == CodexInputKind::User,error);
        if (output && (verification || output->verificationOnly)) output->restrictToVerification();
        return output;
    }
    error = QStringLiteral("无法确认本轮请求的项目。");
    return std::nullopt;
}

bool CodexAdapterModule::BindContext(const QString& actor, const QString& thread, const QStringList& roots,
                                    const CodexApprovalPolicy& policy, const QString& reviewerModel, QString& error,
                                    const QString& resumedTurn) {
    ModelSelection model;
    if (!ResolveModel(actor, model, error)) return false;
    const auto live = sessions_.constFind(actor);
    if (live == sessions_.cend() || live->threadId != thread || live->model != model) {
        error = QStringLiteral("会话模型配置在绑定期间已更改，请重新发送。");
        return false;
    }
    if (!RefreshSessionDirectory(error)) return false;
    const auto owner = ProductSession(ExecutionOwner(actor));
    if (!live->workspace.current(*projects_,owner) || live->workspace.roots != roots) {
        error = QStringLiteral("项目工作目录已更改，请重新发送。");
        return false;
    }
    for (const auto& project : projects_->Projects()) {
        if (project.id != owner.projectId) continue;
        const auto child = children_.constFind(actor);
        const bool boundTurn = live->startingTurn || !resumedTurn.isEmpty();
        if (boundTurn && (live->spec.actor != actor || (child == children_.cend() && owner.threadId != thread))) {
            error = QStringLiteral("原生回合与当前会话所属线程不一致，未绑定项目规格。");
            return false;
        }
        DocumentOutput::Policy output{project.id, project.outputDirectory, {}};
        if (live->startingTurn) {
            // Policy confirmation and document preparation can outlive the
            // project settings that were checked before the native request.
            if (!live->isolatedWorkOrder && owner.parentSessionId.isEmpty() &&
                roots.mid(1) != project.additionalDirectories) {
                error = QStringLiteral("项目工作目录已更改，请重新发送。");
                return false;
            }
            output = live->output;
            if (output.projectId != project.id) {
                error = QStringLiteral("本轮输出目录所属项目已变化，请重新发送。");
                return false;
            }
        } else if (!resumedTurn.isEmpty()) {
            // An already-running turn must not acquire a newly selected destination.
            output = live->output;
            if (output.projectId != project.id || output.turnId != resumedTurn) {
                error = QStringLiteral("恢复回合缺少对应的输出授权。");
                return false;
            }
        } else if (child != children_.cend()) {
            const auto parent = sessions_.constFind(owner.id);
            if (parent == sessions_.cend() || parent->threadId != child->task.parentThreadId ||
                parent->turnId != child->task.parentTurnId || parent->output.projectId != project.id ||
                parent->output.turnId != parent->turnId) {
                error = QStringLiteral("无法确认子任务所属父回合的输出目录。");
                return false;
            }
            output = parent->output;
            output.turnId.clear();
            output.userRequest.clear();
            if (live->output.verificationOnly || child->task.spec.verificationOnly)
                output.restrictToVerification();
        }
        const auto role = ContextRole(actor);
        const bool projectCommands = boundTurn && owner.id == actor && owner.threadId == thread &&
            (role == AgentContextRole::ProjectLead || role == AgentContextRole::ComponentLead) &&
            CanRunProjectCommands(actor,*live) && policy.Matches(live->effectiveSettings,"sandboxPolicy",roots);
        const bool nativeCommands = projectCommands && output.scratch.bound() && !managedShell_.isEmpty() &&
            (live->startingTurn || live->nativeCommands) &&
            owner.approvalMode == AgentApprovalMode::FullAccess && live->mode == AgentApprovalMode::FullAccess;
        const auto responsibility = child == children_.cend() ? owner.responsibility : child->task.spec.goal;
        QJsonObject facts{{"project_id",project.id},{"project_name",project.name},{"session_id",owner.id},
            {"verificationOnly",output.verificationOnly},
            {"allow_plan",boundTurn && CanUseTerminal(actor,*live)},
            {"learnableReadControls",tools_->LearnableReadControls()},
            {"output_directory",output.directory},{"output_only",output.guarded},
            {"native_commands",nativeCommands},
            {"project_commands",projectCommands},
            {"output_writable",boundTurn && CanPublishOutput(actor,*live)},
            {"session_name",owner.name},{"relative_directories",QJsonArray::fromStringList(owner.relativeDirectories)},
            {"workspace_labels",QJsonArray::fromStringList(SessionDirectories::labels(owner, roots))},
            {"host_os",QSysInfo::prettyProductName()},{"host_kernel",QSysInfo::kernelType()},
            {"shell",localShell_},{"cwd",roots.first()},
            {"workspace_roots",QJsonArray::fromStringList(roots)},{"responsibility",responsibility},
            {"sandbox",policy.sandbox},{"approval_policy",policy.approval}};
        if (boundTurn && output.explanationOnly) {
            // A question does not advance the work topic. Identical questions
            // still own distinct submissions, stable through same-turn retries.
            const auto queued = nativeQueue_.constFind(actor);
            QString submission;
            if (live->startingTurn) {
                if (queued != nativeQueue_.cend() && queued->thread == thread && !queued->request)
                    submission = queued->id;
            } else if (live->spec.turn == resumedTurn) {
                submission = live->spec.submission;
            }
            if (live->isolatedWorkOrder || owner.id != actor || !NativeTurnOutcome::validIdentity(submission)) {
                error = QStringLiteral("无法核对解释请求的原生提交身份，未绑定费用。");
                return false;
            }
            facts["explanation_only"] = true;
        }
        if (boundTurn && !live->isolatedWorkOrder && actor == owner.id && output.taskId.isEmpty()) {
            error = QStringLiteral("本次任务缺少持久化身份，未绑定费用。");
            return false;
        }
        // The original source owns the task, spec and draft. The relay looks
        // up a rejected proposal by the last attempt in that same task only.
        if (boundTurn && owner.id == actor && output.continuation && !output.sourceTurn.isEmpty() &&
            !output.previousAttemptTurn.isEmpty() &&
            (!live->sessionWork.isEmpty() || (!live->isolatedWorkOrder && !output.taskId.isEmpty())))
            facts["continued_from_turn"] = output.previousAttemptTurn;
        if (facts.value("output_writable").toBool() && !CanPublishOutput(actor,*live,true))
            facts["output_create_only"] = true;
        output.bindParts(facts,!live->sessionWork.isEmpty(),live->isolatedWorkOrder,
                         live->documents.sources,boundTurn ? live->publication.progress() : QJsonObject{});
        if (nativeCommands) {
#ifdef Q_OS_MACOS
            facts["execution_os"] = "macOS";
            facts["execution_environment"] = "exec_command runs /bin/zsh in cwd on this Mac without a login shell or TTY. "
                "Use write_stdin only for a live session from this turn. Remove temporary files before exiting. "
                "When published, run_project_command runs offline Linux /bin/sh in a disposable copy.";
#else
            facts["execution_os"] = "Windows";
            facts["execution_environment"] = "exec_command runs managed Windows PowerShell in cwd on the actual host. "
                "Put all one-off scripts, caches and temporary files in $env:AGENTAPP_SCRATCH and finish using them "
                "in that same command. The host creates and reclaims it. Never guess the output root. "
                "Use write_stdin only for a live session from this turn. When published, run_project_command is "
                "an optional offline Linux /bin/sh in a disposable copy, not the Windows host.";
#endif
        } else if (projectCommands) {
            facts["execution_os"] = "Linux";
            facts["shell"] = "/bin/sh";
            facts["execution_environment"] = "run_project_command uses a fresh private copy of one assigned root at /workspace. "
                "All command changes, child processes and /tmp are discarded on exit. Only structured file tools persist edits.";
        }
        if (child != children_.cend()) facts["session_responsibility"] = owner.responsibility;
        output.ticketPrefix.clear();
        if (live->isolatedWorkOrder) {
            if (!live->sessionWork.isEmpty())
                facts["session_work"] = QJsonObject{{"id",live->sessionWork.value("id")},
                                                   {"number",live->sessionWork.value("number")}};
            else {
                facts["isolated_work_order"] = true;
                // A queued ticket narrows the restored sandbox but cannot
                // own a charge until the turn journal confirms its identity.
                if (live->activeTicket > 0 && (live->startingTurn || (!resumedTurn.isEmpty() &&
                    productSessions_->CollaborationTurn(actor,resumedTurn).number == live->activeTicket)))
                    facts["billing_ticket"] = live->activeTicket;
                facts["isolated_executor"] = live->isolatedExecutor && !owner.parentSessionId.isEmpty();
                if (live->startingTurn && owner.id == actor && child == children_.cend() &&
                    live->activeTicket > 0 && !live->recoverySource.isEmpty()) {
                    const auto* history = dynamic_cast<const IAgentHistory*>(runs_);
                    const auto notes = history ? history->PublicProgress({actor,thread,live->recoverySource,{}},
                                                                        live->activeTicket) : QStringList{};
                    if (!notes.isEmpty()) {
                        QJsonArray bounded;
                        for (const auto& note : notes.last(std::min<qsizetype>(3,notes.size())))
                            bounded.append(note.left(600));
                        facts["recovery_progress"] = QJsonObject{{"session",actor},{"thread",thread},
                            {"turn",live->recoverySource},{"number",live->activeTicket},{"notes",bounded}};
                    }
                }
            }
            facts["desktop_shell"] = localShell_;
            const auto* workspaces=dynamic_cast<const IDispatchWorkspace*>(collaboration_);
            if (live->isolatedExecutor && workspaces && workspaces->UsesProjectDirectory(project.id,live->activeTicket)) {
                facts["execution_environment"] = "Published structured file tools use paths relative to project_root. "
                    "Authorized edits change the real project. Builds see read-only sources. Each run_isolated_command "
                    "uses a fresh Linux /bin/sh. Its writable copies and /tmp are discarded on exit. "
                    "Commands cannot persist edits or deliver files.";
                facts["project_root"] = project.path;
                facts["workspace_mode"] = "project";
                const auto& prefix = live->workspace.ticketPrefix;
                if (boundTurn && !prefix.isEmpty() && !output.verificationOnly && !output.readOnly &&
                    !output.directory.isEmpty() && output.directory == live->output.directory &&
                    owner.id == actor && owner.threadId == thread && live->activeRevision > 0) {
                    // The directory is usable only when this executor's current workflow can create a file.
                    QJsonObject permissions;
                    if (!live->sessionWork.isEmpty() && !ProjectOutputPath::isReserved(prefix) &&
                        live->sessionWork.value("number").toInteger() == live->activeTicket) {
                        if (const auto* flow = dynamic_cast<const ISessionWorkflow*>(collaboration_))
                            permissions = flow->SessionProgress(actor);
                    } else if (facts.value("isolated_executor").toBool() && facts.contains("billing_ticket") &&
                               (!ProjectOutputPath::isReserved(prefix) || live->workspace.grantsExternalOutput(output.directory))) {
                        for (const auto& ticket : collaboration_->Requests(project.id,actor)) {
                            if (ticket.projectId != project.id || ticket.responderId != actor ||
                                ticket.number != live->activeTicket || ticket.revision != live->activeRevision) continue;
                            permissions = WorkflowRules::ticketSummary(ticket.workflow,ticket.revision,ticket.status);
                            break;
                        }
                    }
                    if (permissions.value("allowed_tools").toArray().contains(QStringLiteral("ticket_create_file")))
                        output.ticketPrefix = prefix;
                }
                if (!output.ticketPrefix.isEmpty()) facts["ticket_output_directory"] = output.ticketPrefix;
            } else {
                facts["execution_os"] = "Linux";
                facts["execution_environment"] = live->isolatedExecutor
                    ? "Private ticket snapshot. Published structured file tools use paths relative to /workspace. "
                      "Each run_isolated_command uses a fresh Linux /bin/sh. Command writes are disposable. "
                      "Use authorized structured edits for lasting changes."
                    : "Review the exact immutable delivery with collaboration_inbox.";
                facts["cwd"] = QStringLiteral("/workspace/") + owner.relativeDirectories.value(0);
                QStringList guestRoots;
                for (const auto& path : owner.relativeDirectories) guestRoots.append(QDir::cleanPath("/workspace/" + path));
                facts["workspace_roots"] = QJsonArray::fromStringList(guestRoots);
                facts["shell"] = "/bin/sh";
            }
        }
        if (output.verificationOnly)
            facts["execution_environment"] = "Read only. When ticket_build is published, use mode=test for existing "
                "Go or CMake tests in the managed isolated copy. No shell, edits or publishing.";
        if (boundTurn && !BindRequirementContext(project.id,*live,facts,error)) return false;
        if (boundTurn && live->isolatedExecutor && (facts.contains("billing_ticket") || facts.contains("session_work"))) {
            auto* runner = dynamic_cast<IIsolatedCommand*>(tools_);
            if (!runner || live->activeRevision < 1 ||
                !runner->PrepareReceipts(project.id,actor,live->activeTicket,live->activeRevision,error)) {
                if (error.isEmpty()) error = QStringLiteral("无法核对本轮工作区的受管工具回执。");
                return false;
            }
            // Only the executor with a prepared receipt ledger may group workspace calls.
            if (facts.value("isolated_executor").toBool() ||
                (owner.id == actor && live->activeRevision == 1 &&
                 live->sessionWork.value("number").toInteger() == live->activeTicket && live->activeTicket > 0))
                facts["ticket_call_policy"] = ticketCallPolicy(ProjectToolDefinitions());
        }
        if (!budgets_->Bind(actor, role, thread, error, reviewerModel, project.id, facts, model.profileId)) return false;
        auto current = sessions_.find(actor);
        if (current != sessions_.end() && current->threadId == thread) {
            current->output = output;
            current->nativeCommands = nativeCommands;
            if (!boundTurn) current->publication = {};
            current->reviewerRole = reviewerModel.isEmpty() ? std::nullopt : std::optional(role);
        }
        return true;
    }
    error = QStringLiteral("无法确认该 Agent 的所属项目和会话。");
    return false;
}

QJsonObject CodexAdapterModule::SessionContext(const QString& ownerId, const QStringList& roots, bool includeInbox) const {
    const auto owner = ProductSession(ownerId);
    if (owner.id.isEmpty()) return {};
    auto assignment = sessionAssignment(owner);
    assignment["project_id"] = owner.projectId;
    // AgentApp launches the local Codex tool process on this host. The inference server may run elsewhere.
    assignment["host_os"] = QSysInfo::prettyProductName();
    assignment["host_kernel"] = QSysInfo::kernelType();
    for (const auto& project : projects_->Projects()) {
        if (project.id == owner.projectId) {
            assignment["project_name"] = project.name;
            break;
        }
    }
    assignment["workspace_roots"] = QJsonArray::fromStringList(roots);
    assignment["workspace_labels"] = QJsonArray::fromStringList(SessionDirectories::labels(owner, roots));
    const auto live = sessions_.constFind(ownerId);
    if (live != sessions_.cend() && live->output.projectId == owner.projectId)
        assignment["output_directory"] = live->output.directory;
    const auto* workspaces=dynamic_cast<const IDispatchWorkspace*>(collaboration_);
    if (live != sessions_.cend() && live->isolatedExecutor && workspaces
        && workspaces->UsesProjectDirectory(owner.projectId,live->activeTicket)) {
        assignment["workspace_mode"]="project";
        assignment["shell"]=localShell_;
    } else if (live != sessions_.cend() && live->isolatedWorkOrder) {
        QJsonArray guest;
        for (const auto& directory : owner.relativeDirectories) guest.append(QDir::cleanPath("/workspace/" + directory));
        assignment["workspace_roots"] = guest;
        assignment["execution_os"] = "Linux";
        assignment["shell"] = "/bin/sh";
    }
    // Application context is replaced on submission, but an older developer
    // message can still be visible in history. Explicitly invalidate its scope.
    QJsonObject context;
    assignment["failure_for_submission"] = QJsonValue::Null;
    const auto queued = nativeQueue_.constFind(ownerId);
    if (live != sessions_.cend() && !live->resume && queued != nativeQueue_.cend() && !queued->request &&
        queued->thread == live->threadId && live->previousTurnOutcome.value("thread_id") == live->threadId &&
        NativeTurnOutcome::validIdentity(queued->id)) {
        auto outcome = live->previousTurnOutcome;
        outcome["applies_to_client_turn_id"] = queued->id;
        assignment["failure_for_submission"] = queued->id;
        context["previous_turn_outcome"] = QJsonObject{{"kind","application"},{"value",json(outcome)}};
    }
    context["gamesprout_session"] = QJsonObject{{"kind","application"},{"value",json(assignment)}};
    if (!includeInbox) return context;
    QStringList refs;
    for (const auto& r : collaboration_->Requests(owner.projectId, owner.id)) {
        if (std::any_of(r.history.cbegin(), r.history.cend(), [&](const CollaborationEvent& e) {
                return e.actorId != owner.id && !e.received;
            })) {
            refs << QStringLiteral("#%1@%2").arg(r.number).arg(r.revision);
            if (refs.size() == pageSize) break;
        }
    }
    if (refs.isEmpty()) return context;
    // The assignment is user-configured. For peer-authored requests inject only host-issued numbers.
    const QString note = QStringLiteral("Pending cross-session events at the start of this turn: %1. "
        "Use collaboration_inbox for current details when relevant to the user's task.").arg(refs.join(", "));
    context["gamesprout_inbox"] = QJsonObject{{"kind","application"},{"value",note}};
    return context;
}

void CodexAdapterModule::BindDispatch(const QString& id, const QString& turnId) {
    auto live = sessions_.find(id);
    if (turnId.isEmpty() || live == sessions_.end() || children_.contains(id)) return;
    if (live->dispatch.turnId == turnId && live->dispatch.number) return;
    const auto work = productSessions_->CollaborationTurn(id, turnId);
    if (!work.number && live->dispatch.turnId == turnId) return;
    live->dispatch = {};
    if (work.number) live->dispatch.Bind(work, collaboration_->Requests(ProductSession(id).projectId, id));
    else live->dispatch.turnId = turnId;
}

void CodexAdapterModule::Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done) {
    const auto owner = ProductSession(call.sessionId);
    if (owner.id.isEmpty() || owner.threadId != call.threadId) {
        done(false, QStringLiteral("该工具只供项目内各会话的主 Agent 调用。"));
        return;
    }
    const auto& a = call.arguments;
    auto live = sessions_.find(owner.id);
    if (live == sessions_.end()) { done(false,QStringLiteral("执行会话已结束。")); return; }
    BindDispatch(owner.id, call.turnId);
    if (!live->sessionWork.isEmpty()) {
        auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
        if (call.name != "ticket_workflow" || !flow || ActiveWorkspaceOperation(owner.id)) {
            done(false,QStringLiteral("本轮直接处理用户任务，不能执行协作动作或与文件操作同时推进。"));
            return;
        }
        auto data = a;
        const auto action = data.take("action").toString();
        QString error;
        const bool advanced = flow->AdvanceSessionWork(owner.id,live->activeTicket,action,data,error);
        done(advanced,advanced ? json(flow->SessionProgress(owner.id)) : error);
        return;
    }
    if (call.name == "ticket_workflow") {
        const auto scope = live->dispatch;
        if (!live->isolatedExecutor || scope.kind != "execute" || scope.number < 1 || scope.turnId != call.turnId ||
            ActiveWorkspaceOperation(owner.id)) {
            done(false,QStringLiteral("只能在本次执行工单内推进开发步骤，请先等待工作区工具回执。")); return;
        }
        auto data = a;
        const auto step = data.take("action").toString();
        CollaborationRequest accepted;
        QString reason;
        if (!collaboration_->AdvanceWorkflow(owner.projectId,owner.id,scope.number,scope.revision,step,data,accepted,reason)) {
            done(false,reason); return;
        }
        done(true,json(WorkflowRules::ticketSummary(accepted.workflow,accepted.revision,accepted.status)));
        return;
    }
    if (call.name == "collaboration_inbox") {
        const auto number = a["number"].toInteger(-1);
        const int offset = a.contains("offset") ? a["offset"].toInt(-1) : 0;
        const bool delivery = a.contains("delivery_version");
        if (!allowed(a, {"number","offset","delivery_version","path"}) || offset < 0 || (a.contains("number") && number <= 0)
            || (delivery && (number <= 0 || a["delivery_version"].toInt() <= 0))
            || (a.contains("path") && (!delivery || a["path"].toString().isEmpty()))) {
            done(false, QStringLiteral("收件查询需要有效的编号或非负偏移量。")); return;
        }
        auto requests = collaboration_->Requests(owner.projectId,owner.id);
        if (number > 0) {
            for (const auto& r : requests) if (r.number == number) {
                if (delivery) {
                    if (a.contains("path") && live->isolatedExecutor && live->activeTicket==number && r.responderId==owner.id) {
                        done(false,json({{"code","HISTORICAL_ATTACHMENT"},{"path",a["path"]},
                            {"message","This is your earlier delivery, not your working file. Use ticket_read_file on this path; "
                                       "recover unpublished work from work_state.saved_drafts."}}));
                        return;
                    }
                    const int version = a["delivery_version"].toInt();
                    readDelivery(changes_,r,version,a["path"].toString(),offset,
                            [this,call,number,version,generation=connectionGeneration_,done=std::move(done)](bool ok, const QString& output) {
                        auto current = sessions_.find(call.sessionId);
                        if (!ready_ || generation != connectionGeneration_ || (call.cancelled && call.cancelled->load()) ||
                            current == sessions_.end() || current->interrupting ||
                            current->threadId != call.threadId || current->turnId != call.turnId) {
                            done(false,QStringLiteral("读取交付时会话已结束。")); return;
                        }
                        if (ok && !call.arguments.value("offset").toInt())
                            current->dispatch.ObserveDelivery(number,version,call.arguments.value("path").toString());
                        done(ok, output);
                    });
                } else done(true,json(details(r,offset,*productSessions_)));
                return;
            }
            done(false,QStringLiteral("本会话没有该协作请求。")); return;
        }
        std::sort(requests.begin(),requests.end(),[](const auto& l, const auto& r) { return l.number > r.number; });
        QJsonArray rows, peers;
        for (qsizetype i=offset; i<requests.size() && rows.size()<pageSize; ++i)
            rows.append(inboxSummary(requests[i],*productSessions_));
        const auto members = productSessions_->Sessions(owner.projectId);
        int peerCount = 0;
        for (const auto& s : members) {
            if (s.id == owner.id) continue;
            if (peerCount++ >= offset && peers.size() < pageSize) peers.append(sessionAssignment(s));
        }
        done(true,json({{"self",owner.id},{"name",owner.name},{"session",sessionAssignment(owner)},{"peers",peers},{"requests",rows},
                        {"more", offset + rows.size() < requests.size() || offset + peers.size() < peerCount}}));
        return;
    }

    const auto action = a["action"].toString();
    const auto fields = requestFields(action);
    const auto& scope = live->dispatch;
    const auto [number, revision] = scope.ResolveTarget(action, a);
    const bool boundHere = scope.number > 0 && scope.turnId == call.turnId;
    // Attribute a rejected attempt to its authenticated target even if the payload
    // is invalid or a required review has not yet been performed.
    const auto target = scope.TraceNumber(call.turnId,action,{number,revision},live->isolatedWorkOrder);

    auto scopeError = requestFieldsError(a, action, fields);
    if (live->output.verificationOnly && !(action == "create" || scope.OwnsAction(action)))
        scopeError = QStringLiteral("仅验证回合不允许改变其他工单的状态。");
    if (live->output.verificationOnly && action == "deliver" &&
        (!a.value("paths").toArray().isEmpty() || a.contains("root") || a.contains("path_base")))
        scopeError = QStringLiteral("仅验证回合只可交付测试结果，不允许发布文件。");
    if (live->isolatedWorkOrder && !boundHere)
        scopeError = QStringLiteral("自动工单未绑定到当前回合，无法变更工单。");
    if (scopeError.isEmpty()) scopeError = scope.Check(action, number, revision);
    if (scopeError.isEmpty() && action == "sign") {
        for (const auto& request : collaboration_->Requests(owner.projectId,owner.id))
            if (request.number == number && request.revision == revision)
                scopeError = scope.CheckEvidence(request);
    }
    if (scopeError.isEmpty() && action != "create" && (number < 1 || revision < 1))
        scopeError = QStringLiteral("%1 需要正整数 number 和 revision。请从收件箱或上次操作的回执读取。").arg(action);
    done = TraceTool(call, std::move(done), target, revision);
    if (!scopeError.isEmpty()) { done(false, scopeError); return; }
    const auto op = QJsonDocument(QJsonArray{owner.id,call.threadId,call.turnId,call.callId}).toJson(QJsonDocument::Compact);
    const QString operation = "dynamic:" + QString::fromLatin1(QCryptographicHash::hash(op,QCryptographicHash::Sha256).toHex());
    QString error;
    CollaborationRequest result;
    bool ok = false;
    if (action == "create") {
        const auto contract = a.value("delivery_contract").toObject();
        if (a.contains("delivery_contract")) {
            if (contract.isEmpty()) {
                done(false,QStringLiteral("delivery_contract 必须是包含 files 和 verification 的非空对象。"));
                return;
            }
            error = DeliveryContract::validate(contract);
            if (!error.isEmpty()) { done(false,error); return; }
            if (live->output.verificationOnly ||
                (WorkflowRules::requiresBuild(QJsonObject{{"deliveryContract",contract}}) &&
                 !live->output.allowsTool(DocumentOutput::Role::Executor,"ticket_build",false))) {
                done(false,QStringLiteral("当前授权无法同时满足文件交付与验证要求，未派单。请先核对交付和验证权限。"));
                return;
            }
        }
        QString peerId;
        const auto peer = a["peer"].toString().trimmed();
        for (const auto& s : productSessions_->Sessions(owner.projectId)) {
            if (s.id == peer) { peerId = s.id; break; }
            if (s.name.compare(peer,Qt::CaseInsensitive) == 0) peerId = s.id;
        }
        if (peerId.isEmpty()) { done(false,QStringLiteral("本项目找不到目标会话，请查询 collaboration_inbox。")); return; }
        CollaborationOrigin origin;
        if (!live->dispatch.number && CoordinatesProject(owner.id)) {
            origin = live->origin;
            if (origin.threadId != call.threadId || origin.turnId != call.turnId || origin.userRequest.isEmpty()) {
                done(false,QStringLiteral("当前协调回合缺少可核对的原始用户需求，未建立工单。")); return;
            }
        }
        int frozenSpecRevision = -1;
        if (!DispatchSpec(owner,*live,origin,frozenSpecRevision,error)) { done(false,error); return; }
        const auto before = collaboration_->Requests(owner.projectId,owner.id);
        ok = collaboration_->Create(owner.projectId,owner.id,peerId,a["title"].toString(),a["acceptance"].toString(),
                                    a["task_id"].toString(),operation,result,error,
                                    live->dispatch.number,live->dispatch.revision,origin,frozenSpecRevision,contract);
        if (ok) {
            auto receipt = inboxSummary(result, *productSessions_);
            receipt["acceptance"] = result.acceptance;
            receipt["existing_ticket"] = std::any_of(before.cbegin(),before.cend(),[&](const CollaborationRequest& request) {
                return request.number == result.number;
            });
            if (!origin.turnId.isEmpty() && result.origin != origin) receipt["reuse_reason"] = "original_assignment_for_repair";
            done(true,json(receipt));
            return;
        }
    } else {
        if (action == "resume" || action == "sync" || action == "archive") {
            const auto data = action == "resume" ? QJsonObject{{"reason",a["note"]}} : QJsonObject{};
            ok = collaboration_->AdvanceWorkflow(owner.projectId,owner.id,number,revision,action,data,result,error);
            done(ok,ok ? json(details(result,0,*productSessions_)) : error); return;
        }
        if (action == "ack") {
            ok = collaboration_->Acknowledge(owner.projectId,owner.id,number,revision,error);
            done(ok,ok ? json({{"number",number},{"acknowledged_revision",revision}}) : error); return;
        }
        QStringList paths;
        if (action == "deliver" && !attachmentPaths(a,owner.relativeDirectories,paths,error)) { done(false,error); return; }
        bool external = false;
        for (const auto& path : paths) {
            if (!ProjectOutputPath::isReserved(path)) continue;
            external = true;
            if (!boundHere || !live->isolatedExecutor || !live->sessionWork.isEmpty() ||
                live->activeTicket != number || live->activeRevision != revision ||
                !live->workspace.grantsExternalOutput(live->output.directory) || !live->output.acceptsExternalFile(path)) {
                done(false,QStringLiteral("该附件不在本轮执行工单绑定的输出范围内。请核对工单修订及创建回执。"));
                return;
            }
        }
        if (action == "deliver" || action == "sign") {
            auto* workspace = dynamic_cast<IDispatchWorkspace*>(collaboration_);
            if (ActiveWorkspaceOperation(owner.id)) {
                done(false,QStringLiteral("工单工作区操作尚未结束，请在结果回执到达后继续。")); return;
            }
            if (!workspace || (action == "deliver" && live->isolatedWorkOrder && !live->isolatedExecutor)) {
                done(false,QStringLiteral("当前会话无法执行本工单的交付或验收。")); return;
            }
            live->deliveryPending = true;
            auto current = [this,owner,turn=call.turnId,generation=connectionGeneration_,cancelled=call.cancelled,external] {
                if (cancelled && cancelled->load()) return false;
                const auto active = sessions_.constFind(owner.id);
                if (!ready_ || connectionGeneration_ != generation || active == sessions_.cend() ||
                    active->threadId != owner.threadId || active->turnId != turn || active->interrupting ||
                    !active->deliveryPending || ActiveWorkspaceOperation(owner.id)) return false;
                const auto assignment = ProductSession(owner.id);
                return assignment.projectId == owner.projectId && assignment.relativeDirectories == owner.relativeDirectories &&
                       (!external || active->workspace.current(*projects_,assignment));
            };
            auto reply = [this,actor=owner.id,thread=owner.threadId,generation=connectionGeneration_,
                                    done=std::move(done)](bool saved,const CollaborationRequest& receipt,const QString& reason) {
                    auto active = sessions_.find(actor);
                    if (generation == connectionGeneration_ && active != sessions_.end() && active->threadId == thread)
                        active->deliveryPending = false;
                    done(saved,saved ? json(summary(receipt)) : reason);
                };
            if (action == "sign")
                workspace->SignAsync(owner.projectId,owner.id,number,revision,a["note"].toString(),operation,
                                     std::move(current),std::move(reply));
            else
                workspace->DeliverAsync(owner.projectId,owner.id,number,revision,a["note"].toString(),paths,operation,
                                        std::move(current),std::move(reply));
            return;
        } else if (action == "reopen") {
            auto* repair = dynamic_cast<ISignedDeliveryRepair*>(collaboration_);
            if (!repair) { done(false,QStringLiteral("当前协作模块不支持已签收工单返修。")); return; }
            if (CoordinatesProject(owner.id)) {
                auto* coordinated = dynamic_cast<ICoordinatorDeliveryRepair*>(repair);
                if (!coordinated || live->origin.threadId != call.threadId || live->origin.turnId != call.turnId) {
                    done(false,QStringLiteral("无法绑定本次项目返修反馈，请刷新主会话及协作模块。")); return;
                }
                ok = coordinated->ReopenFromTurn(owner.projectId,owner.id,number,revision,a["delivery_version"].toInt(),
                                                a["note"].toString(),operation,live->origin,result,error);
            } else {
                ok = repair->Reopen(owner.projectId,owner.id,number,revision,a["delivery_version"].toInt(),
                                    a["note"].toString(),operation,result,error);
            }
        } else {
            ok = collaboration_->Apply(owner.projectId,owner.id,number,revision,action,a["note"].toString(),
                                       paths,operation,result,error);
        }
    }
    done(ok,ok ? json(summary(result)) : error);
}

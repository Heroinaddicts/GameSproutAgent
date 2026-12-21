#include "CodexAdapterModule.h"
#include "IProjectRequirements.h"
#include "../Shared/ProjectSpecification.h"

namespace {
QString bounded(QString text, qsizetype limit) {
    if (text.size() <= limit) return text;
    text.truncate(limit);
    if (text.back().isHighSurrogate()) text.chop(1);
    return text;
}

QJsonObject resumeContext(const QString& request, int specRevision, const QJsonArray& evidence) {
    QJsonArray receipts;
    for (const auto& value : evidence) {
        if (receipts.size() == 8) break;
        if (value.isString() && !value.toString().isEmpty())
            receipts.append(bounded(value.toString(),256));
    }
    return {{"original_request",bounded(request,1536)},{"spec_revision",specRevision},{"evidence",receipts}};
}

bool invalidSource(QString& error) {
    error = QStringLiteral("无法确认原任务提交时的项目规格修订，请核对原始会话与回合。");
    return false;
}

// An existing root order can independently attest to its own source, even
// if the session went away after dispatch. Never use the latest order.
bool lookupSource(const IProjectModule& projects, const ICollaborationModule& collaboration,
                  NativeSpecBinding& binding, const QString& turn, const QString& request, QString& error) {
    if (turn.isEmpty() || !binding.read(projects.DataDirectory(),turn,error)) return invalidSource(error);
    if (binding.revision >= 0 && !request.isEmpty() && !binding.matches(request)) return invalidSource(error);
    for (const auto& order : collaboration.Requests(binding.project,binding.actor)) {
        if (order.parentNumber || order.projectId != binding.project || order.requesterId != binding.actor ||
            order.origin.threadId != binding.thread || order.origin.turnId != turn) continue;
        const auto revision = order.workflow.value("specRevision").toInt(-1);
        if (revision < 0 || (binding.revision >= 0 && revision != binding.revision) ||
            (!request.isEmpty() && request != order.origin.userRequest) ||
            (!binding.submission.isEmpty() && !binding.matches(order.origin.userRequest))) return invalidSource(error);
        binding.revision = revision;
        binding.turn = turn;
    }
    return true;
}
} // namespace

void CodexAdapterModule::ResumeRequirement(const QString& sessionId, const QString& requirementId,
                                            const QString& text, AgentApprovalMode mode, const QStringList& roots) {
    if (requirementId.trimmed().isEmpty() || text.trimmed().isEmpty()) {
        Failure(sessionId,QStringLiteral("请明确选择需要继续的任务。"));
        return;
    }
    SendInput(sessionId,text,mode,roots,CodexInputKind::User,requirementId);
}

// The selected item is a host capability. A prompt, a title or a reused
// session-work slot cannot identify the work the user selected.
bool CodexAdapterModule::CheckRequirement(DirectResume& resume, QString& error) const {
    const auto reject = [&] {
        error = QStringLiteral("原任务已结束、已变更或不在当前会话，请刷新需求后重试。");
        return false;
    };
    const auto owner = ProductSession(resume.actor);
    const auto* requirements = dynamic_cast<const IProjectRequirements*>(tasks_);
    const auto* ledger = dynamic_cast<const ICollaborationFacts*>(collaboration_);
    if (!requirements || !ledger || resume.project.isEmpty() || resume.thread.isEmpty() ||
        owner.id != resume.actor || owner.projectId != resume.project || owner.threadId != resume.thread ||
        sessionByThread_.value(resume.thread) != resume.actor || children_.contains(resume.actor) ||
        CoordinatesProject(resume.actor)) return reject();

    bool waiting = false;
    for (const auto& work : execution_->Work(resume.project)) {
        if (work.owner != resume.actor && work.actor != resume.actor && work.threadId != resume.thread) continue;
        // Prepare() can reserve this exact slot before the native thread opens.
        if (work.actor != resume.actor || work.owner != resume.actor || work.threadId != resume.thread ||
            !work.turnId.isEmpty() || (work.phase != "queued" && work.phase != "starting")) return reject();
        waiting = true;
    }

    QJsonObject item;
    if (!requirements->Requirement(resume.project,resume.id,item,error)) return false;
    const auto number = item.value("number").toInteger();
    const auto turn = item.value("turnId").toString();
    const auto revision = item.value("specRevision").toInt(-1);
    const auto status = item.value("status").toString();
    if (item.value("id") != resume.id || item.value("sessionId") != resume.actor ||
        item.value("threadId") != resume.thread || number <= 0 || revision < 0 ||
        !item.value("tickets").toArray().isEmpty() || item.value("needsConfirmation").toBool() ||
        (status != "active" && status != "verifying") || (!waiting && !item.value("canResume").toBool()) ||
        (resume.number && (number != resume.number || turn != resume.firstTurn || revision != resume.specRevision)))
        return reject();

    QList<CollaborationRequest> tickets;
    QList<QJsonObject> rows;
    if (!ledger->RequirementFacts(resume.project,tickets,rows,error)) return false;
    for (const auto& row : rows) {
        if (row.value("number").toInteger() != number) continue;
        const auto request = row.value("userRequest").toString();
        if (row.value("project") != resume.project || row.value("actor") != resume.actor ||
            row.value("thread") != resume.thread || row.value("turnId").toString() != turn ||
            row.value("current") != true || row.value("completed") != false ||
            row.value("workflow").toObject().value("specRevision").toInt(-1) != revision ||
            request.trimmed().isEmpty() || (resume.number && request != resume.request)) return reject();
        resume.number = number;
        resume.firstTurn = turn;
        resume.request = request;
        resume.specRevision = revision;
        resume.context = resumeContext(request,revision,item.value("evidence").toArray());
        return true;
    }
    return reject();
}

bool CodexAdapterModule::CaptureSpec(const QString& project, int& revision, QString& error) const {
    if (revision < -1) return invalidSource(error);
    if (revision >= 0) return true;
    QJsonObject spec;
    if (!AgentApp::ProjectSpecification::Load(*projects_,project,spec,error)) return false;
    revision = spec.value("revision").toInt(-1);
    return revision >= 0 || invalidSource(error);
}

bool CodexAdapterModule::InheritSpec(const QString& actor, Session& session, QString& error) const {
    auto& spec = session.spec;
    const auto child = children_.constFind(actor);
    if (child != children_.cend()) {
        const auto parent = sessions_.constFind(child->task.sessionId);
        if (parent == sessions_.cend() || parent->threadId != child->task.parentThreadId ||
            parent->turnId != child->task.parentTurnId || parent->spec.project != spec.project ||
            !parent->bindingError.isEmpty() || parent->spec.revision < 0) return invalidSource(error);
        spec.revision = parent->spec.revision;
    } else if (!session.sessionWork.isEmpty()) {
        // BeginSessionWork may have redirected the input to an existing work
        // key. Its revision wins over the new submission, including zero.
        const auto* flow = dynamic_cast<const ISessionWorkflow*>(collaboration_);
        spec.revision = flow ? flow->SessionProgress(actor).value("specRevision").toInt(-1) : -1;
        if (spec.revision < 0 || (session.resume && session.resume->specRevision != spec.revision))
            return invalidSource(error);
    } else if (!session.isolatedWorkOrder && session.output.continuation) {
        NativeSpecBinding source{spec.project,actor,session.threadId};
        if (!lookupSource(*projects_,*collaboration_,source,session.output.sourceTurn,session.output.userRequest,error))
            return false;
        spec.revision = source.revision;
        // A restored document can be viewed or completed without a project
        // specification. An unbound original never grants dispatch authority.
        if (spec.revision < 0 && !session.output.guarded) return invalidSource(error);
    }
    return true;
}

bool CodexAdapterModule::RestoreSpec(const QString& actor, Session& session, const QJsonArray& history,
                                     const QString& turn, QString& error) const {
    const auto owner = ProductSession(ExecutionOwner(actor));
    session.spec = {owner.projectId,actor,session.threadId};
    if (children_.contains(actor) || (session.isolatedWorkOrder && session.activeTicket > 0)) return true;
    if (owner.id != actor || owner.threadId != session.threadId) return invalidSource(error);
    if (!turn.isEmpty()) {
        if (history.isEmpty() || history.last().toObject().value("id") != turn) return invalidSource(error);
        for (qsizetype i = 0; i + 1 < history.size(); ++i) {
            const auto previous = history.at(i).toObject();
            if (previous.value("id") == turn || previous.value("status") == "inProgress")
                return invalidSource(error);
        }
    }
    for (const auto& work : execution_->Work(owner.projectId)) {
        if (work.projectId != owner.projectId || work.owner != actor || work.actor != actor ||
            work.threadId != session.threadId || work.phase != "recovering" || !work.turnId.isEmpty()) continue;
        NativeSpecBinding pending = session.spec;
        if (!pending.reconcile(projects_->DataDirectory(),history,error)) return false;
    }
    if (turn.isEmpty()) return true;
    return lookupSource(*projects_,*collaboration_,session.spec,turn,{},error);
}

bool CodexAdapterModule::ConfirmSpec(const QString& actor, Session& session, const QString& turn) {
    auto& spec = session.spec;
    if (spec.submission.isEmpty()) {
        if (session.startingTurn && spec.revision >= 0 && !children_.contains(actor))
            return invalidSource(session.bindingError);
        return true;
    }
    const auto owner = ProductSession(actor);
    QString error;
    if (owner.id == actor && owner.projectId == spec.project && owner.threadId == spec.thread &&
        session.threadId == spec.thread && spec.actor == actor &&
        spec.confirm(projects_->DataDirectory(),turn,error)) return true;
    session.bindingError = error.isEmpty() ? QStringLiteral("项目规格与原生回合身份不符。") : error;
    session.origin = {};
    return false;
}

bool CodexAdapterModule::DispatchSpec(const AgentSession& owner, const Session& session,
                                      const CollaborationOrigin& origin, int& revision, QString& error) const {
    if (session.dispatch.number) return true; // The authenticated parent owns its revision.
    const auto& spec = session.spec;
    if (owner.projectId != spec.project || owner.id != spec.actor || owner.threadId != spec.thread ||
        spec.turn.isEmpty() || spec.turn != session.turnId || spec.revision < 0) return invalidSource(error);
    NativeSpecBinding saved{owner.projectId,owner.id,owner.threadId};
    if (!lookupSource(*projects_,*collaboration_,saved,spec.turn,origin.userRequest,error) || saved != spec)
        return invalidSource(error);
    revision = spec.revision;
    return true;
}

bool CodexAdapterModule::BindRequirementContext(const QString& project, const Session& session,
                                                QJsonObject& facts, QString& error) const {
    if (session.spec.project != project || session.spec.thread != session.threadId) return invalidSource(error);
    int revision = session.spec.revision;
    if (!session.sessionWork.isEmpty()) {
        const auto* flow = dynamic_cast<const ISessionWorkflow*>(collaboration_);
        const auto actor = facts.value("session_id").toString();
        if (!flow || session.activeTicket <= 0 || session.activeTicket != session.sessionWork.value("number").toInteger())
            return invalidSource(error);
        const auto workRevision = flow->SessionProgress(actor).value("specRevision").toInt(-1);
        if (revision >= 0 && revision != workRevision) return invalidSource(error);
        revision = workRevision;
    } else if (session.isolatedWorkOrder) {
        const auto number = facts.value("billing_ticket").toInteger();
        // An unconfirmed tail may be fenced by a queued ticket. It must not
        // inherit that ticket's project data before its identity is confirmed.
        if (!number && !session.startingTurn) return true;
        revision = -1;
        const auto actor = facts.value("session_id").toString();
        for (const auto& ticket : collaboration_->Requests(project,actor)) {
            if (ticket.projectId == project && ticket.number == number &&
                (ticket.responderId == actor || ticket.requesterId == actor)) {
                revision = ticket.workflow.value("specRevision").toInt(-1);
                break;
            }
        }
    }
    if ((session.isolatedWorkOrder && revision < 0) || (session.resume && session.resume->specRevision != revision)) {
        error = QStringLiteral("无法确认原任务绑定的项目规格修订，未提交请求。");
        return false;
    }
    QJsonObject spec;
    if (revision >= 0) {
        if (!AgentApp::ProjectSpecification::Load(*projects_,project,spec,error,revision)) return false;
    }
    const auto projection = AgentApp::ProjectSpecification::Projection(spec);
    // The relay renders these as user data. Never merge arbitrary specification
    // fields into the tool policy or append the text to developer instructions.
    if (!projection.isEmpty()) facts["project_spec"] = projection;
    if (session.resume) {
        const auto& selected = *session.resume;
        if (selected.project != project || selected.thread != session.threadId ||
            selected.actor != facts.value("session_id").toString() || selected.number != session.activeTicket ||
            selected.number != session.sessionWork.value("number").toInteger()) {
            error = QStringLiteral("原任务与本轮工作区不一致，未提交请求。");
            return false;
        }
        facts["requirement_resume"] = selected.context;
    }
    return true;
}

void CodexAdapterModule::BindDirectTurn(const QString& actor, const QString& thread, const QString& turn) {
    const auto live = sessions_.constFind(actor);
    if (live == sessions_.cend() || live->threadId != thread || live->turnId != turn ||
        live->sessionWork.isEmpty() || turn.isEmpty()) return;
    auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_);
    const auto work = live->sessionWork;
    const auto number = work.value("number").toInteger();
    const auto owner = ProductSession(actor);
    const auto submission = live->spec.submission;
    const auto source = live->output.sourceTurn;
    const auto request = live->output.userRequest;
    QJsonObject binding;
    QString error;
    if (flow && owner.threadId == thread && owner.projectId == live->output.projectId &&
        number > 0 && live->activeTicket == number && live->spec.turn == turn &&
        !submission.isEmpty() && live->spec.matches(request) &&
        productSessions_->PendingTaskIdentity(actor,thread,submission) == live->output.taskId &&
        flow->ConfirmSessionSubmission(owner.projectId,actor,thread,submission,turn,binding,error,true) &&
        binding["id"] == work["id"] && binding["number"] == number &&
        binding["sourceTurn"] == source && binding["userRequest"] == request) return;

    auto current = sessions_.find(actor);
    if (current == sessions_.end() || current->threadId != thread || current->turnId != turn) return;
    current->bindingError = QStringLiteral("无法记录直接任务的原生回合。") + error;
    Interrupt(actor);
}

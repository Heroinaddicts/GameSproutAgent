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

bool CodexAdapterModule::BindRequirementContext(const QString& project, const Session& session,
                                                QJsonObject& facts, QString& error) const {
    const auto* requirements = dynamic_cast<const IProjectRequirements*>(tasks_);
    // The current head is only for unbound work. Zero is a frozen decision
    // too: a task created without a specification must stay that way.
    int revision = -1;
    if (!session.sessionWork.isEmpty()) {
        const auto* flow = dynamic_cast<const ISessionWorkflow*>(collaboration_);
        const auto actor = facts.value("session_id").toString();
        if (flow && session.activeTicket > 0 && session.activeTicket == session.sessionWork.value("number").toInteger())
            revision = flow->SessionProgress(actor).value("specRevision").toInt(-1);
    } else if (session.isolatedWorkOrder) {
        const auto number = facts.value("billing_ticket").toInteger();
        // An unconfirmed tail may be fenced by a queued ticket. It must not
        // inherit that ticket's project data before its identity is confirmed.
        if (!number && !session.startingTurn) return true;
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
    } else if (requirements && !requirements->ProjectSpec(project,spec,error)) return false;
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
    auto* ledger = dynamic_cast<ICollaborationFacts*>(collaboration_);
    if (!ledger) return;
    const auto number = live->sessionWork.value("number").toInteger();
    const auto owner = ProductSession(actor);
    QString error;
    if (owner.threadId == thread && owner.projectId == live->output.projectId &&
        number > 0 && live->activeTicket == number &&
        ledger->BindSessionTurn(owner.projectId,actor,thread,number,turn,error)) return;

    auto current = sessions_.find(actor);
    if (current == sessions_.end() || current->threadId != thread || current->turnId != turn) return;
    current->bindingError = QStringLiteral("无法记录直接任务的原生回合。") + error;
    Interrupt(actor);
}

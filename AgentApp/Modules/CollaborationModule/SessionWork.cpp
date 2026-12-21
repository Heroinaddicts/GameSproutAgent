#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ISessionRoster.h"
#include "../Shared/ProjectSpecification.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TaskIntent.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/WorkflowRules.h"
#include <QDateTime>
#include <QRandomGenerator>
#include <QSet>
#include <QUuid>
#include <algorithm>
#ifdef Q_OS_UNIX
#include <cerrno>
#include <sys/stat.h>
#endif

namespace {
QString slot(const QString& project, const QString& actor, const QString& thread) {
    const auto name = QJsonDocument(QJsonArray{project,actor,thread}).toJson(QJsonDocument::Compact);
    return QUuid::createUuidV5(QUuid{},name).toString(QUuid::WithoutBraces);
}

QString archiveName(const QJsonObject& work) {
    return work["id"].toString() + "-" + QString::number(work["number"].toInteger()) + ".json";
}

QString lastAttempt(const QJsonObject& work) {
    const auto attempts = work["continuationTurns"].toArray();
    return attempts.isEmpty() ? work["turnId"].toString() : attempts.last().toString();
}

QJsonObject sessionSummary(const QJsonObject& work) {
    const auto state = work["workflow"].toObject();
    const bool completed = work["completed"].toBool();
    auto summary = WorkflowRules::summary(state,1,true,!completed);
    summary["completed"] = completed;
    if (completed) summary["next"] = QStringLiteral("本次任务已完成。");
    else if (state["stage"] == "ready") summary["next"] = QStringLiteral("核对验收条件、说明验证结果和未覆盖的范围，直接答复用户。");
    else if (state["mode"] == "explore") summary["next"] = QStringLiteral("只读调查，直接答复用户并给出依据。");
    else if (state["stage"] == "escalated") summary["next"] = QStringLiteral("三次修复验证失败，已暂停。请补充新的排查方向后再继续。");
    const auto failure = work["acceptanceFailures"].toObject().value(lastAttempt(work)).toString();
    if (!completed && !failure.isEmpty()) summary["next"] = failure;
    return summary;
}

bool validWork(const QJsonObject& work) {
    const auto project = work["project"].toString(), actor = work["actor"].toString(), thread = work["thread"].toString();
    const auto workflow = work["workflow"].toObject();
    if (work.contains("continuationTurns")) {
        const auto first = work["turnId"].toString();
        if (first.trimmed().isEmpty() || !work["continuationTurns"].isArray()) return false;
        QSet<QString> seen{first};
        for (const auto& value : work["continuationTurns"].toArray()) {
            const auto turn = value.toString();
            if (turn.trimmed().isEmpty() || seen.contains(turn)) return false;
            seen.insert(turn);
        }
    }
    if (work.contains("verifyingTurn") && (work["completed"] != false || lastAttempt(work).isEmpty() ||
        work["verifyingTurn"] != lastAttempt(work) || work["acceptanceFailures"].toObject().contains(lastAttempt(work))))
        return false;
    if (work.contains("acceptanceFailures")) {
        if (!work["acceptanceFailures"].isObject()) return false;
        const auto failures = work["acceptanceFailures"].toObject();
        for (auto it = failures.begin(); it != failures.end(); ++it)
            if (it.key().isEmpty() || it.value().toString().trimmed().isEmpty() ||
                (work["turnId"] != it.key() && !work["continuationTurns"].toArray().contains(it.key()))) return false;
    }
    return !project.isEmpty() && !actor.isEmpty() && !thread.isEmpty() && work["id"] == slot(project,actor,thread)
        && work["number"].toInteger() > 0 && !work["userRequest"].toString().trimmed().isEmpty()
        && work["completed"].isBool() && workflow["specRevision"].toInt(-1) >= 0
        && workflow["verificationOnly"].isBool()
        && WorkflowRules::validStage(workflow)
        && (workflow["mode"] != "standard" || WorkflowRules::verificationOnly(workflow))
        && WorkflowRules::samePolicy(work["workflowSummary"].toObject(),sessionSummary(work));
}

QString verificationInterrupted() {
    return QStringLiteral("宿主核验中断，本轮未通过验收。请核对已有证据后再继续。");
}

void rejectAttempt(QJsonObject& work, const QString& reason) {
    auto state = work["workflow"].toObject();
    if (state["stage"] == "ready") {
        WorkflowRules::returned(state);
        if (WorkflowRules::verificationOnly(state)) state.remove("integrationChecks");
        work["workflow"] = state;
    }
    auto failures = work.value("acceptanceFailures").toObject();
    failures[lastAttempt(work)] = reason;
    work["acceptanceFailures"] = failures;
    work.remove("verifyingTurn");
    work["workflowSummary"] = sessionSummary(work);
    work["updatedMs"] = QDateTime::currentMSecsSinceEpoch();
}

bool noEditLedger(const QString& ticket) {
    if (ticket.isEmpty()) return false;
    const ProjectFileAccess::Directory parent(ticket);
    if (parent.resolved != ticket) return false;
    const auto path = QDir(ticket).filePath("edits.json");
#ifdef Q_OS_WIN
    const auto name = ProjectFileAccess::nativeFileName(path);
    return GetFileAttributesW(reinterpret_cast<LPCWSTR>(name.utf16())) == INVALID_FILE_ATTRIBUTES &&
           GetLastError() == ERROR_FILE_NOT_FOUND;
#elif defined(Q_OS_UNIX)
    struct stat info{};
    return ::lstat(QFile::encodeName(path).constData(),&info) != 0 && errno == ENOENT;
#else
    return false;
#endif
}

QString verifySession(const QJsonObject& work, const QString& ticket, const AgentProject& project,
                      const CommandScratch::Target& target) {
    const auto& root = project.path;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(root);
    QString error;
    if (!SessionDirectories::checkRoot(root,drive,project.rootDriveIdentity,error)) return error;
    const auto state = work["workflow"].toObject();
    if (state["mode"] == "explore") return {};
    if (state["stage"] != "ready") return WorkflowRules::summary(state)["next"].toString();
    if (target.directory.isEmpty() || target.driveIdentity.isNull() ||
        !ProjectFileAccess::DriveBinding::forPath(target.directory).matches(target.driveIdentity))
        return QStringLiteral("无法确认本轮输出目录或驱动器映射，请核对后重新验证。");
    CollaborationRequest owner;
    owner.number = work["number"].toInteger();
    owner.projectId = work["project"].toString();
    owner.responderId = work["actor"].toString();
    owner.revision = 1;
    const auto build = state["build"].toObject();
    if (WorkflowRules::verificationOnly(state)) {
        owner.workflow = state;
        const auto call = build["callId"].toString(), candidate = build["candidate_version"].toString();
        const auto checks = state["integrationChecks"].toArray();
        QJsonObject proof;
        bool live = false;
        if (build["mode"] != "test" || build["source_read_only"] != true ||
            !WorkflowRules::detail::fresh(build,call,true) || !WorkflowRules::independentTests(state,1,candidate) ||
            checks.isEmpty() || checks.last().toObject()["callId"] != call ||
            !WorkflowRules::detail::sameTarget(build,checks.last().toObject()) ||
            !TicketBuildEvidence::load(ticket,root,owner,call,candidate,proof,live,error,&drive) || !live ||
            !WorkflowRules::detail::sameTarget(build,proof) ||
            !TicketBuildEvidence::verifyInputs(root,live,proof["files"].toObject(),error,&drive,target))
            return error.isEmpty() ? QStringLiteral("无法确认当前源码已通过隔离测试，请重新验证。") : error;
        return {};
    }
    QJsonObject edits;
    const auto path = ProjectFileAccess::resolve(ticket,"edits.json");
    const auto unchanged = QStringLiteral("未找到本次任务的实际文件改动。");
    const auto damaged = QStringLiteral("无法确认项目文件改动，请检查写入结果。");
    // The first write creates the ledger. An inaccessible or linked file is
    // not evidence that no write occurred.
    if (path.isEmpty()) return noEditLedger(ticket) ? unchanged : damaged;
    if (!QFileInfo(path).isFile() || !AgentApp::StateFile::Load(path,edits,error) || edits.isEmpty() ||
        edits.contains("pending") || (edits.contains("files") && !edits["files"].isObject())) return damaged;
    const auto committed = edits["files"].toObject();
    QList<ChangeSetFile> files;
    for (auto it = committed.begin(); it != committed.end(); ++it) {
        const auto entry = it.value().toObject();
        if (!ProjectFileAccess::validRelative(it.key()) ||
            (entry["base"] != "absent" && !TicketBuildEvidence::digest(entry["base"].toString())) ||
            !TicketBuildEvidence::digest(entry["committed"].toString())) return damaged;
        if (entry["base"] != entry["committed"])
            files.append({it.key(),entry["committed"].toString()});
    }
    if (files.isEmpty()) return unchanged;
    const auto missing = WorkflowRules::canDeliver(state,committed.keys());
    if (!missing.isEmpty()) return missing;
    if (!TicketBuildEvidence::validate(ticket,root,owner,files,error,build["callId"].toString(),
                                       build["candidate_version"].toString(),&drive,target))
        return error.isEmpty() ? QStringLiteral("无法复核本次任务的构建输入。") : error;
    return {};
}
}

void CollaborationModule::LoadSessionWorkFacts() {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("session-work"));
    if (!dir.exists() || ProjectFileAccess::isLink(QFileInfo(dir.path()))) return;
    // Load archived slots first. If a crash interrupted replacement, the current slot wins.
    for (const bool current : {false,true}) {
        const QDir source(current ? dir.path() : dir.filePath("history"));
        if (!source.exists() || ProjectFileAccess::isLink(QFileInfo(source.path()))) continue;
        for (const auto& file : source.entryList({"*.json"},QDir::Files | QDir::NoSymLinks)) {
            QJsonObject work;
            QString error;
            if (!AgentApp::StateFile::Load(source.filePath(file),work,error) || !validWork(work)
                || file != (current ? work["id"].toString()+".json" : archiveName(work))) {
                recoveryWarnings_.append(QStringLiteral("无法核对会话任务记录：%1").arg(file));
                continue;
            }
            // A local proof check cannot survive process death. Close its
            // attempt without replaying the native turn or granting tools.
            if (current && work.contains("verifyingTurn")) {
                rejectAttempt(work,verificationInterrupted());
                if (!AgentApp::StateFile::Save(source.filePath(file),work,error))
                    recoveryWarnings_.append(QStringLiteral("无法落盘核验中断原因：%1").arg(error));
            }
            IndexSessionWork(work,current);
            if (current && !work["completed"].toBool() &&
                work["acceptanceFailures"].toObject().contains(lastAttempt(work)))
                restoredFailureProjects_.insert(work["actor"].toString(),work["project"].toString());
        }
    }
}

void CollaborationModule::IndexSessionWork(const QJsonObject& work, bool current) {
    const auto project = work["project"].toString(), turn = work["turnId"].toString();
    const auto number = work["number"].toInteger();
    workByProject_[project].insert(number,work);
    if (current) currentWork_.insert(work["id"].toString(),number);
    if (turn.isEmpty()) return;
    // Archived work can still be the source of a first assignment after a restart.
    const auto index = [&](const QString& nativeTurn) {
        auto& owner = directByTurn_[{project,work["actor"].toString(),work["thread"].toString(),nativeTurn}];
        owner = !owner || owner == number ? number : -1;
    };
    index(turn);
    for (const auto& value : work["continuationTurns"].toArray()) index(value.toString());
}

bool CollaborationModule::ValidHandoff(const CollaborationRequest& ticket) const {
    if (!ticket.workflow.contains("handoff")) return true;
    const auto source = ticket.workflow.value("handoff").toObject();
    const auto number = source["number"].toInteger();
    const auto& origin = ticket.origin;
    const auto original = workByProject_.value(ticket.projectId).value(number);
    return number > 0 && !ticket.parentNumber && !origin.turnId.isEmpty() && source["sourceTurn"] == origin.turnId &&
        !source["dispatchTurn"].toString().trimmed().isEmpty() && original["completed"] == false &&
        original["turnId"] == origin.turnId && original["userRequest"] == origin.userRequest &&
        original["workflow"].toObject()["specRevision"] == ticket.workflow.value("specRevision") &&
        directByTurn_.value({ticket.projectId,ticket.requesterId,origin.threadId,origin.turnId}) == number;
}

bool CollaborationModule::RequirementFacts(const QString& project, QList<CollaborationRequest>& tickets,
                                           QList<QJsonObject>& sessionWork, QString& error) const {
    error.clear();
    tickets.clear();
    sessionWork.clear();
    const auto projects = projects_->Projects();
    if (project.isEmpty() || std::none_of(projects.cbegin(),projects.cend(),[&](const auto& p){ return p.id == project; })) {
        error = QStringLiteral("无法读取该项目的需求记录。");
        return false;
    }
    const auto ids = byProject_.value(project);
    tickets.reserve(ids.size());
    QSet<qint64> handedOff;
    for (const auto id : ids) {
        const auto& ticket = records_.constFind(id).value();
        tickets.append(ticket);
        if (ticket.workflow.contains("handoff"))
            handedOff.insert(ticket.workflow.value("handoff").toObject()["number"].toInteger());
    }
    const auto work = workByProject_.value(project);
    sessionWork.reserve(work.size());
    for (auto row : work) {
        const auto member = roster_->FindSession(project,row["actor"].toString());
        const bool transferred = handedOff.contains(row["number"].toInteger());
        row["handedOff"] = transferred;
        row["current"] = !transferred && member && member->threadId == row["thread"].toString() && !row["completed"].toBool()
            && currentWork_.value(row["id"].toString()) == row["number"].toInteger();
        sessionWork.append(row);
    }
    return true;
}

bool CollaborationModule::BindSessionTurn(const QString& project, const QString& actor, const QString& thread,
                                          qint64 number, const QString& turnId, QString& error) {
    return CommitSessionTurn(project,actor,thread,number,turnId,error,true);
}

bool CollaborationModule::CommitSessionTurn(const QString& project, const QString& actor, const QString& thread,
                                            qint64 number, const QString& turnId, QString& error, bool activate) {
    error.clear();
    auto work = preparingWork_.value(actor,sessionWork_.value(actor));
    const auto member = roster_->FindSession(project,actor);
    if (!member || member->threadId != thread || thread.isEmpty() || turnId.trimmed().isEmpty() || number <= 0 ||
        currentWork_.value(slot(project,actor,thread)) != work.value("previousNumber").toInteger(number) ||
        work["project"] != project || work["actor"] != actor || work["thread"] != thread ||
        work["number"].toInteger() != number || work["completed"].toBool()) {
        error = QStringLiteral("当前回合与会话任务的项目、会话、线程或工作编号不匹配。");
        return false;
    }
    const QStringList origin{project,actor,thread,turnId};
    const auto existing = directByTurn_.value(origin);
    if (existing == number) {
        if (!preparingWork_.contains(actor)) return true;
        error = QStringLiteral("本次准备的任务不能复用已有的原生回合。");
        return false;
    }
    if (existing && existing != number) {
        error = QStringLiteral("当前回合已关联其他会话任务。");
        return false;
    }
    const auto assigned = records_.constFind(originRoots_.value(origin));
    if (assigned != records_.cend() && (assigned->origin.userRequest != work.value("userRequest").toString() ||
        assigned->workflow.value("specRevision") != work.value("workflow").toObject().value("specRevision"))) {
        error = QStringLiteral("当前回合已派出的工单与会话任务来源或规格修订不一致。");
        return false;
    }
    if (work.value("turnId").toString().isEmpty()) work["turnId"] = turnId;
    else {
        auto turns = work.value("continuationTurns").toArray();
        turns.append(turnId);
        work["continuationTurns"] = turns;
    }
    work.remove("previousNumber");
    return SaveSessionWork(work,error,activate);
}

QJsonObject CollaborationModule::PreparedSessionWork(const QString& actor,const QString& thread) const {
    const auto work = preparingWork_.value(actor);
    return work["thread"] == thread ? work : QJsonObject{};
}

void CollaborationModule::DiscardSessionPreparation(const QString& actor,const QString& thread) {
    if (preparingWork_.value(actor)["thread"] == thread) preparingWork_.remove(actor);
}

bool CollaborationModule::ConfirmSessionSubmission(const QString& project,const QString& actor,const QString& thread,
                                                   const QString& submission,const QString& turn,
                                                   QJsonObject& binding,QString& error,bool restoreActive) {
    error.clear();
    binding = {};
    const auto* sessions = dynamic_cast<const ISessionModule*>(roster_);
    const auto* claims = dynamic_cast<const ISessionWorkClaims*>(roster_);
    const auto member = roster_->FindSession(project,actor);
    const auto task = sessions ? sessions->PendingTaskIdentity(actor,thread,submission) : QString{};
    const auto known = sessions && !turn.isEmpty() ? sessions->TaskIdentity(actor,thread,turn) : QString{};
    if (!member || member->threadId != thread || !claims || turn.trimmed().isEmpty() ||
        task.isEmpty() || (!known.isEmpty() && task != known)) {
        error = QStringLiteral("提交与会话、线程或回合不符，未切换任务。");
        return false;
    }
    auto prepared = claims->PendingSessionWork(actor,thread,submission);
    if (prepared.isEmpty()) return true;
    const auto id = slot(project,actor,thread);
    const auto number = prepared["number"].toInteger();
    const auto current = currentWork_.value(id);
    const auto existing = directByTurn_.value({project,actor,thread,turn});
    if (prepared.take("submission") != submission || !validWork(prepared) || prepared["id"] != id ||
        prepared["completed"] != false || prepared["project"] != project || prepared["actor"] != actor ||
        prepared["thread"] != thread || prepared.contains("verifyingTurn") ||
        (preparingWork_.contains(actor) && preparingWork_.value(actor) != prepared) ||
        (existing ? existing != number || current != number : current != prepared["previousNumber"].toInteger(-1))) {
        error = QStringLiteral("直接任务的提交、来源或当前工作位置已变化，未覆盖原记录。");
        return false;
    }
    const auto source = prepared.value("turnId").toString(turn);
    if (restoreActive && (originRoots_.contains({project,actor,thread,source}) ||
                          HasUnreadableTickets(project,actor,thread,source,0))) {
        error = QStringLiteral("直接任务的转交记录已存在或无法核对，未恢复执行权限。");
        return false;
    }
    const auto prior = workByProject_.value(project).value(current);
    if (existing) {
        // A crash can leave the new slot on disk while its submission is
        // still pending. Never replay the prepared (pre-execution) workflow.
        const auto policy = prepared["workflow"].toObject();
        const auto state = prior["workflow"].toObject();
        if (prior["id"] != id || prior["turnId"] != source || lastAttempt(prior) != turn ||
            prior["userRequest"] != prepared["userRequest"] || policy["mode"] != state["mode"] ||
            policy["specRevision"] != state["specRevision"] || policy["verificationOnly"] != state["verificationOnly"] ||
            (restoreActive && (prior["completed"] != false || prior.contains("verifyingTurn") ||
                               prior["acceptanceFailures"].toObject().contains(turn)))) {
            error = QStringLiteral("当前任务与待核回合或原执行权限不符，未恢复执行。");
            return false;
        }
        if (restoreActive) {
            restoredFailureProjects_.remove(actor);
            sessionWork_[actor] = prior;
        }
    } else {
        if ((current == number && (prior["turnId"] != prepared["turnId"] || prior["completed"] != false ||
             prior["continuationTurns"] != prepared.value("continuationTurns") ||
             prior["userRequest"] != prepared["userRequest"] || prior["updatedMs"] != prepared["updatedMs"])) ||
            (current != number && (prepared.contains("turnId") || workByProject_.value(project).contains(number)))) {
            error = QStringLiteral("原任务已变化，请核对本次提交。");
            return false;
        }
        preparingWork_.insert(actor,prepared);
        if (!CommitSessionTurn(project,actor,thread,number,turn,error,restoreActive)) {
            preparingWork_.remove(actor);
            return false;
        }
    }
    const auto committed = workByProject_.value(project).value(number);
    binding = {{"number",number},{"id",id},{"sourceTurn",committed["turnId"]},
               {"userRequest",committed["userRequest"]}};
    return true;
}

QString CollaborationModule::AcceptanceFailure(const QString& project, const QString& actor,
                                               const QString& thread, const QString& turn) const {
    const auto number = directByTurn_.value({project,actor,thread,turn});
    if (number <= 0 || turn.isEmpty()) return {};
    return workByProject_.value(project).value(number)["acceptanceFailures"].toObject().value(turn).toString();
}

QJsonObject CollaborationModule::SessionProgress(const QString& actor) const {
    const auto work = preparingWork_.value(actor,sessionWork_.value(actor));
    if (work.isEmpty()) {
        // A cold verdict is display-only until a new request or a verified
        // live turn explicitly restores the execution.
        const auto project = restoredFailureProjects_.value(actor);
        if (project.isEmpty()) return {};
        const auto member = roster_->FindSession(project,actor);
        const auto* sessions = dynamic_cast<const ISessionModule*>(roster_);
        if (!member || !sessions) return {};
        const auto& thread = member->threadId;
        const auto number = currentWork_.value(slot(project,actor,thread));
        const auto saved = workByProject_.value(project).value(number);
        const auto turn = sessions->Conversation(actor).lastTurnId;
        if (!number || turn.isEmpty() || turn != lastAttempt(saved) || saved["completed"] != false ||
            originRoots_.contains({project,actor,thread,saved["turnId"].toString()})) return {};
        const auto reason = AcceptanceFailure(project,actor,thread,turn);
        if (reason.isEmpty()) return {};
        return {{"next",reason}};
    }
    if (currentWork_.value(work["id"].toString()) != work.value("previousNumber").toInteger(work["number"].toInteger())) return {};
    const auto member = roster_->FindSession(work["project"].toString(),actor);
    if (!member || member->threadId != work["thread"].toString()) return {};
    auto progress = sessionSummary(work);
    progress["specRevision"] = work.value("workflow").toObject().value("specRevision");
    return progress;
}

bool CollaborationModule::SaveSessionWork(QJsonObject work, QString& error, bool activate) {
    const auto actor = work["actor"].toString();
    work["workflowSummary"] = sessionSummary(work);
    const QDir dir(QDir(projects_->DataDirectory()).filePath("session-work"));
    if (!dir.mkpath(".") || ProjectFileAccess::isLink(QFileInfo(dir.path()))) {
        error = QStringLiteral("无法建立会话任务记录目录。");
        return false;
    }
    const auto key = work["id"].toString(), project = work["project"].toString();
    const auto number = work["number"].toInteger();
    const auto previous = currentWork_.value(key);
    const auto path = dir.filePath(key+".json");
    if (ProjectFileAccess::isLink(QFileInfo(path)) || (!previous && QFileInfo::exists(path))) {
        error = QStringLiteral("原会话任务记录无法核对，未覆盖现有文件。");
        return false;
    }
    if (previous && previous != number) {
        const auto prior = workByProject_.value(project).value(previous);
        const QDir history(dir.filePath("history"));
        if (prior.isEmpty() || !history.mkpath(".") || ProjectFileAccess::isLink(QFileInfo(history.path()))) {
            error = QStringLiteral("无法归档上一份会话任务。");
            return false;
        }
        if (!AgentApp::StateFile::Save(history.filePath(archiveName(prior)),prior,error)) return false;
    }
    work["updatedMs"] = QDateTime::currentMSecsSinceEpoch();
    if (!AgentApp::StateFile::Save(path,work,error)) return false;
    IndexSessionWork(work,true);
    restoredFailureProjects_.remove(actor);
    preparingWork_.remove(actor);
    if (activate) sessionWork_[actor] = work;
    else sessionWork_.remove(actor);
    Notify(work["project"].toString(),0);
    return true;
}

bool CollaborationModule::BeginSessionWork(const QString& project, const QString& actor, const QString& thread,
                                            const QString& request, const QString& mode, bool follow,
                                            QJsonObject& binding, QString& error, int frozenSpecRevision,
                                            const QString& sourceTurn) {
    binding = {};
    error.clear();
    if (frozenSpecRevision < -1) {
        error = QStringLiteral("提交时绑定的项目规格修订无效。");
        return false;
    }
    const auto member = roster_->FindSession(project,actor);
    if (thread.isEmpty() || !member || member->threadId != thread) {
        error = QStringLiteral("无法绑定当前会话和项目。");
        return false;
    }
    const auto id = slot(project,actor,thread);
    const auto decision = TaskIntent::decide(request);
    const bool verification = mode != "explore" && decision.verificationOnly;
    const auto current = currentWork_.value(id);
    const auto source = directByTurn_.value({project,actor,thread,sourceTurn});
    // A follow-up after an ordinary turn must not pick up an older direct task
    // just because that task still occupies the thread's resumable slot.
    if (follow && (sourceTurn.trimmed().isEmpty() || source < 0 || (source && source != current) ||
                   (!source && (mode != "standard" || verification)))) {
        error = QStringLiteral("无法核对原始回合与当前任务的绑定，请从需求中选择要继续的任务。");
        return false;
    }
    if (decision.explanationOnly) {
        error = QStringLiteral("解释性追问不应启动或替换执行任务。");
        return false;
    }
    QJsonObject work;
    // Only a paused debug workflow accepts a new direction in place of a
    // standalone continuation. Other instructions start their own task.
    const bool redirect = !follow && !verification && (mode == "standard" || mode == "debug") &&
        current && source == current &&
        !decision.resumeReason.isEmpty() &&
        workByProject_.value(project).value(current)["workflow"].toObject()["stage"] == "escalated";
    if ((follow && source) || redirect) {
        const auto path = QDir(projects_->DataDirectory()).filePath("session-work/" + id + ".json");
        if (!AgentApp::StateFile::Load(path,work,error)) return false;
        // StateFile adds its own version on disk. Compare the actual goal,
        // authorization and evidence against the live slot, not the envelope.
        const auto indexed = workByProject_.value(project).value(current);
        if (!validWork(work) || work["id"] != id || work["actor"] != actor ||
            work["project"] != project || work["thread"] != thread || work["number"].toInteger() != current ||
            work.value("userRequest") != indexed["userRequest"] || work.value("workflow") != indexed["workflow"] ||
            work.value("completed") != indexed["completed"] || work.value("turnId") != indexed["turnId"] ||
            work.value("continuationTurns") != indexed["continuationTurns"] ||
            work.value("acceptanceFailures") != indexed["acceptanceFailures"] ||
            (work["turnId"] != sourceTurn && !work.value("continuationTurns").toArray().contains(sourceTurn)) ||
            (follow && work["userRequest"] != request)) {
            error = QStringLiteral("原任务与当前项目或会话不匹配，未复用记录。");
            return false;
        }
        const auto turn = work["turnId"].toString();
        const bool isolated = std::any_of(damagedTickets_.cbegin(),damagedTickets_.cend(),[&](const auto& damage) {
            return damage.project == project && damage.requester == actor && damage.thread == thread && damage.turn == turn;
        });
        if (isolated) {
            error = QStringLiteral("原任务的转交记录已隔离，请先修复工单再核对执行权限。");
            return false;
        }
        if (originRoots_.contains({project,actor,thread,turn})) {
            error = QStringLiteral("原任务已经转交职责会话，请在工单中核对进度。");
            return false;
        }
        if (work.value("completed").toBool()) {
            error = QStringLiteral("原任务已完成，请明确提出新的任务。");
            return false;
        }
        auto state = work.value("workflow").toObject();
        if (follow && ((verification && !WorkflowRules::verificationOnly(state)) ||
                       (mode != "standard" && mode != state["mode"]))) {
            error = QStringLiteral("继续的会话任务与原工作流权限不一致，未执行。");
            return false;
        } else if (state["stage"] == "escalated") {
            if (follow) {
                error = QStringLiteral("三次修复未通过，已暂停。请用“继续”并补充新的排查方向。");
                return false;
            }
            error = WorkflowRules::advance(state,"resume",{{"reason",decision.resumeReason}});
            if (!error.isEmpty()) return false;
            work["workflow"] = state;
        }
    }
    if (work.isEmpty() && (follow || (!verification && mode == "standard"))) {
        preparingWork_.remove(actor);
        restoredFailureProjects_.remove(actor);
        if (sessionWork_.remove(actor)) Notify(project,0);
        return true;
    }
    // A continuation keeps the original work's revision, including zero.
    // Resolve it before changing either the current slot or its archive.
    const int revision = work.isEmpty() ? frozenSpecRevision : work["workflow"].toObject()["specRevision"].toInt();
    QJsonObject spec;
    if (!AgentApp::ProjectSpecification::Load(*projects_,project,spec,error,revision)) return false;
    if (work.isEmpty()) {
        auto workflow = WorkflowRules::initial(verification ? QStringLiteral("standard") : mode);
        if (workflow.isEmpty()) {
            error = QStringLiteral("无法识别本轮会话的任务模式。");
            return false;
        }
        workflow["specRevision"] = spec.value("revision");
        workflow["verificationOnly"] = verification;
        // Keep IDs exactly representable in JSON and separate from the sequential dispatch counter.
        qint64 key;
        do {
            key = qint64(QRandomGenerator::system()->generate64() & ((quint64(1)<<51)-1)) + (qint64(1)<<51);
        } while (records_.contains(key) || workByProject_.value(project).contains(key) || QFileInfo::exists(TicketDirectory(project,key)));
        work = {{"number",key},{"id",id},{"project",project},{"actor",actor},{"thread",thread},
                {"userRequest",request},{"createdMs",QDateTime::currentMSecsSinceEpoch()},
                {"workflow",workflow},{"completed",false}};
    }
    // No durable slot changes until the native side confirms its turn.
    // The queue snapshots this object together with its submission ID.
    work["previousNumber"] = current;
    work["workflowSummary"] = sessionSummary(work);
    preparingWork_[actor] = work;
    binding = {{"number",work["number"]},{"id",id},{"sourceTurn",work.value("turnId").toString()},
               {"userRequest",work.value("userRequest")}};
    return true;
}

bool CollaborationModule::AdvanceSessionWork(const QString& actor, qint64 key, const QString& action,
                                             const QJsonObject& data, QString& error) {
    auto work = sessionWork_.value(actor);
    if (key <= 0 || work["number"].toInteger() != key ||
        !SessionProgress(actor)["workflow_actions"].toArray().contains(action)) {
        error = QStringLiteral("当前操作不能推进此会话任务。");
        return false;
    }
    auto state = work["workflow"].toObject();
    error = WorkflowRules::advance(state,action,data);
    if (!error.isEmpty()) return false;
    work["workflow"] = state;
    return SaveSessionWork(work,error);
}

void CollaborationModule::RecordAcceptanceFailure(QJsonObject work, QString& reason) {
    // A later successful retry must not erase the original host verdict.
    const auto turn = lastAttempt(work);
    if (turn.isEmpty() || reason.isEmpty() || work["completed"] != false ||
        sessionWork_.value(work["actor"].toString()) != work) return;
    rejectAttempt(work,reason);
    QString saveError;
    if (!SaveSessionWork(work,saveError)) reason += saveError;
}

bool CollaborationModule::InterruptSessionVerification(const QString& actor,qint64 number,
                                                         const QString& turn,QString& error) {
    error.clear();
    auto work = sessionWork_.value(actor);
    if (turn.isEmpty() || number <= 0 || work["number"].toInteger() != number ||
        work["completed"] != false || lastAttempt(work) != turn || work["verifyingTurn"] != turn) {
        error = QStringLiteral("待中断核验与当前任务或原生回合不一致。");
        return false;
    }
    rejectAttempt(work,verificationInterrupted());
    return SaveSessionWork(work,error);
}

void CollaborationModule::FinishSessionWork(const QString& actor, qint64 key, const QString& scratchDirectory,
                                            const QString& scratchDriveIdentity, std::function<bool()> current,
                                            std::function<void(QString)> done) {
    const CommandScratch::Target target{scratchDirectory,scratchDriveIdentity,projects_->DataDirectory()};
    auto work = sessionWork_.value(actor);
    const auto project = work["project"].toString();
    QString root, error;
    QStringList writable;
    AgentProject source;
    const auto turn = lastAttempt(work);
    if (!current() || key <= 0 || work["number"].toInteger() != key || turn.isEmpty() ||
        work["completed"] != false || work.contains("verifyingTurn") ||
        work.value("acceptanceFailures").toObject().contains(turn)) {
        done(QStringLiteral("当前任务身份已变化。"));
        return;
    }
    work["verifyingTurn"] = turn;
    if (!SaveSessionWork(work,error)) {
        done(error);
        return;
    }
    work = sessionWork_.value(actor);
    // A synchronous listener may have interrupted this exact verification.
    if (work["number"].toInteger() != key || work["verifyingTurn"] != turn) return;
    if (!current()) {
        if (!InterruptSessionVerification(actor,key,turn,error)) qWarning().noquote() << error;
        return;
    }
    if (!PrepareWorkspace(project,actor,key,root,writable,error) ||
        !SessionDirectories::boundProject(*projects_,project,source,error) || source.path != root) {
        if (error.isEmpty()) error = QStringLiteral("当前任务身份已变化。");
        if (current()) RecordAcceptanceFailure(work,error);
        done(error);
        return;
    }
    const auto dir = TicketDirectory(project,key);
    archives_.Post([work,source,dir,target] { return verifySession(work,dir,source,target); },
        [this,work,actor,dir,current=std::move(current),done=std::move(done)](QString reason) {
            if (!current()) {
                if (work == sessionWork_.value(actor)) {
                    QString error;
                    if (!InterruptSessionVerification(actor,work["number"].toInteger(),lastAttempt(work),error))
                        qWarning().noquote() << error;
                }
                return;
            }
            if (reason.isEmpty() && WorkflowRules::verificationOnly(work["workflow"].toObject()) &&
                !TicketBuildEvidence::settled(dir,1,reason) && reason.isEmpty())
                reason = QStringLiteral("当前测试尚未完成，请重新验证。");
            if (work != sessionWork_.value(actor)) {
                reason = QStringLiteral("核验期间任务状态已更新，请重新验证。");
            } else if (reason.isEmpty()) {
                auto finished = work;
                finished.remove("verifyingTurn");
                finished["completed"] = true;
                if (!SaveSessionWork(finished,reason)) RecordAcceptanceFailure(work,reason);
            } else {
                RecordAcceptanceFailure(work,reason);
            }
            done(reason);
        });
}

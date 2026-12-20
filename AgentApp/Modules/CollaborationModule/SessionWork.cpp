#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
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

namespace {
QString slot(const QString& project, const QString& actor, const QString& thread) {
    const auto name = QJsonDocument(QJsonArray{project,actor,thread}).toJson(QJsonDocument::Compact);
    return QUuid::createUuidV5(QUuid{},name).toString(QUuid::WithoutBraces);
}

QString archiveName(const QJsonObject& work) {
    return work["id"].toString() + "-" + QString::number(work["number"].toInteger()) + ".json";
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
    return !project.isEmpty() && !actor.isEmpty() && !thread.isEmpty() && work["id"] == slot(project,actor,thread)
        && work["number"].toInteger() > 0 && !work["userRequest"].toString().trimmed().isEmpty()
        && work["completed"].isBool() && workflow["specRevision"].toInt(-1) >= 0
        && workflow["verificationOnly"].isBool()
        && WorkflowRules::validStage(workflow)
        && (workflow["mode"] != "standard" || WorkflowRules::verificationOnly(workflow))
        && WorkflowRules::samePolicy(work["workflowSummary"].toObject(),sessionSummary(work));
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
    if (path.isEmpty() || !AgentApp::StateFile::Load(path,edits,error) || edits.contains("pending"))
        return QStringLiteral("无法确认项目文件改动，请检查写入结果。");
    const auto committed = edits["files"].toObject();
    QList<ChangeSetFile> files;
    for (auto it = committed.begin(); it != committed.end(); ++it) {
        const auto entry = it.value().toObject();
        if (entry["base"] != entry["committed"])
            files.append({it.key(),entry["committed"].toString()});
    }
    if (files.isEmpty()) return QStringLiteral("未找到本次任务的实际文件改动。");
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
            IndexSessionWork(work,current);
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
    for (const auto id : ids) tickets.append(records_.constFind(id).value());
    const auto work = workByProject_.value(project);
    sessionWork.reserve(work.size());
    for (auto row : work) {
        const auto member = roster_->FindSession(project,row["actor"].toString());
        row["current"] = member && member->threadId == row["thread"].toString() && !row["completed"].toBool()
            && currentWork_.value(row["id"].toString()) == row["number"].toInteger();
        sessionWork.append(row);
    }
    return true;
}

bool CollaborationModule::BindSessionTurn(const QString& project, const QString& actor, const QString& thread,
                                          qint64 number, const QString& turnId, QString& error) {
    error.clear();
    auto work = sessionWork_.value(actor);
    const auto member = roster_->FindSession(project,actor);
    if (!member || member->threadId != thread || thread.isEmpty() || turnId.trimmed().isEmpty() || number <= 0 ||
        currentWork_.value(slot(project,actor,thread)) != number ||
        work["project"] != project || work["actor"] != actor || work["thread"] != thread ||
        work["number"].toInteger() != number || work["completed"].toBool()) {
        error = QStringLiteral("当前回合与会话任务的项目、会话、线程或工作编号不匹配。");
        return false;
    }
    const QStringList origin{project,actor,thread,turnId};
    const auto existing = directByTurn_.value(origin);
    if (existing == number) return true;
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
    return SaveSessionWork(work,error);
}

QJsonObject CollaborationModule::SessionProgress(const QString& actor) const {
    const auto work = sessionWork_.value(actor);
    if (work.isEmpty() || currentWork_.value(work["id"].toString()) != work["number"].toInteger()) return {};
    const auto member = roster_->FindSession(work["project"].toString(),actor);
    if (!member || member->threadId != work["thread"].toString()) return {};
    auto progress = sessionSummary(work);
    progress["specRevision"] = work.value("workflow").toObject().value("specRevision");
    return progress;
}

bool CollaborationModule::SaveSessionWork(QJsonObject work, QString& error) {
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
    sessionWork_[actor] = work;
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
    const bool verification = mode != "explore" && TaskIntent::verificationOnly(request);
    const auto current = currentWork_.value(id);
    const auto source = directByTurn_.value({project,actor,thread,sourceTurn});
    // A follow-up after an ordinary turn must not pick up an older direct task
    // just because that task still occupies the thread's resumable slot.
    if (follow && (sourceTurn.trimmed().isEmpty() || source < 0 || (source && source != current) ||
                   (!source && (mode != "standard" || verification)))) {
        error = QStringLiteral("无法核对原始回合与当前任务的绑定，请从需求中选择要继续的任务。");
        return false;
    }
    if (TaskIntent::explanationOnly(request)) {
        error = QStringLiteral("解释性追问不应启动或替换执行任务。");
        return false;
    }
    QJsonObject work;
    // Only a paused debug workflow accepts a new direction in place of a
    // standalone continuation. Other instructions start their own task.
    const bool redirect = !follow && !verification && (mode == "standard" || mode == "debug") &&
        current && source == current &&
        request.trimmed().startsWith(QStringLiteral("继续")) &&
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
            (work["turnId"] != sourceTurn && !work.value("continuationTurns").toArray().contains(sourceTurn)) ||
            (follow && work["userRequest"] != request)) {
            error = QStringLiteral("原任务与当前项目或会话不匹配，未复用记录。");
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
            error = WorkflowRules::advance(state,"resume",{{"reason",request.trimmed().mid(2).trimmed()}});
            if (!error.isEmpty()) return false;
            work["workflow"] = state;
        }
    }
    if (work.isEmpty() && (follow || (!verification && mode == "standard"))) {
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
    if (!SaveSessionWork(work,error)) return false;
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

void CollaborationModule::FinishSessionWork(const QString& actor, qint64 key, const QString& scratchDirectory,
                                            const QString& scratchDriveIdentity, std::function<bool()> current,
                                            std::function<void(QString)> done) {
    const CommandScratch::Target target{scratchDirectory,scratchDriveIdentity,projects_->DataDirectory()};
    const auto work = sessionWork_.value(actor);
    const auto project = work["project"].toString();
    QString root, error;
    QStringList writable;
    AgentProject source;
    if (key <= 0 || work["number"].toInteger() != key ||
        !PrepareWorkspace(project,actor,key,root,writable,error) ||
        !SessionDirectories::boundProject(*projects_,project,source,error) || source.path != root) {
        done(error.isEmpty() ? QStringLiteral("当前任务身份已变化。") : error);
        return;
    }
    const auto dir = TicketDirectory(project,key);
    archives_.Post([work,source,dir,target] { return verifySession(work,dir,source,target); },
        [this,work,actor,dir,current=std::move(current),done=std::move(done)](QString reason) {
            if (!current()) return;
            if (reason.isEmpty() && WorkflowRules::verificationOnly(work["workflow"].toObject()) &&
                !TicketBuildEvidence::settled(dir,1,reason) && reason.isEmpty())
                reason = QStringLiteral("当前测试尚未完成，请重新验证。");
            if (work != sessionWork_.value(actor)) {
                reason = QStringLiteral("核验期间任务状态已更新，请重新验证。");
            } else if (reason.isEmpty()) {
                auto finished = work;
                finished["completed"] = true;
                SaveSessionWork(finished,reason);
            } else if (work["workflow"].toObject().value("stage") == "ready") {
                // A stale candidate must not look verified in the UI or on the next turn.
                auto pending = work;
                auto state = work["workflow"].toObject();
                WorkflowRules::returned(state);
                if (WorkflowRules::verificationOnly(state)) state.remove("integrationChecks");
                pending["workflow"] = state;
                QString saveError;
                if (!SaveSessionWork(pending,saveError)) reason += saveError;
            }
            done(reason);
        });
}

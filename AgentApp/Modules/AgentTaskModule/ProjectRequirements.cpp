#include "AgentTaskModule.h"
#include "RequirementIndex.h"
#include "RequirementProjection.h"
#include "IChangeSetModule.h"
#include "IDispatchWorkspace.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ISessionRoster.h"
#include "../Shared/CommandScratch.h"
#include "../Shared/DeliveryContract.h"
#include "../Shared/ProjectSpecification.h"
#include "../Shared/RequirementWorkspace.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/WorkflowRules.h"
#include <QDateTime>
#include <QJsonArray>
#include <QSet>
#include <algorithm>
#include <utility>

namespace {
bool fail(QString& error, const QString& reason) {
    error = reason;
    return false;
}

QJsonObject unknown(const QString& reason) {
    return {{"workspaceStatus","unknown"},{"workspaceReason",reason}};
}

QString acceptanceError(const QJsonObject& row, const QString& expected,
                        const QJsonArray& checked, bool confirm) {
    if (expected.isEmpty() || row["candidateId"] != expected || (confirm && row["needsConfirmation"] != true))
        return QStringLiteral("需求尚未通过验证、候选已变化或无需确认，请刷新后核对。");
    if (confirm && (checked.isEmpty() || checked != row["specCriteria"].toArray()))
        return QStringLiteral("请按当前顺序逐项核对全部验收条件后再确认。");
    if (!confirm && !checked.isEmpty()) return QStringLiteral("预览工作区时不能提交验收条件。");
    return {};
}

// Called only for explicit acceptance, after the current candidate, signatures
// and criteria have been checked. Files verifies the archive's content address.
QString checkDeliveries(const RequirementGroup& group, const IChangeSetModule* changes) {
    for (const auto& ticket : group.tickets) {
        if (group.withdrawn.contains(ticket.number)) continue;
        if (ticket.status != "signed" || ticket.history.size() < 2)
            return QStringLiteral("工单 #%1 尚无有效签收记录。").arg(ticket.number);
        const auto& delivery = ticket.history.at(ticket.history.size() - 2);
        if (delivery.paths.isEmpty()) continue;
        if (!changes) return QStringLiteral("无法读取交付快照，请检查快照服务。");
        QString error;
        const auto files = changes->Files(ticket.projectId,delivery.snapshotId,error);
        if (error.isEmpty()) error = DeliveryContract::checkSnapshot(ticket.workflow,delivery.paths,files);
        if (!error.isEmpty()) return QStringLiteral("工单 #%1 · ").arg(ticket.number) + error;
        if (!ticket.workflow.contains("deliveryContract")) {
            QSet<QString> paths;
            for (const auto& file : files) paths.insert(file.path);
            if (paths.size() != delivery.paths.size() ||
                paths != QSet<QString>(delivery.paths.cbegin(),delivery.paths.cend()))
                return QStringLiteral("工单 #%1 的快照与当前交付附件不一致。").arg(ticket.number);
        }
    }
    return {};
}

// Detached values only. No project, session or collaboration object can be
// called from the worker. A candidate digest does not include local paths.
struct WorkspacePlan {
    QString root;
    QString rootDriveIdentity;
    CommandScratch::Target target;
    bool required = false;
    QList<RequirementWorkspace::Input> inputs;

    bool matches(const WorkspacePlan& other) const {
        if (root != other.root || !SessionDirectories::samePath(rootDriveIdentity,other.rootDriveIdentity) ||
            !SessionDirectories::samePath(target.directory,other.target.directory) ||
            !SessionDirectories::samePath(target.driveIdentity,other.target.driveIdentity) ||
            !SessionDirectories::samePath(target.dataDirectory,other.target.dataDirectory) ||
            required != other.required || inputs.size() != other.inputs.size()) return false;
        for (qsizetype i = 0; i < inputs.size(); ++i) {
            const auto& a = inputs.at(i);
            const auto& b = other.inputs.at(i);
            if (a.directory != b.directory || a.check != b.check || a.ticket.projectId != b.ticket.projectId ||
                a.ticket.number != b.ticket.number || a.ticket.responderId != b.ticket.responderId ||
                a.ticket.revision != b.ticket.revision || a.ticket.workflow != b.ticket.workflow) return false;
        }
        return true;
    }
};

// Filenames are derived only from host-computed digests. A confirmation can
// never be carried across projects, work slots, or accepted delivery versions.
bool confirmation(const IProjectModule& projects, const QString& project, const QString& id,
                  const QString& candidate, const QJsonArray& criteria, bool save, bool& confirmed, QString& error) {
    confirmed = false;
    const QDir dir(QDir(projects.DataDirectory()).filePath("requirement-confirmations"));
    if (ProjectFileAccess::isLink(QFileInfo(dir.path())) || (save && !dir.mkpath(".")))
        return fail(error, QStringLiteral("无法访问需求验收记录目录。"));
    if (!save && !dir.exists()) return true;
    ProjectFileAccess::Directory anchor(dir.path());
    const auto path = dir.filePath(candidate + ".json");
    if (anchor.resolved != dir.path() || ProjectFileAccess::isLink(QFileInfo(path)))
        return fail(error, QStringLiteral("需求验收记录位置异常。"));
    if (save) {
        return AgentApp::StateFile::Save(path, {{"projectId",project},{"requirementId",id},
            {"candidateId",candidate},{"checkedCriteria",criteria},{"confirmedMs",QDateTime::currentMSecsSinceEpoch()}}, error);
    }
    if (!QFileInfo::exists(path)) return true;
    QJsonObject record;
    if (!AgentApp::StateFile::Load(path, record, error)) return false;
    if (record["projectId"] != project || record["requirementId"] != id ||
        record["candidateId"] != candidate || record["checkedCriteria"].toArray() != criteria ||
        record["confirmedMs"].toInteger() <= 0)
        return fail(error, QStringLiteral("验收记录与当前项目或候选版本不一致。"));
    confirmed = true;
    return true;
}

// One read per distinct frozen revision on this page. In particular, never
// substitute today's specification for a missing historical revision.
class Page {
public:
    Page(const IProjectModule& projects, const QString& project, const ISessionRoster* roster,
         const IProjectExecutionModule* execution, const ICollaborationModule* collaboration)
        : projects_(projects), project_(project), roster_(roster), collaboration_(collaboration) {
        if (execution) {
            for (const auto& work : execution->Work(project)) {
                busy_.insert(work.owner);
                busy_.insert(work.actor);
            }
        }
    }

    QJsonObject item(const RequirementGroup& group, WorkspacePlan* plan = nullptr) {
        const auto& work = group.work;
        const auto state = work.isEmpty() ? group.tickets.first().workflow : work["workflow"].toObject();
        const auto revision = state["specRevision"].toInt(-1);
        QString error;
        if (revision > 0 && !specs_.contains(revision)) {
            QJsonObject value;
            if (AgentApp::ProjectSpecification::Load(projects_, project_, value, error, revision))
                specs_.insert(revision, value);
        }
        bool current = false, coordinating = false;
        if (roster_ && work["current"].toBool() && !work["completed"].toBool() && group.tickets.isEmpty()) {
            const auto member = roster_->FindSession(project_, group.sessionId);
            current = member && member->threadId == group.threadId;
            if (current && member->parentSessionId.isEmpty()) {
                const auto* sessions = dynamic_cast<const ISessionModule*>(roster_);
                if (!sessions) current = false;
                else {
                    const auto members = sessions->Sessions(project_);
                    coordinating = std::any_of(members.cbegin(),members.cend(),[&](const auto& actor) {
                        return actor.parentSessionId == group.sessionId;
                    });
                }
            }
        }
        QMap<qint64,QJsonObject> accepted;
        auto row = ProjectRequirement(group, project_, specs_.value(revision), current,
                                      busy_.contains(group.sessionId), collaboration_, plan ? &accepted : nullptr);
        if (row.value("status") != "blocked" && row.value("candidateId").toString().isEmpty()) {
            const auto reason = dispatchBlocker(group);
            if (!reason.isEmpty()) {
                row["status"] = "blocked";
                row["reason"] = reason;
                row["canResume"] = false;
            }
        }
        if (coordinating) {
            row["canResume"] = false;
            row["status"] = "blocked";
            row["reason"] = QStringLiteral("项目已有职责会话，主会话负责协调和验收。请将实施任务派给职责会话。");
        }
        if (plan) {
            plan->required = row.value("workspaceRequired").toBool();
            const auto* workspace = dynamic_cast<const IDispatchWorkspace*>(collaboration_);
            const auto add = [&](qint64 number, const QString& actor, int executionRevision,
                                 const QJsonObject& check, const QJsonObject& workflow) {
                CollaborationRequest execution;
                execution.projectId = project_;
                execution.number = number;
                execution.responderId = actor;
                execution.revision = executionRevision;
                execution.workflow = workflow;
                const auto directory = workspace ? workspace->TicketDirectory(project_,number) : QString{};
                plan->inputs.append(RequirementWorkspace::Input{execution,directory,check});
            };
            const auto direct = work["workflow"].toObject();
            const auto build = direct.value("build").toObject();
            if (!build.isEmpty()) add(work["number"].toInteger(),group.sessionId,1,build,direct);
            for (const auto& ticket : group.tickets) {
                const auto check = accepted.constFind(ticket.number);
                if (check == accepted.cend()) continue;
                // TicketBuildEvidence::load needs the frozen contract and
                // execution journal to authenticate the private manifest.
                add(ticket.number,ticket.responderId,ticket.revision - 2,*check,
                    WorkflowRules::requiresBuild(ticket.workflow) ? ticket.workflow : QJsonObject{});
            }
        }
        if (error.isEmpty() && row.value("needsConfirmation").toBool()) {
            bool confirmed = false;
            if (confirmation(projects_, project_, group.id, row.value("candidateId").toString(),
                             row.value("specCriteria").toArray(), false, confirmed, error)
                && confirmed) {
                row["needsConfirmation"] = false;
                row["status"] = "completed";
                row["reason"] = QString{};
                auto evidence = row.value("evidence").toArray();
                evidence.append(QStringLiteral("用户已确认本候选版本的全部验收条件。"));
                row["evidence"] = evidence;
            }
        }
        if (!error.isEmpty()) {
            row["status"] = "blocked";
            row["reason"] = error;
            row["canResume"] = false;
            row["needsConfirmation"] = false;
            row["candidateId"] = QString{};
        }
        return row;
    }

private:
    // A dispatch can stop or resume without a change to the signed ledger.
    // Read it once per owner on this page, never cache it in RequirementIndex.
    QString dispatchBlocker(const RequirementGroup& group) {
        const auto* sessions = dynamic_cast<const ISessionModule*>(roster_);
        if (!sessions) return {};
        for (const auto& ticket : group.tickets) {
            if (group.withdrawn.contains(ticket.number)) continue;
            const bool review = ticket.status == "delivered";
            if (!review && ticket.status != "accepted" && ticket.status != "returned") continue;
            const auto& owner = review ? ticket.requesterId : ticket.responderId;
            if (!stopped_.contains(owner)) {
                auto& jobs = stopped_[owner];
                if (roster_->FindSession(project_,owner))
                    for (const auto& job : sessions->CollaborationWork(owner))
                        if (job.phase == "blocked") jobs.insert(job.number,job);
            }
            const auto& jobs = stopped_[owner];
            const auto job = jobs.constFind(ticket.number);
            if (job == jobs.cend() || job->revision != ticket.revision ||
                job->kind != (review ? "review" : "execute")) continue;
            const auto label = review ? QStringLiteral("工单 #%1 验收受阻。") : QStringLiteral("工单 #%1 执行受阻。");
            return label.arg(ticket.number) + job->detail;
        }
        return {};
    }

    const IProjectModule& projects_;
    const QString project_;
    const ISessionRoster* roster_;
    const ICollaborationModule* collaboration_;
    QSet<QString> busy_;
    QHash<int,QJsonObject> specs_;
    QHash<QString,QHash<qint64,AgentCollaborationWork>> stopped_;
};
}

bool AgentTaskModule::ProjectSpec(const QString& project, QJsonObject& spec, QString& error) const {
    return AgentApp::ProjectSpecification::Load(*projects_, project, spec, error);
}

bool AgentTaskModule::SaveProjectSpec(const QString& project, int revision, const QJsonObject& values,
                                      QJsonObject& saved, QString& error) {
    return AgentApp::ProjectSpecification::Save(*projects_, project, revision, values, saved, error);
}

std::shared_ptr<const RequirementIndex> AgentTaskModule::Requirements(const QString& project, QString& error) const {
    const auto* facts = dynamic_cast<const ICollaborationFacts*>(collaboration_);
    if (!facts) {
        error = QStringLiteral("无法取得项目工单和直接任务记录。");
        return {};
    }
    const auto projects = projects_->Projects();
    if (project.isEmpty() || std::none_of(projects.cbegin(), projects.cend(),
        [&](const auto& p) { return p.id == project; })) {
        error = QStringLiteral("找不到该项目，无法读取需求。");
        return {};
    }
    if (const auto cached = requirements_.value(project)) return cached;
    auto index = std::make_shared<RequirementIndex>();
    if (!index->Build(*facts, project, error)) return {};
    if (factsSubscription_) requirements_.insert(project, index);
    return index;
}

bool AgentTaskModule::RequirementPage(const QString& project, int offset, int limit,
                                      QJsonObject& page, QString& error) const {
    page = {};
    error.clear();
    if (offset < 0 || limit < 1 || limit > 100)
        return fail(error, QStringLiteral("需求起始位置不能为负，每次可读取 1 至 100 条。"));
    const auto index = Requirements(project, error);
    if (!index) return false;
    Page view(*projects_, project, roster_, execution_, collaboration_);
    QJsonArray items;
    for (qsizetype i = offset; i < index->groups.size() && items.size() < limit; ++i)
        items.append(view.item(index->groups.at(i)));
    page = {{"items",items},{"total",index->groups.size()}};
    return true;
}

std::shared_ptr<const RequirementGroup> AgentTaskModule::FindRequirement(
        const QString& project, const QString& id, QString& error) const {
    error.clear();
    const auto index = Requirements(project, error);
    if (!index) return {};
    const auto position = index->positions.value(id, -1);
    if (position < 0) {
        error = QStringLiteral("当前项目没有这条需求，请刷新列表。");
        return {};
    }
    return {index, &index->groups.at(position)};
}

bool AgentTaskModule::Requirement(const QString& project, const QString& id,
                                  QJsonObject& item, QString& error) const {
    item = {};
    const auto group = FindRequirement(project,id,error);
    if (!group) return false;
    Page view(*projects_, project, roster_, execution_, collaboration_);
    item = view.item(*group);
    return true;
}

bool AgentTaskModule::ConfirmCriteria(const QString& project, const QString& id,
                                      const QString& expected, const QJsonArray& checkedCriteria, QString& error) {
    // Do not trust the view's prior page, its status or any caller-supplied proof.
    requirements_.remove(project);
    const auto group = FindRequirement(project,id,error);
    if (!group) return false;
    Page view(*projects_,project,roster_,execution_,collaboration_);
    const auto row = view.item(*group);
    error = acceptanceError(row,expected,checkedCriteria,true);
    if (!error.isEmpty()) return false;
    if (row["workspaceRequired"].toBool(true))
        return fail(error, QStringLiteral("此需求须重新核对工作区源码后才能确认。"));
    error = checkDeliveries(*group,changes_);
    if (!error.isEmpty()) return false;
    bool confirmed = false;
    return confirmation(*projects_,project,id,expected,checkedCriteria,true,confirmed,error);
}

void AgentTaskModule::CheckWorkspace(const QString& project, const QString& id, const QString& expected,
                                     const QJsonArray& checkedCriteria, bool confirm, WorkspaceCallback done) {
    if (!done) return;
    // Share only pending previews. A refresh after completion or any explicit
    // confirmation must sample the source again, even for the same candidate.
    if (!confirm && checkedCriteria.isEmpty()) {
        const QStringList key{project,id,expected};
        auto& waiting = workspacePreviews_[key];
        waiting.append(std::move(done));
        if (waiting.size() > 1) return;
        done = [this,key](const QJsonObject& result) {
            const auto callbacks = workspacePreviews_.take(key);
            for (const auto& callback : callbacks) callback(result);
        };
    }
    const auto freeze = [this,project,id,expected,checkedCriteria,confirm](WorkspacePlan& plan, bool returning) -> QString {
        QString error;
        const auto group = FindRequirement(project,id,error);
        if (!group) return error.isEmpty() ? QStringLiteral("无法读取当前项目的需求记录。") : error;
        Page view(*projects_,project,roster_,execution_,collaboration_);
        const auto row = view.item(*group,&plan);
        error = acceptanceError(row,expected,checkedCriteria,confirm);
        if (!error.isEmpty()) return error;
        if (confirm && returning) {
            error = checkDeliveries(*group,changes_);
            if (!error.isEmpty()) return error;
        }
        if (plan.required != !plan.inputs.isEmpty())
            return QStringLiteral("无法确定此需求的构建输入，请核对原始验收记录。");
        // Only a new source check may establish a binding. A queued result
        // may compare the stored grant, never issue one for a reassigned drive.
        AgentProject source;
        if (plan.required && !returning) {
            if (!SessionDirectories::boundProject(*projects_,project,source,error))
                return error.isEmpty() ? QStringLiteral("无法核对当前项目的驱动器绑定。") : error;
            const auto output = source.outputDirectory;
            if (source.driveIdentityFor(output).isNull() &&
                !projects_->BindProjectDirectory(project,output,source,error))
                return error.isEmpty() ? QStringLiteral("无法核对项目输出目录的驱动器绑定。") : error;
        } else {
            for (const auto& p : projects_->Projects()) if (p.id == project) { source = p; break; }
        }
        if (source.id != project || (plan.required && source.rootDriveIdentity.isNull()))
            return QStringLiteral("项目驱动器绑定已变化，请重新核对。");
        plan.root = source.path;
        plan.rootDriveIdentity = source.rootDriveIdentity;
        if (plan.required) {
            plan.target = {source.outputDirectory,source.driveIdentityFor(source.outputDirectory),projects_->DataDirectory()};
            if (plan.target.directory.isEmpty() || plan.target.driveIdentity.isNull())
                return QStringLiteral("缺少已绑定的项目输出目录，请重新核对。");
            if (!QDir::isAbsolutePath(plan.target.dataDirectory))
                return QStringLiteral("无法确定工作区核对所需的私有数据目录。");
        }
        return {};
    };

    if (confirm) requirements_.remove(project);
    WorkspacePlan plan;
    const auto error = freeze(plan,false);
    workspaceChecks_.Post([plan,error] {
        if (!error.isEmpty()) return unknown(error);
        return RequirementWorkspace::verify(plan.root,plan.inputs,plan.rootDriveIdentity,plan.target);
    }, [this,project,id,expected,checkedCriteria,confirm,done=std::move(done),freeze,plan](QJsonObject result) {
        bool confirmed = false;
        if (result.value("workspaceStatus") != "unknown") {
            // A source scan can outlive a sign-off, a project relocation or
            // another confirmation. Reconstruct the target on the owner thread.
            // Previews reuse the subscription-invalidated project index.
            // Confirmation always reads fresh facts before persisting.
            if (confirm) requirements_.remove(project);
            WorkspacePlan current;
            auto reason = freeze(current,true);
            if (!reason.isEmpty() || !current.matches(plan)) {
                result = unknown(reason.isEmpty() ? QStringLiteral("项目路径或验收依据已变更，请重新核对。") : reason);
            } else if (confirm && result.value("workspaceStatus") == (plan.required ? "current" : "not_applicable")) {
                bool previous = false;
                if (!plan.required || SessionDirectories::checkRoot(plan.root,
                        ProjectFileAccess::DriveBinding::forPath(plan.root),plan.rootDriveIdentity,reason))
                    confirmed = confirmation(*projects_,project,id,expected,checkedCriteria,true,previous,reason);
                if (!confirmed) result = unknown(reason);
            }
        }
        result["candidateId"] = expected;
        result["confirmed"] = confirmed;
        done(result);
    });
}

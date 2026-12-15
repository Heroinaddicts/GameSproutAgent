#include "AgentTaskModule.h"
#include "RequirementIndex.h"
#include "RequirementProjection.h"
#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionRoster.h"
#include "../Shared/ProjectSpecification.h"
#include <QDateTime>
#include <QJsonArray>
#include <QSet>
#include <algorithm>

namespace {
bool fail(QString& error, const QString& reason) {
    error = reason;
    return false;
}

// Filenames are derived only from host-computed digests. A confirmation can
// never be carried across projects, work slots, or accepted delivery versions.
bool confirmation(const IProjectModule& projects, const QString& project, const QString& id,
                  const QString& candidate, bool save, bool& confirmed, QString& error) {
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
            {"candidateId",candidate},{"confirmedMs",QDateTime::currentMSecsSinceEpoch()}}, error);
    }
    if (!QFileInfo::exists(path)) return true;
    QJsonObject record;
    if (!AgentApp::StateFile::Load(path, record, error)) return false;
    if (record["projectId"] != project || record["requirementId"] != id ||
        record["candidateId"] != candidate || record["confirmedMs"].toInteger() <= 0)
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
        for (const auto& p : projects.Projects()) if (p.id == project) root_ = p.path;
        if (execution) {
            for (const auto& work : execution->Work(project)) {
                busy_.insert(work.owner);
                busy_.insert(work.actor);
            }
        }
    }

    QJsonObject item(const RequirementGroup& group) {
        const auto& work = group.work;
        const auto state = work.isEmpty() ? group.tickets.first().workflow : work["workflow"].toObject();
        const auto revision = state["specRevision"].toInt(-1);
        QString error;
        if (revision > 0 && !specs_.contains(revision)) {
            QJsonObject value;
            if (AgentApp::ProjectSpecification::Load(projects_, project_, value, error, revision))
                specs_.insert(revision, value);
        }
        bool current = false;
        if (roster_ && work["current"].toBool() && !work["completed"].toBool() && group.tickets.isEmpty()) {
            const auto member = roster_->FindSession(project_, group.sessionId);
            current = member && member->threadId == group.threadId;
        }
        auto row = ProjectRequirement(group, project_, specs_.value(revision), current,
                                      busy_.contains(group.sessionId), collaboration_, root_);
        if (error.isEmpty() && row.value("needsConfirmation").toBool()) {
            bool confirmed = false;
            if (confirmation(projects_, project_, group.id, row.value("candidateId").toString(), false, confirmed, error)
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
    const IProjectModule& projects_;
    const QString project_;
    QString root_;
    const ISessionRoster* roster_;
    const ICollaborationModule* collaboration_;
    QSet<QString> busy_;
    QHash<int,QJsonObject> specs_;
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

bool AgentTaskModule::Requirement(const QString& project, const QString& id,
                                  QJsonObject& item, QString& error) const {
    item = {};
    error.clear();
    const auto index = Requirements(project, error);
    if (!index) return false;
    const auto position = index->positions.value(id, -1);
    if (position < 0) return fail(error, QStringLiteral("当前项目没有这条需求，请刷新列表。"));
    Page view(*projects_, project, roster_, execution_, collaboration_);
    item = view.item(index->groups.at(position));
    return true;
}

bool AgentTaskModule::ConfirmCriteria(const QString& project, const QString& id,
                                      const QString& expected, QString& error) {
    // Do not trust the view's prior page, its status or any caller-supplied proof.
    requirements_.remove(project);
    QJsonObject row;
    if (!Requirement(project, id, row, error)) return false;
    if (expected.isEmpty() || row["candidateId"] != expected || !row["needsConfirmation"].toBool())
        return fail(error, QStringLiteral("需求尚未通过验证、候选已变化或无需确认，请刷新后核对。"));
    bool confirmed = false;
    return confirmation(*projects_, project, id, row.value("candidateId").toString(), true, confirmed, error);
}

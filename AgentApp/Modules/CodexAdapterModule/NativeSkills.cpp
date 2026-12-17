#include "CodexAdapterModule.h"
#include "../Shared/SessionDirectories.h"

#include <QDir>
#include <QJsonArray>
#include <utility>

// Constructed only from an enabled entry returned by Codex. The UI and the
// session queue can keep a choice alive but never supply a filesystem path.
struct INativeSkills::Binding {
    QString project, session, thread, cwd, name, path;
};

namespace {
QString changedDirectory() {
    return QStringLiteral("会话或工作目录已变化，请重新选择技能。");
}

QList<INativeSkills::Skill> enabledSkills(const QJsonObject& result, const AgentSession& owner,
                                        const NativeWorkspace& workspace, QString& error) {
    const auto data = result.value("data").toArray();
    const auto entry = data.size() == 1 ? data.first().toObject() : QJsonObject{};
    const auto cwd = workspace.roots.first();
    if (workspace.logical(entry.value("cwd").toString()) != cwd || !entry.value("skills").isArray()) {
        error = QStringLiteral("无法核对当前工作目录的技能列表。");
        return {};
    }
    QHash<QString, int> counts;
    const auto skills = entry.value("skills").toArray();
    for (const auto value : skills) {
        const auto skill = value.toObject();
        if (skill.value("enabled").toBool()) ++counts[skill.value("name").toString()];
    }
    QList<INativeSkills::Skill> unique;
    for (const auto value : skills) {
        const auto skill = value.toObject();
        const auto name = skill.value("name").toString();
        const auto path = skill.value("path").toString();
        if (!skill.value("enabled").toBool() || counts.value(name) != 1 || name.isEmpty() || name != name.simplified() ||
            !QDir::isAbsolutePath(path) || path.startsWith(':')) continue;
        auto label = skill.value("interface").toObject().value("shortDescription").toString();
        if (label.isEmpty()) label = skill.value("shortDescription").toString();
        if (label.isEmpty()) label = skill.value("description").toString();
        auto binding = std::make_shared<const INativeSkills::Binding>(
            INativeSkills::Binding{owner.projectId, owner.id, owner.threadId, cwd, name, path});
        unique.append({name, label.simplified(), std::move(binding)});
    }
    if (unique.isEmpty() && !entry.value("errors").toArray().isEmpty())
        error = QStringLiteral("无法加载此工作目录的技能，请检查技能配置后重试。");
    return unique;
}
}

bool CodexAdapterModule::CurrentSkillOwner(const AgentSession& owner) const {
    if (owner.id.isEmpty() || owner.projectId != projects_->ActiveProjectId() ||
        productSessions_->ActiveSessionId(owner.projectId) != owner.id) return false;
    const auto live = ProductSession(owner.id);
    return owner.id == live.id && owner.projectId == live.projectId &&
           owner.threadId == live.threadId && owner.relativeDirectories == live.relativeDirectories;
}

void CodexAdapterModule::ListSkills(const QString& sessionId, INativeSkills::Callback done) {
    if (!done) return;
    const auto owner = ProductSession(sessionId);
    if (owner.id != sessionId || !CurrentSkillOwner(owner)) {
        done({}, changedDirectory());
        return;
    }
    // New conversations have no thread until the first send. Resolve the same
    // authorised cwd without opening a thread, requesting a model or reading skills.
    AgentProject project;
    QString error;
    if (!SessionDirectories::boundProject(*projects_, owner.projectId, project, error)) {
        done({},error);
        return;
    }
    workspaceChecks_.Post([project,owner] {
        return NativeWorkspace::check(project,owner,false);
    }, [this, owner, done=std::move(done)](NativeWorkspace workspace) mutable {
        if (!workspace.current(*projects_,owner) || !CurrentSkillOwner(owner)) {
            done({}, changedDirectory());
            return;
        }
        const auto id = ++nextSkillRequest_;
        skillRequests_.insert(id, {owner, std::move(workspace), std::move(done)});
        if (ready_) RequestSkillCatalog(id);
        else EnsureNativeConnection();
    });
}

void CodexAdapterModule::FinishSkillConnection(bool connected) {
    const auto pending = skillRequests_.keys();
    for (const auto id : pending) {
        if (connected) RequestSkillCatalog(id);
        else if (auto request = skillRequests_.take(id); request.done)
            request.done({}, QStringLiteral("原生连接已断开，请重新获取技能。"));
    }
}

void CodexAdapterModule::RequestSkillCatalog(quint64 id) {
    const auto pending = skillRequests_.constFind(id);
    if (pending == skillRequests_.cend()) return;
    if (!CurrentSkillOwner(pending->owner) || !pending->workspace.current(*projects_,pending->owner)) {
        skillRequests_.take(id).done({}, changedDirectory());
        return;
    }
    Request("skills/list", {{"cwds", QJsonArray{pending->workspace.roots.first()}}},
        [this, id](const QJsonObject& result, const QString& rpcError) {
            const auto request = skillRequests_.take(id);
            if (!request.done) return;
            if (!ready_ || !CurrentSkillOwner(request.owner) || !request.workspace.current(*projects_,request.owner)) {
                request.done({}, changedDirectory());
                return;
            }
            if (!rpcError.isEmpty()) {
                request.done({}, QStringLiteral("获取技能列表失败，请稍后重试。"));
                return;
            }
            QString error;
            const auto skills = enabledSkills(result, request.owner, request.workspace, error);
            request.done(skills, error);
        }, 10000);
}

bool CodexAdapterModule::BindNativeSkills(const QString& sessionId, const QStringList& roots,
                                          const INativeSkills::Selection& skills, QJsonArray& input,
                                          QString& error) const {
    input = {};
    if (skills.isEmpty()) return true;

    // A choice may predate the first thread/start. Once a thread exists a
    // choice cannot migrate to a replacement thread, actor or workspace.
    const auto owner = ProductSession(sessionId);
    const auto cwd = roots.value(0);
    QHash<QString, QString> selected;
    QJsonArray bound;
    for (const auto& skill : skills) {
        if (!skill || owner.id != sessionId || owner.projectId != skill->project || skill->session != sessionId ||
            cwd.isEmpty() || cwd != skill->cwd || owner.threadId.isEmpty() ||
            (!skill->thread.isEmpty() && skill->thread != owner.threadId) ||
            sessionByThread_.value(owner.threadId) != sessionId) {
            error = changedDirectory();
            return false;
        }
        if (selected.contains(skill->name)) {
            if (selected.value(skill->name) == skill->path) continue;
            error = QStringLiteral("同名技能指向不同位置，请重新选择。");
            return false;
        }
        selected.insert(skill->name, skill->path);
        bound.append(QJsonObject{{"type", "skill"}, {"name", skill->name}, {"path", skill->path}});
    }
    input = std::move(bound);
    return true;
}

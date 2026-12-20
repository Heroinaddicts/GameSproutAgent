#include "CodexAdapterModule.h"
#include "../Shared/SessionDirectories.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <algorithm>
#include <QJsonDocument>
#include <QRegularExpression>
#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif
#include <QJsonArray>
#include <utility>

// A stored binding is only a reference. A fresh enabled native entry must
// match the entire binding before its path can be submitted.
struct INativeSkills::Binding {
    QString project, session, thread, cwd, name, path, fingerprint;
};

namespace {
// Only inspect paths in a fresh native catalog. Never open paths supplied by
// a saved draft. A same-name replacement or an in-place edit invalidates it.
QString fingerprint(const QString& path, const QJsonObject& skill) {
    QJsonArray stamp{skill};
#ifdef Q_OS_WIN
    const auto native = ProjectFileAccess::nativeFileName(path);
    HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    const bool valid = GetFileInformationByHandle(handle,&info) &&
        GetFileInformationByHandleEx(handle,FileBasicInfo,&basic,sizeof(basic));
    CloseHandle(handle);
    if (!valid || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return {};
    stamp.append(QString::number(info.dwVolumeSerialNumber));
    stamp.append(QString::number(info.nFileIndexHigh));
    stamp.append(QString::number(info.nFileIndexLow));
    stamp.append(QString::number(basic.ChangeTime.QuadPart));
    stamp.append(QString::number(basic.LastWriteTime.QuadPart));
#else
    struct stat info{};
    if (::lstat(QFile::encodeName(path).constData(),&info) || !S_ISREG(info.st_mode)) return {};
    stamp.append(QString::number(info.st_dev));
    stamp.append(QString::number(info.st_ino));
#ifdef Q_OS_MACOS
    const auto changed = info.st_ctimespec;
#else
    const auto changed = info.st_ctim;
#endif
    stamp.append(QString::number(changed.tv_sec));
    stamp.append(QString::number(changed.tv_nsec));
#endif
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(stamp).toJson(QJsonDocument::Compact),
                                                        QCryptographicHash::Sha256).toHex());
}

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
        const auto identity = fingerprint(path,skill);
        if (identity.isEmpty()) continue;
        auto binding = std::make_shared<const INativeSkills::Binding>(
            INativeSkills::Binding{owner.projectId, owner.id, owner.threadId, cwd, name, path, identity});
        unique.append({name, label.simplified(), std::move(binding)});
    }
    if (unique.isEmpty() && !entry.value("errors").toArray().isEmpty())
        error = QStringLiteral("无法加载此工作目录的技能，请检查技能配置后重试。");
    return unique;
}
}

QString CodexAdapterModule::SkillName(const Choice& choice) const {
    return choice ? choice->name : QString{};
}

QJsonArray CodexAdapterModule::EncodeSkills(const Selection& skills) const {
    QJsonArray encoded;
    for (const auto& skill : skills) {
        if (!skill) return {};
        encoded.append(QJsonObject{{"project",skill->project},{"session",skill->session},{"thread",skill->thread},
                                   {"cwd",skill->cwd},{"name",skill->name},{"path",skill->path},
                                   {"fingerprint",skill->fingerprint}});
    }
    return encoded;
}

bool CodexAdapterModule::DecodeSkills(const QJsonArray& data, Selection& skills) const {
    static const QRegularExpression digest(QStringLiteral(R"(\A[0-9a-f]{64}\z)"));
    Selection decoded;
    for (const auto entry : data) {
        const auto row = entry.toObject();
        Binding value{row["project"].toString(),row["session"].toString(),row["thread"].toString(),
                      row["cwd"].toString(),row["name"].toString(),row["path"].toString(),row["fingerprint"].toString()};
        if (value.project.trimmed().isEmpty() || value.session.trimmed().isEmpty() ||
            value.name.isEmpty() || value.name != value.name.simplified() || !QDir::isAbsolutePath(value.cwd) ||
            !QDir::isAbsolutePath(value.path) || value.path.startsWith(':') || !digest.match(value.fingerprint).hasMatch())
            return false;
        decoded.append(std::make_shared<const Binding>(std::move(value)));
    }
    if (EncodeSkills(decoded) != data) return false;
    skills = std::move(decoded);
    return true;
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
    Request("skills/list", {{"cwds", QJsonArray{pending->workspace.roots.first()}},{"forceReload",true}},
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
            workspaceChecks_.Post([result,owner=request.owner,workspace=request.workspace] {
                QString error;
                auto skills = enabledSkills(result,owner,workspace,error);
                return std::pair{std::move(skills),std::move(error)};
            },[this,request,generation=connectionGeneration_](auto result) {
                if (!ready_ || generation != connectionGeneration_ || !CurrentSkillOwner(request.owner) ||
                    !request.workspace.current(*projects_,request.owner)) return request.done({},changedDirectory());
                request.done(result.first,result.second);
            });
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

void CodexAdapterModule::VerifyQueuedSkills(const QString& actor, const QString& text, CodexInputKind kind) {
    const auto owner = ProductSession(actor);
    const auto workspace = sessions_.value(actor).workspace;
    const auto submission = nativeQueue_.value(actor).id;
    const auto current = [this,actor,submission,thread=owner.threadId,generation=connectionGeneration_] {
        const auto live = sessions_.constFind(actor);
        return ready_ && generation == connectionGeneration_ && live != sessions_.cend() &&
            live->threadId == thread && live->startingTurn && !live->opening && !QueueStarting(actor) &&
            nativeQueue_.value(actor).id == submission;
    };
    auto finish = [this,current,owner,workspace,actor,text,kind](const QList<Skill>& fresh) {
        if (!current()) return;
        auto& live = sessions_[actor];
        QString error;
        QJsonArray input;
        bool valid = workspace.current(*projects_,ProductSession(actor)) && live.workspace.roots == workspace.roots &&
                     BindNativeSkills(actor,live.roots,live.skillChoices,input,error);
        for (const auto& selected : std::as_const(live.skillChoices)) {
            if (!valid) break;
            valid = std::any_of(fresh.cbegin(),fresh.cend(),[&](const Skill& entry) {
                return entry.name == selected->name && entry.choice->path == selected->path &&
                       entry.choice->fingerprint == selected->fingerprint;
            });
        }
        if (!valid || input.isEmpty()) {
            live.startingTurn = false;
            Failure(actor,QStringLiteral("排队期间所选技能已变化、已禁用或无法核验。输入已保留，请重新选择技能。"));
            return;
        }
        StartTurn(actor,text,kind,input);
    };
    Request("skills/list",{{"cwds",QJsonArray{workspace.roots.first()}},{"forceReload",true}},
        [this,current,owner,workspace,finish](const QJsonObject& result,const QString& error) {
            if (!current()) return;
            if (!error.isEmpty()) return finish({});
            workspaceChecks_.Post([owner,workspace,result] {
                QString problem;
                return enabledSkills(result,owner,workspace,problem);
            },finish);
        },10000);
}

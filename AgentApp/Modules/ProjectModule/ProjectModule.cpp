#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "ICodexAdapterModule.h"
#include "../Shared/ManagedProcess.h"
#include "../Shared/NativeGoal.h"
#include "../Shared/NativeQueueCheck.h"
#include "../Shared/ProjectFileAccess.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>
#include <utility>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
#ifdef Q_OS_MACOS
// Pin each parent before creating a missing component. A pre-existing link
// must not redirect even the first startup's directory creation.
bool prepareProfile(const QString& path) {
    if (path == "/" || path.startsWith("//") || path.split('/').contains("..")) return false;
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    int parent = ::open("/",flags);
    if (parent < 0) return false;
    for (const auto& part : path.split('/',Qt::SkipEmptyParts)) {
        const auto name = QFile::encodeName(part);
        int next = ::openat(parent,name.constData(),flags);
        if (next < 0 && errno == ENOENT &&
            (::mkdirat(parent,name.constData(),0700) == 0 || errno == EEXIST))
            next = ::openat(parent,name.constData(),flags);
        ::close(parent);
        if (next < 0) return false;
        parent = next;
    }
    struct stat info{};
    const bool safe = ::fstat(parent,&info) == 0 && info.st_uid == ::geteuid() && !(info.st_mode & 0022);
    ::close(parent);
    return safe;
}
#endif

QString normalizedPath(QString path) {
    path = QDir::fromNativeSeparators(path.trimmed());
#ifdef Q_OS_MACOS
    path = path.normalized(QString::NormalizationForm_C);
#endif
    if (path.startsWith("//") || path.split('/').contains("..") || path.contains(QChar::Null) ||
        !path.isValidUtf16() || !QFileInfo(path).filesystemFilePath().is_absolute()) return {};
    return QDir::cleanPath(path);
}

QString pathKey(const QString& path) {
#ifdef Q_OS_WIN
    return path.toCaseFolded();
#else
    return path;
#endif
}

bool validName(const QString& name) {
    return !name.isEmpty() && name == name.trimmed() && name.isValidUtf16() && !name.contains(QChar::Null);
}

// Only opening or using a project probes its directory. Restoring the list
// and editing its labels must also work when a drive is offline.
bool checkRoot(AgentProject& project, QString& error, bool bind = false) {
    const auto& path = project.path;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(path);
    if (!drive.available()) {
        error = QStringLiteral("无法访问项目驱动器，请检查连接和映射：%1").arg(path);
        return false;
    }
    if (!bind && !drive.matches(project.rootDriveIdentity)) {
        error = QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用：%1").arg(path);
        return false;
    }
    const auto volume = path.left(path.indexOf('/') + 1);
    const auto tail = path.mid(volume.size());
    if (tail.isEmpty() || !ProjectFileAccess::resolve(volume, tail).isEmpty()) {
        const ProjectFileAccess::Directory opened(path, &drive);
        const QFileInfo info(path);
        bool matches = pathKey(opened.resolved) == pathKey(path);
#ifdef Q_OS_MACOS
        if (bind && opened.current())
            matches = opened.resolved.compare(path,Qt::CaseInsensitive) == 0;
#endif
        if (matches && info.isDir() && !ProjectFileAccess::isLink(info) && drive.current()) {
            project.path = opened.resolved;
            project.rootDriveIdentity = drive.identity();
            return true;
        }
    }
    error = QStringLiteral("项目根目录不存在、不是目录、经过链接或路径已变化：%1").arg(path);
    return false;
}
}

bool ProjectModule::AcquireProfileLock(const QString& path) {
#ifdef Q_OS_WIN
    // The non-inheritable handle owns the lock. A copied file or a recycled
    // PID is irrelevant. Never truncate or unlink the marker on either path.
    const auto name = ProjectFileAccess::nativeFileName(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ | GENERIC_WRITE,
                                    0, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    decltype(lock_) held(handle, &::CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nNumberOfLinks != 1) return false;
    lock_ = std::move(held);
    return true;
#elif defined(Q_OS_MACOS)
    // Atomic open and nonblocking exclusive lock. The descriptor owns the
    // reservation until shutdown completes, including after a previous crash.
    const int fd = ::open(QFile::encodeName(path).constData(),
                          O_RDWR | O_CREAT | O_EXLOCK | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC,0600);
    if (fd < 0) return false;
    auto file = std::make_unique<QFile>(path);
    if (!file->open(fd,QIODevice::ReadWrite,QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    struct stat metadata{};
    if (::fstat(fd,&metadata) || !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 ||
        metadata.st_uid != ::geteuid() || ProjectFileAccess::handlePath(fd) != path) return false;
    lock_ = std::move(file);
    return true;
#else
    lock_ = std::make_unique<QLockFile>(path);
    lock_->setStaleLockTime(0);
    return lock_->tryLock(0);
#endif
}

bool ProjectModule::Initialize(AgentApp::AgentModuleApi*) {
    const auto configured = QCoreApplication::instance()->property("agentapp.dataDirectory");
    const auto location = configured.isValid() ? configured.toString()
        : QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    // An invalid host path must never redirect an isolated run into the user's profile.
    if ((configured.isValid() && configured.typeId() != QMetaType::QString) ||
        location.contains(QChar::Null) || !location.isValidUtf16() ||
        !QFileInfo(location).filesystemFilePath().is_absolute()) {
        qCritical() << "AgentApp requires an absolute data directory";
        return false;
    }
#ifdef Q_OS_MACOS
    if (!prepareProfile(location)) {
#else
    if (!QDir().mkpath(location)) {
#endif
        qCritical() << "Cannot create AgentApp data directory" << location;
        return false;
    }
    QDir dir(QDir(location).absolutePath());
#ifdef Q_OS_MACOS
    const ProjectFileAccess::Directory opened(dir.path());
    if (!opened.current() || opened.resolved.compare(dir.path(),Qt::CaseInsensitive) != 0) return false;
    dir.setPath(opened.resolved);
#elif defined(Q_OS_WIN)
    const ProjectFileAccess::Directory opened(dir.path());
    if (pathKey(dir.path()) != pathKey(opened.resolved)) return false;
    for (auto parent = dir;;) {
        if (ProjectFileAccess::isLink(QFileInfo(parent.path()))) return false;
        if (parent.isRoot()) break;
        if (!parent.cdUp()) return false;
    }
    dir.setPath(opened.resolved);
#endif
    dataDirectory_ = dir.absolutePath();
    statePath_ = dir.filePath("project-selection.json");
    if (!AcquireProfileLock(dir.filePath("client.lock"))) {
        qCritical() << "AgentApp data directory already in use or not writable:" << dataDirectory_;
        return false;
    }
    QString error;
    if (!ManagedProcess::recoverWriters(dataDirectory_, error)) {
        qCritical().noquote() << error;
        return false;
    }
    LoadModelSettings();
    QJsonObject state;
    if (ProjectFileAccess::isLink(QFileInfo(statePath_)) ||
        !AgentApp::StateFile::Load(statePath_, state, error) ||
        (!state.isEmpty() && (state.size() != 2 || !state["activeProject"].isString()))) {
        selectionWarning_ = QStringLiteral("无法读取上次选择，将按原生项目列表显示。");
    } else selection_ = state["activeProject"].toString();
    context_ = std::make_unique<QObject>();
    return true;
}

namespace {
constexpr auto driveKey = "agentapp.rootDriveIdentity";
constexpr int pageSize = 100;

QString nativePath(QString path) {
#ifdef Q_OS_WIN
    path = QDir::fromNativeSeparators(path);
    if (path.startsWith("//?/") && path.mid(5, 2) == ":/") path.remove(0, 4);
#endif
    return path == path.trimmed() ? normalizedPath(path) : QString{};
}

bool decodeProject(const QJsonObject& value, AgentProject& project) {
    const auto roots = value["roots"].toArray();
    if (roots.size() != 1 || !value["metadata"].isObject()) return false;
    const auto drive = value["metadata"].toObject().value(driveKey);
    project = {value["id"].toString(), value["name"].toString(),
               nativePath(roots.first().toObject()["path"].toString()), drive.toString()};
    return validName(project.id) && validName(project.name) && !project.path.isEmpty()
        && (drive.isUndefined() || drive.isString());
}

bool nextPage(const QJsonObject& response, QSet<QString>& visited, QString& cursor) {
    const auto next = response["nextCursor"];
    if (!response["data"].isArray()) return false;
    if (next.isNull()) return true;
    cursor = next.toString();
    if (cursor.isEmpty() || visited.contains(cursor)) return false;
    visited.insert(cursor);
    return true;
}

bool unassignedRoot(const QJsonObject& thread, const QString& root) {
    const auto source = thread["source"].toString();
    return !thread["id"].toString().isEmpty() && thread["projectId"].isNull()
        && thread["parentThreadId"].isNull() && thread["attachedToThreadId"].toString().isEmpty()
        && thread["ephemeral"] == false && (source == "vscode" || source == "appServer")
        && pathKey(nativePath(thread["cwd"].toString())) == pathKey(root);
}

void removeRow(QList<AgentProject>& projects, qsizetype index, QString& selected) {
    const bool active = projects.at(index).id == selected;
    projects.removeAt(index);
    if (active) selected = projects.isEmpty() ? QString{} : projects.at(qMin(index, projects.size()-1)).id;
}
}

struct ProjectModule::Listing {
    QList<AgentProject> rows;
    QSet<QString> ids, cursors;
    int unsupported = 0;
};

struct ProjectModule::Change {
    Completion done;
    AgentProject project;
    QSet<QString> cursors, candidates, reassigned;
    QStringList hints, toRead;
    QJsonArray threads;
    bool submitted = false, activate = false;
    bool removing = false, archived = false, invalidated = false, deletionSeen = false;
    QString ancestor;
    QStringList roots;
    QSet<QString> members, changedThreads;
    void CheckRemoval(ProjectModule* host, QString cursor = {});
    void ContinueRemoval(ProjectModule* host);
    bool AddMember(const QJsonObject& row, bool inArchive);
};

void ProjectModule::SetNamedEmptyHints(const QStringList& ids) {
    if (change_ && change_->removing && !change_->submitted)
        for (const auto& id : ids)
            if (!id.isEmpty() && !namedEmpty_.contains(id) && !change_->members.contains(id))
                change_->invalidated = true;
    namedEmpty_ = ids;
    namedEmpty_.removeAll(QString{});
    namedEmpty_.removeDuplicates();
}

bool ProjectModule::Change::AddMember(const QJsonObject& row, bool inArchive) {
    const auto id = row["id"].toString();
    const auto status = row["status"].toObject()["type"].toString();
    if (id.isEmpty() || id == ancestor
        || (row["projectId"] != project.id && (ancestor.isEmpty() || !row["projectId"].isNull()))
        || (status != "idle" && status != "notLoaded" && status != "systemError")) return false;
    if (ancestor.isEmpty() && row["parentThreadId"].toString().isEmpty() && !members.contains(id))
        roots.append(id);
    members.insert(id);
    // Archived and ephemeral threads are not queue-addressable.
    if (!inArchive && !row["ephemeral"].toBool()) candidates.insert(id);
    return true;
}

void ProjectModule::Change::CheckRemoval(ProjectModule* host, QString cursor) {
    // Membership, including non-visible providers, is independent of cwd. A
    // detached or remapped volume must not be opened just to remove its ID.
    QJsonObject params{{"limit", pageSize}, {"useStateDbOnly", true}};
    if (ancestor.isEmpty()) {
        params["projectId"] = project.id;
        params["modelProviders"] = QJsonArray{};
        params["sourceKinds"] = QJsonArray{"vscode", "appServer", "cli", "exec", "subAgent",
            "subAgentReview", "subAgentCompact", "subAgentThreadSpawn", "subAgentOther", "unknown"};
    } else params["ancestorThreadId"] = ancestor;
    if (archived) params["archived"] = true;
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    QPointer<QObject> guard(host->context_.get());
    host->adapter_->Request("thread/list", params,
        [host, guard, op = host->change_](QJsonObject result, QString error) {
            if (!guard || op != host->change_) return;
            const auto changed = QStringLiteral("无法确认项目会话和 Agent 均已空闲，已取消移除。");
            QString next;
            if (!error.isEmpty() || op->invalidated || !nextPage(result, op->cursors, next))
                return host->Complete(changed);
            for (const auto& value : result["data"].toArray())
                if (!op->AddMember(value.toObject(), op->archived)) return host->Complete(changed);
            if (!next.isEmpty()) return op->CheckRemoval(host, next);
            op->cursors.clear();
            if (!op->archived) {
                op->archived = true;
                return op->CheckRemoval(host);
            }
            op->ContinueRemoval(host);
        });
}

void ProjectModule::Change::ContinueRemoval(ProjectModule* host) {
    QPointer<QObject> guard(host->context_.get());
    const auto op = host->change_;
    const auto changed = QStringLiteral("无法确认项目会话和 Agent 均已空闲，已取消移除。");
    if (invalidated) return host->Complete(changed);
    // The ordinary list omits empty previews. Archived records are already
    // accounted for. A hint permits only a metadata read, never a resume.
    while (!hints.isEmpty()) {
        const auto id = hints.takeFirst();
        if (members.contains(id)) continue;
        host->adapter_->Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
            [host, guard, op, id, changed](QJsonObject result, QString error) {
                if (!guard || op != host->change_) return;
                const auto row = result["thread"].toObject();
                const auto owner = row["projectId"];
                if (!error.isEmpty() || row["id"] != id || (!owner.isNull() && owner.toString().isEmpty())
                    || (owner == op->project.id && !op->AddMember(row, false))) return host->Complete(changed);
                op->ContinueRemoval(host);
            });
        return;
    }
    if (!roots.isEmpty()) {
        ancestor = roots.takeLast();
        archived = false;
        // A persisted goal can be active even on a notLoaded root. Use the
        // same membership proof as the queue scan, including named empty roots.
        if (!candidates.contains(ancestor)) return CheckRemoval(host);
        host->adapter_->Request("thread/goal/get", {{"threadId", ancestor}},
            [host, guard, op, id = ancestor](QJsonObject result, QString error) {
                if (!guard || op != host->change_) return;
                const auto goal = result.value("goal");
                if (!error.isEmpty() || !NativeGoal::valid(id, goal))
                    return host->Complete(QStringLiteral("无法核实会话的原生目标，已取消移除项目。"));
                if (goal.toObject()["status"] == "active")
                    return host->Complete(QStringLiteral("项目中仍有活动目标，请先暂停目标再移除项目。"));
                op->CheckRemoval(host);
            });
        return;
    }
    NativeQueueCheck::verify(candidates.values(),
        [host, guard, op](const QString& method, QJsonObject params, ICodexAdapterModule::Reply done) {
            if (guard && op == host->change_)
                host->adapter_->Request(method, params, std::move(done));
        },
        [host, guard, op, changed](QString failure) {
            if (!guard || op != host->change_) return;
            if (!failure.isEmpty()) return host->Complete(failure);
            if (op->invalidated || op->members.intersects(op->changedThreads))
                return host->Complete(changed);
            host->Write("project/delete", {{"projectId", op->project.id}});
        });
}

bool ProjectModule::Launch(AgentApp::AgentModuleApi* api) {
    if (!AgentGetModule(api, adapter_, CodexAdapterModule)) {
        projectError_ = QStringLiteral("未连接 Codex，无法载入项目。");
        return true;
    }
    subscription_ = adapter_->Subscribe([this](const QString& method, const QJsonObject& params, QJsonValue request) {
        if (request.isUndefined() && method == "thread/deleted")
            namedEmpty_.removeAll(params["threadId"].toString());
        if (change_ && change_->removing && !change_->submitted) {
            const auto thread = params["thread"].toObject();
            if ((method == "project/changed" || method == "thread/project/updated")
                    && params["projectId"] == change_->project.id)
                change_->invalidated = true;
            if (method == "thread/started" && thread["projectId"] == change_->project.id)
                change_->invalidated = true;
            if (!request.isUndefined() || method == "thread/queue/changed" || method == "turn/started"
                || method == "thread/goal/updated" || method == "thread/goal/cleared"
                || method == "thread/project/updated" || method == "thread/archived"
                || method == "thread/unarchived" || method == "thread/deleted"
                || (method == "thread/status/changed" && params["status"].toObject()["type"] == "active"))
                change_->changedThreads.insert(params["threadId"].toString());
        }
        if (!request.isUndefined()) return;
        if (method == "client/ready") Connection(true, {});
        else if (method == "client/disconnected") Connection(false, params["message"].toString());
        else if (method == "project/changed" && adapter_->Ready()) {
            if (params["changeType"] == "deleted") {
                // Codex commits the deletion and notifies before replying. No
                // later authorization may use a pre-delete list or project.
                listing_.reset();
                const auto id = params["projectId"].toString();
                QString error;
                const auto index = FindProject(id, error);
                if (index >= 0) {
                    if (change_ && change_->removing && change_->submitted && change_->project.id == id)
                        change_->deletionSeen = true;
                    auto next = projects_;
                    auto selected = activeId_;
                    removeRow(next, index, selected);
                    Publish(std::move(next), selected);
                }
            }
            Refresh();
        }
        else if (method == "thread/project/updated" && change_ && !change_->submitted
                 && !params["projectId"].isNull()) {
            // The store's import RPC accepts arbitrary existing IDs. Do not
            // move a thread assigned elsewhere during the asynchronous scan.
            change_->reassigned.insert(params["threadId"].toString());
        }
    });
    if (adapter_->Ready()) Connection(true, {});
    else projectError_ = adapter_->LastError();
    return subscription_ != 0;
}

void ProjectModule::Connection(bool ready, const QString& error) {
    listing_.reset();
    dirty_ = ready_ = false;
    projects_.clear();
    activeId_.clear();
    projectError_ = ready ? QString{} : error;
    if (!ready && projectError_.isEmpty()) projectError_ = QStringLiteral("Codex 连接已断开。");
    if (change_) Complete(QStringLiteral("Codex 连接已变化，请重新核对项目状态。"));
    SetCatalogConnection(ready ? adapter_ : nullptr);
    if (ready) Refresh();
    else Notify();
}

void ProjectModule::Refresh() {
    if (listing_ || change_) {
        dirty_ = true;
        return;
    }
    dirty_ = false;
    listing_ = std::make_shared<Listing>();
    ListPage();
}

void ProjectModule::ListPage(const QString& cursor) {
    QJsonObject params{{"limit", pageSize}};
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    adapter_->Request("project/list", params, [this, list = listing_](QJsonObject result, QString error) {
        if (listing_ != list) return;
        QString next;
        if (error.isEmpty() && !nextPage(result, list->cursors, next))
            error = QStringLiteral("Codex 项目列表分页无效。");
        if (error.isEmpty()) {
            for (const auto& row : result["data"].toArray()) {
                const auto value = row.toObject();
                const auto id = value["id"].toString();
                if (!validName(id) || list->ids.contains(id) || !validName(value["name"].toString())
                    || !value["roots"].isArray() || !value["metadata"].isObject()) {
                    error = QStringLiteral("Codex 返回了无效或重复的项目。");
                    break;
                }
                list->ids.insert(id);
                if (value["roots"].toArray().size() != 1) {
                    ++list->unsupported;
                    continue;
                }
                AgentProject project;
                if (!decodeProject(value, project)) {
                    error = QStringLiteral("Codex 返回了无效的项目根目录。");
                    break;
                }
                list->rows.append(project);
            }
        }
        if (!dirty_ && error.isEmpty() && !next.isEmpty()) return ListPage(next);
        listing_.reset();
        if (dirty_ && adapter_->Ready()) return Refresh();
        if (!error.isEmpty()) {
            ready_ = false;
            projects_.clear();
            activeId_.clear();
            projectError_ = error;
            return Notify();
        }
        const auto previous = listWarning_;
        listWarning_ = list->unsupported
            ? QStringLiteral("有 %1 个项目没有根目录或含多个根目录，暂不显示。").arg(list->unsupported) : QString{};
        Publish(std::move(list->rows), selection_);
        if (listWarning_ != previous) Notify();
    });
}

QString ProjectModule::ProjectError() const {
    if (!ready_) return projectError_;
    return listWarning_ + selectionWarning_;
}

void ProjectModule::SaveSelection(const QString& id) {
    if (selection_ == id && selectionWarning_.isEmpty()) return;
    selection_ = id;
    QString error;
    if (ProjectFileAccess::isLink(QFileInfo(statePath_)) ||
        !AgentApp::StateFile::Save(statePath_, {{"activeProject", id}}, error))
        selectionWarning_ = QStringLiteral("未能保存当前选择，下次启动时可能需要重新选择项目。");
    else selectionWarning_.clear();
}

void ProjectModule::Publish(QList<AgentProject> projects, const QString& selection) {
    QString id = projects.isEmpty() ? QString{} : projects.first().id;
    for (const auto& item : std::as_const(projects))
        if (item.id == selection) { id = item.id; break; }
    const bool changed = !ready_ || activeId_ != id || projects_ != projects;
    if (ready_ && selection_ != id) SaveSelection(id);
    else selection_ = id;
    projects_ = std::move(projects);
    activeId_ = id;
    projectError_.clear();
    ready_ = true;
    if (changed) Notify();
}

qsizetype ProjectModule::FindProject(const QString& id, QString& error) const {
    error.clear();
    if (!ready_ || !adapter_ || !adapter_->Ready()) {
        error = projectError_.isEmpty() ? QStringLiteral("Codex 项目列表尚未就绪。") : projectError_;
        return -1;
    }
    for (qsizetype i = 0; i < projects_.size(); ++i)
        if (projects_.at(i).id == id) return i;
    error = QStringLiteral("未找到指定项目。");
    return -1;
}

bool ProjectModule::CheckProjectRoot(const QString& id, AgentProject& project, QString& error) {
    const auto index = FindProject(id, error);
    project = {};
    if (index < 0) return false;
    if (change_ && change_->removing && change_->project.id == id) {
        error = QStringLiteral("正在核对项目移除，请等待操作完成。");
        return false;
    }
    auto checked = projects_.at(index);
    if (!checkRoot(checked, error)) return false;
    project = std::move(checked);
    return true;
}

bool ProjectModule::SelectProject(const QString& id, QString& error) {
    if (FindProject(id, error) < 0) return false;
    const auto previous = selectionWarning_;
    SaveSelection(id);
    if (activeId_ != id || previous != selectionWarning_) {
        activeId_ = id;
        Notify();
    }
    return true;
}

void ProjectModule::Post(Completion done, QString error) {
    if (done) QMetaObject::invokeMethod(context_.get(), [done = std::move(done), error = std::move(error)] {
        done(error);
    }, Qt::QueuedConnection);
}

bool ProjectModule::Begin(Completion done) {
    if (!ready_ || !adapter_ || !adapter_->Ready()) {
        Post(std::move(done), projectError_.isEmpty() ? QStringLiteral("Codex 项目列表尚未就绪。") : projectError_);
        return false;
    }
    if (change_) {
        Post(std::move(done), QStringLiteral("已有项目操作正在进行，请稍后再试。"));
        return false;
    }
    if (listing_) {
        listing_.reset();
        dirty_ = true;
    }
    change_ = std::make_shared<Change>();
    change_->done = std::move(done);
    return true;
}

void ProjectModule::Complete(QString error) {
    auto change = std::move(change_);
    Post(std::move(change->done), std::move(error));
    if (dirty_ && adapter_ && adapter_->Ready()) Refresh();
}

void ProjectModule::OpenProject(const QString& path, const QString& name, Completion done) {
    if (!Begin(std::move(done))) return;
    change_->activate = true;
    auto& project = change_->project;
    project.path = normalizedPath(path);
    if (project.path.isEmpty())
        return Complete(QStringLiteral("请选择有效的项目绝对路径，请勿使用上级目录或直接输入网络共享路径。"));
    QString error;
    if (!checkRoot(project, error, true)) return Complete(error);
    project.name = name.trimmed();
    if (project.name.isEmpty()) project.name = QFileInfo(project.path).fileName().trimmed();
    if (project.name.isEmpty()) project.name = QDir::toNativeSeparators(project.path);
    if (!validName(project.name)) return Complete(QStringLiteral("请填写有效的项目名称。"));
    QString existingName;
    for (const auto& existing : std::as_const(projects_)) {
        if (pathKey(existing.path) != pathKey(project.path)) continue;
        if (pathKey(existing.rootDriveIdentity) != pathKey(project.rootDriveIdentity))
            return Complete(QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用。"));
        if (!project.id.isEmpty()) return Complete(QStringLiteral("同一目录存在多个项目，请从项目列表选择。"));
        project.id = existing.id;
        existingName = existing.name;
    }
    if (!project.id.isEmpty()) {
        if (name.trimmed().isEmpty() || existingName == project.name) {
            SelectProject(project.id, error);
            return Complete(error);
        }
        return Write("project/update", {{"projectId", project.id}, {"name", project.name}});
    }
    // Removing a native project also removes the verified share identity.
    // An unassigned thread's drive letter can now name a different share.
    if (!project.rootDriveIdentity.isEmpty()) return CreateProject();
    change_->hints = namedEmpty_;
    ListUnassigned();
}

void ProjectModule::ListUnassigned(bool archived, const QString& cursor) {
    const auto& project = change_->project;
    QJsonObject params{{"cwd", project.path}, {"projectId", QJsonValue::Null}, {"limit", pageSize},
                       {"modelProviders", QJsonArray{}}, {"sourceKinds", QJsonArray{"vscode", "appServer"}}};
    if (archived) params["archived"] = true;
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    adapter_->Request("thread/list", params, [this, op = change_, archived](QJsonObject result, QString error) {
        if (op != change_) return;
        if (!error.isEmpty()) return Complete(error);
        QString next;
        if (!nextPage(result, op->cursors, next)) return Complete(QStringLiteral("无法核对未归属会话列表。"));
        for (const auto& row : result["data"].toArray()) {
            const auto thread = row.toObject();
            if (unassignedRoot(thread, op->project.path)) op->candidates.insert(thread["id"].toString());
        }
        if (!next.isEmpty()) return ListUnassigned(archived, next);
        op->cursors.clear();
        // Project deletion unassigns both sets. Import changes membership
        // alone, so archived roots must not be unarchived or resumed here.
        if (!archived) return ListUnassigned(true);
        op->toRead = op->candidates.values();
        // Named empty threads may be absent from the ordinary list. A hint
        // authorizes only a metadata read, never membership on its own.
        for (const auto& id : std::as_const(op->hints))
            if (!op->candidates.contains(id)) op->toRead.append(id);
        ConfirmThreads();
    });
}

void ProjectModule::ConfirmThreads() {
    auto& op = *change_;
    if (!op.toRead.isEmpty()) {
        const auto id = op.toRead.takeFirst();
        adapter_->Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
            [this, entry = change_, id](QJsonObject result, QString error) {
                if (entry != change_ || !adapter_->Ready()) return;
                const auto thread = result["thread"].toObject();
                const bool listed = entry->candidates.contains(id);
                if (listed && !error.isEmpty()) return Complete(error);
                if (error.isEmpty() && thread["id"] == id && unassignedRoot(thread, entry->project.path)
                    && (listed || (thread["preview"] == "" && !thread["name"].toString().trimmed().isEmpty()
                                     && !thread["path"].toString().isEmpty()))) {
                    entry->threads.append(id);
                }
                ConfirmThreads();
            });
        return;
    }
    CreateProject();
}

void ProjectModule::CreateProject() {
    auto& op = *change_;
    QString error;
    if (!checkRoot(op.project, error)) return Complete(error);
    QJsonObject params{{"name", op.project.name}, {"roots", QJsonArray{QJsonObject{{"path", op.project.path}}}},
        {"metadata", QJsonObject{{driveKey, op.project.rootDriveIdentity}}},
        {"idempotencyKey", QUuid::createUuid().toString(QUuid::WithoutBraces)}};
    for (auto i = op.threads.size(); i-- > 0;)
        if (op.reassigned.contains(op.threads.at(i).toString())) op.threads.removeAt(i);
    if (op.threads.isEmpty()) return Write("project/create", params);
    params["threads"] = op.threads;
    Write("project/import", params);
}

void ProjectModule::RenameProject(const QString& id, const QString& name, Completion done) {
    if (!Begin(std::move(done))) return;
    QString error;
    const auto index = FindProject(id, error);
    if (index < 0) return Complete(error);
    auto& project = change_->project;
    project = projects_.at(index);
    project.name = name.trimmed();
    if (!validName(project.name)) return Complete(QStringLiteral("请填写有效的项目名称。"));
    if (projects_.at(index).name == project.name) return Complete();
    Write("project/update", {{"projectId", id}, {"name", project.name}});
}

void ProjectModule::RemoveProject(const QString& id, Completion done) {
    if (!Begin(std::move(done))) return;
    QString error;
    const auto index = FindProject(id, error);
    if (index < 0) return Complete(error);
    change_->project = projects_.at(index);
    change_->removing = true;
    change_->hints = namedEmpty_;
    change_->CheckRemoval(this);
}

void ProjectModule::Write(const QString& method, QJsonObject params) {
    change_->submitted = true;
    adapter_->Request(method, params, [this, op = change_, method](QJsonObject result, QString error) {
        if (op != change_) return;
        if (!error.isEmpty()) return Complete(error);
        auto next = projects_;
        auto selected = activeId_;
        const auto& expected = op->project;
        const auto index = expected.id.isEmpty() ? -1 : FindProject(expected.id, error);
        if (method == "project/delete") {
            if (!result.isEmpty()) return Complete(QStringLiteral("无法确认项目移除结果。"));
            if (op->deletionSeen) return Complete();
            if (index < 0) return Complete(QStringLiteral("无法确认项目移除结果。"));
            removeRow(next, index, selected);
        } else {
            AgentProject actual;
            if (!decodeProject(result["project"].toObject(), actual)
                || actual.name != expected.name || pathKey(actual.path) != pathKey(expected.path)
                || pathKey(actual.rootDriveIdentity) != pathKey(expected.rootDriveIdentity)
                || (!expected.id.isEmpty() && (index < 0 || actual.id != expected.id))
                || (expected.id.isEmpty() && FindProject(actual.id, error) >= 0)) {
                dirty_ = true;
                return Complete(QStringLiteral("无法确认 Codex 返回的项目身份或目录。"));
            }
            if (index < 0) next.append(actual);
            else next[index] = actual;
            if (op->activate) selected = actual.id;
        }
        Publish(std::move(next), selected);
        Complete(projectError_);
    });
}

quint64 ProjectModule::Subscribe(std::function<void()> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ProjectModule::Notify() {
    if (notifyPosted_) return;
    notifyPosted_ = true;
    QMetaObject::invokeMethod(context_.get(), [this] {
        notifyPosted_ = false;
        const auto keys = listeners_.keys();
        for (const auto token : keys) {
            const auto listener = listeners_.value(token);
            if (listener) listener();
        }
    }, Qt::QueuedConnection);
}

void ProjectModule::Release(AgentApp::AgentModuleApi*) noexcept {
    if (subscription_) adapter_->Unsubscribe(subscription_);
    subscription_ = 0;
    listing_.reset();
    change_.reset();
    context_.reset();
    SetCatalogConnection(nullptr);
    adapter_ = nullptr;
    modelListeners_.clear();
    listeners_.clear();
    projects_.clear();
    activeId_.clear();
    lock_.reset();
}

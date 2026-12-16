#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketPaths.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>
#include <algorithm>
#include <utility>

namespace {
QString outputPath(const QString& root, const QString& value, QString& error, bool checkDisk = true) {
    auto path = QDir::fromNativeSeparators(value.trimmed());
    const bool useDefault = path.isEmpty();
    if (useDefault) path = QStringLiteral("Output");
    if (QDir::isRelativePath(path)) {
        path = QDir::cleanPath(path);
        if (!ProjectFileAccess::validRelative(path)) {
            error = QStringLiteral("输出目录的相对路径无效或超出项目根目录。项目外的目录请填写绝对路径。");
            return {};
        }
        path = QDir(root).filePath(path);
    }
#ifdef Q_OS_WIN
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
    const bool absolute = path.contains(drive);
    if (absolute) path[0] = path.at(0).toUpper();
    constexpr int volumeLength = 3;
#else
    const bool absolute = path.startsWith('/') && !path.startsWith("//");
    constexpr int volumeLength = 1;
#endif
    path = QDir::cleanPath(path);
    const auto relative = path.mid(volumeLength);
    if (!absolute || !relative.isValidUtf16() || (!relative.isEmpty() && !TicketPaths::safeRelative(relative))) {
#ifdef Q_OS_WIN
        error = QStringLiteral("请使用有效的目录路径。网络共享请先映射到盘符，再填写盘符下的目录。");
#else
        error = QStringLiteral("请使用有效的输出目录路径。");
#endif
        return {};
    }
    // Restoring a project must not probe or redirect a disconnected output drive.
    if (!checkDisk) return path;
    if (relative.isEmpty() || relative == ".") {
        error = QStringLiteral("不能将磁盘根目录设为输出目录，请选择一个子目录。");
        return {};
    }
    if (!useDefault && !TicketPaths::allowedName(relative)) {
        error = QStringLiteral("输出路径包含受保护的目录或名称（如 .git、.ssh），请选择其他目录。");
        return {};
    }
    auto current = path.left(volumeLength);
    const ProjectFileAccess::DriveBinding volume(current);
    if (!volume.available()) {
        error = QStringLiteral("无法访问磁盘 %1。请确认磁盘已连接，网络驱动器已映射到当前登录用户。")
                    .arg(QDir::toNativeSeparators(current));
        return {};
    }
    for (const auto& part : relative.split('/', Qt::SkipEmptyParts)) {
        current = QDir(current).filePath(part);
        const QFileInfo info(current);
        if (ProjectFileAccess::isLink(info)) {
            error = QStringLiteral("输出目录路径不能经过链接或重解析点：%1").arg(current);
            return {};
        }
        if (!info.exists()) break;
        if (!info.isDir()) {
            error = QStringLiteral("输出目录路径指向文件而非目录：%1").arg(current);
            return {};
        }
        if (volume.mapped() && ProjectFileAccess::Directory(current, &volume).resolved.compare(current, Qt::CaseInsensitive) != 0) {
            error = QStringLiteral("无法核对网络目录 %1，请检查映射和访问权限。").arg(QDir::toNativeSeparators(current));
            return {};
        }
    }
    return path;
}

bool prepareDirectories(const QString& root, QStringList& directories, QString& error,
                        const QStringList* previous = nullptr) {
#ifdef Q_OS_WIN
    constexpr auto sensitivity = Qt::CaseInsensitive;
#else
    constexpr auto sensitivity = Qt::CaseSensitive;
#endif
    QStringList seen{root};
    for (auto& path : directories) {
        if (!SessionDirectories::normalizeAdditional(path, error)) return false;
        // Recheck newly granted directories off the UI thread. Leave unrelated
        // edits (including removing a disconnected drive) available offline.
        if (previous && !previous->contains(path) && !SessionDirectories::checkAdditional(path, error, &path))
            return false;
        if (seen.contains(path, sensitivity)) {
            error = QStringLiteral("此工作目录已添加：%1").arg(QDir::toNativeSeparators(path));
            return false;
        }
        seen.append(path);
    }
    return true;
}

// Resolve a snapshot only. Project identity, session assignments and the active
// selection belong to the owning thread and never travel through the file system.
bool prepareProject(ProjectSetup& input, const AgentProject& before, QString& error) {
    error.clear();
    input.name = input.name.trimmed();
    if (input.name.isEmpty() || input.name.contains(QChar::Null) || !input.name.isValidUtf16()) {
        error = QStringLiteral("请填写有效的项目名称。");
        return false;
    }
    if (before.id.isEmpty()) {
        const QFileInfo info(input.root.trimmed());
        input.root = info.canonicalFilePath();
        if (info.isRelative() || !info.isDir() || input.root.isEmpty()) {
            error = QStringLiteral("请选择已存在的项目根目录（绝对路径）。");
            return false;
        }
    } else {
        input.root = before.path;
    }
    if (!prepareDirectories(input.root, input.additionalDirectories, error, &before.additionalDirectories)) return false;
    if (!before.id.isEmpty()) {
        // Renaming a project must not depend on its existing output drive being online.
        if (QDir::fromNativeSeparators(input.outputDirectory.trimmed()) == before.outputDirectory) {
            input.outputDirectory = before.outputDirectory;
            return true;
        }
    }
    input.outputDirectory = outputPath(input.root, input.outputDirectory, error);
    return !input.outputDirectory.isEmpty();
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
    if (!QDir().mkpath(location)) {
        qCritical() << "Cannot create AgentApp data directory" << location;
        return false;
    }
    QDir dir(QDir(location).absolutePath());
#ifdef Q_OS_WIN
    // Use the spelling returned by Windows for the existing profile. Never turn
    // a reparse point into a trusted root by resolving it here.
    {
        const ProjectFileAccess::Directory opened(dir.path());
        if (dir.path() != opened.resolved && dir.path().compare(opened.resolved, Qt::CaseInsensitive) == 0) {
            auto parent = dir;
            while (!ProjectFileAccess::isLink(QFileInfo(parent.path()))) {
                if (parent.isRoot()) {
                    dir.setPath(opened.resolved);
                    break;
                }
                if (!parent.cdUp()) break;
            }
        }
    }
#endif
    dataDirectory_ = dir.absolutePath();
    statePath_ = dir.filePath("projects.json");
    if (!AcquireProfileLock(dir.filePath("client.lock"))) {
        qCritical() << "AgentApp data directory already in use or not writable:" << dataDirectory_;
        return false;
    }
    LoadModelSettings();
    QString error;
    QJsonObject state;
    if (!AgentApp::StateFile::Load(statePath_, state, error)) {
        qCritical().noquote() << error;
        return false;
    }
    if (state.isEmpty()) return true;
    const auto removed = state.value("removedIds");
    if (!removed.isUndefined() && !removed.isArray()) return false;
    for (const auto& entry : removed.toArray()) {
        if (entry.toString().isEmpty()) return false;
        removedIds_.insert(entry.toString());
    }
    activeId_ = state.value("activeProject").toString();
    if (!state.value("projects").isArray()) return false;
    QSet<QString> ids, childIds;
    for (const auto value : state.value("projects").toArray()) {
        const auto row = value.toObject();
        AgentProject project{row.value("id").toString(), row.value("name").toString(), row.value("path").toString(),
                             row.value("initialMainModelProfileId").toString()};
        if (project.id.isEmpty() || project.name.isEmpty() || !QDir::isAbsolutePath(project.path) || ids.contains(project.id) || IsRemoved(project.id))
            return false;
        const auto output = row.value("outputDirectory");
        if (!output.isUndefined() && !output.isString()) return false;
        project.outputDirectory = outputPath(project.path, output.toString(), error, false);
        if (project.outputDirectory.isEmpty()) {
            qCritical().noquote() << error;
            return false;
        }
        const auto extra = row.value("additionalDirectories");
        if (!extra.isUndefined() && !extra.isArray()) return false;
        for (const auto& path : extra.toArray()) project.additionalDirectories.append(path.toString());
        if (!prepareDirectories(project.path, project.additionalDirectories, error)) {
            qCritical().noquote() << error;
            return false;
        }
        const auto initial = row.value("initialChildren");
        if (!initial.isUndefined() && !initial.isArray()) return false;
        for (const auto& value : initial.toArray()) {
            const auto child = value.toObject();
            InitialChildSession seed{child.value("id").toString(),
                {child.value("name").toString(), child.value("responsibility").toString(), {}, child.value("modelProfileId").toString()}};
            for (const auto& dir : child.value("directories").toArray())
                seed.assignment.directories.append(dir.toString());
            if (QUuid(seed.id).isNull() || childIds.contains(seed.id) || seed.assignment.name.isEmpty() ||
                seed.assignment.responsibility.isEmpty() || seed.assignment.directories.isEmpty() ||
                seed.assignment.directories.contains(QString())) return false;
            for (const auto& dir : seed.assignment.directories)
                if (!ProjectFileAccess::validRelative(dir)) return false;
            childIds.insert(seed.id);
            initialChildren_[project.id].append(seed);
        }
        ids.insert(project.id);
        projects_.append(project);
    }
    mode_ = state.value("executionMode") == "parallel"
        ? ProjectCollaborationMode::Parallel : ProjectCollaborationMode::Serial;
    return activeId_.isEmpty() || ids.contains(activeId_);
}

bool ProjectModule::OpenProject(const QString& path, QString& error) {
    const QFileInfo info(path);
    if (path.trimmed().isEmpty() || !info.isDir() || info.canonicalFilePath().isEmpty()) {
        error = QStringLiteral("工作区目录不存在：%1").arg(path);
        return false;
    }
    const QString canonical = info.canonicalFilePath();
    for (const auto& project : projects_) {
        if (QDir(project.path) == QDir(canonical)) return SelectProject(project.id, error);
    }
    auto name = QFileInfo(canonical).fileName();
    if (name.isEmpty()) name = QDir::toNativeSeparators(canonical);
    return CreateProject({canonical, name, {}}, error);
}

bool ProjectModule::CreateProject(const ProjectSetup& setup, QString& error) {
    auto checked = setup;
    return prepareProject(checked, {}, error) && CommitCreation(checked, error);
}

bool ProjectModule::CommitCreation(const ProjectSetup& setup, QString& error) {
    const auto& root = setup.root;
    for (const auto& project : projects_) {
        if (QDir(project.path) == QDir(root)) {
            error = QStringLiteral("这个项目目录已经在左侧项目树中。");
            return false;
        }
    }
    AgentModelProfile profile;
    if (!setup.mainModelProfileId.isEmpty() && !ResolveModelProfile(setup.mainModelProfileId, profile, error)) return false;
    QSet<QString> names{QStringLiteral("项目主会话")};
    QList<InitialChildSession> seeds;
    for (const auto& child : setup.children) {
        ProjectChildSetup entry{child.name.trimmed(), child.responsibility.trimmed(), {}, child.modelProfileId};
        const auto field = QStringLiteral("第 %1 个子会话：").arg(seeds.size() + 1);
        if (!entry.modelProfileId.isEmpty() && !ResolveModelProfile(entry.modelProfileId, profile, error)) {
            error.prepend(field);
            return false;
        }
        if (entry.name.isEmpty() || entry.responsibility.isEmpty()) {
            error = field + QStringLiteral("请填写名称与负责的任务。");
            return false;
        }
        if (names.contains(entry.name.toCaseFolded())) {
            error = field + QStringLiteral("会话名称重复：") + entry.name;
            return false;
        }
        names.insert(entry.name.toCaseFolded());
        const auto absolute = SessionDirectories::resolve(root, child.directories, error);
        if (absolute.isEmpty()) {
            error.prepend(field);
            return false;
        }
        for (const auto& path : absolute) {
            const auto relative = QDir(root).relativeFilePath(path);
            if (!entry.directories.contains(relative)) entry.directories.append(relative);
        }
        seeds.append({QUuid::createUuid().toString(QUuid::WithoutBraces), entry});
    }
    const QString previous = activeId_;
    activeId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    projects_.append({activeId_, setup.name, root, setup.mainModelProfileId, setup.outputDirectory, setup.additionalDirectories});
    if (!seeds.isEmpty()) initialChildren_.insert(activeId_, seeds);
    if (!Save(error)) {
        initialChildren_.remove(activeId_);
        projects_.removeLast();
        activeId_ = previous;
        return false;
    }
    Notify();
    return true;
}

AgentProject ProjectModule::FindProject(const QString& id) const {
    for (const auto& project : projects_)
        if (project.id == id) return project;
    return {};
}

bool ProjectModule::SetOutputDirectory(const QString& id, const QString& directory, QString& error) {
    return UpdateProject(id, FindProject(id).name, directory, error);
}

bool ProjectModule::UpdateProject(const QString& id, const QString& name, const QString& directory, QString& error) {
    const auto before = FindProject(id);
    if (before.id.isEmpty()) {
        error = QStringLiteral("未找到指定项目。");
        return false;
    }
    ProjectSetup checked{before.path, name, {}, {}, directory, before.additionalDirectories};
    return prepareProject(checked, before, error) && CommitEdit(before, checked, error);
}

void ProjectModule::SubmitProject(const QString& id, ProjectSetup setup, QObject* request,
                                  std::function<void(QString)> finished) {
    const auto before = FindProject(id);
    if (!id.isEmpty() && before.id.isEmpty()) {
        finished(QStringLiteral("项目已移除。"));
        return;
    }
    validation_.Post([before, setup = std::move(setup)]() mutable {
        QString error;
        if (!prepareProject(setup, before, error) && error.isEmpty()) error = QStringLiteral("目录检查失败。");
        return std::make_pair(std::move(setup), error);
    }, [this, before, owner = QPointer<QObject>(request), finished = std::move(finished)](auto result) {
        if (!owner) return;
        auto& [checked, error] = result;
        if (error.isEmpty()) {
            const bool saved = before.id.isEmpty() ? CommitCreation(checked, error) : CommitEdit(before, checked, error);
            if (!saved && error.isEmpty()) error = QStringLiteral("保存项目失败。");
        }
        if (owner) finished(error);
    });
}

bool ProjectModule::CommitEdit(const AgentProject& before, const ProjectSetup& checked, QString& error) {
    for (auto& project : projects_) {
        if (project.id != before.id) continue;
        if (project.name != before.name || project.outputDirectory != before.outputDirectory || project.path != before.path ||
            project.additionalDirectories != before.additionalDirectories) {
            error = QStringLiteral("项目设置已变更，请重新打开后再编辑。");
            return false;
        }
        if (project.name == checked.name && project.outputDirectory == checked.outputDirectory &&
            project.additionalDirectories == checked.additionalDirectories) return true;
        project.name = checked.name;
        project.outputDirectory = checked.outputDirectory;
        project.additionalDirectories = checked.additionalDirectories;
        if (!Save(error)) {
            project = before;
            return false;
        }
        Notify();
        return true;
    }
    error = QStringLiteral("未找到指定项目。");
    return false;
}

bool ProjectModule::SelectProject(const QString& id, QString& error) {
    for (const auto& project : projects_) {
        if (project.id != id) continue;
        if (activeId_ == id) return true;
        const QString previous = activeId_;
        activeId_ = id;
        if (!Save(error)) {
            activeId_ = previous;
            return false;
        }
        Notify();
        return true;
    }
    error = QStringLiteral("未找到指定项目");
    return false;
}

bool ProjectModule::RegisterRemovalCheck(const std::shared_ptr<const Check>& check) {
    if (!check || !*check || !removalCheck_.expired()) return false;
    removalCheck_ = check;
    return true;
}

bool ProjectModule::RemoveProject(const QString& id, QString& error) {
    error.clear();
    const auto it = std::find_if(projects_.cbegin(), projects_.cend(),
        [&](const AgentProject& project) { return project.id == id; });
    if (it == projects_.cend()) {
        error = QStringLiteral("该项目已从工作区移除。");
        return false;
    }
    const auto check = removalCheck_.lock();
    if (!check || !*check) {
        error = QStringLiteral("无法核对项目会话的执行状态。");
        return false;
    }
    QStringList ids;
    if (!(*check)(id,ids,error)) return false;
    if (ids.isEmpty() || ids.contains(QString{})) {
        error = QStringLiteral("项目会话名册不完整，不能删除。");
        return false;
    }
    ids.append(id);
    const auto index = it - projects_.cbegin();
    const auto previous = activeId_;
    const auto project = projects_.takeAt(index);
    if (activeId_ == id)
        activeId_ = projects_.isEmpty() ? QString{} : projects_.at(qMin(index, projects_.size()-1)).id;
    for (const auto& key : ids) removedIds_.insert(key);
    if (!Save(error)) {
        for (const auto& key : ids) removedIds_.remove(key);
        projects_.insert(index, project);
        activeId_ = previous;
        return false;
    }
    initialChildren_.remove(id);
    Notify();
    return true;
}

bool ProjectModule::Save(QString& error) const {
    QJsonArray rows;
    for (const auto& project : projects_) {
        QJsonObject row{{"id", project.id}, {"name", project.name}, {"path", project.path},
                        {"outputDirectory", project.outputDirectory},
                        {"additionalDirectories", QJsonArray::fromStringList(project.additionalDirectories)}};
        if (!project.initialMainModelProfileId.isEmpty()) row.insert("initialMainModelProfileId", project.initialMainModelProfileId);
        QJsonArray children;
        for (const auto& seed : initialChildren_.value(project.id)) {
            children.append(QJsonObject{{"id", seed.id}, {"name", seed.assignment.name},
                {"responsibility", seed.assignment.responsibility}, {"modelProfileId", seed.assignment.modelProfileId},
                {"directories", QJsonArray::fromStringList(seed.assignment.directories)}});
        }
        if (!children.isEmpty()) row.insert("initialChildren", children);
        rows.append(row);
    }
    QJsonObject state{{"activeProject", activeId_}, {"projects", rows},
        {"executionMode", mode_ == ProjectCollaborationMode::Parallel ? "parallel" : "serial"}};
    if (!removedIds_.isEmpty()) {
        auto keys = removedIds_.values();
        std::sort(keys.begin(), keys.end());
        state["removedIds"] = QJsonArray::fromStringList(keys);
    }
    return AgentApp::StateFile::Save(statePath_, state, error);
}

ProjectCollaborationMode ProjectModule::ExecutionMode() const { return mode_; }

bool ProjectModule::SetExecutionMode(ProjectCollaborationMode mode, QString& error) {
    error.clear();
    if (mode == mode_) return true;
    if (mode != ProjectCollaborationMode::Serial && mode != ProjectCollaborationMode::Parallel) {
        error = QStringLiteral("执行方式无效");
        return false;
    }
    const auto previous = std::exchange(mode_, mode);
    if (!Save(error)) { mode_ = previous; return false; }
    Notify();
    return true;
}

quint64 ProjectModule::Subscribe(std::function<void()> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ProjectModule::Notify() {
    const auto keys = listeners_.keys();
    for (const auto token : keys) {
        const auto listener = listeners_.value(token);
        if (listener) listener();
    }
}

void ProjectModule::Release(AgentApp::AgentModuleApi*) noexcept {
    validation_.Close();
    modelListeners_.clear();
    listeners_.clear();
    projects_.clear();
    removedIds_.clear();
    removalCheck_.reset();
    initialChildren_.clear();
    mode_ = ProjectCollaborationMode::Serial;
    activeId_.clear();
    lock_.reset();
}

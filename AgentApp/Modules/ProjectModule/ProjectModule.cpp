#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketPaths.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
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
            error = QStringLiteral("输出目录的相对路径无效或超出项目根目录。项目外的目录请填写本机绝对路径。");
            return {};
        }
        path = QDir(root).filePath(path);
    }
#ifdef Q_OS_WIN
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
    const bool local = path.contains(drive);
    if (local) path[0] = path.at(0).toUpper();
    constexpr int volumeLength = 3;
#else
    const bool local = path.startsWith('/') && !path.startsWith("//");
    constexpr int volumeLength = 1;
#endif
    path = QDir::cleanPath(path);
    const auto relative = path.mid(volumeLength);
    if (!local || !relative.isValidUtf16() || (!relative.isEmpty() && !TicketPaths::safeRelative(relative))) {
        error = QStringLiteral("输出目录必须是有效的本机目录路径。");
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
#ifdef Q_OS_WIN
    const auto volume = QDir::toNativeSeparators(current);
    const auto type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(volume.utf16()));
    if (type == DRIVE_REMOTE || type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR) {
        error = QStringLiteral("请选择本机可用磁盘上的输出目录。");
        return {};
    }
#endif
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
    }
    return path;
}
}

bool ProjectModule::Initialize(AgentApp::AgentModuleApi* api) {
    moduleApi_ = api;
    auto location = qEnvironmentVariable("AGENTAPP_DATA_DIR");
    if (location.isEmpty()) location = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (location.isEmpty() || !QDir().mkpath(location)) {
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
    lock_ = std::make_unique<QLockFile>(dir.filePath("client.lock"));
    lock_->setStaleLockTime(0);
    if (!lock_->tryLock(0)) {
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
    bool allParallel = !state.value("projects").toArray().isEmpty();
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
        allParallel &= row.value("collaborationMode") == "parallel";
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
    const auto mode = state.value("executionMode");
    mode_ = (mode == "parallel" || (mode.isUndefined() && allParallel))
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
    error.clear();
    const QFileInfo info(setup.root.trimmed());
    const auto root = info.canonicalFilePath();
    const auto name = setup.name.trimmed();
    if (info.isRelative() || !info.isDir() || root.isEmpty() || name.isEmpty()) {
        error = QStringLiteral("请填写项目名称，并选择已存在的项目根目录（绝对路径）。");
        return false;
    }
    for (const auto& project : projects_) {
        if (QDir(project.path) == QDir(root)) {
            error = QStringLiteral("这个项目目录已经在左侧项目树中。");
            return false;
        }
    }
    const auto output = outputPath(root, setup.outputDirectory, error);
    if (output.isEmpty()) return false;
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
    projects_.append({activeId_, name, root, setup.mainModelProfileId, output});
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

bool ProjectModule::SetOutputDirectory(const QString& projectId, const QString& directory, QString& error) {
    error.clear();
    for (auto& project : projects_) {
        if (project.id != projectId) continue;
        const auto output = outputPath(project.path, directory, error);
        if (output.isEmpty()) return false;
        if (project.outputDirectory == output) return true;
        const auto previous = std::exchange(project.outputDirectory, output);
        if (!Save(error)) {
            project.outputDirectory = previous;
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

bool ProjectModule::RemoveProject(const QString& id, QString& error) {
    error.clear();
    const auto it = std::find_if(projects_.cbegin(), projects_.cend(),
        [&](const AgentProject& project) { return project.id == id; });
    if (it == projects_.cend()) {
        error = QStringLiteral("该项目已从工作区移除。");
        return false;
    }
    const auto* roster = moduleApi_->GetAgentModule<IProjectRemovalRoster>("SessionModule");
    if (!roster) {
        error = QStringLiteral("无法核对项目会话的执行状态。");
        return false;
    }
    QStringList ids{id};
    if (!roster->CollectIdleSessions(id, ids, error)) return false;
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
                        {"outputDirectory", project.outputDirectory}};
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
    modelListeners_.clear();
    listeners_.clear();
    projects_.clear();
    removedIds_.clear();
    moduleApi_ = nullptr;
    initialChildren_.clear();
    mode_ = ProjectCollaborationMode::Serial;
    activeId_.clear();
    lock_.reset();
}

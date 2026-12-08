#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "../Shared/SessionDirectories.h"

#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <utility>

bool ProjectModule::Initialize(AgentApp::AgentModuleApi*) {
    auto location = qEnvironmentVariable("AGENTAPP_DATA_DIR");
    if (location.isEmpty()) location = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (location.isEmpty() || !QDir().mkpath(location)) {
        qCritical() << "Cannot create AgentApp data directory" << location;
        return false;
    }
    const QDir dir(QDir(location).absolutePath());
    dataDirectory_ = dir.absolutePath();
    statePath_ = dir.filePath("projects.json");
    lock_ = std::make_unique<QLockFile>(dir.filePath("client.lock"));
    lock_->setStaleLockTime(0);
    if (!lock_->tryLock(0)) {
        qCritical() << "AgentApp data directory already in use or not writable:" << dataDirectory_;
        return false;
    }
    QString error;
    QJsonObject state;
    if (!AgentApp::StateFile::Load(statePath_, state, error)) {
        qCritical().noquote() << error;
        return false;
    }
    if (state.isEmpty()) return true;
    activeId_ = state.value("activeProject").toString();
    if (!state.value("projects").isArray()) return false;
    bool allParallel = !state.value("projects").toArray().isEmpty();
    QSet<QString> ids, childIds;
    for (const auto value : state.value("projects").toArray()) {
        const auto row = value.toObject();
        AgentProject project{row.value("id").toString(), row.value("name").toString(), row.value("path").toString()};
        if (project.id.isEmpty() || project.name.isEmpty() || !QDir::isAbsolutePath(project.path) || ids.contains(project.id))
            return false;
        allParallel &= row.value("collaborationMode") == "parallel";
        const auto initial = row.value("initialChildren");
        if (!initial.isUndefined() && !initial.isArray()) return false;
        for (const auto& value : initial.toArray()) {
            const auto child = value.toObject();
            InitialChildSession seed{child.value("id").toString(),
                {child.value("name").toString(), child.value("responsibility").toString(), {}}};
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
    QSet<QString> names{QStringLiteral("项目主会话")};
    QList<InitialChildSession> seeds;
    for (const auto& child : setup.children) {
        ProjectChildSetup entry{child.name.trimmed(), child.responsibility.trimmed(), {}};
        const auto field = QStringLiteral("第 %1 个子会话：").arg(seeds.size() + 1);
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
    projects_.append({activeId_, name, root});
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

bool ProjectModule::Save(QString& error) const {
    QJsonArray rows;
    for (const auto& project : projects_) {
        QJsonObject row{{"id", project.id}, {"name", project.name}, {"path", project.path}};
        QJsonArray children;
        for (const auto& seed : initialChildren_.value(project.id)) {
            children.append(QJsonObject{{"id", seed.id}, {"name", seed.assignment.name},
                {"responsibility", seed.assignment.responsibility},
                {"directories", QJsonArray::fromStringList(seed.assignment.directories)}});
        }
        if (!children.isEmpty()) row.insert("initialChildren", children);
        rows.append(row);
    }
    return AgentApp::StateFile::Save(statePath_, {{"activeProject", activeId_}, {"projects", rows},
        {"executionMode", mode_ == ProjectCollaborationMode::Parallel ? "parallel" : "serial"}}, error);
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
    listeners_.clear();
    projects_.clear();
    initialChildren_.clear();
    mode_ = ProjectCollaborationMode::Serial;
    activeId_.clear();
    lock_.reset();
}

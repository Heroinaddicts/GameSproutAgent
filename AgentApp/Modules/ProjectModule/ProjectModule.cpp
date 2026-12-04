#include "ProjectModule.h"
#include "AgentStateFile.h"

#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>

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
    QSet<QString> ids;
    for (const auto value : state.value("projects").toArray()) {
        const auto row = value.toObject();
        AgentProject project{row.value("id").toString(), row.value("name").toString(), row.value("path").toString()};
        if (project.id.isEmpty() || project.name.isEmpty() || !QDir::isAbsolutePath(project.path) || ids.contains(project.id))
            return false;
        const auto mode = row.value("collaborationMode");
        if (mode == "parallel") parallelProjects_.insert(project.id);
        else if (!mode.isUndefined() && mode != "serial")
            qWarning().noquote() << "Unknown project collaboration mode; using serial for" << project.name;
        ids.insert(project.id);
        projects_.append(project);
    }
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
    const QString previous = activeId_;
    activeId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    projects_.append({activeId_, name, canonical});
    if (!Save(error)) {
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
    for (const auto& project : projects_)
        rows.append(QJsonObject{{"id", project.id}, {"name", project.name}, {"path", project.path},
                                {"collaborationMode",parallelProjects_.contains(project.id) ? "parallel" : "serial"}});
    return AgentApp::StateFile::Save(statePath_, {{"activeProject", activeId_}, {"projects", rows}}, error);
}

ProjectCollaborationMode ProjectModule::CollaborationMode(const QString& id) const {
    return parallelProjects_.contains(id) ? ProjectCollaborationMode::Parallel : ProjectCollaborationMode::Serial;
}

bool ProjectModule::SetCollaborationMode(const QString& id, ProjectCollaborationMode mode, QString& error) {
    error.clear();
    if (mode != ProjectCollaborationMode::Serial && mode != ProjectCollaborationMode::Parallel) {
        error = QStringLiteral("无效的项目协作方式");
        return false;
    }
    for (const auto& project : projects_) {
        if (project.id != id) continue;
        if (CollaborationMode(id) == mode) return true;
        const bool parallel = mode == ProjectCollaborationMode::Parallel;
        if (parallel) parallelProjects_.insert(id);
        else parallelProjects_.remove(id);
        if (!Save(error)) {
            if (parallel) parallelProjects_.remove(id);
            else parallelProjects_.insert(id);
            return false;
        }
        Notify();
        return true;
    }
    error = QStringLiteral("未找到指定项目");
    return false;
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
    parallelProjects_.clear();
    activeId_.clear();
    lock_.reset();
}

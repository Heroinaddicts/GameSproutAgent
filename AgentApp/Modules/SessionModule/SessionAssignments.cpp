#include "SessionModule.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>
#include <QUuid>

QString SessionModule::MainSessionId(const QString& projectId) {
    // Once projects.json commits, the main session exists even if the client exits before
    // the first chat or before sessions.json is written.
    static const QUuid projectNamespace(QStringLiteral("{e427b384-2a44-49bb-8104-cea7f0559698}"));
    return QUuid::createUuidV5(projectNamespace, projectId.toUtf8()).toString(QUuid::WithoutBraces);
}

bool SessionModule::NameInUse(const QString& projectId, const QString& name, const QString& exceptId) const {
    for (const auto& session : sessions_)
        if (session.projectId == projectId && session.id != exceptId &&
            session.name.compare(name, Qt::CaseInsensitive) == 0) return true;
    return false;
}

void SessionModule::EnsureMainSessions() {
    for (const auto& project : projects_->Projects()) {
        const QString id = MainSessionId(project.id);
        if (!sessions_.contains(id)) {
            AgentSession main;
            main.id = id;
            main.projectId = project.id;
            const auto baseName = QStringLiteral("项目主会话");
            main.name = baseName;
            for (int suffix = 2; NameInUse(project.id, main.name); ++suffix)
                main.name = QStringLiteral("%1 (%2)").arg(baseName).arg(suffix);
            main.responsibility = QStringLiteral("统筹项目任务、协调子会话并验收交付");
            sessions_.insert(id, main);
            order_.append(id);
        }
        if (!selected_.contains(project.id)) selected_.insert(project.id, id);
    }
}

QStringList SessionModule::WorkingDirectories(const QString& projectId, const QStringList& relativeDirectories, QString& error) const {
    error.clear();
    if (relativeDirectories.isEmpty()) {
        error = QStringLiteral("请至少指定一个职责目录");
        return {};
    }
    const QString projectPath = ProjectPath(projectId);
    if (projectPath.isEmpty()) {
        error = QStringLiteral("未找到该会话的项目");
        return {};
    }
    ProjectFileAccess::Directory root(projectPath);
    if (root.resolved != projectPath || ProjectFileAccess::isLink(QFileInfo(projectPath))) {
        error = QStringLiteral("项目工作区不存在或路径已变化：%1").arg(projectPath);
        return {};
    }
    QStringList directories;
    for (const auto& relative : relativeDirectories) {
        const auto path = ProjectFileAccess::resolve(root.resolved, relative);
        if (!path.isEmpty() && QFileInfo(path).isDir()) {
            ProjectFileAccess::Directory bound(path);
            if (ProjectFileAccess::within(root.resolved, bound.resolved)) {
                directories.append(bound.resolved);
                continue;
            }
        }
        error = QStringLiteral("职责目录必须是项目内已存在的目录：%1").arg(relative);
        return {};
    }
    return directories;
}

bool SessionModule::SetAssignment(AgentSession& session, const QString& name, const QString& responsibility,
                                  const QStringList& relativeDirectories, QString& error) const {
    const auto newName = name.trimmed();
    const auto task = responsibility.trimmed();
    if (newName.isEmpty() || task.isEmpty()) {
        error = QStringLiteral("请填写子会话名称与负责的任务");
        return false;
    }
    if (NameInUse(session.projectId, newName, session.id)) {
        error = QStringLiteral("该项目已有同名会话");
        return false;
    }
    QStringList input;
    for (const auto& relative : relativeDirectories) input.append(relative.trimmed());
    const auto directories = WorkingDirectories(session.projectId, input, error);
    if (directories.isEmpty()) return false;
    const QDir root(ProjectPath(session.projectId));
    QStringList normalized;
    for (const auto& directory : directories) {
        const auto relative = root.relativeFilePath(directory);
        if (!normalized.contains(relative)) normalized.append(relative);
    }
    session.name = newName;
    session.responsibility = task;
    session.relativeDirectories = normalized;
    session.relativeDirectory = normalized.first();
    return true;
}

bool SessionModule::ConfigureChildSession(const QString& sessionId, const QString& name, const QString& responsibility,
                                         const QString& relativeDirectory, QString& error) {
    return ConfigureChildSessionWithDirectories(sessionId, name, responsibility, {relativeDirectory}, error);
}

bool SessionModule::ConfigureChildSessionWithDirectories(const QString& sessionId, const QString& name, const QString& responsibility,
                                                        const QStringList& relativeDirectories, QString& error) {
    auto session = sessions_.find(sessionId);
    if (session == sessions_.end() || session->parentSessionId.isEmpty()) {
        error = QStringLiteral("请选择一个项目子会话");
        return false;
    }
    const auto state = states_.constFind(sessionId);
    if (state != states_.cend() && (state->opening || state->chat.busy || !state->turnId.isEmpty())) {
        error = QStringLiteral("会话正在处理请求，请等本轮结束后再调整职责");
        return false;
    }
    const AgentSession previous = *session;
    AgentSession updated = previous;
    if (!SetAssignment(updated, name, responsibility, relativeDirectories, error)) return false;
    *session = updated;
    if (!Save(error)) {
        *session = previous;
        return false;
    }
    Notify({});
    if (projects_->ActiveProjectId() == updated.projectId && ActiveSessionId(updated.projectId) == sessionId)
        Open(updated);
    return true;
}

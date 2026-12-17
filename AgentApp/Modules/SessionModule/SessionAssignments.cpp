#include "SessionModule.h"
#include "../Shared/SessionDirectories.h"
#include "IProjectSetup.h"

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
            main.modelProfileId = project.initialMainModelProfileId;
            const auto baseName = QStringLiteral("项目主会话");
            main.name = baseName;
            for (int suffix = 2; NameInUse(project.id, main.name); ++suffix)
                main.name = QStringLiteral("%1 (%2)").arg(baseName).arg(suffix);
            main.responsibility = QStringLiteral("统筹项目任务、协调子会话并验收交付");
            sessions_.insert(id, main);
            order_.append(id);
        }
        if (const auto* setup = dynamic_cast<const IProjectSetup*>(projects_)) {
            for (const auto& seed : setup->InitialChildren(project.id)) {
                if (sessions_.contains(seed.id)) continue;
                AgentSession child;
                child.id = seed.id;
                child.projectId = project.id;
                child.parentSessionId = id;
                child.name = seed.assignment.name;
                child.modelProfileId = seed.assignment.modelProfileId;
                child.responsibility = seed.assignment.responsibility;
                child.relativeDirectories = seed.assignment.directories;
                child.relativeDirectory = child.relativeDirectories.first();
                sessions_.insert(child.id, child);
                order_.append(child.id);
            }
        }
        if (!selected_.contains(project.id)) selected_.insert(project.id, id);
    }
}

QStringList SessionModule::WorkingDirectories(const AgentSession& session, qint64 dispatchNumber, QString& error) const {
    // Project settings can change while a native thread stays open.
    AgentProject project;
    const bool lead = !dispatchNumber && session.parentSessionId.isEmpty();
    if (!SessionDirectories::boundProject(*projects_, session.projectId, project, error, lead)) return {};
    if (dispatchNumber) return SessionDirectories::resolve(project, session.relativeDirectories, error);
    return SessionDirectories::workspace(project, session, error);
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
    AgentProject project;
    if (!SessionDirectories::boundProject(*projects_, session.projectId, project, error)) return false;
    const auto directories = SessionDirectories::resolve(project, input, error);
    if (directories.isEmpty()) return false;
    const QDir root(project.path);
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
                                                        const QStringList& relativeDirectories, QString& error, std::optional<QString> modelProfileId) {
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
    if (modelProfileId && !AssignModel(updated, *modelProfileId, error)) return false;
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

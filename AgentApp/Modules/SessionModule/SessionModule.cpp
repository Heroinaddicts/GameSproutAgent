#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <QUuid>

namespace {
QString storedMode(AgentApprovalMode mode) {
    switch (mode) {
    case AgentApprovalMode::Ask: return QStringLiteral("ask");
    case AgentApprovalMode::AutoReview: return QStringLiteral("auto-review");
    case AgentApprovalMode::FullAccess: return QStringLiteral("full-access");
    }
    return {};
}

AgentApprovalMode loadMode(const QJsonObject& row) {
    const auto value = row.value("approvalMode");
    for (const auto mode : {AgentApprovalMode::Ask, AgentApprovalMode::AutoReview, AgentApprovalMode::FullAccess}) {
        if (value.toString() == storedMode(mode)) return mode;
    }
    if (!value.isUndefined())
        qWarning().noquote() << "Unknown approval mode; using Ask for session" << row.value("id").toString();
    return AgentApprovalMode::Ask;
}

bool loadDirectories(const QJsonObject& row, AgentSession& session, bool& migrated) {
    const auto stored = row.value("relativeDirectories");
    if (!stored.isUndefined() && !stored.isArray()) return false;
    const auto entries = stored.isUndefined() ? QJsonArray{row.value("relativeDirectory")} : stored.toArray();
    QStringList directories;
    for (const auto& entry : entries) {
        auto path = entry.toString();
        if (!ProjectFileAccess::validRelative(path)) return false;
        path = QDir::cleanPath(path.replace('\\', '/'));
        if (!directories.contains(path)) directories.append(path);
    }
    if (directories.isEmpty()) return false;
    session.relativeDirectories = directories;
    session.relativeDirectory = directories.first();
    if (stored != QJsonArray::fromStringList(directories) || row.value("relativeDirectory") != session.relativeDirectory)
        migrated = true;
    return true;
}
}

bool SessionModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, adapter_, CodexAdapterModule);
}

bool SessionModule::Launch(AgentApp::AgentModuleApi*) {
    statePath_ = QDir(projects_->DataDirectory()).filePath("sessions.json");
    QString error;
    if (!Load(error)) {
        qCritical().noquote() << "Cannot load session index:" << statePath_ << error;
        return false;
    }
    adapter_->SetListener([this](const CodexChatEvent& event) { Handle(event); });
    projectSubscription_ = projects_->Subscribe([this] { RestoreSelection(); });
    return projectSubscription_ != 0;
}

void SessionModule::LaunchFinished(AgentApp::AgentModuleApi*) {
    RestoreSelection();
}

bool SessionModule::Load(QString& error) {
    QJsonObject state;
    if (!AgentApp::StateFile::Load(statePath_, state, error)) return false;
    if (!state.isEmpty() && (!state.value("sessions").isArray() || !state.value("selected").isObject())) return false;
    QSet<QString> threads;
    bool migrated = false;
    for (const auto value : state.value("sessions").toArray()) {
        const auto row = value.toObject();
        AgentSession session{row.value("id").toString(), row.value("projectId").toString(),
                             row.value("name").toString(), row.value("threadId").toString(), loadMode(row)};
        if (session.id.isEmpty() || session.name.isEmpty() || sessions_.contains(session.id) ||
            ProjectPath(session.projectId).isEmpty()) return false;
        const auto rootId = MainSessionId(session.projectId);
        if (!row.contains("parentSessionId")) {
            // Preserve every legacy conversation (including one named "项目主会话") as its own child.
            if (session.id == rootId) return false;
            session.parentSessionId = rootId;
            session.responsibility = session.name;
            migrated = true;
        } else {
            session.parentSessionId = row.value("parentSessionId").toString();
            session.responsibility = row.value("responsibility").toString();
            const bool main = session.id == rootId;
            if (!row.value("parentSessionId").isString() || session.responsibility.trimmed().isEmpty() ||
                !loadDirectories(row, session, migrated) ||
                (main ? !session.parentSessionId.isEmpty() || session.relativeDirectories != QStringList{"."}
                      : session.parentSessionId != rootId)) {
                error = QStringLiteral("会话 %1 的归属或职责目录无效").arg(session.name);
                return false;
            }
        }
        if (!session.threadId.isEmpty()) {
            if (threads.contains(session.threadId)) return false;
            threads.insert(session.threadId);
            if (row.value("provisional").toBool()) provisionalThreads_.insert(session.id);
        }
        sessions_.insert(session.id, session);
        order_.append(session.id);
    }
    const auto selected = state.value("selected").toObject();
    for (auto it = selected.begin(); it != selected.end(); ++it) {
        const auto id = it.value().toString();
        if (!sessions_.contains(id) || sessions_.value(id).projectId != it.key()) return false;
        selected_.insert(it.key(), id);
    }
    EnsureMainSessions();
    return !migrated || Save(error);
}

bool SessionModule::Save(QString& error) const {
    QJsonArray sessions;
    for (const auto& id : order_) {
        const auto s = sessions_.value(id);
        sessions.append(QJsonObject{{"id", s.id}, {"projectId", s.projectId}, {"name", s.name},
                                   {"threadId", s.threadId}, {"provisional", provisionalThreads_.contains(s.id)},
                                   {"approvalMode", storedMode(s.approvalMode)}, {"parentSessionId", s.parentSessionId},
                                   {"responsibility", s.responsibility}, {"relativeDirectory", s.relativeDirectory},
                                   {"relativeDirectories", QJsonArray::fromStringList(s.relativeDirectories)}});
    }
    QJsonObject selected;
    for (auto it = selected_.cbegin(); it != selected_.cend(); ++it) selected.insert(it.key(), it.value());
    return AgentApp::StateFile::Save(statePath_, {{"sessions", sessions}, {"selected", selected}}, error);
}

QString SessionModule::ProjectPath(const QString& projectId) const {
    for (const auto& project : projects_->Projects())
        if (project.id == projectId) return project.path;
    return {};
}

QList<AgentSession> SessionModule::Sessions(const QString& projectId) const {
    QList<AgentSession> result;
    for (const auto& id : order_) {
        const auto s = sessions_.value(id);
        if (s.projectId != projectId) continue;
        if (s.parentSessionId.isEmpty()) result.prepend(s);
        else result.append(s);
    }
    return result;
}

bool SessionModule::CreateSession(const QString& projectId, const QString& name, QString& error) {
    return CreateChildSession(projectId, name, name, QStringLiteral("."), error);
}

bool SessionModule::CreateChildSession(const QString& projectId, const QString& name, const QString& responsibility,
                                      const QString& relativeDirectory, QString& error) {
    return CreateChildSessionWithDirectories(projectId, name, responsibility, {relativeDirectory}, error);
}

bool SessionModule::CreateChildSessionWithDirectories(const QString& projectId, const QString& name, const QString& responsibility,
                                                      const QStringList& relativeDirectories, QString& error) {
    AgentSession s;
    s.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    s.projectId = projectId;
    s.parentSessionId = MainSessionId(projectId);
    if (!SetAssignment(s, name, responsibility, relativeDirectories, error)) return false;
    const auto previous = selected_.value(projectId);
    sessions_.insert(s.id, s);
    order_.append(s.id);
    selected_.insert(projectId, s.id);
    if (!Save(error)) {
        sessions_.remove(s.id);
        order_.removeLast();
        if (previous.isEmpty()) selected_.remove(projectId);
        else selected_.insert(projectId, previous);
        return false;
    }
    // An unused Codex thread has no rollout to resume. Allocate it on the first Send.
    Notify({});
    return true;
}

bool SessionModule::SelectSession(const QString& projectId, const QString& sessionId, QString& error) {
    const auto session = sessions_.value(sessionId);
    if (session.id.isEmpty() || session.projectId != projectId) {
        error = QStringLiteral("会话不属于所选项目");
        return false;
    }
    const auto previous = selected_.value(projectId);
    if (previous != sessionId) {
        selected_.insert(projectId, sessionId);
        if (!Save(error)) {
            if (previous.isEmpty()) selected_.remove(projectId);
            else selected_.insert(projectId, previous);
            return false;
        }
        Notify({});
    }
    Open(session);
    return true;
}

void SessionModule::RestoreSelection() {
    EnsureMainSessions();
    Notify({});
    const auto session = sessions_.value(selected_.value(projects_->ActiveProjectId()));
    if (!session.id.isEmpty()) Open(session);
}

bool SessionModule::SetApprovalMode(const QString& sessionId, AgentApprovalMode mode, QString& error) {
    auto session = sessions_.find(sessionId);
    if (session == sessions_.end() || storedMode(mode).isEmpty()) {
        error = QStringLiteral("会话不存在或审批模式无效");
        return false;
    }
    if (session->approvalMode == mode) return true;
    const auto state = states_.constFind(sessionId);
    if (state != states_.cend() && (state->opening || state->chat.busy || !state->turnId.isEmpty())) {
        error = QStringLiteral("会话正在处理请求，请等本轮结束后再更改审批模式");
        return false;
    }
    const auto previous = session->approvalMode;
    session->approvalMode = mode;
    if (!Save(error)) {
        session->approvalMode = previous;
        return false;
    }
    Notify(sessionId);
    return true;
}

void SessionModule::Open(const AgentSession& session) {
    auto& state = states_[session.id];
    if (state.opened || state.opening || (session.threadId.isEmpty() && state.queuedText.isEmpty())) return;
    QString error;
    const auto directories = WorkingDirectories(session.projectId, session.relativeDirectories, error);
    if (directories.isEmpty()) {
        PreserveUnconfirmed(state);
        state.chat.error = error;
        Notify(session.id);
        return;
    }
    state.opening = true;
    state.chat.busy = true;
    state.chat.error.clear();
    Notify(session.id);
    adapter_->Open(session.id, directories, session.threadId, session.approvalMode);
}

AgentConversation SessionModule::Conversation(const QString& sessionId) const {
    const auto it = states_.constFind(sessionId);
    return it == states_.cend() ? AgentConversation{} : it->chat;
}

bool SessionModule::Send(const QString& sessionId, const QString& text, QString& error) {
    const auto s = sessions_.value(sessionId);
    if (s.id.isEmpty() || text.trimmed().isEmpty()) {
        error = QStringLiteral("请选择会话并输入消息");
        return false;
    }
    const auto directories = WorkingDirectories(s.projectId, s.relativeDirectories, error);
    if (directories.isEmpty()) return false;
    auto& state = states_[sessionId];
    if (state.chat.busy) {
        error = QStringLiteral("该会话正在处理请求");
        return false;
    }
    state.chat.error.clear();
    state.chat.unsentText.clear();
    state.unconfirmedText = text;
    if (!state.opened) {
        state.queuedText = text;
        Open(s);
    } else {
        state.chat.busy = true;
        Notify(sessionId);
        adapter_->Send(sessionId, text, s.approvalMode, directories);
    }
    return true;
}

bool SessionModule::Interrupt(const QString& sessionId, QString& error) {
    auto it = states_.find(sessionId);
    if (it == states_.end() || !it->chat.canInterrupt) {
        error = QStringLiteral("没有可中断的回合");
        return false;
    }
    it->chat.canInterrupt = false;
    Notify(sessionId);
    adapter_->Interrupt(sessionId);
    return true;
}

void SessionModule::PutMessage(State& state, const QString& itemId, const QString& role, const QString& text) {
    if (itemId.isEmpty()) return;
    const auto pos = state.messagePositions.constFind(itemId);
    if (pos != state.messagePositions.cend()) {
        state.chat.messages[*pos] = {role, text};
        return;
    }
    state.messagePositions.insert(itemId, state.chat.messages.size());
    state.chat.messages.append(AgentChatMessage{role, text});
}

void SessionModule::PreserveUnconfirmed(State& state) {
    state.queuedText.clear();
    if (state.unconfirmedText.isEmpty()) return;
    state.chat.unsentText = std::move(state.unconfirmedText);
    state.unconfirmedText.clear();
    ++state.chat.unsentRevision;
}

void SessionModule::Handle(const CodexChatEvent& event) {
    auto sit = sessions_.find(event.sessionId);
    if (sit == sessions_.end()) return;
    auto& state = states_[event.sessionId];
    if (!event.threadId.isEmpty() && !sit->threadId.isEmpty() && event.threadId != sit->threadId) return;

    switch (event.kind) {
    case CodexChatEvent::Snapshot: {
        if (event.threadId.isEmpty()) return;
        state.opening = false;
        if (sit->threadId.isEmpty()) {
            sit->threadId = event.threadId;
            provisionalThreads_.insert(event.sessionId);
            if (!Save(state.chat.error)) {
                provisionalThreads_.remove(event.sessionId);
                sit->threadId.clear();
                PreserveUnconfirmed(state);
                state.chat.busy = false;
                Notify(event.sessionId);
                return;
            }
        }
        state.opened = true;
        state.chat.messages.clear();
        state.chat.error.clear();
        state.messagePositions.clear();
        state.turnId = event.turnId;
        state.chat.busy = !state.turnId.isEmpty();
        state.chat.canInterrupt = state.chat.busy;
        state.chat.lastTurnId = state.turnId.isEmpty() ? event.lastTurnId : state.turnId;
        state.chat.interrupted = event.lastTurnStatus == QStringLiteral("interrupted");
        if (!state.chat.busy && (event.lastTurnStatus == QStringLiteral("failed") || !event.lastTurnError.isEmpty()))
            state.chat.error = event.lastTurnError.isEmpty() ? QStringLiteral("Codex 回合失败。") : event.lastTurnError;
        for (const auto& msg : event.history) PutMessage(state, msg.id, msg.role, msg.text);
        QString pending;
        pending.swap(state.queuedText);
        if (!pending.isEmpty() && state.chat.busy) {
            PreserveUnconfirmed(state);
            state.chat.error = QStringLiteral("恢复的会话正在执行上一回合，请在结束后发送");
        } else if (!pending.isEmpty()) {
            const auto directories = WorkingDirectories(sit->projectId, sit->relativeDirectories, state.chat.error);
            if (directories.isEmpty()) PreserveUnconfirmed(state);
            else {
                state.chat.busy = true;
                adapter_->Send(event.sessionId, pending, sit->approvalMode, directories);
            }
        }
        break;
    }
    case CodexChatEvent::UserMessage:
        if (event.text == state.unconfirmedText && !state.messagePositions.contains(event.itemId))
            state.unconfirmedText.clear();
        if (provisionalThreads_.remove(event.sessionId)) Save(state.chat.error);
        PutMessage(state, event.itemId, "user", event.text);
        break;
    case CodexChatEvent::AssistantMessage:
        PutMessage(state, event.itemId, "assistant", event.text);
        break;
    case CodexChatEvent::TurnStarted:
        state.turnId = event.turnId;
        state.chat.lastTurnId = event.turnId;
        state.chat.interrupted = false;
        state.chat.busy = true;
        state.chat.canInterrupt = true;
        break;
    case CodexChatEvent::TurnFinished:
        if (!state.turnId.isEmpty() && !event.turnId.isEmpty() && event.turnId != state.turnId) return;
        state.chat.busy = false;
        state.chat.canInterrupt = false;
        state.chat.interrupted = event.text == QStringLiteral("interrupted");
        state.turnId.clear();
        break;
    case CodexChatEvent::InterruptFailed:
        if (state.turnId.isEmpty() || state.turnId != event.turnId) return;
        state.chat.error = event.text;
        state.chat.busy = true;
        state.chat.canInterrupt = true;
        break;
    case CodexChatEvent::Failure:
        if (!state.turnId.isEmpty() && !event.turnId.isEmpty() && event.turnId != state.turnId) return;
        state.chat.error = event.text;
        state.chat.busy = false;
        state.chat.canInterrupt = false;
        state.turnId.clear();
        if (state.opening && provisionalThreads_.contains(event.sessionId) &&
            event.text.contains(QStringLiteral("no rollout found"), Qt::CaseInsensitive)) {
            // A crash before the first turn can leave only a thread allocation. Resume must
            // explicitly confirm there is no rollout before allowing a new empty binding.
            const auto previousThread = sit->threadId;
            provisionalThreads_.remove(event.sessionId);
            sit->threadId.clear();
            if (!Save(state.chat.error)) {
                sit->threadId = previousThread;
                provisionalThreads_.insert(event.sessionId);
            } else {
                state.chat.error = QStringLiteral("上次发送未写入会话历史，请重新发送");
            }
        }
        PreserveUnconfirmed(state);
        if (event.needsReopen) {
            state.opening = false;
            state.opened = false;
        }
        break;
    }
    Notify(event.sessionId);
}

quint64 SessionModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void SessionModule::Notify(const QString& id) {
    const auto keys = listeners_.keys();
    for (const auto token : keys) {
        const auto listener = listeners_.value(token);
        if (listener) listener(id);
    }
}

void SessionModule::Release(AgentApp::AgentModuleApi*) noexcept {
    if (projectSubscription_ != 0) projects_->Unsubscribe(projectSubscription_);
    if (adapter_) adapter_->SetListener({});
    projectSubscription_ = 0;
    listeners_.clear();
    states_.clear();
    provisionalThreads_.clear();
    selected_.clear();
    sessions_.clear();
    order_.clear();
    projects_ = nullptr;
    adapter_ = nullptr;
}

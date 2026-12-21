#include "SessionModule.h"
#include "AgentStateFile.h"
#include "IModelSettings.h"
#include "ModelServiceError.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/ProjectSpecification.h"
#include "../Shared/SessionDirectories.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <utility>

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

bool loadDirectories(const QJsonObject& row, AgentSession& session) {
    const auto entries = row.value("relativeDirectories").toArray();
    QStringList directories;
    for (const auto& entry : entries) {
        auto path = entry.toString();
        if (!ProjectFileAccess::validRelative(path)) return false;
        path = QDir::cleanPath(path.replace('\\', '/'));
        if (ProjectFileAccess::inScratch(path)) return false;
        if (!directories.contains(path)) directories.append(path);
    }
    if (directories.isEmpty()) return false;
    session.relativeDirectories = directories;
    session.relativeDirectory = directories.first();
    return entries == QJsonArray::fromStringList(directories) &&
           (!row.contains("relativeDirectory") || row.value("relativeDirectory") == session.relativeDirectory);
}
}

bool SessionModule::Initialize(AgentApp::AgentModuleApi* api) {
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, adapter_, CodexAdapterModule) ||
        !AgentGetModule(api, collaboration_, CollaborationModule)) return false;
    dispatchLedger_ = dynamic_cast<const IDispatchLedger*>(collaboration_);
    requirements_ = api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
    resumeAdapter_ = dynamic_cast<ICodexRequirementResume*>(adapter_);
    return dispatchLedger_ != nullptr;
}

bool SessionModule::Launch(AgentApp::AgentModuleApi*) {
    removal_ = dynamic_cast<const IProjectRemoval*>(projects_);
    statePath_ = QDir(projects_->DataDirectory()).filePath("sessions.json");
    dispatchPath_ = QDir(projects_->DataDirectory()).filePath("collaboration-dispatch.json");
    QString error;
    if (!Load(error)) {
        qCritical().noquote() << "Cannot load session index:" << statePath_ << error;
        return false;
    }
    if (!LoadDispatches(error)) {
        qCritical().noquote() << "Cannot load collaboration dispatch index:" << dispatchPath_ << error;
        return false;
    }
    adapter_->SetListener([this](const CodexChatEvent& event) { Handle(event); });
    projectSubscription_ = projects_->Subscribe([this] { DropRemovedSessions(); RestoreSelection(); ScheduleDispatch(); });
    if (!projectSubscription_) return false;
    if (auto* guard = dynamic_cast<IProjectRemovalGuard*>(projects_)) {
        removalCheck_ = std::make_shared<const IProjectRemovalGuard::Check>(
            [this](const QString& id, QStringList& ids, QString& reason) { return CollectIdleSessions(id,ids,reason); });
        if (!guard->RegisterRemovalCheck(removalCheck_)) return false;
    }
    return true;
}

void SessionModule::LaunchFinished(AgentApp::AgentModuleApi*) {
    dispatchContext_ = new QObject;
    if (execution_ && adapter_->UsesProjectExecution()) {
        for (const auto& owner : std::as_const(unfinishedOwners_)) {
            const auto session = sessions_.value(owner);
            execution_->Remember(session.projectId,owner,owner,session.threadId,lastDispatchTurn_.value(owner).turnId);
        }
        for (const auto& job : std::as_const(dispatches_)) {
            if (job.work.phase != "starting" && job.work.phase != "running") continue;
            const auto session = sessions_.value(job.owner);
            execution_->Remember(session.projectId,session.id,session.id,session.threadId,job.work.turnId);
        }
    }
    if (execution_) executionSubscription_ = execution_->Subscribe([this](const QString& project) {
        for (const auto& session : Sessions(project)) {
            if (waitingForExecution_.contains(session.id) && !RecoveringExecution(session)) {
                waitingForExecution_.remove(session.id);
                ScheduleDispatch(); // Rebuild from the live ledger, never replay a captured grant.
            }
            Notify(session.id);
        }
    });
    HoldRestoredVerifications();
    ReadGuardianGrant();
    ReadContinuation();
    for (const auto& ticket : dispatchLedger_->DispatchSnapshot()) IndexReceipts(ticket);
    collaborationSubscription_ = collaboration_->Subscribe([this](const QString& project, qint64 number) {
        if (!number) return; // Session-local progress does not schedule a dispatch.
        // The signed receipt may be followed immediately by process loss. The
        // persisted queue must stop advertising this job before acknowledging it.
        const auto ledger = dispatchLedger_->DispatchSnapshot();
        const auto ticket = ledger.constFind(number);
        if (ticket != ledger.cend()) {
            IndexReceipts(*ticket);
            if (ticket->status == "signed" && dispatches_.contains(number) && dispatchStorageError_.isEmpty())
                SaveDispatches();
        }
        ScheduleDispatch();
        Notify(MainSessionId(project));
    });
    ScheduleDispatch();
    RestoreSelection(true);
}

bool SessionModule::Load(QString& error) {
    QJsonObject state;
    if (!AgentApp::StateFile::Load(statePath_, state, error)) return false;
    const auto grant = state.value("guardianGrant").toObject();
    guardianGrant_ = {grant.value("number").toInteger(), grant.value("project").toString(),
                      grant.value("originalOwner").toString()};
    if (!state.isEmpty() && (!state.value("sessions").isArray() || !state.value("selected").isObject())) return false;
    QSet<QString> threads;
    for (const auto value : state.value("sessions").toArray()) {
        const auto row = value.toObject();
        if (removal_ && removal_->IsRemoved(row.value("projectId").toString())) continue;
        AgentSession session{row.value("id").toString(), row.value("projectId").toString(),
                             row.value("name").toString(), row.value("threadId").toString(), loadMode(row)};
        if (session.id.isEmpty() || session.name.isEmpty() || sessions_.contains(session.id) ||
            ProjectPath(session.projectId).isEmpty()) return false;
        const auto profileId = row.value("modelProfileId");
        if (!profileId.isUndefined() && !profileId.isString()) {
            error = QStringLiteral("会话 %1 的模型配置标识无效").arg(session.name);
            return false;
        }
        session.modelProfileId = profileId.toString();
        const auto rootId = MainSessionId(session.projectId);
        session.parentSessionId = row.value("parentSessionId").toString();
        session.responsibility = row.value("responsibility").toString();
        const bool main = session.id == rootId;
        if (!row.value("parentSessionId").isString() || session.responsibility.trimmed().isEmpty() ||
            !loadDirectories(row, session) ||
            (main ? !session.parentSessionId.isEmpty() || session.relativeDirectories != QStringList{"."}
                  : session.parentSessionId != rootId)) {
            error = QStringLiteral("会话 %1 的归属或职责目录无效").arg(session.name);
            return false;
        }
        if (!session.threadId.isEmpty()) {
            if (threads.contains(session.threadId)) return false;
            threads.insert(session.threadId);
            if (row.value("provisional").toBool()) provisionalThreads_.insert(session.id);
        }
        sessions_.insert(session.id, session);
        if (!LoadDrafts(session,row,states_[session.id],error)) return false;
        order_.append(session.id);
    }
    const auto selected = state.value("selected").toObject();
    for (auto it = selected.begin(); it != selected.end(); ++it) {
        if (removal_ && removal_->IsRemoved(it.key())) continue;
        const auto id = it.value().toString();
        if (!sessions_.contains(id) || sessions_.value(id).projectId != it.key()) return false;
        selected_.insert(it.key(), id);
    }
    EnsureMainSessions();
    return true;
}

bool SessionModule::Save(QString& error) const {
    QJsonArray sessions;
    for (const auto& id : order_) {
        const auto s = sessions_.value(id);
        QJsonObject row{{"id", s.id}, {"projectId", s.projectId}, {"name", s.name},
                                   {"threadId", s.threadId}, {"provisional", provisionalThreads_.contains(s.id)},
                                   {"approvalMode", storedMode(s.approvalMode)}, {"parentSessionId", s.parentSessionId},
                                   {"responsibility", s.responsibility}, {"relativeDirectory", s.relativeDirectory},
                        {"relativeDirectories", QJsonArray::fromStringList(s.relativeDirectories)}};
        if (!s.modelProfileId.isEmpty()) row.insert("modelProfileId", s.modelProfileId);
        const auto it = states_.constFind(id);
        if (it != states_.cend() && !SaveDrafts(it.value(),row,error)) return false;
        sessions.append(row);
    }
    QJsonObject selected;
    for (auto it = selected_.cbegin(); it != selected_.cend(); ++it) selected.insert(it.key(), it.value());
    QJsonObject state{{"sessions", sessions}, {"selected", selected}};
    if (guardianGrant_.number > 0)
        state["guardianGrant"] = QJsonObject{{"number", guardianGrant_.number}, {"project", guardianGrant_.project},
                                             {"originalOwner", guardianGrant_.originalOwner}};
    return AgentApp::StateFile::Save(statePath_, state, error);
}

QString SessionModule::ProjectPath(const QString& projectId) const {
    for (const auto& project : projects_->Projects())
        if (project.id == projectId) return project.path;
    return {};
}

std::optional<SessionRosterEntry> SessionModule::FindSession(const QString& projectId, const QString& sessionId) const {
    const auto session = sessions_.constFind(sessionId);
    if (session == sessions_.cend() || session->projectId != projectId) return std::nullopt;
    return SessionRosterEntry{session->parentSessionId, session->threadId, session->relativeDirectories};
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
                                                      const QStringList& relativeDirectories, QString& error, const QString& modelProfileId) {
    AgentSession s;
    s.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    s.projectId = projectId;
    s.parentSessionId = MainSessionId(projectId);
    if (!SetAssignment(s, name, responsibility, relativeDirectories, error)) return false;
    if (!AssignModel(s, modelProfileId, error)) return false;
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

void SessionModule::RestoreSelection(bool startup) {
    EnsureMainSessions();
    Notify({});
    const auto session = sessions_.value(selected_.value(projects_->ActiveProjectId()));
    if (session.id.isEmpty()) return;
    if (!startup || (session.threadId.isEmpty() && !RecoveringExecution(session))) return Open(session);
    // Never block launcher initialization on a disconnected drive. Keep this
    // independent of the dispatch planner so other projects can still progress.
    auto& state = states_[session.id];
    if (state.opened || state.opening) return;
    for (const auto& project : projects_->Projects()) {
        if (project.id != session.projectId) continue;
        if (!project.rootDriveIdentity.isNull() && project.rootDriveIdentity.isEmpty()) return Open(session);
        state.opening = state.chat.busy = true;
        Notify(session.id);
        struct Result { QString identity, error; QStringList roots; };
        restoreChecks_.Post([project,session] {
            const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
            Result result;
            result.identity = project.rootDriveIdentity.isNull() ? drive.identity() : project.rootDriveIdentity;
            if (!SessionDirectories::checkRoot(project.path,drive,result.identity,result.error)) return result;
            result.roots = SessionDirectories::resolveChecked(project.path,session.relativeDirectories,result.error,drive);
            if (!result.roots.isEmpty() && session.parentSessionId.isEmpty())
                result.roots.append(project.additionalDirectories);
            return result;
        }, [this,session,project](Result result) {
            auto it = states_.find(session.id);
            if (it == states_.end() || !it->opening) return;
            it->opening = it->chat.busy = false;
            const auto live = sessions_.value(session.id);
            auto checked = project;
            checked.rootDriveIdentity = result.identity;
            if (!result.roots.isEmpty() && live.id == session.id && live.threadId == session.threadId &&
                live.relativeDirectories == session.relativeDirectories &&
                SessionDirectories::boundProject(*projects_,session.projectId,checked,result.error,session.parentSessionId.isEmpty()) &&
                checked.path == project.path && checked.additionalDirectories == project.additionalDirectories &&
                SessionDirectories::samePath(checked.rootDriveIdentity,result.identity)) {
                Open(live,0,result.roots);
            } else {
                PreserveUnconfirmed(*it);
                it->chat.error = result.error.isEmpty() ? QStringLiteral("恢复期间项目目录已变更，请重新打开会话。") : result.error;
                Notify(session.id);
                ScheduleDispatch();
            }
        });
        return;
    }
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
    const auto previousGrant = guardianGrant_;
    session->approvalMode = mode;
    const bool revokeGrant = session->id == guardianGrant_.originalOwner && mode != AgentApprovalMode::Ask;
    if (revokeGrant) guardianGrant_ = {};
    if (!Save(error)) {
        session->approvalMode = previous;
        guardianGrant_ = previousGrant;
        return false;
    }
    if (revokeGrant) recoveringAskTurn_.clear();
    Notify(sessionId);
    return true;
}

bool SessionModule::CollectIdleSessions(const QString& projectId, QStringList& ids, QString& error) const {
    if (!sessions_.contains(MainSessionId(projectId)) || !dispatchStorageError_.isEmpty() || !execution_) {
        error = QStringLiteral("无法核对项目会话和执行状态，请恢复后再删除项目。");
        return false;
    }
    for (const auto& session : Sessions(projectId)) {
        if (HasPendingModelWork(session)) {
            error = QStringLiteral("「%1」还有待处理的工作。请先停止任务或等它结束，再删除项目。").arg(session.name);
            return false;
        }
        ids.append(session.id);
    }
    if (!execution_->Work(projectId).isEmpty()) {
        error = QStringLiteral("该项目的 Agent 仍在执行或排队，请先停止任务或等它结束。");
        return false;
    }
    return true;
}

void SessionModule::DropRemovedSessions() {
    if (!removal_) return;
    bool changed = false;
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (!removal_->IsRemoved(it->projectId)) { ++it; continue; }
        const auto id = it.key();
        selected_.remove(it->projectId);
        order_.removeAll(id);
        states_.remove(id);
        provisionalThreads_.remove(id);
        lastDispatchTurn_.remove(id);
        lastDispatchEventId_.remove(id);
        it = sessions_.erase(it);
        changed = true;
    }
    if (!changed) return;
    for (auto it = dispatches_.begin(); it != dispatches_.end();) {
        if (removal_->IsRemoved(it->owner)) it = dispatches_.erase(it);
        else ++it;
    }
    if (removal_->IsRemoved(guardianGrant_.project)) guardianGrant_ = {};
    QString error;
    if (!Save(error)) qWarning().noquote() << error;
    SaveDispatches();
}

bool SessionModule::SetModelProfile(const QString& sessionId, const QString& profileId, QString& error) {
    error.clear();
    auto session = sessions_.find(sessionId);
    if (session == sessions_.end()) {
        error = QStringLiteral("未找到指定会话");
        return false;
    }
    if (session->modelProfileId == profileId) return true;
    const auto previous = session->modelProfileId;
    if (!AssignModel(*session, profileId, error)) return false;
    if (!Save(error)) {
        session->modelProfileId = previous;
        return false;
    }
    Notify(sessionId);
    return true;
}

bool SessionModule::AssignModel(AgentSession& session, const QString& id, QString& error) const {
    if (session.modelProfileId == id) return true;
    if (!id.isEmpty()) {
        const auto* settings = dynamic_cast<const IModelSettings*>(projects_);
        AgentModelProfile profile;
        if (!settings) { error = QStringLiteral("当前项目模块未提供模型配置"); return false; }
        if (!settings->ResolveModelProfile(id, profile, error)) return false;
    }
    if (HasPendingModelWork(session)) {
        error = QStringLiteral("会话有待处理的工作，请等会话空闲后再切换模型配置");
        return false;
    }
    session.modelProfileId = id;
    return true;
}

void SessionModule::Open(const AgentSession& session, qint64 dispatchNumber, const QStringList& checkedDirectories) {
    auto& state = states_[session.id];
    // A snapshot can succeed while the local task shard or sessions.json
    // cannot be saved. Re-selecting an open session retries only persistence.
    if (!dispatchNumber && !state.confirmedClaims.isEmpty()) {
        if (state.savingClaims) return;
        if (PersistConfirmed(session,state) && state.confirmedClaims.isEmpty()) state.chat.error.clear();
        Notify(session.id);
        if (!state.confirmedClaims.isEmpty()) return;
    }
    if (state.opened && !state.chat.busy && !dispatchNumber && !state.pendingWork.isEmpty())
        state.opened = false;
    if (state.opened || state.opening) return;
    // A missing provisional thread may have been cleared before the old slot
    // was reconciled. Its detached probe needs a connection, not a new input.
    if (!dispatchNumber && session.threadId.isEmpty() && state.queuedText.isEmpty() &&
        !RecoveringExecution(session)) return;
    QString error;
    const auto directories = checkedDirectories.isEmpty()
        ? WorkingDirectories(session, dispatchNumber, error) : checkedDirectories;
    if (directories.isEmpty()) {
        PreserveUnconfirmed(state);
        state.chat.error = error;
        if (!dispatchNumber && execution_) execution_->ReleasePrepared(session.id);
        Notify(session.id);
        return;
    }
    state.opening = true;
    state.restoredTurnResults.clear();
    state.chat.busy = true;
    state.chat.error.clear();
    Notify(session.id);
    // A resumed thread may still contain an unrelated manual turn. Read its snapshot
    // under the session policy. Only a fresh, exclusively assigned thread can open
    // directly with the ticket policy. Send selects it again after reconciliation.
    const auto mode = session.threadId.isEmpty() ? DispatchMode(session, dispatchNumber) : session.approvalMode;
    adapter_->Open(session.id, directories, session.threadId, mode);
}

AgentConversation SessionModule::Conversation(const QString& sessionId) const {
    const auto it = states_.constFind(sessionId);
    if (it == states_.cend()) return {};
    auto result = it->chat;
    if (!it->sendingDraft.isEmpty() || it->reconcilingDrafts) {
        result.drafts.removeIf([&](const AgentDraft& draft) {
            return draft.id == it->sendingDraft || (it->reconcilingDrafts && !draft.submissionId.isEmpty());
        });
    }
    if (execution_) {
        for (const auto& work : execution_->Work(sessions_.value(sessionId).projectId)) {
            if (work.actor != sessionId) continue;
            result.executionPhase = work.phase;
            break;
        }
    }
    if (it->turnId.isEmpty() && (result.busy || result.executionPhase == "queued") &&
        !it->sendingDraft.isEmpty() && !it->chat.drafts.isEmpty())
        for (const auto& draft : it->chat.drafts)
            if (draft.id == it->sendingDraft) result.waitingGoal = draft.text.simplified().left(200);
    return result;
}

bool SessionModule::Send(const QString& sessionId, const QString& text, QString& error,
                         const INativeSkills::Selection& skills, const QList<AgentSkillSpan>& spans,
                         const QString& draftId) {
    return SendText(sessionId, text, error, 0, {}, skills, spans, draftId);
}

bool SessionModule::ResumeRequirement(const QString& projectId, const QString& requirementId, QString& error) {
    error.clear();
    const auto* facts = dynamic_cast<const ICollaborationFacts*>(collaboration_);
    if (!requirements_ || !facts || !resumeAdapter_) {
        error = QStringLiteral("当前服务不支持按需求继续会话。");
        return false;
    }
    QJsonObject item;
    if (!requirements_->Requirement(projectId,requirementId,item,error)) return false;
    const auto actor = item.value("sessionId").toString();
    const auto session = sessions_.value(actor);
    const auto number = item.value("number").toInteger();
    if (requirementId.isEmpty() || item.value("id") != requirementId || !item.value("canResume").toBool()
        || (item.value("status") != "active" && item.value("status") != "verifying")
        || !item.value("tickets").toArray().isEmpty() || item.value("needsConfirmation").toBool()
        || number <= 0 || session.id.isEmpty() || session.projectId != projectId
        || session.threadId.isEmpty() || item.value("threadId") != session.threadId) {
        error = QStringLiteral("该需求已变化、已完成或不属于当前会话，请刷新后核对。");
        return false;
    }
    QList<CollaborationRequest> tickets;
    QList<QJsonObject> work;
    if (!facts->RequirementFacts(projectId,tickets,work,error)) return false;
    const bool current = std::any_of(work.cbegin(),work.cend(),[&](const QJsonObject& row) {
        return row["current"].toBool() && row["completed"] == false && row["number"].toInteger() == number
            && row["project"] == projectId && row["actor"] == actor && row["thread"] == session.threadId
            && row["workflow"].toObject()["specRevision"] == item.value("specRevision")
            && row["turnId"].toString() == item.value("turnId").toString();
    });
    if (!current || HasPendingModelWork(session)) {
        error = QStringLiteral("原任务已不再是当前任务，或会话仍有待处理工作。");
        return false;
    }
    return SendText(actor,QStringLiteral("继续"),error,0,requirementId);
}

void SessionModule::Submit(const AgentSession& session, const QString& text, const QStringList& directories,
                           qint64 dispatchNumber, const QString& requirementId, int frozenSpecRevision,
                           const INativeSkills::Selection& skills) {
    states_[session.id].resumingRequirement = !requirementId.isEmpty();
    if (!requirementId.isEmpty()) {
        resumeAdapter_->ResumeRequirement(session.id,requirementId,text,session.approvalMode,directories);
        return;
    }
    adapter_->Send(session.id,text,DispatchMode(session,dispatchNumber),directories,
                   dispatchNumber ? CodexInputKind::Collaboration : CodexInputKind::User,frozenSpecRevision,skills);
}

void SessionModule::PrepareExecution(const AgentSession& session,qint64 number) {
    if (!execution_ || !adapter_->UsesProjectExecution()) return;
    // An existing turn (including an unconfirmed recovery) retains its original priority.
    const bool prepared = execution_->Prepare(session.projectId,session.id,session.id,session.threadId,[this,owner=session.id,number] {
        preparedDispatch_.remove(owner);
        auto& state = states_[owner];
        state.queuedText.clear();
        state.queuedSkills.clear();
        state.queuedRequirementId.clear();
        state.queuedSpecRevision = -1;
        state.queuedDispatchNumber = 0;
        const auto job = dispatches_.find(number);
        if (job != dispatches_.end() && job->owner == owner && job->work.phase == "queued" && job->awaitingAdmission) {
            CancelAdmission(*job);
            SaveDispatches();
        }
        Handle({CodexChatEvent::QueueCancelled,owner});
    });
    if (prepared && number) preparedDispatch_[session.id] = number;
}

bool SessionModule::SendText(const QString& sessionId, const QString& text, QString& error, qint64 dispatchNumber,
                             const QString& requirementId, INativeSkills::Selection skills,
                             const QList<AgentSkillSpan>& spans, const QString& draftId) {
    const auto s = sessions_.value(sessionId);
    if (s.id.isEmpty() || text.trimmed().isEmpty()) {
        error = QStringLiteral("请选择会话并输入消息");
        return false;
    }
    if (isolatedActiveOwners_.contains(sessionId)) {
        error = QStringLiteral("该会话有尚未核实的在途工单，请修复隔离记录后重启。");
        return false;
    }
    auto& state = states_[sessionId];
    if (state.chat.busy) {
        error = QStringLiteral("该会话正在处理请求");
        return false;
    }
    const auto directories = WorkingDirectories(s, dispatchNumber, error);
    if (directories.isEmpty()) return false;
    if (!dispatchNumber && !state.confirmedClaims.isEmpty()) {
        Open(s,0,directories);
        error = state.confirmedClaims.isEmpty() ? QStringLiteral("已补记上次提交，未重发。请核对后再发送。")
                                                : state.chat.error;
        return false;
    }
    if (!dispatchNumber && (RecoveringExecution(s) || !state.pendingWork.isEmpty())) {
        // A new input must not replace the pending native submission identity.
        Open(s, 0, directories);
        error = QStringLiteral("正在核对该会话上次提交的回合，请在核对完成后发送");
        return false;
    }
    // Capture before Open, admission or a notification can yield to an edit.
    // An existing dispatch or selected requirement has its own durable binding.
    int frozenSpecRevision = -1;
    if (!dispatchNumber && requirementId.isEmpty()) {
        QJsonObject spec;
        if (!AgentApp::ProjectSpecification::Load(*projects_,s.projectId,spec,error)) return false;
        frozenSpecRevision = spec.value("revision").toInt();
    }
    state.chat.error.clear();
    state.chat.queueCancelled = false;
    // A failed scheduler envelope belongs to the dispatch journal. Never put it
    // into the user's composer or erase their own previously unsent message.
    // A selected requirement must never become an unbound "continue" in the composer.
    if (!dispatchNumber && requirementId.isEmpty()) {
        const auto id = draftId.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : draftId;
        const AgentDraft draft{id,s.threadId,{},text,skills,spans};
        if (!ValidSkillSpans(draft)) {
            error = QStringLiteral("所选技能与文本位置不一致，请重新选择后发送。");
            return false;
        }
        const auto previous = state.chat.drafts;
        if (draftId.isEmpty()) state.chat.drafts.append(draft);
        else {
            auto& items = state.chat.drafts;
            const auto found = std::find_if(items.begin(),items.end(),[&](const auto& item) { return item.id == id; });
            if (found == items.end() || !found->submissionId.isEmpty() || !state.sendingDraft.isEmpty()) {
                error = QStringLiteral("草稿已送达、已放弃或正在核对，请重新选择。");
                return false;
            }
            *found = draft;
        }
        state.sendingDraft = id;
        if (!Save(error)) {
            state.chat.drafts = previous;
            state.sendingDraft.clear();
            return false;
        }
    }
    if (!state.opened) {
        PrepareExecution(s,dispatchNumber);
        state.queuedText = text;
        state.queuedSkills = std::move(skills);
        state.queuedRequirementId = requirementId;
        state.queuedSpecRevision = frozenSpecRevision;
        state.queuedDispatchNumber = dispatchNumber;
        Open(s, dispatchNumber, directories);
    } else {
        state.chat.busy = true;
        Notify(sessionId);
        Submit(s,text,directories,dispatchNumber,requirementId,frozenSpecRevision,skills);
    }
    if (!requirementId.isEmpty()) {
        const auto current = states_.constFind(sessionId);
        if (current != states_.cend() && !current->chat.busy && !current->chat.error.isEmpty()) {
            error = current->chat.error;
            return false;
        }
    }
    return true;
}

bool SessionModule::Interrupt(const QString& sessionId, QString& error) {
    return InterruptTurn(sessionId, error, true);
}

bool SessionModule::InterruptTurn(const QString& sessionId, QString& error, bool userRequested) {
    if (userRequested && execution_ && execution_->CancelQueued(sessionId)) return true;
    auto it = states_.find(sessionId);
    if (it == states_.end() || !it->chat.canInterrupt) {
        error = QStringLiteral("没有可中断的回合");
        return false;
    }
    const auto turnId = it->turnId;
    it->chat.canInterrupt = false;
    it->chat.stopping = true;
    if (userRequested && !turnId.isEmpty()) {
        for (auto& job : dispatches_) {
            if (job.owner != sessionId || job.work.turnId != turnId || job.work.phase != "running") continue;
            job.userStoppedTurn = turnId;
            continuations_.remove(job.work.number);
            if (recoveringAskTurn_ == turnId) recoveringAskTurn_.clear();
            SaveDispatches();
            break;
        }
    }
    Notify(sessionId);
    adapter_->Interrupt(sessionId);
    return true;
}

void SessionModule::IndexReceipts(const CollaborationRequest& ticket) {
    // The journal is append-only. A status change invalidates the view, but
    // only a creation or repair establishes a new native turn association.
    auto& revision = indexedRevisions_[ticket.number];
    for (; revision < ticket.history.size(); ++revision) {
        const auto& event = ticket.history.at(revision);
        if (event.actorId != ticket.requesterId) continue;
        auto thread = event.sourceThread, turn = event.sourceTurn;
        if (event.action == "create") {
            thread = ticket.origin.threadId;
            turn = ticket.workflow.value("handoff").toObject()["dispatchTurn"].toString(ticket.origin.turnId);
        } else if (event.action != "reopen") continue;
        if (!thread.isEmpty() && !turn.isEmpty())
            receiptsByTurn_[{ticket.requesterId,thread,turn}].append({ticket.number,event.revision});
    }
}

QList<SessionDispatchReceipt> SessionModule::DispatchReceipts(const QString& sessionId, qsizetype first, qsizetype end) const {
    const auto owner = sessions_.constFind(sessionId);
    const auto state = states_.constFind(sessionId);
    if (owner == sessions_.cend() || state == states_.cend() || !owner->parentSessionId.isEmpty() ||
        owner->threadId.isEmpty() || state->humanTurnEnds.isEmpty() || first < 0 || first >= end ||
        std::none_of(sessions_.cbegin(),sessions_.cend(),[&](const auto& s){return s.parentSessionId == sessionId;}))
        return {};
    const auto labelFor = [&](const QString& peer) {
        const auto member = sessions_.constFind(peer);
        return member != sessions_.cend() && member->parentSessionId == sessionId ? member->name : peer;
    };
    QList<SessionDispatchReceipt> result;
    const auto ledger = dispatchLedger_->DispatchSnapshot();
    const auto& messages = state->chat.messages;
    end = std::min(end,messages.size());
    for (auto i = first; i < end; ++i) {
        const auto& turn = messages.at(i).turnId;
        if (state->humanTurnEnds.value(turn,-1) != i || (state->chat.busy && state->turnId == turn)) continue;
        SessionDispatchReceipt row{i};
        for (const auto& peer : state->attemptedRecipients.value(turn)) {
            auto label = labelFor(peer);
            if (label.isEmpty()) label = QStringLiteral("未指定接收会话");
            if (!row.unconfirmedRecipients.contains(label,Qt::CaseInsensitive)) row.unconfirmedRecipients.append(label);
        }
        for (const auto ref : receiptsByTurn_.value({sessionId,owner->threadId,turn})) {
            const auto ticket = ledger.constFind(ref.number);
            if (ticket == ledger.cend() || ticket->projectId != owner->projectId || ticket->requesterId != sessionId ||
                ref.revision < 1 || ref.revision > ticket->history.size()) continue;
            const auto& action = ticket->history.at(ref.revision-1).action;
            const auto label = labelFor(ticket->responderId);
            row.tickets.append({ticket->number,label,ticket->status,action,ticket->title});
            if (action == "create")
                row.unconfirmedRecipients.removeIf([&](const auto& p){ return p.compare(label,Qt::CaseInsensitive)==0; });
        }
        result.append(std::move(row));
    }
    return result;
}

void SessionModule::PutMessage(State& state, const QString& itemId, const QString& turn, const QString& role, const QString& text) {
    if (itemId.isEmpty()) return;
    if (role == "dispatch_attempt") {
        if (!turn.isEmpty() && !state.attemptedRecipients[turn].contains(text)) state.attemptedRecipients[turn].append(text);
        return;
    }
    if (role == "turn_failure" && (turn.trimmed().isEmpty() || itemId != turn + "/turn_failure")) return;
    const auto key = qMakePair(role,itemId);
    const auto pos = state.messagePositions.constFind(key);
    const qsizetype index = pos == state.messagePositions.cend() ? state.chat.messages.size() : *pos;
    if (!turn.isEmpty() && (role == "user" || (role == "assistant" && state.humanTurnEnds.contains(turn))))
        state.humanTurnEnds[turn] = std::max(index, state.humanTurnEnds.value(turn));
    if (pos == state.messagePositions.cend()) {
        state.messagePositions.insert(key,index);
        state.chat.messages.append({role,text,turn});
    } else if (role != "turn_failure") {
        state.chat.messages[index] = {role,text,turn};
    }
}

void SessionModule::PreserveUnconfirmed(State& state) {
    state.resumingRequirement = false;
    state.queuedText.clear();
    state.queuedSkills.clear();
    state.queuedRequirementId.clear();
    state.queuedSpecRevision = -1;
    state.queuedDispatchNumber = 0;
    state.sendingDraft.clear();
    state.reconcilingDrafts = false;
}

void SessionModule::Handle(const CodexChatEvent& event) {
    auto sit = sessions_.find(event.sessionId);
    if (sit == sessions_.end()) return;
    auto& state = states_[event.sessionId];
    if (!event.threadId.isEmpty() && (!sit->threadId.isEmpty() || event.threadMissing) && event.threadId != sit->threadId) return;

    bool clearedProvisionalThread = false;
    switch (event.kind) {
    case CodexChatEvent::EarlierHistory: {
        if (!state.opened || state.opening || event.threadId.isEmpty() || event.threadId != sit->threadId) return;
        // Only prepend display rows. An overlapping page must never replace a
        // newer streamed item or acknowledge a pending input with the same text.
        State prefix;
        for (const auto& msg : event.history) {
            if (msg.role != "user" && msg.role != "assistant" && msg.role != "turn_failure") continue;
            const auto slash = msg.id.indexOf('/');
            if (slash <= 0 || slash + 1 == msg.id.size() || state.messagePositions.contains({msg.role,msg.id})) continue;
            const auto turn = msg.id.left(slash);
            if (turn != state.turnId) PutMessage(prefix,msg.id,turn,msg.role,msg.text);
        }
        const auto count = prefix.chat.messages.size();
        if (!count) return;
        for (auto it = state.messagePositions.cbegin(); it != state.messagePositions.cend(); ++it)
            prefix.messagePositions.insert(it.key(),it.value()+count);
        for (auto it = state.humanTurnEnds.cbegin(); it != state.humanTurnEnds.cend(); ++it)
            prefix.humanTurnEnds.insert(it.key(),it.value()+count);
        prefix.chat.messages.append(std::move(state.chat.messages));
        state.chat.messages.swap(prefix.chat.messages);
        state.messagePositions.swap(prefix.messagePositions);
        state.humanTurnEnds.swap(prefix.humanTurnEnds);
        Notify(event.sessionId);
        return;
    }
    case CodexChatEvent::RestoredTurnResult:
        if (state.opening && !event.turnId.isEmpty() && !sit->threadId.isEmpty() && event.threadId == sit->threadId)
            state.restoredTurnResults.insert(event.turnId, {event.lastTurnStatus, event.lastTurnError, event.recovery});
        return;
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
                if (execution_) execution_->ReleasePrepared(event.sessionId);
                CodexChatEvent failure{CodexChatEvent::Failure, event.sessionId};
                failure.text = state.chat.error;
                DispatchEvent(failure);
                Notify(event.sessionId);
                return;
            }
        }
        state.opened = true;
        state.chat.messages.clear();
        state.chat.error.clear();
        state.messagePositions.clear();
        state.humanTurnEnds.clear();
        state.attemptedRecipients.clear();
        if (event.turnId.isEmpty() || state.turnId != event.turnId) state.chat.stopping = false;
        state.turnId = event.turnId;
        state.chat.busy = !state.turnId.isEmpty();
        state.chat.canInterrupt = state.chat.busy && !state.chat.stopping;
        state.chat.lastTurnId = state.turnId.isEmpty() ? event.lastTurnId : state.turnId;
        state.lastTurnStatus = state.turnId.isEmpty() ? event.lastTurnStatus : QString{};
        state.chat.interrupted = event.lastTurnStatus == QStringLiteral("interrupted");
        if (!state.chat.busy && (event.lastTurnStatus == QStringLiteral("failed") || !event.lastTurnError.isEmpty()))
            state.chat.error = event.lastTurnError.isEmpty() ? QStringLiteral("Codex 回合失败。") : event.lastTurnError;
        for (const auto& msg : event.history) {
            // Native message IDs are qualified by the turn in thread/start and thread/resume snapshots.
            const auto slash = msg.id.indexOf('/');
            const auto turn = slash > 0 ? msg.id.left(slash) : QString{};
            if (msg.role == "turn_failure" && turn == state.turnId) continue;
            PutMessage(state,msg.id,turn,msg.role,msg.text);
        }
        state.reconcilingDrafts = false;
        ConfirmInput(event,state);
        QString pending;
        pending.swap(state.queuedText);
        const auto skills = std::exchange(state.queuedSkills,INativeSkills::Selection{});
        const auto requirementId = std::exchange(state.queuedRequirementId, QString{});
        const auto frozenSpecRevision = std::exchange(state.queuedSpecRevision,-1);
        const auto dispatchNumber = std::exchange(state.queuedDispatchNumber, qint64{0});
        if (!pending.isEmpty() && state.chat.busy) {
            PreserveUnconfirmed(state);
            state.chat.error = QStringLiteral("恢复的会话正在执行上一回合，请在结束后发送");
        } else if (!pending.isEmpty()) {
            const auto directories = WorkingDirectories(*sit, dispatchNumber, state.chat.error);
            if (directories.isEmpty()) {
                PreserveUnconfirmed(state);
                if (execution_) execution_->ReleasePrepared(event.sessionId);
            }
            else {
                state.chat.busy = true;
                Submit(*sit,pending,directories,dispatchNumber,requirementId,frozenSpecRevision,skills);
            }
        }
        break;
    }
    case CodexChatEvent::QueueCancelled:
        if (auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_))
            flow->DiscardSessionPreparation(sit->id,sit->threadId);
        PreserveUnconfirmed(state);
        state.chat.busy = false;
        state.chat.canInterrupt = false;
        state.chat.stopping = false;
        state.chat.queueCancelled = true;
        state.chat.error.clear();
        Save(state.chat.error);
        break;
    case CodexChatEvent::UserMessage:
        PutMessage(state, event.itemId, event.turnId, "user", event.text);
        break;
    case CodexChatEvent::AssistantMessage:
        PutMessage(state, event.itemId, event.turnId, "assistant", event.text);
        break;
    case CodexChatEvent::DispatchAttempt:
        PutMessage(state, event.itemId, event.turnId, "dispatch_attempt", event.text);
        break;
    case CodexChatEvent::TurnStarted:
        if (!ConfirmInput(event,state) && submitting_.contains(event.sessionId) &&
            provisionalThreads_.remove(event.sessionId)) Save(state.chat.error);
        if (state.turnId != event.turnId) state.chat.stopping = false;
        state.turnId = event.turnId;
        state.chat.queueCancelled = false;
        state.chat.lastTurnId = event.turnId;
        state.lastTurnStatus.clear();
        state.chat.interrupted = false;
        state.chat.busy = true;
        state.chat.canInterrupt = !state.chat.stopping;
        break;
    case CodexChatEvent::TurnFinished:
        if (!state.turnId.isEmpty() && !event.turnId.isEmpty() && event.turnId != state.turnId) return;
        if (!state.sendingDraft.isEmpty()) PreserveUnconfirmed(state);
        if (!event.turnId.isEmpty() && event.turnId == state.chat.lastTurnId) state.lastTurnStatus = event.text;
        state.chat.busy = false;
        state.chat.canInterrupt = false;
        state.chat.stopping = false;
        state.chat.interrupted = event.text == QStringLiteral("interrupted");
        state.turnId.clear();
        break;
    case CodexChatEvent::InterruptFailed:
        if (state.turnId.isEmpty() || state.turnId != event.turnId) return;
        state.chat.error = event.text;
        state.chat.busy = true;
        state.chat.canInterrupt = true;
        state.chat.stopping = false;
        break;
    case CodexChatEvent::Failure:
        if (!state.turnId.isEmpty() && !event.turnId.isEmpty() && event.turnId != state.turnId) return;
        if (auto* flow = dynamic_cast<ISessionWorkflow*>(collaboration_))
            flow->DiscardSessionPreparation(sit->id,sit->threadId);
        // A transport or setup failure may also carry a turn ID. Only a verified
        // terminal failure on this thread belongs in the transcript.
        if (event.lastTurnStatus == "failed" && !event.needsReopen && !event.threadMissing &&
            !event.threadId.isEmpty() && event.threadId == sit->threadId &&
            !event.turnId.trimmed().isEmpty() && event.turnId == state.chat.lastTurnId && state.lastTurnStatus.isEmpty())
            PutMessage(state,event.turnId + "/turn_failure",event.turnId,"turn_failure",turnFailureText(event.text));
        state.lastTurnStatus = !event.turnId.isEmpty() && event.turnId == state.chat.lastTurnId
            ? event.lastTurnStatus : QString{};
        state.chat.error = event.text;
        state.chat.busy = false;
        state.chat.canInterrupt = false;
        state.chat.stopping = false;
        if (state.opening && event.needsReopen && event.threadMissing && state.turnId.isEmpty() && event.turnId.isEmpty() &&
            !event.threadId.trimmed().isEmpty() && event.threadId == sit->threadId &&
            provisionalThreads_.contains(event.sessionId)) {
            // If submission could have reached Codex, keep its thread for reconciliation,
            // including the interval before turn/started supplied an ID.
            const bool possiblySubmitted = !state.pendingTasks.isEmpty() || HasTurnIndex(*sit) || unfinishedOwners_.contains(event.sessionId) ||
                isolatedActiveOwners_.contains(event.sessionId) ||
                std::any_of(dispatches_.cbegin(), dispatches_.cend(), [&](const Dispatch& job) {
                    if (job.owner != event.sessionId || job.admissionCancelled) return false;
                    if (!job.work.turnId.isEmpty() || (job.work.phase != "queued" && !job.awaitingAdmission)) return true;
                    // A background selection cannot stand in for an explicit replacement check.
                    return job.work.phase == "blocked" && !job.missingThreadId.isEmpty() &&
                           job.replacementCheck != event.threadId;
                });
            if (!possiblySubmitted) {
                const auto previousThread = sit->threadId;
                provisionalThreads_.remove(event.sessionId);
                sit->threadId.clear();
                if (!Save(state.chat.error)) {
                    sit->threadId = previousThread;
                    provisionalThreads_.insert(event.sessionId);
                } else {
                    clearedProvisionalThread = true;
                    state.chat.error = QStringLiteral("上次发送未写入会话历史，请重新发送");
                }
            }
        }
        state.turnId.clear();
        PreserveUnconfirmed(state);
        if (event.needsReopen) {
            state.opening = false;
            state.opened = false;
        }
        break;
    }
    DispatchEvent(event, clearedProvisionalThread);
    if (event.kind == CodexChatEvent::Snapshot || event.kind == CodexChatEvent::Failure)
        states_[event.sessionId].restoredTurnResults.clear();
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
    removalCheck_.reset();
    if (execution_ && executionSubscription_) execution_->Unsubscribe(executionSubscription_);
    executionSubscription_ = 0;
    execution_ = nullptr;
    bool saveClosingTurns = false;
    for (auto& job : dispatches_) {
        const auto& turn = job.work.turnId;
        if (job.work.phase == "running" && !turn.isEmpty() && job.userStoppedTurn != turn &&
            states_.value(job.owner).turnId == turn) {
            job.closingTurn = turn;
            saveClosingTurns = true;
        }
    }
    if (saveClosingTurns && dispatchStorageError_.isEmpty()) SaveDispatches();
    dispatchPlanner_.Close();
    restoreChecks_.Close();
    dispatchDirty_ = false;
    delete dispatchContext_;
    dispatchContext_ = nullptr;
    if (collaborationSubscription_) collaboration_->Unsubscribe(collaborationSubscription_);
    collaborationSubscription_ = 0;
    receiptsByTurn_.clear();
    indexedRevisions_.clear();
    dispatchLedger_ = nullptr;
    collaboration_ = nullptr;
    dispatchScheduled_ = false;
    dispatches_.clear();
    isolatedJobs_ = {};
    isolatedTurns_ = {};
    isolatedActiveOwners_.clear();
    lastDispatchTurn_.clear();
    lastDispatchEventId_.clear();
    unfinishedOwners_.clear();
    tailRestoreAttempted_.clear();
    tailRetryDelayMs_.clear();
    tailRetryForTurn_.clear();
    nextReconnectDelay_.clear();
    reconnectPending_.clear();
    submitting_.clear();
    openingDispatch_.clear();
    preparedDispatch_.clear();
    waitingForExecution_.clear();
    stopPendingTurns_.clear();
    dispatchStorageError_.clear();
    guardianGrant_ = {};
    recoveringAskTurn_.clear();
    continuations_.clear();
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
    resumeAdapter_ = nullptr;
    requirements_ = nullptr;
}

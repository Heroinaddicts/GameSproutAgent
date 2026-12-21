#include "SessionModule.h"
#include "AgentStateFile.h"

#include <QDir>
#include <utility>

namespace {
bool validPermission(const QString& permission) {
    return permission == "read-only" || permission == "workspace-write" || permission == "danger-full-access";
}

QString approval(const QString& permission) {
    return permission == "danger-full-access" ? "never" : "on-request";
}

QJsonObject sandbox(const QString& permission) {
    if (permission == "danger-full-access") return {{"type", "dangerFullAccess"}};
    if (permission == "read-only") return {{"type", "readOnly"}, {"networkAccess", false}};
    return {{"type", "workspaceWrite"}, {"networkAccess", false}};
}
} // namespace

bool SessionModule::Initialize(AgentApp::AgentModuleApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, adapter_, CodexAdapterModule))
        return false;
    settings_ = dynamic_cast<IModelSettings*>(projects_);
    return settings_ != nullptr;
}

bool SessionModule::Launch(AgentApp::AgentModuleApi*) {
    path_ = QDir(projects_->DataDirectory()).filePath("thread-selections.json");
    QJsonObject data;
    if (AgentApp::StateFile::Load(path_, data, storageError_) && !data.isEmpty()) {
        if (data["threads"].isObject() && data["selected"].isObject()) {
            bindings_ = data["threads"].toObject();
            selected_ = data["selected"].toObject();
            for (auto it = bindings_.constBegin(); it != bindings_.constEnd(); ++it) {
                const auto binding = it.value().toObject();
                if (it.key().isEmpty() || binding["projectId"].toString().isEmpty()
                    || binding["profileId"].toString().isEmpty() || !binding["readOnly"].isBool()
                    || (binding.contains("namedEmpty") && !binding["namedEmpty"].toBool())) {
                    storageError_ = QStringLiteral("无法核对会话的项目、模型或只读设置。");
                    break;
                }
            }
        } else {
            storageError_ = QStringLiteral("无法核对本地会话选择记录。");
        }
    }
    projectSubscription_ = projects_->Subscribe([this] { Refresh(); });
    modelSubscription_ = settings_->SubscribeModelSettings([this] {
        if (opening_ || resumed_ || !bindings_.isEmpty()) {
            settingsChanged_ = true;
            Fail(QStringLiteral("模型配置已变更，请在回合结束后重新连接，以核对服务和凭据。"));
        } else {
            error_.clear();
            Notify();
        }
    });
    connectionSubscription_ = adapter_->Subscribe([this](const QString& method, const QJsonObject& params, QJsonValue id) {
        Event(method, params, id);
    });
    return projectSubscription_ && modelSubscription_ && connectionSubscription_;
}

void SessionModule::LaunchFinished(AgentApp::AgentModuleApi*) {
    Refresh();
}

void SessionModule::Release(AgentApp::AgentModuleApi*) noexcept {
    ++connection_;
    if (connectionSubscription_) adapter_->Unsubscribe(connectionSubscription_);
    if (modelSubscription_) settings_->UnsubscribeModelSettings(modelSubscription_);
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    connectionSubscription_ = modelSubscription_ = projectSubscription_ = 0;
    listeners_.clear();
    inFlight_ = 0;
    treeVerified_ = refreshDeferred_ = false;
    ClearView();
    project_ = {};
    threads_.clear();
    renaming_.clear();
    deleting_.clear();
    discovering_.clear();
    removed_.clear();
    archived_.clear();
    unverifiedRoots_.clear();
    listingError_.clear();
    order_.clear();
    bindings_ = selected_ = {};
    requests_ = skills_ = {};
    storageError_.clear();
    settingsChanged_ = false;
    adapter_ = nullptr;
    settings_ = nullptr;
    projects_ = nullptr;
}

quint64 SessionModule::Subscribe(std::function<void()> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void SessionModule::Unsubscribe(quint64 subscription) {
    listeners_.remove(subscription);
}

void SessionModule::Notify() {
    ++notification_;
    const auto tokens = listeners_.keys();
    for (const auto token : tokens)
        if (auto listener = listeners_.value(token)) listener();
}

void SessionModule::Fail(const QString& reason) {
    error_ = reason;
    Notify();
}

void SessionModule::Request(const QString& method, QJsonObject params, ICodexAdapterModule::Reply reply) {
    const auto connection = connection_;
    ++inFlight_;
    adapter_->Request(method, std::move(params),
        [this, connection, reply = std::move(reply)](QJsonObject result, QString error) {
            if (!adapter_ || connection != connection_) return;
            --inFlight_;
            const auto before = notification_;
            reply(std::move(result), std::move(error));
            // A stale page may be deliberately ignored. Its completion can
            // still release the last pending operation protecting removal.
            if (connection == connection_ && !inFlight_ && notification_ == before) Notify();
        });
}

bool SessionModule::CanSend() const {
    const auto it = threads_.constFind(current_);
    return adapter_ && adapter_->Ready() && !settingsChanged_ && storageError_.isEmpty()
        && !opening_ && loaded_ && resumed_ && it != threads_.cend()
        && it->direct && !it->child && !it->busy() && !it->posting && !deleting_.contains(current_);
}

QJsonObject SessionModule::Snapshot() const {
    QJsonArray rows;
    const auto blocked = ProtectedThreads();
    for (const auto& id : order_) {
        const auto it = threads_.constFind(id);
        if (it == threads_.cend()) continue;
        const bool manage = CanManage(id);
        rows.append(QJsonObject{{"id", id}, {"title", it->title(id)}, {"parentThreadId", it->parent},
                                {"status", it->status}, {"isSubAgent", it->child},
                                {"activities", it->activity.rows()}, {"progress", it->activity.progress()},
                                {"canRename", manage}, {"canDelete", manage && !listingPending_ && !blocked.contains(id)},
                                {"operationPending", renaming_.contains(id) || deleting_.contains(id)},
                                {"canAcceptDirectInput", it->direct && !it->child}});
    }
    const auto thread = threads_.value(current_);
    const bool ready = adapter_ && adapter_->Ready();
    const bool removable = ready && !project_.id.isEmpty() && project_.id == projects_->ActiveProjectId()
        && treeVerified_ && !listingPending_ && listingError_.isEmpty() && storageError_.isEmpty()
        && !opening_ && !paging_ && (current_.isEmpty() || loaded_) && !inFlight_
        && blocked.isEmpty() && requests_.isEmpty()
        && renaming_.isEmpty() && deleting_.isEmpty() && discovering_.isEmpty();
    auto error = error_;
    if (ready && error.isEmpty()) error = listingError_;
    if (!ready && error.isEmpty() && adapter_) error = adapter_->LastError();
    if (settingsChanged_ && ready) error = QStringLiteral("模型设置已更改，请重新连接后再发送。");
    if (!storageError_.isEmpty()) error = storageError_;
    return {{"ready", ready}, {"error", error}, {"projectId", project_.id}, {"threadId", current_},
            {"canRemoveProject", removable}, {"creatingThread", CreatingThread()},
            {"profileId", profile_}, {"permission", permission_}, {"threads", rows},
            {"messages", transcript_.rows()}, {"busy", thread.busy()}, {"canSend", CanSend()},
            {"hasMore", !paging_ && !cursor_.isEmpty()}, {"requests", requests_}, {"skills", skills_},
            {"usage", thread.usage}};
}

bool SessionModule::CheckRoot() {
    AgentProject checked;
    QString error;
    if (project_.id.isEmpty() || project_.id != projects_->ActiveProjectId()
        || !projects_->CheckProjectRoot(project_.id, checked, error) || checked.path != project_.path
        || checked.rootDriveIdentity != project_.rootDriveIdentity) {
        Fail(error.isEmpty() ? QStringLiteral("请核对当前项目目录。") : error);
        return false;
    }
    return true;
}

void SessionModule::SaveSelection() {
    if (!storageError_.isEmpty() || current_.isEmpty()) return;
    // The read-only choice follows this thread across restarts. Never
    // persist a grant of unrestricted access or disabled approvals.
    QJsonObject binding{{"projectId", project_.id}, {"profileId", profile_},
                        {"readOnly", permission_ == "read-only"}};
    if (bindings_.value(current_).toObject()["namedEmpty"].toBool()) binding["namedEmpty"] = true;
    if (selected_.value(project_.id).toString() == current_
        && (!resumed_ || bindings_.value(current_).toObject() == binding)) return;
    selected_.insert(project_.id, current_);
    if (resumed_) bindings_.insert(current_, binding);
    SaveBindings();
}

void SessionModule::SaveBindings() {
    if (storageError_.isEmpty())
        AgentApp::StateFile::Save(path_, {{"threads", bindings_}, {"selected", selected_}}, storageError_);
}

void SessionModule::ClearView(const QString& threadId) {
    ++view_;
    current_ = threadId;
    const auto binding = bindings_.value(threadId).toObject();
    profile_ = binding["profileId"].toString();
    permission_ = binding["readOnly"].toBool() ? QStringLiteral("read-only") : QStringLiteral("workspace-write");
    cursor_.clear();
    visitedPages_.clear();
    transcript_ = {};
    opening_ = resumed_ = paging_ = loaded_ = false;
    error_.clear();
}

void SessionModule::NewThread(const QString& projectId, const QString& profileId, const QString& permission) {
    if (projectId.isEmpty() || project_.id != projectId || !validPermission(permission))
        return Fail(QStringLiteral("项目或权限选择无效。"));
    if (!adapter_->Ready() || settingsChanged_ || opening_ || !storageError_.isEmpty())
        return Fail(QStringLiteral("当前无法新建会话，请核对连接状态。"));
    if (!CheckRoot()) return;
    ClearView();
    permission_ = permission;
    Open(profileId, true);
}

void SessionModule::Open(const QString& profileId, bool create) {
    const auto view = view_;
    AgentModelProfile model;
    QString error;
    if (!settings_->ResolveModelProfile(profileId, model, error)) {
        opening_ = false;
        if (!create) LoadPage();
        return Fail(error);
    }
    opening_ = true;
    resumed_ = false;
    QJsonObject params{{"_projectId", project_.id}, {"_profileId", model.id}, {"cwd", project_.path},
                       {"sandbox", permission_}, {"approvalPolicy", approval(permission_)}};
    if (create) params["historyMode"] = "paginated";
    else {
        params["threadId"] = current_;
        params["excludeTurns"] = true;
    }
    Request(create ? "thread/start" : "thread/resume", params,
        [this, view, create, profile = model.id](const QJsonObject& result, QString error) {
            if (view != view_) return;
            opening_ = false;
            const auto native = result["thread"].toObject();
            const auto id = native["id"].toString();
            if (error.isEmpty() && (id.isEmpty() || (!create && id != current_) || !UpdateThread(native)
                                    || threads_.value(id).child))
                error = QStringLiteral("内核返回的会话身份或目录不匹配。");
            if (!error.isEmpty()) {
                if (!create) LoadPage();
                if (create && refreshDeferred_) Refresh();
                return Fail(error);
            }
            current_ = id;
            profile_ = profile;
            if (create) error_.clear();
            resumed_ = true;
            SaveSelection();
            if (create) threads_[id].fresh = true;
            if (threads_.value(id).fresh) loaded_ = true;
            else LoadPage();
            if (create && refreshDeferred_) return Refresh();
            Notify();
        });
    Notify();
}

void SessionModule::SetPermission(const QString& permission) {
    const auto thread = threads_.value(current_);
    if (!validPermission(permission) || opening_ || thread.busy() || thread.posting || thread.child
        || (!current_.isEmpty() && !resumed_))
        return Fail(QStringLiteral("当前不能更改会话权限。"));
    permission_ = permission;
    if (resumed_) SaveSelection();
    Notify();
}

void SessionModule::SetProfile(const QString& profileId) {
    const auto thread = threads_.value(current_);
    if (thread.busy() || thread.posting || thread.child || opening_ || paging_ || settingsChanged_)
        return Fail(QStringLiteral("当前不能更改模型配置。"));
    AgentModelProfile profile;
    QString error;
    if (!settings_->ResolveModelProfile(profileId, profile, error)) return Fail(error);
    if (current_.isEmpty()) {
        profile_ = profile.id;
        return Notify();
    }
    // Native provider identities include the profile ID. A different
    // provider must never inherit an existing conversation.
    if (profile_ != profile.id)
        return Fail(QStringLiteral("原生会话绑定了模型服务，请使用所选配置新建会话。"));
    if (!resumed_ && adapter_->Ready()) SelectThread(current_);
}

void SessionModule::Send(const QString& text, const QJsonArray& skills) {
    if (!CanSend()) return Fail(QStringLiteral("当前会话不可直接输入或仍有活动回合。"));
    if (!CheckRoot()) return;
    QJsonArray input;
    if (!text.trimmed().isEmpty()) input.append(QJsonObject{{"type", "text"}, {"text", text}});
    QSet<QString> paths;
    for (const auto& value : skills) {
        const auto selected = value.toObject();
        const auto name = selected["name"].toString(), path = selected["path"].toString();
        bool found = false;
        for (const auto& entry : std::as_const(skills_)) {
            const auto skill = entry.toObject();
            if (skill["name"] == name && skill["path"] == path) { found = true; break; }
        }
        if (!found || paths.contains(path)) return Fail(QStringLiteral("所选技能已失效或重复，请刷新后重选。"));
        paths.insert(path);
        input.append(QJsonObject{{"type", "skill"}, {"name", name}, {"path", path}});
    }
    if (input.isEmpty()) return Fail(QStringLiteral("请输入消息或选择技能。"));
    const auto id = current_;
    error_.clear();
    threads_[id].posting = true;
    Request("turn/start", {{"threadId", id}, {"input", input}, {"cwd", project_.path},
                          {"approvalPolicy", approval(permission_)}, {"sandboxPolicy", sandbox(permission_)}},
        [this, id, first = threads_.value(id).fresh, preview = text.simplified().left(100)]
        (const QJsonObject& result, const QString& error) {
            auto it = threads_.find(id);
            if (it == threads_.end()) return;
            it->posting = false;
            const auto turn = result["turn"].toObject();
            if (!error.isEmpty() || turn["id"].toString().isEmpty()) {
                if (id == current_) {
                    resumed_ = false;
                    return Fail(error.isEmpty() ? QStringLiteral("未收到有效回合标识，请刷新核对。") : error);
                }
            } else {
                if (first && !preview.isEmpty()) it->preview = preview;
                Turn(id, turn);
            }
            Notify();
        });
    Notify();
}

void SessionModule::Stop() {
    const auto thread = threads_.value(current_);
    if (!adapter_->Ready() || thread.activeTurn.isEmpty() || thread.child)
        return Fail(QStringLiteral("没有可直接中断的原生回合。"));
    Request("turn/interrupt", {{"threadId", current_}, {"turnId", thread.activeTurn}},
        [this, id = current_](QJsonObject, const QString& error) {
            if (id == current_ && !error.isEmpty()) Fail(error);
        });
}

void SessionModule::Reconnect() {
    Disconnected(QStringLiteral("正在重新连接，未重发任何输入。"));
    adapter_->Reconnect();
}

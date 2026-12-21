#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/NativeProvider.h"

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

QString nativePermission(const QJsonObject& settings) {
    const auto policy = settings["sandboxPolicy"].toObject();
    const auto type = policy["type"].toString();
    if (type == "dangerFullAccess" && settings["approvalPolicy"] == "never") return "danger-full-access";
    if (policy["networkAccess"] != QJsonValue(false) || settings["approvalPolicy"] != "on-request") return {};
    if (type == "workspaceWrite") return "workspace-write";
    if (type == "readOnly") return "read-only";
    return {};
}

QByteArray modelStamp(const AgentModelProfile& profile) {
    // A transient comparison only. Credentials and service configuration
    // never go into the navigation preferences.
    const QJsonArray values{NativeProvider::ProviderId(profile), profile.model, profile.contextWindow, profile.apiKey};
    return QCryptographicHash::hash(QJsonDocument(values).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256);
}

bool loadIds(const QJsonValue& value, QSet<QString>& ids) {
    if (!value.isArray()) return false;
    for (const auto& entry : value.toArray()) {
        const auto id = entry.toString();
        if (id.isEmpty()) return false;
        ids.insert(id);
    }
    return true;
}
} // namespace

bool SessionModule::Initialize(AgentApp::AgentModuleApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, adapter_, CodexAdapterModule))
        return false;
    settings_ = dynamic_cast<IModelSettings*>(projects_);
    return settings_ != nullptr;
}

bool SessionModule::Launch(AgentApp::AgentModuleApi*) {
    path_ = QDir(projects_->DataDirectory()).filePath("thread-preferences.json");
    QJsonObject data;
    preferencesReadable_ = AgentApp::StateFile::Load(path_, data, preferenceWarning_)
        && (data.isEmpty() || (loadIds(data["readOnly"], readOnly_) && loadIds(data["namedEmpty"], namedEmpty_)
                               && data["selected"].isObject()));
    if (preferencesReadable_) selected_ = data["selected"].toObject();
    else {
        namedEmpty_.clear();
        preferenceWarning_ = QStringLiteral("会话偏好不可读，已有会话先按只读打开。");
    }
    projects_->SetNamedEmptyHints(namedEmpty_.values());
    projectSubscription_ = projects_->Subscribe([this] { Refresh(); });
    modelSubscription_ = settings_->SubscribeModelSettings([this] { ModelChanged(); });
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
    history_.reset();
    steering_.clear();
    inFlight_ = 0;
    treeVerified_ = refreshDeferred_ = false;
    ClearView();
    project_ = {};
    threads_.clear();
    live_.clear();
    receipts_.clear();
    patches_.clear();
    renaming_.clear();
    deleting_.clear();
    discovering_.clear();
    removed_.clear();
    archived_.clear();
    unverifiedRoots_.clear();
    listingError_.clear();
    order_.clear();
    selected_ = {};
    readOnly_.clear();
    namedEmpty_.clear();
    requests_ = skills_ = {};
    preferenceWarning_.clear();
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

bool SessionModule::InputBound() const {
    const auto it = threads_.constFind(current_);
    return adapter_ && adapter_->Ready() && projects_->ProjectsReady() && project_.id == projects_->ActiveProjectId()
        && !opening_ && loaded_ && resumed_ && it != threads_.cend()
        && (!history_ || history_->value != current_)
        && it->direct && !it->child && it->interrupting.isEmpty() && !deleting_.contains(current_);
}

bool SessionModule::CanInput() const {
    return InputBound() && !threads_.value(current_).posting && !steering_.contains(current_);
}

bool SessionModule::CanSend() const {
    return CanInput() && !threads_.value(current_).busy();
}

bool SessionModule::CanSteer() const {
    return CanQueue() && !threads_.constFind(current_)->activeTurn.isEmpty();
}

bool SessionModule::CanQueue() const {
    const auto it = threads_.constFind(current_);
    return CanInput() && it->status == "active" && it->queueReady;
}

bool SessionModule::CanRemoveQueued() const {
    const auto it = threads_.constFind(current_);
    return adapter_ && adapter_->Ready() && projects_->ProjectsReady() && project_.id == projects_->ActiveProjectId()
        && it != threads_.cend() && !it->child && it->queueReady && !it->queued.isEmpty()
        && (!opening_ || waitingModel_) && !it->posting && !steering_.contains(current_) && !deleting_.contains(current_)
        && (!history_ || history_->value != current_);
}

QJsonObject SessionModule::Snapshot() const {
    QJsonArray rows;
    const auto blocked = ProtectedThreads();
    for (const auto& id : order_) {
        const auto it = threads_.constFind(id);
        if (it == threads_.cend()) continue;
        const bool manage = CanManage(id);
        rows.append(QJsonObject{{"id", id}, {"title", it->title(id)}, {"parentThreadId", it->parent},
                                {"status", it->status}, {"activeFlags", it->activeFlags}, {"isSubAgent", it->child},
                                {"activities", it->activity.rows()}, {"progress", it->activity.progress()},
                                {"canRename", manage}, {"canDelete", manage && !listingPending_ && !blocked.contains(id)},
                                {"operationPending", renaming_.contains(id) || deleting_.contains(id)
                                    || (history_ && history_->value == id)},
                                {"canAcceptDirectInput", it->direct && !it->child}});
    }
    const auto thread = threads_.value(current_);
    const bool ready = adapter_ && adapter_->Ready();
    const bool removable = ready && !project_.id.isEmpty() && project_.id == projects_->ActiveProjectId()
        && projects_->ProjectsReady() && treeVerified_ && !listingPending_ && listingError_.isEmpty()
        && !opening_ && !paging_ && (current_.isEmpty() || loaded_) && !inFlight_ && !history_
        && blocked.isEmpty() && requests_.isEmpty()
        && renaming_.isEmpty() && deleting_.isEmpty() && discovering_.isEmpty();
    auto error = error_;
    if (ready && error.isEmpty()) error = listingError_;
    if (!ready && error.isEmpty() && adapter_) error = adapter_->LastError();
    if (error.isEmpty() && projects_) error = projects_->ProjectError();
    if (error.isEmpty()) error = preferenceWarning_;
    return {{"ready", ready}, {"error", error}, {"projectId", project_.id}, {"threadId", current_},
            {"canRemoveProject", removable}, {"creatingThread", CreatingThread()},
            {"profileId", profile_}, {"permission", permission_}, {"threads", rows},
            {"messages", transcript_.rows()}, {"busy", thread.busy()}, {"activeTurnId", thread.activeTurn},
            {"canSend", CanSend()},
            {"canSteer", CanSteer()}, {"canQueue", CanQueue()}, {"queued", QueueRows(thread)}, {"planMode", planMode_},
            {"canRemoveQueued", CanRemoveQueued()}, {"inputReceipt", receipts_.value(current_)},
            {"hasMore", !paging_ && !cursor_.isEmpty()}, {"requests", PendingRequests()}, {"skills", skills_},
            {"usage", thread.usage}};
}

bool SessionModule::CheckRoot() {
    AgentProject checked;
    QString error;
    if (!projects_->ProjectsReady() || project_.id.isEmpty() || project_.id != projects_->ActiveProjectId()
        || !projects_->CheckProjectRoot(project_.id, checked, error) || checked.path != project_.path
        || checked.rootDriveIdentity != project_.rootDriveIdentity) {
        Fail(error.isEmpty() ? QStringLiteral("请核对当前项目目录。") : error);
        return false;
    }
    return true;
}

void SessionModule::SaveSelection() {
    if (current_.isEmpty() || selected_.value(project_.id).toString() == current_) return;
    for (const auto& key : selected_.keys())
        if (selected_.value(key) == current_) selected_.remove(key);
    selected_.insert(project_.id, current_);
    SavePreferences();
}

void SessionModule::RememberPermission(const QString& id, const QString& permission) {
    const bool restrict = permission == "read-only";
    if (readOnly_.contains(id) == restrict) return;
    if (restrict) readOnly_.insert(id);
    else readOnly_.remove(id);
    SavePreferences();
}

void SessionModule::SavePreferences() {
    projects_->SetNamedEmptyHints(namedEmpty_.values());
    if (!preferencesReadable_) return;
    preferenceWarning_.clear();
    AgentApp::StateFile::Save(path_, {{"selected", selected_},
        {"readOnly", QJsonArray::fromStringList(readOnly_.values())},
        {"namedEmpty", QJsonArray::fromStringList(namedEmpty_.values())}}, preferenceWarning_);
}

QString SessionModule::ProfileFor(const QString& provider) const {
    QString match;
    for (const auto& profile : settings_->ModelSettings().profiles) {
        if (NativeProvider::ProviderId(profile) != provider) continue;
        if (!match.isEmpty()) return {};
        match = profile.id;
    }
    return match;
}

void SessionModule::ModelChanged() {
    if (!adapter_->Ready()) return Notify();
    AgentModelProfile model;
    QString error;
    if (waitingModel_) {
        if (!CheckRoot()) {
            opening_ = waitingModel_ = false;
            if (refreshDeferred_) Refresh();
            return Notify();
        }
        return Open(profile_, current_.isEmpty());
    } else if (resumed_ && (!settings_->ResolveModelProfile(profile_, model, error) || modelStamp(model) != modelStamp_)) {
        resumed_ = false;
        return Fail(QStringLiteral("当前会话的模型配置已更改，请重新连接核对。"));
    }
    Notify();
}

void SessionModule::ClearView(const QString& threadId) {
    ++view_;
    current_ = threadId;
    profile_.clear();
    model_.clear();
    modelStamp_.clear();
    pendingSettings_ = {};
    effort_ = QJsonValue::Null;
    planMode_ = waitingModel_ = checkingQueue_ = false;
    permission_ = (!threadId.isEmpty() && (!preferencesReadable_ || readOnly_.contains(threadId)))
        ? QStringLiteral("read-only") : QStringLiteral("workspace-write");
    cursor_.clear();
    visitedPages_.clear();
    transcript_ = {};
    opening_ = resumed_ = paging_ = loaded_ = false;
    error_.clear();
}

void SessionModule::NewThread(const QString& projectId, const QString& profileId, const QString& permission) {
    if (projectId.isEmpty() || project_.id != projectId || !validPermission(permission))
        return Fail(QStringLiteral("项目或权限选择无效。"));
    if (!adapter_->Ready() || opening_)
        return Fail(QStringLiteral("当前无法新建会话，请核对连接状态。"));
    if (!CheckRoot()) return;
    ClearView();
    permission_ = permission;
    Open(profileId, true);
}

void SessionModule::Open(const QString& profileId, bool create, OpenStage stage) {
    const auto view = view_;
    const bool reconciled = stage == OpenStage::Recheck;
    const auto profiles = settings_->ModelSettings();
    const auto selected = profileId.isEmpty() && create ? profiles.defaultId : profileId;
    AgentModelProfile saved;
    for (const auto& entry : profiles.profiles)
        if (entry.id == selected) saved = entry;
    const bool changed = waitingModel_ && modelStamp(saved) != modelStamp_;
    waitingModel_ = false;
    AgentModelProfile model;
    QString error;
    if (changed || saved.id.isEmpty() || (!create && NativeProvider::ProviderId(saved) != threads_.value(current_).provider))
        error = QStringLiteral("会话的模型服务无法核对，请检查配置。");
    else if (!settings_->ResolveModelProfile(selected, model, error)) {
        // Only the catalog subscription may complete this selection. Freeze
        // the explicit ID even when the user chose the default at creation.
        if (!reconciled && settings_->ModelSettingsLoadError().isEmpty()) {
            profile_ = selected;
            modelStamp_ = modelStamp(saved);
            opening_ = waitingModel_ = true;
            if (!create && !loaded_ && !threads_.value(current_).fresh) LoadPage();
            return Notify();
        }
        if (error.isEmpty()) error = settings_->ModelSettingsLoadError();
    }
    if (!error.isEmpty() || model.id != selected) {
        return OpenFailure(error.isEmpty() ? QStringLiteral("模型配置未通过核对。") : error, create);
    }
    profile_ = model.id;
    modelStamp_ = modelStamp(model);
    opening_ = true;
    resumed_ = false;
    error_.clear();
    if (!create) {
        const auto thread = threads_.value(current_);
        const auto live = live_.constFind(current_);
        if (live != live_.cend()) {
            if (live->project != project_.id || live->provider != thread.provider || live->stamp != modelStamp_)
                return OpenFailure(QStringLiteral("当前线程的模型服务已变更，请重新连接核对。"), false);
            if (live->permission == "read-only") permission_ = live->permission;
            if (live->permission != permission_) {
                // The native idle hook can start queued work *inside* resume.
                // Restrict the attached thread before issuing that request.
                if (reconciled || permission_ == "danger-full-access")
                    return OpenFailure(QStringLiteral("未能确认原生会话的权限。"), false);
                return ChangeSettings(permission_, live->plan, true);
            }
            if (thread.fresh) {
                model_ = model.model;
                planMode_ = live->plan;
                effort_ = live->effort;
                return Opened(false);
            }
        } else if (stage == OpenStage::Initial && (thread.status != "notLoaded" || thread.direct)) {
            // thread/read has no effective sandbox. A loaded thread without
            // a verified subscription must not drain an unknown queue.
            checkingQueue_ = true;
            ReadQueue(current_);
            return Notify();
        }
    }
    QJsonObject params{{"_projectId", project_.id}, {"_profileId", model.id}, {"cwd", project_.path},
                       {"sandbox", permission_}, {"approvalPolicy", approval(permission_)}};
    if (create) {
        params["historyMode"] = "paginated";
        params["projectId"] = project_.id;
    } else {
        params["threadId"] = current_;
        params["excludeTurns"] = true;
    }
    Request(create ? "thread/start" : "thread/resume", params,
        [this, view, create, reconciled](const QJsonObject& result, QString error) {
            if (view != view_) return;
            opening_ = false;
            const auto native = result["thread"].toObject();
            const auto id = native["id"].toString();
            if (error.isEmpty() && (id.isEmpty() || (!create && id != current_) || !UpdateThread(native)
                                    || threads_.value(id).child))
                error = QStringLiteral("内核返回的会话身份或目录不匹配。");
            const bool restrict = result["_needsPermissionUpdate"].toBool();
            if (restrict && (create || reconciled || permission_ == "danger-full-access" || threads_.value(id).busy()))
                error = QStringLiteral("内核未确认会话权限，请重新连接。");
            if (!error.isEmpty()) {
                if (!create) live_.remove(current_);
                return OpenFailure(error, create);
            }
            current_ = id;
            model_ = result["model"].toString();
            effort_ = result["reasoningEffort"].isString() ? result["reasoningEffort"] : QJsonValue::Null;
            planMode_ = result["collaborationMode"].toObject()["mode"] == "plan";
            if (restrict) return ChangeSettings(permission_, planMode_, true);
            if (create) threads_[id].fresh = true;
            Opened(create);
        });
    Notify();
}

void SessionModule::OpenFailure(const QString& reason, bool create) {
    opening_ = resumed_ = checkingQueue_ = false;
    if (!create) {
        const auto thread = threads_.value(current_);
        if (!thread.queueRequest) ReadQueue(current_);
        if (!loaded_ && !thread.fresh) LoadPage();
    }
    if (create && refreshDeferred_) Refresh();
    Fail(reason);
}

void SessionModule::Opened(bool create) {
    opening_ = false;
    const auto id = current_;
    const auto thread = threads_.value(id);
    live_.insert(id, LiveThread{project_.id, thread.provider, model_, permission_, modelStamp_, planMode_, effort_});
    RememberPermission(id, permission_);
    SaveSelection();
    AgentModelProfile selected;
    QString failure;
    resumed_ = settings_->ResolveModelProfile(profile_, selected, failure) && modelStamp(selected) == modelStamp_;
    if (!resumed_) error_ = QStringLiteral("当前会话的模型配置已更改，请重新连接核对。");
    ReadQueue(id);
    if (thread.fresh) loaded_ = true;
    else if (!loaded_) LoadPage();
    if (create && refreshDeferred_) return Refresh();
    Notify();
}

void SessionModule::SetPermission(const QString& permission) {
    if (!validPermission(permission) || opening_ || (!current_.isEmpty() && !CanSend()))
        return Fail(QStringLiteral("当前不能更改会话权限。"));
    if (current_.isEmpty()) {
        permission_ = permission;
        return Notify();
    }
    if (permission != permission_ && CheckRoot()) ChangeSettings(permission, planMode_, false);
}

void SessionModule::SetPlanMode(bool enabled) {
    if (!CanSend()) return Fail(QStringLiteral("请先打开可输入的空闲会话。"));
    if (enabled != planMode_ && CheckRoot()) ChangeSettings(permission_, enabled, false);
}

void SessionModule::ChangeSettings(const QString& permission, bool plan, bool reconcile) {
    const auto id = current_;
    const bool setAccess = reconcile || permission != permission_;
    QJsonObject params{{"threadId", id}};
    if (setAccess) {
        params["sandboxPolicy"] = sandbox(permission);
        params["approvalPolicy"] = approval(permission);
        if (permission == "read-only") RememberPermission(id, permission);
    } else {
        const QJsonObject settings{{"model", model_}, {"reasoning_effort", effort_}, {"developer_instructions", QJsonValue::Null}};
        params["collaborationMode"] = QJsonObject{{"mode", plan ? "plan" : "default"}, {"settings", settings}};
    }
    error_.clear();
    threads_[id].posting = true;
    opening_ = reconcile;
    pendingSettings_ = params;
    Request("thread/settings/update", params,
        [this, view = view_, id, permission, plan, reconcile, setAccess](QJsonObject, const QString& error) {
            if (error.isEmpty()) {
                auto live = live_.find(id);
                if (live != live_.end()) {
                    if (setAccess) live->permission = permission;
                    else live->plan = plan;
                }
            }
            auto it = threads_.find(id);
            if (it != threads_.end()) it->posting = false;
            if (view != view_ || it == threads_.end()) return Notify();
            opening_ = false;
            const auto received = std::exchange(pendingSettings_, {}).value("observed");
            if (!error.isEmpty()) {
                if (reconcile) return OpenFailure(error, false);
                if (setAccess && permission == "read-only") resumed_ = false;
                return Fail(error);
            }
            if (reconcile) {
                const auto observed = received.toObject();
                if (received.isObject() && (nativePermission(observed) != permission
                    || observed["modelProvider"] != it->provider || observed["model"] != model_)) {
                    live_.remove(id);
                    return OpenFailure(QStringLiteral("内核尚未确认降权，未恢复会话。"), false);
                }
                return Open(profile_, false, OpenStage::Recheck);
            }
            if (setAccess) {
                permission_ = permission;
                RememberPermission(id, permission);
            } else planMode_ = plan;
            if (received.isObject()) return SettingsUpdated(id, received.toObject());
            Notify();
        });
    Notify();
}

void SessionModule::SettingsUpdated(const QString& id, const QJsonObject& settings) {
    const auto actual = nativePermission(settings);
    if (const auto op = steering_.value(id); op && op->permission != actual) op->cancelled = true;
    auto live = live_.find(id);
    if (live != live_.end()) {
        if (actual.isEmpty() || settings["modelProvider"] != live->provider || settings["model"] != live->model)
            live_.erase(live);
        else {
            live->permission = actual;
            live->plan = settings["collaborationMode"].toObject()["mode"] == "plan";
            live->effort = settings["effort"].isString() ? settings["effort"] : QJsonValue::Null;
        }
    }
    if (id != current_) return;
    if (!pendingSettings_.isEmpty()) {
        pendingSettings_["observed"] = settings;
        return;
    }
    if (!resumed_) return;
    if (actual.isEmpty() || (actual == "danger-full-access" && permission_ != actual)
        || (permission_ == "read-only" && actual != permission_)
        || settings["modelProvider"] != threads_.value(current_).provider || settings["model"] != model_) {
        resumed_ = false;
        return Fail(QStringLiteral("内核设置与当前会话的权限或模型不一致，请重新核对。"));
    }
    permission_ = actual;
    RememberPermission(current_, actual);
    planMode_ = settings["collaborationMode"].toObject()["mode"] == "plan";
    effort_ = settings["effort"].isString() ? settings["effort"] : QJsonValue::Null;
    Notify();
}

void SessionModule::SetProfile(const QString& profileId) {
    const auto thread = threads_.value(current_);
    if (thread.busy() || thread.posting || thread.child || opening_ || paging_)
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

QString SessionModule::Input(const QString& text, const QJsonArray& skills, QJsonArray& input) const {
    if (!text.trimmed().isEmpty()) input.append(QJsonObject{{"type", "text"}, {"text", text}});
    QSet<QString> paths;
    for (const auto& value : skills) {
        const auto selected = value.toObject();
        const auto name = selected["name"].toString(), path = selected["path"].toString();
        bool found = false;
        for (const auto& entry : skills_) {
            const auto skill = entry.toObject();
            if (skill["name"] == name && skill["path"] == path) { found = true; break; }
        }
        if (!found || paths.contains(path)) return QStringLiteral("所选技能已失效或重复，请刷新后重选。");
        paths.insert(path);
        input.append(QJsonObject{{"type", "skill"}, {"name", name}, {"path", path}});
    }
    if (input.isEmpty()) return QStringLiteral("请输入消息或选择技能。");
    return {};
}

void SessionModule::Send(const QString& text, const QJsonArray& skills) {
    if (!CanSend()) return Fail(QStringLiteral("当前会话不可直接输入或仍有活动回合。"));
    if (!CheckRoot()) return;
    QJsonArray input;
    if (const auto reason = Input(text, skills, input); !reason.isEmpty()) return Fail(reason);
    const auto id = current_;
    error_.clear();
    threads_[id].posting = true;
    Request("turn/start", {{"threadId", id}, {"input", input}, {"cwd", project_.path},
                          {"approvalPolicy", approval(permission_)}, {"sandboxPolicy", sandbox(permission_)}},
        [this, id, first = threads_.value(id).fresh, preview = text.simplified().left(100)]
        (const QJsonObject& result, const QString& error) {
            const auto turn = result["turn"].toObject();
            const bool confirmed = error.isEmpty() && !turn["id"].toString().isEmpty();
            if (confirmed && !removed_.contains(id)) ++receipts_[id];
            auto it = threads_.find(id);
            if (it == threads_.end()) return;
            it->posting = false;
            if (!confirmed) {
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
    if (!thread.interrupting.isEmpty()) return;
    threads_[current_].interrupting = thread.activeTurn;
    if (const auto op = steering_.value(current_)) op->cancelled = true;
    Request("turn/interrupt", {{"threadId", current_}, {"turnId", thread.activeTurn}},
        [this, id = current_, turn = thread.activeTurn](QJsonObject, const QString& error) {
            if (error.isEmpty()) return;
            auto it = threads_.find(id);
            if (it == threads_.end() || it->interrupting != turn) return;
            it->interrupting.clear();
            if (id == current_) Fail(error);
        });
    Notify();
}

void SessionModule::Reconnect() {
    Disconnected(QStringLiteral("正在重新连接，未重发任何输入。"));
    adapter_->Reconnect();
}

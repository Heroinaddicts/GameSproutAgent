#include "SessionModule.h"
#include "AgentStateFile.h"
#include "../Shared/NativePermissions.h"
#include "../Shared/NativeQueueCheck.h"
#include "../Shared/NativeProvider.h"
#include "../Shared/ProjectFileAccess.h"

#include <QDir>
#include <utility>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace {
using NativePermissions::validPermission;
using NativePermissions::isCustom;

bool needsGrant(const QString& permission) {
    return permission == "danger-full-access" || isCustom(permission);
}

QString policyDigest(const QJsonObject& sandbox) {
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(sandbox).toJson(QJsonDocument::Compact),
                                                        QCryptographicHash::Sha256).toHex());
}
using NativePermissions::nativePermission;
using NativeProvider::modelStamp;

QString reviewer(const QJsonObject& settings) {
    return NativePermissions::knownReviewer(settings) ? settings["approvalsReviewer"].toString() : QString{};
}

bool loadIds(const QJsonValue& value, QSet<QString>& ids) {
    if (!value.isArray()) return false;
    for (const auto& entry : value.toArray()) {
        const auto id = entry.toString();
        if (id.isEmpty() || ids.contains(id)) return false;
        ids.insert(id);
    }
    return true;
}

bool validPreferences(const QJsonObject& data, const QSet<QString>& restricted) {
    if (!data["selected"].isObject()) return false;
    for (const auto& id : data["selected"].toObject())
        if (id.toString().isEmpty()) return false;
    const auto custom = data["customAccess"].toObject();
    if (data.contains("customAccess") && custom.isEmpty()) return false;
    for (auto it = custom.constBegin(); it != custom.constEnd(); ++it) {
        const auto grant = it.value().toObject();
        if (it.key().isEmpty() || restricted.contains(it.key()) || data["fullAccess"].toObject().contains(it.key())
            || !isCustom(grant["permission"].toString())) return false;
        for (const auto key : {"binding", "policy"}) {
            const auto digest = grant[key].toString().toLatin1();
            if (digest.size() != 64 || QByteArray::fromHex(digest).toHex() != digest) return false;
        }
    }
    if (!data.contains("fullAccess")) return true;
    const auto grants = data["fullAccess"].toObject();
    if (grants.isEmpty()) return false;
    for (auto it = grants.begin(); it != grants.end(); ++it) {
        const auto digest = it.value().toString().toLatin1();
        if (it.key().isEmpty() || restricted.contains(it.key()) || digest.size() != 64
            || QByteArray::fromHex(digest).toHex() != digest) return false;
    }
    return true;
}

// Replacing a directory at the same path must not silently inherit a grant.
QString directoryIdentity(const QString& path) {
#ifdef Q_OS_WIN
    const auto name = ProjectFileAccess::nativeFileName(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool valid = GetFileInformationByHandle(handle, &info);
    CloseHandle(handle);
    if (!valid || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        || (!info.nFileIndexHigh && !info.nFileIndexLow)) return {};
    return QStringLiteral("%1:%2:%3").arg(info.dwVolumeSerialNumber).arg(info.nFileIndexHigh).arg(info.nFileIndexLow);
#elif defined(Q_OS_UNIX)
    struct stat info{};
    if (::lstat(QFile::encodeName(path).constData(), &info) || !S_ISDIR(info.st_mode) || !info.st_ino) return {};
    return QStringLiteral("%1:%2").arg(info.st_dev).arg(info.st_ino);
#else
    return {};
#endif
}
} // namespace

bool SessionModule::Initialize(AgentApp::AgentModuleApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, adapter_, CodexAdapterModule))
        return false;
    settings_ = dynamic_cast<IModelSettings*>(projects_);
    return settings_ != nullptr;
}

bool SessionModule::Launch(AgentApp::AgentModuleApi*) {
    streamTimer_.setSingleShot(true);
    QObject::connect(&streamTimer_, &QTimer::timeout, &streamTimer_, [this] { Publish(); });
    settingsDeadline_.setSingleShot(true);
    QObject::connect(&settingsDeadline_, &QTimer::timeout, &settingsDeadline_, [this] {
        if (!pendingSettings_.value("accepted").toBool()) return;
        if (pendingSettings_.contains("probing")) return UnconfirmedSettings();
        CheckEffectiveSettings();
    });
    path_ = QDir(projects_->DataDirectory()).filePath("thread-preferences.json");
    QJsonObject data;
    preferencesReadable_ = !ProjectFileAccess::isLink(QFileInfo(path_))
        && AgentApp::StateFile::Load(path_, data, preferenceWarning_)
        && (data.isEmpty() || (loadIds(data["readOnly"], readOnly_) && loadIds(data["namedEmpty"], namedEmpty_)
                               && validPreferences(data, readOnly_)));
    if (preferencesReadable_) {
        selected_ = data["selected"].toObject();
        fullAccess_ = data["fullAccess"].toObject();
        customAccess_ = data["customAccess"].toObject();
        stoppedTurns_ = data["stoppedTurns"].toObject();
    }
    else {
        namedEmpty_.clear();
        preferenceWarning_ = QStringLiteral("会话偏好不可读，已有会话先按只读打开。");
    }
    PublishEmptyHints();
    projectSubscription_ = projects_->Subscribe([this] { RefreshListing(); });
    modelSubscription_ = settings_->SubscribeModelSettings([this] { ModelChanged(); });
    connectionSubscription_ = adapter_->Subscribe([this](const QString& method, const QJsonObject& params, QJsonValue id) {
        Event(method, params, id);
    });
    return projectSubscription_ && modelSubscription_ && connectionSubscription_;
}

void SessionModule::LaunchFinished(AgentApp::AgentModuleApi*) {
    RefreshListing();
}

void SessionModule::Release(AgentApp::AgentModuleApi*) noexcept {
    ++connection_;
    streamTimer_.stop();
    navigation_ = {};
    profilesByProvider_.clear();
    profilesIndexed_ = false;
    settingsDeadline_.stop();
    if (connectionSubscription_) adapter_->Unsubscribe(connectionSubscription_);
    if (modelSubscription_) settings_->UnsubscribeModelSettings(modelSubscription_);
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    connectionSubscription_ = modelSubscription_ = projectSubscription_ = 0;
    listeners_.clear();
    resumeDone_ = {};
    history_.reset();
    nextSearch_.reset();
    searchHits_.clear();
    steering_.clear();
    queueChanges_.clear();
    releases_.clear();
    recoveryEvidence_.clear();
    acceptedSteers_.clear();
    recoveries_ = {};
    recoveryWarning_.clear();
    inFlight_ = 0;
    treeVerified_ = refreshDeferred_ = false;
    ClearView();
    project_ = {};
    threads_.clear();
    live_.clear();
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
    fullAccess_ = {};
    customAccess_ = {};
    stoppedTurns_ = {};
    invalidRecoveries_.clear();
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
    navigation_.dirty = true;
    Publish();
}

void SessionModule::StreamChanged(const QString& id, bool activity) {
    if (activity && !navigation_.dirty) navigation_.activityChanges.insert(id);
    // All changes have already been applied in native order. Batch only
    // listener wakeups within this event-loop turn. Explicit reads stay live.
    if (!streamTimer_.isActive()) streamTimer_.start(0);
}

void SessionModule::Publish() {
    streamTimer_.stop();
    if (refreshDeferred_ && !opening_ && !PermissionChanging() && adapter_ && adapter_->Ready())
        return RefreshListing();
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
    navigation_.dirty = true;
    ++inFlight_;
    adapter_->Request(method, std::move(params),
        [this, connection, reply = std::move(reply)](QJsonObject result, QString error) {
            if (!adapter_ || connection != connection_) return;
            --inFlight_;
            navigation_.dirty = true;
            const auto before = notification_;
            reply(std::move(result), std::move(error));
            // A stale page may be deliberately ignored. Its completion can
            // still release the last pending operation protecting removal.
            if (connection == connection_ && !inFlight_ && notification_ == before) Notify();
        });
}

bool SessionModule::PermissionConfirmed() const {
    const auto it = threads_.constFind(current_);
    const auto live = live_.constFind(current_);
    return adapter_ && adapter_->Ready() && projects_->ProjectsReady() && project_.id == projects_->ActiveProjectId()
        && !opening_ && !PermissionChanging() && resumed_ && it != threads_.cend()
        && live != live_.cend() && live->subscribed && live->project == project_.id && live->provider == it->provider
        && live->permission == permission_ && live->stamp == modelStamp_ && live->model == model_
        && (permission_ != "danger-full-access" || (it->projectRoot && fullAccess_.contains(current_)))
        && (!isCustom(permission_) || (it->projectRoot
            && customAccess_.value(current_).toObject()["permission"] == permission_))
        && it->direct && !it->child && !deleting_.contains(current_);
}

bool SessionModule::InputBound() const {
    return PermissionConfirmed() && loaded_ && (!history_ || history_->value != current_)
        && threads_.value(current_).interrupting.isEmpty();
}

bool SessionModule::CanInput() const {
    return InputBound() && !threads_.value(current_).posting && !steering_.contains(current_)
        && !queueChanges_.contains(current_);
}

bool SessionModule::CanSend() const {
    const auto it = threads_.constFind(current_);
    return CanInput() && it->projectRoot && it->queueReady && !invalidRecoveries_.contains(current_)
        && !recoveries_.contains(current_);
}

bool SessionModule::CanSteerNow() const {
    const auto it = threads_.constFind(current_);
    return CanInput() && it->status == "active" && it->projectRoot && !it->activeTurn.isEmpty()
        && !invalidRecoveries_.contains(current_) && !recoveries_.contains(current_);
}

bool SessionModule::CanSteer() const {
    return CanSteerNow() && threads_.constFind(current_)->queueReady;
}

bool SessionModule::IdleForSettings() const {
    const auto it = threads_.constFind(current_);
    return CanInput() && !it->busy() && it->queueReady && it->queued.isEmpty()
        && !recoveries_.contains(current_) && !invalidRecoveries_.contains(current_);
}

bool SessionModule::CanRemoveQueued() const {
    const auto it = threads_.constFind(current_);
    return adapter_ && adapter_->Ready() && projects_->ProjectsReady() && project_.id == projects_->ActiveProjectId()
        && it != threads_.cend() && !it->child && it->queueReady && !it->queued.isEmpty()
        && (!opening_ || waitingModel_) && !it->posting && !steering_.contains(current_)
        && !queueChanges_.contains(current_) && !deleting_.contains(current_)
        && (!history_ || history_->value != current_);
}

bool SessionModule::CanStartQueued() const {
    const auto it = threads_.constFind(current_);
    return CanSend() && !it->goalPending && it->stopAfterGoal.isEmpty()
        && it->status == "idle" && !it->busy() && !it->queued.isEmpty();
}

void SessionModule::ProjectNavigation() const {
    auto& cache = navigation_;
    const bool ready = adapter_ && adapter_->Ready();
    const bool projectsReady = projects_ && projects_->ProjectsReady();
    const auto active = projects_ ? projects_->ActiveProjectId() : QString{};
    if (!cache.dirty && cache.ready == ready && cache.projectsReady == projectsReady && cache.activeProject == active) {
        bool changed = false;
        for (const auto& id : std::as_const(cache.activityChanges)) {
            const auto it = threads_.constFind(id);
            const auto pos = cache.positions.value(id, -1);
            if (pos < 0 || it == threads_.cend()) continue;
            auto row = cache.rows.at(pos).toObject();
            const auto activities = it->activity.rows();
            const auto progress = it->activity.progress();
            if (row.value("activities") == activities && row.value("progress") == progress) continue;
            row["activities"] = activities;
            row["progress"] = progress;
            cache.rows.replace(pos, row);
            changed = true;
        }
        cache.activityChanges.clear();
        if (changed) ++cache.revision;
        return;
    }
    cache.activeProject = active;
    cache.ready = ready;
    cache.projectsReady = projectsReady;
    cache.positions.clear();
    cache.activityChanges.clear();
    QJsonArray rows;
    cache.blocked = ProtectedThreads();
    const auto& blocked = cache.blocked;
    for (const auto& id : order_) {
        const auto it = threads_.constFind(id);
        if (it == threads_.cend()) continue;
        const bool manage = CanManage(id);
        QJsonObject row{{"id", id}, {"title", it->title(id)}, {"parentThreadId", it->parent},
                                {"status", it->status}, {"activeFlags", it->activeFlags}, {"isSubAgent", it->child},
                                {"activities", it->activity.rows()}, {"progress", it->activity.progress()},
                                {"readRevision", it->readState.value("revision").toString()},
                                {"unread", it->readState.value("firstUnread").isObject()},
                                {"canSetRead", CanSetRead(id)},
                                {"canRename", manage}, {"canDelete", manage && !listingPending_ && !blocked.contains(id)},
                                {"canArchive", CanHistory("archive", id, blocked)},
                                {"canFork", CanHistory("fork", id, blocked)},
                                {"canCompact", CanHistory("compact", id, blocked)},
                                {"operationPending", renaming_.contains(id) || deleting_.contains(id)
                                    || (history_ && history_->value == id)},
                                {"canAcceptDirectInput", it->direct && !it->child}};
        const auto flags = it->activityFlags();
        for (auto key = flags.begin(); key != flags.end(); ++key) row.insert(key.key(), key.value());
        cache.positions.insert(id, rows.size());
        rows.append(row);
    }
    if (cache.rows != rows) {
        cache.rows = std::move(rows);
        ++cache.revision;
    }
    cache.dirty = false;
}

QJsonObject SessionModule::Snapshot() const {
    ProjectNavigation();
    const auto& blocked = navigation_.blocked;
    const auto thread = threads_.value(current_);
    const bool ready = adapter_ && adapter_->Ready();
    // The list publishes roots before the selected thread can be opened.
    // Do not show a new-thread default while restoring an existing selection.
    const bool restoringSelection = ready && current_.isEmpty() && !project_.id.isEmpty()
        && selected_.contains(project_.id) && !treeVerified_ && listingError_.isEmpty() && error_.isEmpty();
    const bool removable = ready && !project_.id.isEmpty() && project_.id == projects_->ActiveProjectId()
        && projects_->ProjectsReady() && (rootUnavailable_
            || (treeVerified_ && !listingPending_ && listingError_.isEmpty()))
        && !opening_ && !paging_ && (current_.isEmpty() || loaded_) && !inFlight_ && !history_
        && blocked.isEmpty() && requests_.isEmpty()
        && renaming_.isEmpty() && deleting_.isEmpty() && discovering_.isEmpty();
    auto error = error_;
    if (ready && error.isEmpty()) error = listingError_;
    if (!ready && error.isEmpty() && adapter_) error = adapter_->LastError();
    if (error.isEmpty() && projects_) error = projects_->ProjectError();
    if (error.isEmpty()) error = preferenceWarning_;
    if (error.isEmpty() && current_ == recoveryWarningThread_) error = recoveryWarning_;
    if (invalidRecoveries_.contains(current_))
        error = QStringLiteral("本会话的输入恢复记录损坏，已保留原件，暂停本会话的发送和引导。") + error;
    else if (recoveries_.contains(current_) && RecoveryFor(current_).isEmpty())
        error = QStringLiteral("未确认输入与当前项目归属不符，已保留原件，未启用发送。") + error;
    QJsonObject result{{"ready", ready}, {"error", error}, {"projectId", project_.id}, {"threadId", current_},
            {"rootUnavailable", rootUnavailable_}, {"skillWarning", skillWarning_},
            {"canSearch", CanHistory("search", {}, blocked)}, {"canListArchived", CanHistory("archived", {}, blocked)},
            {"canRemoveProject", removable}, {"creatingThread", CreatingThread()},
            {"profileId", profile_}, {"permission", permission_}, {"threads", navigation_.rows},
            {"threadsRevision", navigation_.revision},
            {"permissionConfirmed", PermissionConfirmed()},
            {"effectiveSandbox", PermissionConfirmed() ? thread.effectiveSandbox : QJsonObject{}},
            {"permissionChanging", PermissionChanging()},
            {"permissionPending", restoringSelection || opening_ || PermissionChanging()},
            {"busy", thread.busy()}, {"activeTurnId", thread.activeTurn},
            {"canSend", CanSend()}, {"canReorderQueued", CanSend() && thread.queued.size() > 1},
            {"approvalsReviewer", thread.reviewer},
            {"modelReroute", thread.modelReroute.value("turnId") == (thread.busy() ? thread.activeTurn : thread.lastFinished)
                                ? thread.modelReroute : QJsonObject{}},
            {"canSteerNow", CanSteerNow()}, {"canSteer", CanSteer()}, {"queueReady", thread.queueReady},
            {"queueFingerprint", thread.queueReady ? thread.queueFingerprint : QString{}},
            {"queued", QueueRows(thread)}, {"planMode", planMode_},
            {"steerRecovery", SteerRecovery()}, {"steerConfirming", SteerConfirming()},
            {"mcpStatus", adapter_ ? adapter_->McpStatus(current_) : QJsonObject{}},
            {"canRemoveQueued", CanRemoveQueued()}, {"canStartQueued", CanStartQueued()},
            {"canChangeSettings", IdleForSettings()},
            {"hasMore", !paging_ && !cursor_.isEmpty()}, {"requests", PendingRequests()}, {"skills", skills_},
            {"usage", thread.usage}, {"recoveryIssue", RecoveryIssue()}};
    transcript_.project(result);
    CollaborationState(result, thread);
    const auto flags = thread.activityFlags();
    for (auto key = flags.begin(); key != flags.end(); ++key) result.insert(key.key(), key.value());
    return result;
}

bool SessionModule::VerifyProject(QString& error) const {
    AgentProject checked;
    return projects_->ProjectsReady() && !project_.id.isEmpty() && project_.id == projects_->ActiveProjectId()
        && projects_->CheckProjectRoot(project_.id, checked, error) && checked.id == project_.id
        && checked.path == project_.path && checked.rootDriveIdentity == project_.rootDriveIdentity;
}

bool SessionModule::CheckRoot() {
    QString error;
    if (!VerifyProject(error)) {
        Fail(error.isEmpty() ? QStringLiteral("请核对当前项目目录。") : error);
        return false;
    }
    if (resumed_ && isCustom(permission_)
        && customAccess_.value(current_).toObject()["binding"] != AccessBinding(current_, threads_.value(current_).provider, model_)) {
        resumed_ = false;
        Fail(QStringLiteral("自定义权限的项目或模型已变化，请重新核对。"));
        return false;
    }
    if (resumed_ && permission_ == "danger-full-access"
        && fullAccess_.value(current_) != AccessBinding(current_, threads_.value(current_).provider, model_)) {
        resumed_ = false;
        Fail(QStringLiteral("会话的完全访问授权与当前目录或模型不符，请重新核对。"));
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

QString SessionModule::AccessBinding(const QString& id, const QString& provider, const QString& model) const {
    if (!preferencesReadable_ || id.isEmpty() || provider.isEmpty() || model.isEmpty()
        || project_.id.isEmpty() || !QDir::isAbsolutePath(project_.path)) return {};
    const auto directory = directoryIdentity(project_.path);
    if (directory.isEmpty()) return {};
    const QJsonArray identity{project_.id, project_.path, project_.rootDriveIdentity, directory, id, provider, model};
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                       QCryptographicHash::Sha256).toHex());
}

bool SessionModule::RememberPermission(const QString& id, const QString& permission, const QString& grant) {
    const bool restrict = permission == "read-only";
    if (needsGrant(permission) && grant.isEmpty()) return false;
    if (isCustom(permission)) {
        const auto policy = threads_.value(id).effectiveSandbox;
        if (policy.isEmpty()) return false;
        const QJsonObject entry{{"permission", permission}, {"binding", grant}, {"policy", policyDigest(policy)}};
        if (customAccess_.value(id) == entry) return true;
        customAccess_.insert(id, entry);
    } else if (customAccess_.take(id).isUndefined() && readOnly_.contains(id) == restrict
               && fullAccess_.value(id).toString() == grant) return true;
    if (restrict) readOnly_.insert(id);
    else readOnly_.remove(id);
    if (fullAccess_.value(id).toString() != grant) stoppedTurns_.remove(id);
    if (permission == "danger-full-access") fullAccess_.insert(id, grant);
    else fullAccess_.remove(id);
    if (SavePreferences()) return true;
    customAccess_.remove(id);
    fullAccess_.remove(id);
    readOnly_.insert(id);
    return false;
}

void SessionModule::PublishEmptyHints() {
    auto ids = namedEmpty_;
    for (auto it = threads_.cbegin(); it != threads_.cend(); ++it)
        if (it->projectRoot && !it->child && it->preview.isEmpty()) ids.insert(it.key());
    projects_->SetNamedEmptyHints(ids.values());
}

bool SessionModule::SavePreferences() {
    PublishEmptyHints();
    if (!preferencesReadable_) return false;
    preferenceWarning_.clear();
    QJsonObject data{{"selected", selected_},
        {"readOnly", QJsonArray::fromStringList(readOnly_.values())},
        {"namedEmpty", QJsonArray::fromStringList(namedEmpty_.values())}};
    for (const auto& id : customAccess_.keys())
        if (removed_.contains(id)) customAccess_.remove(id);
    if (!customAccess_.isEmpty()) data["customAccess"] = customAccess_;
    if (!fullAccess_.isEmpty()) data["fullAccess"] = fullAccess_;
    for (const auto& id : stoppedTurns_.keys())
        if (!fullAccess_.contains(id) || stoppedTurns_.value(id).toString().isEmpty()) stoppedTurns_.remove(id);
    if (!stoppedTurns_.isEmpty()) data["stoppedTurns"] = stoppedTurns_;
    return AgentApp::StateFile::Save(path_, data, preferenceWarning_);
}

QString SessionModule::ProfileFor(const QString& provider) const {
    if (!profilesIndexed_) {
        profilesByProvider_.clear();
        const auto settings = settings_->ModelSettings();
        for (const auto& profile : settings.profiles) {
            const auto key = NativeProvider::ProviderId(profile);
            if (profilesByProvider_.contains(key)) profilesByProvider_[key].clear();
            else profilesByProvider_.insert(key, profile.id);
        }
        profilesIndexed_ = true;
    }
    return profilesByProvider_.value(provider);
}

void SessionModule::ModelChanged() {
    profilesIndexed_ = false;
    navigation_.dirty = true;
    if (!adapter_->Ready()) return Notify();
    AgentModelProfile model;
    QString error;
    if (waitingModel_) {
        if (!CheckRoot()) {
            opening_ = waitingModel_ = false;
            if (refreshDeferred_) RefreshListing();
            return Notify();
        }
        return Open(profile_, current_.isEmpty());
    } else if (resumed_ && !PermissionChanging()
               && (!NativeProvider::Resolve(*settings_, profile_, model, error) || modelStamp(model) != modelStamp_)) {
        if (!model.id.isEmpty() && NativeProvider::serviceStamp(model) == serviceStamp_
            && model.model != model_ && IdleForSettings() && CheckRoot()) {
            // The old full-access grant is bound to the old model. Revoke
            // and observe read-only before changing the native model.
            const auto access = needsGrant(permission_) ? QStringLiteral("read-only") : permission_;
            return ChangeSettings(access, planMode_, false, model.model);
        }
        resumed_ = false;
        return Fail(QStringLiteral("当前会话的模型配置已更改，请重新连接核对。"));
    }
    Notify();
}

void SessionModule::ClearView(const QString& threadId) {
    navigation_.dirty = true;
    resumeReason_.clear();
    FinishResume(QStringLiteral("会话已切换，未重复恢复。"));
    if (threadId != current_) ConsiderRelease();
    if (auto binding = live_.find(threadId); binding != live_.end()) binding->departure.reset();
    ++view_;
    current_ = threadId;
    profile_.clear();
    model_.clear();
    modelStamp_.clear();
    serviceStamp_.clear();
    pendingSettings_ = {};
    effort_ = QJsonValue::Null;
    planMode_ = waitingModel_ = checkingQueue_ = false;
    permission_ = (!threadId.isEmpty() && (!preferencesReadable_ || readOnly_.contains(threadId)))
        ? QStringLiteral("read-only") : QStringLiteral("workspace-write");
    cursor_.clear();
    visitedPages_.clear();
    transcript_.clear();
    opening_ = resumed_ = paging_ = loaded_ = false;
    error_.clear();
}

void SessionModule::NewThread(const QString& projectId, const QString& profileId, const QString& permission) {
    if (projectId.isEmpty() || project_.id != projectId || !validPermission(permission))
        return Fail(QStringLiteral("项目或权限选择无效。"));
    if (!adapter_->Ready() || opening_ || PermissionChanging())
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
    const auto requestedProfile = profileId;
    const auto selected = requestedProfile.isEmpty() && create ? profiles.defaultId : requestedProfile;
    AgentModelProfile saved;
    for (const auto& entry : profiles.profiles)
        if (entry.id == selected) saved = entry;
    const bool changed = waitingModel_ && !modelStamp_.isEmpty() && modelStamp(saved) != modelStamp_;
    waitingModel_ = false;
    AgentModelProfile model;
    QString error;
    if (changed || (saved.id.isEmpty() && (!create || !profileId.isEmpty() || profiles.profiles.isEmpty()))
        || (!create && NativeProvider::ProviderId(saved) != threads_.value(current_).provider))
        error = QStringLiteral("会话的模型服务无法核对，请检查配置。");
    else if (!NativeProvider::Resolve(*settings_, profileId, model, error)) {
        // An empty selection must go through native default verification,
        // including when catalog synchronization has not completed yet.
        if (!reconciled && settings_->ModelSettingsLoadError().isEmpty()) {
            profile_ = profileId;
            modelStamp_ = saved.id.isEmpty() ? QByteArray{} : modelStamp(saved);
            opening_ = waitingModel_ = true;
            return Notify();
        }
        if (error.isEmpty()) error = settings_->ModelSettingsLoadError();
    }
    if (!error.isEmpty() || model.id != selected) {
        return OpenFailure(error.isEmpty() ? QStringLiteral("模型配置未通过核对。") : error, create);
    }
    profile_ = model.id;
    modelStamp_ = modelStamp(model);
    serviceStamp_ = NativeProvider::serviceStamp(model);
    opening_ = true;
    resumed_ = false;
    error_.clear();
    if (!create) {
        const auto thread = threads_.value(current_);
        const auto live = live_.constFind(current_);
        if (customAccess_.contains(current_)) {
            const auto grant = customAccess_.value(current_).toObject();
            if (!thread.projectRoot || grant["binding"] != AccessBinding(current_, thread.provider, model.model)) {
                permission_ = QStringLiteral("read-only");
                RememberPermission(current_, permission_);
            } else permission_ = grant["permission"].toString();
        }
        if (fullAccess_.contains(current_)) {
            const auto key = AccessBinding(current_, thread.provider, model.model);
            if (key.isEmpty() || !thread.projectRoot || fullAccess_.value(current_) != key) {
                // Never carry access across project re-import, root replacement
                // or provider changes, even if the thread id is unchanged.
                permission_ = QStringLiteral("read-only");
                RememberPermission(current_, permission_);
            } else if (stage == OpenStage::Interrupted || thread.queued.isEmpty() || (thread.busy() && live != live_.cend() && live->permission == "danger-full-access")) {
                permission_ = QStringLiteral("danger-full-access");
            }
        }
        if (stage == OpenStage::Interrupted && (permission_ != "danger-full-access"
            || !fullAccess_.contains(current_) || live != live_.cend() || thread.status != "notLoaded"))
            return OpenFailure(QStringLiteral("中断会话的原授权已变化，未恢复执行。"), false);
        const bool stopping = !thread.interrupting.isEmpty() && thread.goalPending;
        if (stage == OpenStage::Initial && stopping
            && (live == live_.cend() || !live->subscribed || live->stamp != modelStamp_
                || live->permission != permission_))
            return OpenFailure(QStringLiteral("原回合的停止操作仍待核对，未恢复执行。"), false);
        if (stage == OpenStage::Initial && !stopping
            && !(thread.fresh && live != live_.cend() && live->subscribed))
            return BeforeResume();
        if (stage == OpenStage::Recheck && (!thread.queueReady || !thread.queued.isEmpty()
            || thread.goal.isUndefined() || thread.activeGoal()))
            return BrowseOnly(QStringLiteral("设置复核期间目标或待发状态发生变化，请核对后再恢复。"));
        if (live != live_.cend()) {
            if (live->project != project_.id || live->provider != thread.provider || live->service != serviceStamp_
                || !sameRoot(live->root, project_.path))
                return OpenFailure(QStringLiteral("当前线程的模型服务已变更，请重新连接核对。"), false);
            model_ = live->model;
            if (!live->subscribed && thread.busy())
                return OpenFailure(QStringLiteral("原生会话正忙，未自动恢复输入。"), false);
            if (live->stamp != modelStamp_) {
                if (stage == OpenStage::Initial && !thread.busy()) {
                    checkingQueue_ = true;
                    ReadQueue(current_);
                    return Notify();
                }
                if (thread.busy() || thread.posting || !thread.queueReady || !thread.queued.isEmpty()
                    || !thread.direct || recoveries_.contains(current_) || stage != OpenStage::QueueChecked)
                    return OpenFailure(QStringLiteral("请先核对待发消息和会话状态，再更换模型。"), false);
                if (!live->subscribed) return ReattachForSettings();
                resumed_ = true;
                permission_ = live->permission;
                const auto access = needsGrant(permission_) ? QStringLiteral("read-only") : permission_;
                return ChangeSettings(access, live->plan, false, model.model);
            }
            if (live->permission == "read-only") permission_ = live->permission;
            if (live->permission != permission_) {
                // The native idle hook can start queued work *inside* resume.
                // Restrict the attached thread before issuing that request.
                if (reconciled || needsGrant(permission_) || thread.busy()
                    || !thread.queued.isEmpty() || thread.posting)
                    return OpenFailure(QStringLiteral("未能确认原生会话的权限。"), false);
                if (!live->subscribed) return ReattachForSettings();
                return ChangeSettings(permission_, live->plan, true);
            }
            if (live->subscribed && (thread.fresh || thread.activeGoal() || !thread.queued.isEmpty()
                || !thread.interrupting.isEmpty())) {
                model_ = model.model;
                planMode_ = live->plan;
                effort_ = live->effort;
                return Opened(false);
            }
        }
    }
    const bool full = needsGrant(permission_);
    const auto directory = full ? directoryIdentity(project_.path) : QString{};
    if (full && (!preferencesReadable_ || directory.isEmpty()))
        return OpenFailure(QStringLiteral("无法核对授权目录或偏好，未启用完全访问。"), create);
    QJsonObject params{{"_projectId", project_.id}, {"_profileId", requestedProfile}, {"cwd", project_.path}};
    if (!NativePermissions::apply(params, permission_))
        return OpenFailure(QStringLiteral("权限配置无效。"), create);
    if (create) {
        params["historyMode"] = "paginated";
        params["projectId"] = project_.id;
    } else {
        params["threadId"] = current_;
        params["excludeTurns"] = true;
        if (!loaded_) params["initialTurnsPage"] = QJsonObject{{"limit", 12}, {"sortDirection", "desc"},
                                                                {"itemsView", "notLoaded"}};
    }
    Request(create ? "thread/start" : "thread/resume", params,
        [this, view, create, reconciled, full, directory, requested = permission_, owner = current_,
         grant = customAccess_.value(current_), requestedModel = model.model](const QJsonObject& result, QString error) {
            if (view != view_) return;
            opening_ = false;
            // A complete native catalog can revoke a named grant before
            // resume returns any thread data. Never infer revocation from
            // an RPC failure or resume automatically under another policy.
            if (!create && !error.isEmpty() && isCustom(requested) && requested == permission_
                && result["reason"] == "permissionProfileUnavailable" && result["permissionId"] == requested.mid(8)
                && owner == current_ && adapter_->Ready() && grant == customAccess_.value(owner)
                && grant.toObject()["permission"] == requested && threads_.value(owner).projectRoot) {
                QString reason;
                if (VerifyProject(reason) && grant.toObject()["binding"] ==
                    AccessBinding(owner, threads_.value(owner).provider, requestedModel)) {
                    error = RememberPermission(owner, QStringLiteral("read-only"))
                        ? QStringLiteral("原生权限配置已删除或停用。请重新打开此会话，按只读核对后再选择权限。")
                        : QStringLiteral("原生权限配置已失效，未能保存只读偏好。请检查本地数据目录。");
                }
            }
            const auto native = result["thread"].toObject();
            const auto id = native["id"].toString();
            if (error.isEmpty() && (id.isEmpty() || (!create && id != current_) || !UpdateThread(native)
                                    || threads_.value(id).child))
                error = QStringLiteral("内核返回的会话身份或目录不匹配。");
            if (error.isEmpty() && full && (requested != permission_ || !threads_.value(id).projectRoot
                || !threads_.value(id).direct || !CheckRoot() || directory != directoryIdentity(project_.path)))
                error = QStringLiteral("内核未确认当前项目的权限，未启用输入。");
            const bool restrict = result["_needsPermissionUpdate"].toBool();
            if (error.isEmpty() && !restrict && NativePermissions::effectivePermission(result, project_.path) != requested)
                error = QStringLiteral("原生审批人或执行权限未获确认。");
            if (!create && isCustom(requested) && id == current_ && result["sandbox"].isObject()
                && customAccess_.value(id).toObject()["policy"] != policyDigest(result["sandbox"].toObject())) {
                RememberPermission(id, QStringLiteral("read-only"));
                error = QStringLiteral("自定义权限的实际范围已变化，请重新打开会话后核对授权。");
            }
            if (restrict && (create || reconciled || needsGrant(permission_) || threads_.value(id).busy()))
                error = QStringLiteral("内核未确认会话权限，请重新连接。");
            if (!error.isEmpty()) {
                if (!create) live_.remove(current_);
                return OpenFailure(error, create);
            }
            current_ = id;
            threads_[id].reviewer = reviewer(result);
            threads_[id].effectiveSandbox = result["sandbox"].toObject();
            model_ = result["model"].toString();
            effort_ = result["reasoningEffort"].isString() ? result["reasoningEffort"] : QJsonValue::Null;
            planMode_ = result["collaborationMode"].toObject()["mode"] == "plan";
            if (restrict) return ChangeSettings(permission_, planMode_, true);
            if (create) threads_[id].fresh = true;
            Opened(create, result["initialTurnsPage"].toObject());
        });
    Notify();
}

void SessionModule::OpenFailure(const QString& reason, bool create) {
    opening_ = resumed_ = checkingQueue_ = false;
    FinishResume(reason);
    if (needsGrant(permission_)) permission_ = QStringLiteral("read-only");
    if (!create) {
        if (auto it = threads_.find(current_); it != threads_.end()) it->reviewer.clear();
        const auto thread = threads_.value(current_);
        if (!thread.queueRequest) ReadQueue(current_);
        if (!loaded_ && !thread.fresh) LoadPage();
    }
    if (create && refreshDeferred_) RefreshListing();
    Fail(reason);
}

void SessionModule::Opened(bool create, const QJsonObject& initialPage) {
    opening_ = false;
    resumeReason_.clear();
    const auto id = current_;
    const auto thread = threads_.value(id);
    live_.insert(id, LiveThread{project_.id, thread.provider, model_, permission_, modelStamp_, planMode_, effort_, serviceStamp_, project_.path});
    AgentModelProfile selected;
    QString failure;
    resumed_ = NativeProvider::Resolve(*settings_, profile_, selected, failure) && modelStamp(selected) == modelStamp_;
    if (!resumed_) error_ = QStringLiteral("当前会话的模型配置已更改，请重新连接核对。");
    else if (needsGrant(permission_)) {
        const auto grant = AccessBinding(id, thread.provider, model_);
        if (grant.isEmpty() || !thread.projectRoot || (!create && (isCustom(permission_)
            ? customAccess_.value(id).toObject()["binding"] : fullAccess_.value(id)) != grant)
            || !RememberPermission(id, permission_, grant)) {
            resumed_ = false;
            error_ = QStringLiteral("无法确认或保存本会话的权限授权，未启用输入。");
        }
    } else RememberPermission(id, permission_);
    SaveSelection();
    FinishResume(resumed_ ? QString{} : error_);
    if (create) GoalRequest("thread/goal/get", {{"threadId", id}}, [](QJsonObject, QString) {});
    ReadQueue(id);
    if (thread.fresh) loaded_ = true;
    else if (!loaded_) LoadPage(initialPage);
    if (!create && thread.preview.isEmpty()) PublishEmptyHints();
    if (create && refreshDeferred_) return RefreshListing();
    Notify();
}

void SessionModule::SetPermission(const QString& permission) {
    if (!validPermission(permission) || opening_ || (!current_.isEmpty() && !IdleForSettings()))
        return Fail(QStringLiteral("当前不能更改会话权限。"));
    if (current_.isEmpty()) {
        permission_ = permission;
        return Notify();
    }
    if (permission != permission_ && CheckRoot()) ChangeSettings(permission, planMode_, false);
}

void SessionModule::SetPlanMode(bool enabled) {
    if (!IdleForSettings()) return Fail(QStringLiteral("请先打开可输入的空闲会话。"));
    if (enabled != planMode_ && CheckRoot()) ChangeSettings(permission_, enabled, false);
}

void SessionModule::ChangeSettings(const QString& permission, bool plan, bool reconcile, const QString& model) {
    const auto id = current_;
    const bool setAccess = reconcile || permission != permission_;
    const bool grant = setAccess && needsGrant(permission);
    const auto binding = grant ? AccessBinding(id, threads_.value(id).provider, model_) : QString{};
    const auto directory = directoryIdentity(project_.path);
    if (directory.isEmpty()) {
        opening_ = resumed_ = false;
        return Fail(QStringLiteral("无法确认设置所对应的项目目录。"));
    }
    if (grant && (binding.isEmpty() || !threads_.value(id).projectRoot))
        return Fail(QStringLiteral("无法确认当前项目和线程身份，未申请新权限。"));
    QJsonObject params{{"threadId", id}};
    if (setAccess) {
        if (!NativePermissions::apply(params, permission, true)) return Fail(QStringLiteral("权限配置无效。"));
        // Withdraw the stored grant before contacting the kernel. A lost
        // reply or rejected downgrade must never restore it on restart.
        if ((fullAccess_.contains(id) || customAccess_.contains(id) || permission == "read-only" || isCustom(permission))
            && !RememberPermission(id, grant ? QStringLiteral("read-only") : permission) && preferencesReadable_) {
            resumed_ = opening_ = false;
            return Fail(QStringLiteral("撤销会话授权时保存偏好失败，请检查数据目录后重试。"));
        }
    } else if (!model.isEmpty()) {
        params["model"] = model;
    } else {
        const QJsonObject settings{{"model", model_}, {"reasoning_effort", effort_}, {"developer_instructions", QJsonValue::Null}};
        params["collaborationMode"] = QJsonObject{{"mode", plan ? "plan" : "default"}, {"settings", settings}};
    }
    error_.clear();
    threads_[id].posting = true;
    opening_ = reconcile;
    const auto token = ++settingRequest_;
    pendingSettings_ = {{"threadId", id}, {"access", permission}, {"directory", directory},
                        {"reconcile", reconcile}, {"binding", binding}, {"targetModel", model},
                        {"changingModel", params.contains("model")}};
    if (params.contains("collaborationMode")) pendingSettings_["mode"] = plan ? "plan" : "default";
    Request("thread/settings/update", params,
        [this, view = view_, id, token, reconcile](QJsonObject, const QString& error) {
            if (view != view_ || settingRequest_ != token || pendingSettings_.isEmpty()) return;
            if (!error.isEmpty()) {
                pendingSettings_ = {};
                if (threads_.contains(id)) threads_[id].posting = false;
                resumed_ = false;
                if (reconcile) return OpenFailure(error, false);
                return Fail(error);
            }
            pendingSettings_["accepted"] = true;
            if (pendingSettings_.contains("observed")) return ConfirmSettings();
            // Delivery order is unspecified. A deadline can trigger a
            // check but can never establish what the kernel applied.
            settingsDeadline_.start(1000);
        });
    Notify();
}

void SessionModule::UnconfirmedSettings() {
    settingsDeadline_.stop();
    const bool reconcile = pendingSettings_.value("reconcile").toBool();
    pendingSettings_ = {};
    if (threads_.contains(current_)) threads_[current_].posting = false;
    resumed_ = false;
    live_.remove(current_);
    const auto reason = QStringLiteral("无法确认内核实际设置，请重新打开会话核对，必要时重新连接。");
    if (reconcile) return OpenFailure(reason, false);
    Fail(reason);
}

void SessionModule::CheckEffectiveSettings() {
    // Resume is not a pure read. Only use it on this connection's own
    // loaded, idle root after a fresh empty-queue check. No overrides.
    const auto id = current_;
    const auto current = [this, id, view = view_, token = settingRequest_] {
        return current_ == id && view_ == view && token == settingRequest_ && !pendingSettings_.isEmpty();
    };
    const auto safe = [this, id, queue = threads_.value(id).queueRequest] {
        QString error;
        AgentModelProfile selected;
        const auto thread = threads_.value(id);
        const auto live = live_.value(id);
        const bool restoring = pendingSettings_.value("reconcile").toBool();
        // An active reconciliation has a verified resume result but cannot
        // grant input until its narrowing has been observed.
        return (resumed_ || restoring) && !thread.fresh && thread.direct && !thread.busy()
            && thread.status == "idle" && thread.projectRoot && (thread.queueReady || restoring)
            && thread.queued.isEmpty() && thread.queueRequest == queue
            && !thread.goal.isUndefined() && !thread.activeGoal() && !thread.goalPending
            && ((restoring && !live_.contains(id)) || (live.project == project_.id
                && live.provider == thread.provider && live.service == serviceStamp_))
            && !recoveries_.contains(id) && !steering_.contains(id)
            && VerifyProject(error) && pendingSettings_.value("directory") == directoryIdentity(project_.path)
            && NativeProvider::Resolve(*settings_, profile_, selected, error)
            && NativeProvider::serviceStamp(selected) == serviceStamp_
            && selected.model == (pendingSettings_.value("targetModel").toString().isEmpty()
                                   ? model_ : pendingSettings_["targetModel"].toString());
    };
    if (!safe()) return UnconfirmedSettings();
    pendingSettings_["probing"] = true;
    settingsDeadline_.start(3000);
    Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
        [this, id, current, safe](QJsonObject result, QString error) {
            if (!current()) return;
            const auto root = result["thread"].toObject();
            if (!error.isEmpty() || !safe() || !ProjectRootThread(root) || root["id"] != id
                || root["status"].toObject()["type"] != "idle" || root["canAcceptDirectInput"] != QJsonValue(true)
                || root["modelProvider"] != threads_.value(id).provider) return UnconfirmedSettings();
            NativeQueueCheck::verify({id},
                [this](const QString& method, QJsonObject params, ICodexAdapterModule::Reply reply) {
                    Request(method, std::move(params), std::move(reply));
                },
                [this, id, current, safe](QString failure) {
                    if (!current()) return;
                    if (!failure.isEmpty() || !safe()) return UnconfirmedSettings();
                    GoalRequest("thread/goal/get", {{"threadId", id}},
                        [this, id, current, safe](QJsonObject, QString error) {
                            if (!current()) return;
                            if (!error.isEmpty() || !safe()) return UnconfirmedSettings();
                            Request("thread/resume", {{"threadId", id}, {"excludeTurns", true}},
                                [this, id, current, safe](QJsonObject effective, QString reason) {
                                    if (!current()) return;
                                    const auto native = effective["thread"].toObject();
                                    if (!reason.isEmpty() || !safe() || !ProjectRootThread(native) || native["id"] != id
                                        || native["status"].toObject()["type"] != "idle"
                                        || native["modelProvider"] != threads_.value(id).provider)
                                        return UnconfirmedSettings();
                                    effective["sandboxPolicy"] = effective.take("sandbox");
                                    effective["effort"] = effective.take("reasoningEffort");
                                    pendingSettings_["observed"] = effective;
                                    ConfirmSettings();
                                });
                        });
                });
        });
}

void SessionModule::ConfirmSettings() {
    if (!pendingSettings_.value("accepted").toBool() || !pendingSettings_.contains("observed")) return;
    settingsDeadline_.stop();
    const auto request = std::exchange(pendingSettings_, {});
    const auto observed = request["observed"].toObject();
    const auto target = request["targetModel"].toString();
    const auto access = request["access"].toString();
    const auto binding = request["binding"].toString();
    const bool changingModel = request["changingModel"].toBool();
    const bool reconcile = request["reconcile"].toBool();
    const auto thread = threads_.value(current_);
    if (auto it = threads_.find(current_); it != threads_.end()) {
        it->posting = false;
        it->reviewer = reviewer(observed);
        it->effectiveSandbox = observed["sandboxPolicy"].toObject();
    }
    auto fail = [this, reconcile, modeChange = request.contains("mode")] {
        live_.remove(current_);
        resumed_ = false;
        const auto reason = modeChange ? QStringLiteral("未确认原生协作模式，请重新打开会话核对。")
                                       : QStringLiteral("内核实际权限或模型与请求不一致，请重新核对。");
        if (reconcile) return OpenFailure(reason, false);
        Fail(reason);
    };
    AgentModelProfile selected;
    QString error;
    const auto collaboration = observed["collaborationMode"].toObject();
    if (request.contains("mode") && (collaboration["mode"] != request["mode"]
        || collaboration["settings"].toObject()["model"] != model_)) return fail();
    if (request["threadId"] != current_ || !thread.projectRoot || thread.child
        || !VerifyProject(error) || request["directory"] != directoryIdentity(project_.path)
        || nativePermission(observed, project_.path) != access
        || observed["modelProvider"] != thread.provider || observed["model"] != (changingModel ? target : model_)
        || !NativeProvider::Resolve(*settings_, profile_, selected, error)
        || NativeProvider::serviceStamp(selected) != serviceStamp_
        || selected.model != (target.isEmpty() ? model_ : target)) return fail();
    if (binding.isEmpty() && isCustom(access)
        && customAccess_.value(current_).toObject()["policy"] != policyDigest(observed["sandboxPolicy"].toObject()))
        return fail();
    if (!binding.isEmpty() && (!resumed_ || !thread.direct || thread.busy() || !thread.queueReady
        || !thread.queued.isEmpty() || binding != AccessBinding(current_, thread.provider, model_)
        || !RememberPermission(current_, access, binding))) return fail();
    if (reconcile) {
        if (auto live = live_.find(current_); live != live_.end()) live->permission = access;
        return Open(profile_, false, OpenStage::Recheck);
    }
    if (!resumed_ || !live_.contains(current_)) return fail();
    permission_ = access;
    if (!target.isEmpty()) {
        if (thread.busy() || !thread.queueReady || !thread.queued.isEmpty() || !thread.direct) return fail();
        if (!changingModel) {
            live_[current_].permission = access;
            return ChangeSettings(access, planMode_, false, target);
        }
        model_ = target;
        modelStamp_ = modelStamp(selected);
        auto& live = live_[current_];
        live.model = target;
        live.stamp = modelStamp_;
        if (!loaded_) {
            planMode_ = observed["collaborationMode"].toObject()["mode"] == "plan";
            effort_ = observed["effort"];
            return Opened(false);
        }
    }
    SettingsUpdated(current_, observed);
}

void SessionModule::SettingsUpdated(const QString& id, const QJsonObject& settings) {
    const auto owner = live_.constFind(id);
    if (id != current_ && owner == live_.cend()) return;
    const auto root = id == current_ ? project_.path : owner->root;
    const auto actual = nativePermission(settings, root);
    if (auto thread = threads_.find(id); thread != threads_.end()) {
        thread->reviewer = reviewer(settings);
        thread->effectiveSandbox = settings["sandboxPolicy"].toObject();
    }
    const auto grant = customAccess_.value(id).toObject();
    const bool unexpected = (isCustom(actual) || !grant.isEmpty()) && (grant.value("permission") != actual
        || grant.value("policy") != policyDigest(settings["sandboxPolicy"].toObject()));
    if (fullAccess_.contains(id) && actual != "danger-full-access")
        RememberPermission(id, actual == "workspace-write" ? actual : QStringLiteral("read-only"));
    if (const auto op = steering_.value(id); op && op->permission != actual) op->cancelled = true;
    if (id == current_ && !pendingSettings_.isEmpty()) {
        pendingSettings_["observed"] = settings;
        return ConfirmSettings();
    }
    if (unexpected) {
        if (!grant.isEmpty()) RememberPermission(id, QStringLiteral("read-only"));
        live_.remove(id);
        if (id != current_ || !resumed_) return;
        resumed_ = false;
        return Fail(QStringLiteral("原生权限配置或实际范围已变化，请重新确认。"));
    }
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
    if (!resumed_) return;
    if (actual.isEmpty() || (actual == "danger-full-access" && (permission_ != actual
            || !sameRoot(settings["cwd"].toString(), project_.path)))
        || (permission_ == "read-only" && actual != permission_)
        || settings["modelProvider"] != threads_.value(current_).provider || settings["model"] != model_) {
        resumed_ = false;
        return Fail(QStringLiteral("内核设置与当前会话的权限或模型不一致，请重新核对。"));
    }
    permission_ = actual;
    if (actual != "danger-full-access") RememberPermission(current_, actual);
    planMode_ = settings["collaborationMode"].toObject()["mode"] == "plan";
    effort_ = settings["effort"].isString() ? settings["effort"] : QJsonValue::Null;
    Notify();
}

void SessionModule::SetProfile(const QString& profileId) {
    const auto thread = threads_.value(current_);
    if (thread.busy() || thread.posting || thread.child || opening_ || paging_ || PermissionChanging())
        return Fail(QStringLiteral("当前不能更改模型配置。"));
    if (current_.isEmpty() && profileId.isEmpty()) {
        profile_.clear();
        return Notify();
    }
    AgentModelProfile profile;
    QString error;
    if (!NativeProvider::Resolve(*settings_, profileId, profile, error)) return Fail(error);
    if (current_.isEmpty()) {
        profile_ = profileId;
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

void SessionModule::Stop(const QString& threadId, const QString& turnId) {
    const auto thread = threads_.value(current_);
    if (!adapter_->Ready() || project_.id != projects_->ActiveProjectId() || threadId != current_
        || turnId.isEmpty() || thread.activeTurn != turnId || thread.child)
        return Fail(QStringLiteral("没有可直接中断的原生回合。"));
    if (!thread.interrupting.isEmpty()) return;
    threads_[current_].interrupting = thread.activeTurn;
    if (const auto op = steering_.value(current_)) op->cancelled = true;
    if (thread.goalPending) {
        threads_[current_].stopAfterGoal = turnId;
        return Notify();
    }
    PauseAndInterrupt(threadId, turnId, thread.activeGoal());
}

void SessionModule::PauseAndInterrupt(const QString& threadId, const QString& turnId, bool knownActive) {
    const auto thread = threads_.value(threadId);
    if (thread.activeTurn != turnId || thread.interrupting != turnId || thread.child || !adapter_->Ready()) return;
    // The kernel owns both effects. Pausing alone does not interrupt, and
    // an interrupt alone does not revoke a persistent objective.
    if (knownActive && thread.projectRoot) {
        return GoalRequest("thread/goal/set", {{"threadId", threadId}, {"origin", "user"}, {"status", "paused"}},
            [this, threadId, turnId](QJsonObject, QString) {
                const auto root = threads_.value(threadId);
                if (current_ == threadId && root.activeTurn == turnId
                    && (root.goal.isUndefined() || root.activeGoal()))
                    error_ = QStringLiteral("未能确认目标已暂停，请核对目标状态。");
                InterruptTurn(threadId, turnId);
            });
    }
    InterruptTurn(threadId, turnId);
}

void SessionModule::InterruptTurn(const QString& threadId, const QString& turnId) {
    const auto thread = threads_.value(threadId);
    if (thread.activeTurn != turnId || thread.interrupting != turnId || thread.child || !adapter_->Ready())
        return Notify();
    Request("turn/interrupt", {{"threadId", threadId}, {"turnId", turnId}},
        [this, id = threadId, turn = turnId](QJsonObject, const QString& error) {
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

#include "SessionModule.h"
#include "../Shared/NativeGoal.h"

#include <utility>

bool SessionModule::CollaborationRoot() const {
    const auto it = threads_.constFind(current_);
    return adapter_ && adapter_->Ready() && projects_->ProjectsReady() && !rootUnavailable_
        && !current_.isEmpty() && project_.id == projects_->ActiveProjectId()
        && it != threads_.cend() && it->projectRoot && !it->child
        && !removed_.contains(current_) && !archived_.contains(current_) && !deleting_.contains(current_)
        && (!history_ || history_->value != current_ || history_->action == "thread/readState/update");
}

void SessionModule::CollaborationState(QJsonObject& state, const Thread& thread) const {
    const bool root = CollaborationRoot();
    const bool known = root && !thread.goal.isUndefined();
    const bool available = known && !thread.goalPending && !opening_ && !PermissionChanging();
    state["goalKnown"] = known;
    state["goal"] = known ? thread.goal : QJsonValue(QJsonValue::Null);
    state["goalPending"] = root && thread.goalPending;
    state["goalError"] = root ? thread.goalError : QString{};
    state["canSetGoal"] = available && CanSend();
    state["canPauseGoal"] = available && thread.activeGoal();
    state["canClearGoal"] = available && thread.goal.isObject();
    state["canReadBoard"] = root && PermissionConfirmed();
    state["canResumeThread"] = CanResumeThread();
    state["resumeReason"] = resumeReason_;
    state["hookRuns"] = thread.hookRuns;
}

void SessionModule::GoalEvent(Thread& thread, const QJsonObject& params, bool cleared) {
    const auto goal = cleared ? QJsonValue(QJsonValue::Null) : params.value("goal");
    thread.goalStamp = ++nextToken_;
    if ((!cleared && !goal.isObject()) || !NativeGoal::valid(params["threadId"].toString(), goal)) {
        thread.goal = QJsonValue::Undefined;
        thread.goalError = QStringLiteral("目标通知无法核实，请重新读取。");
        return;
    }
    thread.goal = goal;
    thread.goalError.clear();
}

// A notification can overtake a reply. The reply acknowledges the operation,
// but must not overwrite a newer native snapshot (including a clear).
void SessionModule::GoalRequest(const QString& action, QJsonObject params, Reply done) {
    const auto id = params.value("threadId").toString();
    auto& thread = threads_[id];
    const auto request = thread.goalPending = ++nextToken_;
    const auto stamp = thread.goalStamp;
    const bool pausing = action == "thread/goal/set" && params.value("status") == "paused";
    Request(action, std::move(params),
        [this, id, action, pausing, stamp, request, project = project_, view = view_, done = std::move(done)]
        (QJsonObject result, QString error) {
        auto it = threads_.find(id);
        if (it == threads_.end() || it->goalPending != request)
            return done({}, QStringLiteral("会话已切换，请重新核对目标。"));
        auto& thread = it.value();
        thread.goalPending = 0;
        if (project.id != project_.id || project.path != project_.path
            || project.rootDriveIdentity != project_.rootDriveIdentity || !thread.projectRoot
            || thread.child || removed_.contains(id) || archived_.contains(id)) {
            thread.stopAfterGoal.clear();
            thread.interrupting.clear();
            return done({}, QStringLiteral("会话归属已变化，请重新核对目标。"));
        }
        const bool active = thread.activeGoal();
        const bool clear = action == "thread/goal/clear";
        const auto goal = clear ? QJsonValue(QJsonValue::Null) : result.value("goal");
        if (!error.isEmpty() || !NativeGoal::valid(id, goal) || (clear && !result["cleared"].isBool())
            || (action == "thread/goal/set" && !goal.isObject())) {
            error = QStringLiteral("未能确认原生目标，请重新读取。未自动重试。");
            if (thread.goalStamp == stamp) thread.goal = QJsonValue::Undefined;
        } else if (thread.goalStamp == stamp) {
            thread.goal = goal;
            thread.goalStamp = ++nextToken_;
        }
        thread.goalError = error;
        if (!clear) result = {{"goal", thread.goal}};
        const auto stop = std::exchange(thread.stopAfterGoal, {});
        // A stop is bound to this connection and the original root/turn, not
        // to the displayed tab. A failed read cannot revoke an observed goal.
        if (!stop.isEmpty()) PauseAndInterrupt(id, stop, !pausing && (thread.activeGoal() || (active && !error.isEmpty())));
        if (view != view_ || current_ != id || !CollaborationRoot())
            done({}, QStringLiteral("会话已切换，请重新核对目标。"));
        else done(error.isEmpty() ? result : QJsonObject{}, error);
        Notify();
    });
    Notify();
}

void SessionModule::CollaborationAction(const QString& action, QJsonObject params, Reply done) {
    const auto id = current_;
    QString error;
    if (!adapter_->Ready() || params.value("threadId") != id || !VerifyProject(error)
        || (!id.isEmpty() && !CollaborationRoot()) || opening_ || PermissionChanging())
        return done({}, QStringLiteral("请先核对当前项目、会话和连接。"));
    if (action == "hooks/list" || action == "hooks/trust")
        return HookAction(std::move(params), action == "hooks/trust", std::move(done));
    if (id.isEmpty()) return done({}, QStringLiteral("请选择当前项目的根会话。"));
    const auto thread = threads_.value(id);
    if (action == "thread/messageBoard/read") {
        const auto op = params["operation"];
        if (!PermissionConfirmed() || !CheckRoot() || params.size() != 3 || !params["arguments"].isObject()
            || (op != "get_channels" && op != "list_threads" && op != "search_posts"
                && op != "read_thread" && op != "read_post"))
            return done({}, QStringLiteral("仅可查询已打开会话的原生消息板。"));
        return Request(action, std::move(params), [this, id, view = view_, done = std::move(done)]
            (QJsonObject result, QString error) {
            if (view != view_ || current_ != id || !CollaborationRoot() || !PermissionConfirmed()
                || !error.isEmpty() || !VerifyProject(error) || !result.contains("result"))
                return done({}, QStringLiteral("未能读取当前会话的原生消息板。"));
            done({{"result", result["result"]}}, {});
        });
    }
    if (action == "thread/resume") {
        if (params.size() != 1 || !CanResumeThread())
            return done({}, QStringLiteral("会话已变化，请重新核对后恢复。"));
        resumeDone_ = std::move(done);
        resumeGoal_ = thread.goal;
        resumeQueue_ = thread.queueFingerprint;
        return Open(profile_, false);
    }
    if (thread.goalPending) return done({}, QStringLiteral("正在核对目标。"));
    if (action == "thread/goal/get" && params.size() == 1)
        return GoalRequest(action, params, std::move(done));
    if (thread.goal.isUndefined() || (params.contains("origin") && params["origin"] != "user"))
        return done({}, QStringLiteral("请先读取目标，只有用户操作可更改目标。"));
    params["origin"] = "user";
    if (action == "thread/goal/clear" && params.size() == 2 && thread.goal.isObject())
        return GoalRequest(action, params, std::move(done));
    const auto status = params.value("status");
    const auto text = params.value("objective");
    const auto limit = params.value("tokenBudget");
    const bool pauseOnly = status == "paused" && params.size() == 3;
    if (action != "thread/goal/set" || (pauseOnly ? !thread.activeGoal() : !CanSend() || !CheckRoot())
        || (!status.isUndefined() && status != "active" && status != "paused")
        || (!text.isUndefined() && text.toString().trimmed().isEmpty())
        || (thread.goal.isNull() && text.isUndefined())
        || (!limit.isUndefined() && !limit.isNull() && limit.toInteger(-1) <= 0)
        || params.size() <= 2 || params.size() != 2 + !text.isUndefined() + !limit.isUndefined() + !status.isUndefined())
        return done({}, QStringLiteral("请核对目标、预算和会话权限。"));
    GoalRequest(action, params, std::move(done));
}

// Both cold and hot resume can start work. Read-only navigation therefore
// inspects both native sources before issuing any resume, even on reconnect.
void SessionModule::BeforeResume() {
    if (!CollaborationRoot()) return OpenFailure(QStringLiteral("无法核对原生根会话，仅可浏览历史。"), false);
    GoalRequest("thread/goal/get", {{"threadId", current_}},
        [this, view = view_](QJsonObject, QString error) {
            if (view != view_) return;
            if (!error.isEmpty()) return OpenFailure(error, false);
            checkingQueue_ = true;
            ReadQueue(current_);
        });
}

void SessionModule::CheckedResume() {
    if (!CollaborationRoot() || !CheckRoot())
        return OpenFailure(QStringLiteral("无法核对当前项目，未恢复执行。"), false);
    const auto thread = threads_.value(current_);
    const auto live = live_.constFind(current_);
    const bool attached = live != live_.cend() && live->subscribed && thread.direct
        && live->stamp == modelStamp_ && live->permission == permission_;
    if (thread.goal.isUndefined() || !thread.queueReady)
        return BrowseOnly(QStringLiteral("无法核对目标或待发队列，当前仅浏览历史。"));
    if (resumeDone_) {
        if (thread.goal != resumeGoal_ || thread.queueFingerprint != resumeQueue_
            || (!thread.queued.isEmpty() && (thread.status != "notLoaded" || live != live_.cend())))
            return BrowseOnly(QStringLiteral("目标、队列或加载状态已变化，请重新核对后恢复。"));
    } else if (thread.activeGoal() && !attached) {
        return BrowseOnly(QStringLiteral("当前仅浏览历史。恢复会话可能继续活动目标或执行待发消息。"));
    } else if (!thread.queued.isEmpty() && !attached) {
        if (fullAccess_.contains(current_) && !thread.activeGoal() && stoppedTurns_.contains(current_))
            return CheckInterruptedQueue();
        return BrowseOnly(QStringLiteral("当前仅浏览历史。恢复可能执行待发消息，可先撤回再打开。"));
    }
    Open(profile_, false, OpenStage::QueueChecked);
}

void SessionModule::BrowseOnly(const QString& reason) {
    resumeReason_ = reason;
    opening_ = resumed_ = checkingQueue_ = false;
    if (!loaded_) LoadPage();
    FinishResume(reason);
    Fail(reason);
}

bool SessionModule::CanResumeThread() const {
    if (resumeReason_.isEmpty() || !CollaborationRoot() || opening_ || resumed_ || !loaded_
        || paging_ || PermissionChanging() || resumeDone_ || profile_.isEmpty()
        || steering_.contains(current_) || queueChanges_.contains(current_)) return false;
    const auto& thread = threads_.constFind(current_).value();
    return thread.queueReady && !thread.goalPending && !thread.goal.isUndefined() && !thread.posting
        && (thread.queued.isEmpty() || (thread.status == "notLoaded" && !live_.contains(current_)));
}

void SessionModule::FinishResume(const QString& reason) {
    if (!resumeDone_) return;
    resumeGoal_ = QJsonValue::Undefined;
    resumeQueue_.clear();
    auto done = std::exchange(resumeDone_, {});
    done({}, reason);
}

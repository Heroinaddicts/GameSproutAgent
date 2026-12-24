#include "SessionModule.h"
#include "../Shared/NativeGoal.h"
#include "../Shared/NativeQueueCheck.h"
#include "../Shared/NativeProvider.h"
#include "../Shared/NativePermissions.h"

#include <utility>

// Unsubscribe only our own, idle subscription. Closing the last subscription
// can also release child ownership, so never do this for a tree of agents.
void SessionModule::ConsiderRelease() {
    if (!connectionSubscription_ || !adapter_->Ready() || current_.isEmpty() || !resumed_ || !loaded_
        || releases_.contains(current_) || !treeVerified_ || listingPending_ || !CanManage(current_)
        || Subtree(current_).size() != 1)
        return;
    auto live = live_.find(current_);
    const auto& thread = threads_.constFind(current_).value();
    if (live == live_.end() || !live->subscribed || live->project != project_.id
        || !thread.projectRoot || !thread.direct || thread.fresh || thread.readPending || thread.goalPending
        || thread.activeGoal()
        || thread.posting || thread.queueLoading || !thread.queueReady || !thread.queued.isEmpty()
        || recoveries_.contains(current_) || invalidRecoveries_.contains(current_)) return;
    auto check = std::make_shared<ReleaseCheck>();
    check->id = current_;
    check->project = project_;
    if (thread.busy()) {
        // A project change can hide the row before the native turn ends.
        // Keep only the departure on this connection's verified binding.
        check->turn = thread.activeTurn;
        live->departure = std::move(check);
        return;
    }
    if (thread.status == "idle" && !ProtectedThreads().contains(current_)) ScheduleRelease(check);
}

void SessionModule::DepartedEvent(const QString& id, const QString& method, const QJsonObject& params) {
    auto live = live_.find(id);
    if (live == live_.end() || !live->departure || id == current_) return;
    const auto& check = live->departure;
    const auto turn = params["turn"].toObject();
    if (method == "turn/started") {
        check->turn = turn["id"].toString();
        return;
    }
    if (method == "turn/completed") {
        const auto status = turn["status"];
        if (turn["id"].toString().isEmpty() || (!check->turn.isEmpty() && turn["id"] != check->turn)
            || (status != "completed" && status != "interrupted" && status != "failed")) return;
        check->turn.clear();
    } else if (method != "thread/status/changed" || params["status"].toObject()["type"] != "idle"
               || !check->turn.isEmpty()) return;
    // Coalesce the terminal turn and status notifications. A new selection
    // or binding supersedes this work before any RPC is issued.
    QTimer::singleShot(0, &settingsDeadline_, [this, id, check] {
        auto binding = live_.find(id);
        if (binding == live_.end() || binding->departure != check || !check->turn.isEmpty()) return;
        binding->departure.reset();
        if (id != current_ && !releases_.contains(id)) ScheduleRelease(check);
    });
}

void SessionModule::ScheduleRelease(const std::shared_ptr<ReleaseCheck>& check) {
    releases_.insert(check->id, check);
    QTimer::singleShot(0, &settingsDeadline_, [this, check] { ProbeRelease(check); });
}

bool SessionModule::WaitForUnsubscribe() {
    const auto check = releases_.value(current_);
    if (!check) return false;
    if (check->phase != ReleaseCheck::Unsubscribe) {
        releases_.remove(current_);
        return false;
    }
    check->waitingView = view_;
    opening_ = true;
    Notify();
    return true;
}

void SessionModule::ProbeRelease(const std::shared_ptr<ReleaseCheck>& check, QString cursor) {
    const auto id = check->id;
    if (releases_.value(id) != check) return;
    const auto abandon = [this, id] { releases_.remove(id); };
    const auto binding = live_.constFind(id);
    if (id == current_ || binding == live_.cend() || !binding->subscribed || binding->project != check->project.id
        || !sameRoot(binding->root, check->project.path) || !projects_->ProjectsReady()
        || steering_.contains(id) || queueChanges_.contains(id) || recoveries_.contains(id) || invalidRecoveries_.contains(id)
        || deleting_.contains(id) || removed_.contains(id) || archived_.contains(id)
        || renaming_.contains(id) || (history_ && history_->value == id)
        || ProtectedThreads().contains(id) || !adapter_->Ready()) return abandon();
    const auto thread = threads_.constFind(id);
    if (thread != threads_.cend() && (project_ != check->project || !thread->projectRoot
        || thread->provider != binding->provider || !thread->direct || thread->status != "idle"
        || thread->fresh || thread->readPending || thread->queueLoading || !thread->queueReady
        || !thread->activeFlags.isEmpty() || thread->authRecovery || thread->strictReview
        || !thread->reviews.isEmpty() || Subtree(id).size() != 1)) return abandon();
    for (const auto& pending : std::as_const(requests_))
        if (pending.toObject()["params"].toObject()["threadId"].toString().isEmpty()) return abandon();

    QString method;
    QJsonObject params{{"threadId", id}};
    switch (check->phase) {
    case ReleaseCheck::Loaded:
        method = "thread/loaded/list";
        params = {{"limit", 100}};
        if (!cursor.isEmpty()) params["cursor"] = cursor;
        break;
    case ReleaseCheck::Children:
    case ReleaseCheck::ArchivedChildren:
        method = "thread/list";
        params = {{"ancestorThreadId", id}, {"limit", 1}, {"archived", check->phase == ReleaseCheck::ArchivedChildren}};
        break;
    case ReleaseCheck::Terminals:
        method = "thread/backgroundTerminals/list";
        params["limit"] = 1;
        break;
    case ReleaseCheck::Queue:
        return NativeQueueCheck::verify({id}, [this](const QString& rpc, QJsonObject args, Reply done) {
            Request(rpc, std::move(args), std::move(done));
        }, [this, id, check, abandon](QString error) {
            if (releases_.value(id) != check) return;
            if (!error.isEmpty()) return abandon();
            check->phase = ReleaseCheck::Identity;
            ProbeRelease(check);
        });
    case ReleaseCheck::Identity:
        method = "thread/read";
        params["includeTurns"] = false;
        break;
    case ReleaseCheck::Goal:
        method = "thread/goal/get";
        break;
    case ReleaseCheck::Unsubscribe: {
        AgentProject actual;
        QString error;
        if (!projects_->CheckProjectRoot(check->project.id, actual, error) || actual != check->project)
            return abandon();
        method = "thread/unsubscribe";
        break;
    }
    }
    Request(method, params, [this, check, id, abandon](QJsonObject result, QString error) {
        if (releases_.value(id) != check) return;
        if (check->phase == ReleaseCheck::Unsubscribe) {
            abandon();
            // Unsubscribed is not closed: the kernel may keep this thread
            // alive. Retain its identity for verified reattachment only.
            if (auto live = live_.find(id); live != live_.end()) {
                if (error.isEmpty() && result["status"] == "unsubscribed") live->subscribed = false;
                else live_.erase(live);
            }
            if (auto it = threads_.find(id); it != threads_.end()) {
                it->direct = false;
                if (error.isEmpty() && result["status"] == "notLoaded") it->status = "notLoaded";
            }
            if (id == current_ && view_ == check->waitingView) {
                opening_ = false;
                SelectThread(id);
            } else Notify();
            return;
        }
        if (!error.isEmpty() || id == current_) return abandon();
        if (check->phase == ReleaseCheck::Goal) {
            if (!NativeGoal::valid(id, result.value("goal")) || result["goal"].toObject()["status"] == "active")
                return abandon();
        } else if (check->phase == ReleaseCheck::Identity) {
            const auto thread = result["thread"].toObject();
            if (thread["id"] != id || thread["projectId"] != check->project.id
                || thread["modelProvider"] != live_.value(id).provider
                || !sameRoot(thread["cwd"].toString(), check->project.path)
                || thread["ephemeral"] != QJsonValue(false) || !thread["parentThreadId"].toString().isEmpty()
                || thread["canAcceptDirectInput"] != QJsonValue(true)
                || thread["source"].toObject().contains("subAgent") || thread["source"] == "subAgentThreadSpawn"
                || thread["status"].toObject()["type"] != "idle") return abandon();
        } else {
            const auto rows = result["data"].toArray();
            if (!result["data"].isArray()) return abandon();
            if (check->phase == ReleaseCheck::Loaded) {
                if (!rows.contains(id)) {
                    const auto next = result["nextCursor"].toString();
                    if (next.isEmpty() || check->cursors.contains(next)) return abandon();
                    check->cursors.insert(next);
                    return ProbeRelease(check, next);
                }
            } else if (!rows.isEmpty() || !result.value("nextCursor").isNull()) return abandon();
        }
        check->phase = static_cast<ReleaseCheck::Phase>(check->phase + 1);
        ProbeRelease(check);
    });
}

// Both model changes and permission reductions need an active listener.
// Resume the original identity without overrides before changing settings.
void SessionModule::ReattachForSettings() {
    const auto id = current_;
    const auto prior = live_.value(id);
    const auto safe = [this, id, prior, queue = threads_.value(id).queueRequest] {
        QString error;
        AgentModelProfile selected;
        const auto thread = threads_.value(id);
        const auto live = live_.constFind(id);
        return id == current_ && live != live_.cend() && !live->subscribed && live->stamp == prior.stamp
            && live->permission == prior.permission && prior.project == project_.id
            && prior.provider == thread.provider && prior.service == serviceStamp_
            && sameRoot(prior.root, project_.path) && thread.projectRoot && thread.direct
            && !thread.goal.isUndefined() && !thread.activeGoal()
            && thread.status == "idle" && !thread.fresh && thread.queueRequest == queue && thread.queueReady
            && thread.queued.isEmpty() && !thread.busy() && !thread.posting && !deleting_.contains(id)
            && !recoveries_.contains(id) && !invalidRecoveries_.contains(id) && requests_.isEmpty()
            && VerifyProject(error) && NativeProvider::Resolve(*settings_, profile_, selected, error)
            && NativeProvider::modelStamp(selected) == modelStamp_
            && (selected.model != prior.model || (permission_ == "read-only" && permission_ != prior.permission));
    };
    const auto failed = [this] {
        OpenFailure(QStringLiteral("无法核实此前退订的原生会话，未更改模型或授权，请重新核对。"), false);
    };
    if (!safe()) return failed();
    Request("thread/resume", {{"threadId", id}, {"excludeTurns", true}},
        [this, view = view_, id, prior, safe, failed](QJsonObject result, QString error) {
            if (view_ != view || id != current_) return;
            const auto thread = result["thread"].toObject();
            if (!error.isEmpty() || !safe() || thread["id"] != id || !ProjectRootThread(thread)
                || thread["status"].toObject()["type"] != "idle" || thread["canAcceptDirectInput"] != QJsonValue(true)
                || thread["modelProvider"] != prior.provider || result["modelProvider"] != prior.provider
                || result["model"] != prior.model || !sameRoot(result["cwd"].toString(), prior.root)
                || NativePermissions::effectivePermission(result, prior.root) != prior.permission)
                return failed();
            live_[id].subscribed = true;
            Open(profile_, false, OpenStage::QueueChecked);
        });
    Notify();
}

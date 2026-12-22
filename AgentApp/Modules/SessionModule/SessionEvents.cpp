#include "SessionModule.h"

#include <utility>

void SessionModule::Thread::setStatus(const QJsonObject& native) {
    status = native["type"].toString();
    activeFlags = status == "active" ? native["activeFlags"].toArray() : QJsonArray{};
}

QJsonObject SessionModule::Thread::activityFlags() const {
    return {{"waitingOnUserInput", activeFlags.contains("waitingOnUserInput")},
            {"waitingOnApproval", activeFlags.contains("waitingOnApproval")},
            {"autoReview", !reviews.isEmpty()}, {"strictReview", strictReview},
            {"authRecovery", authRecovery}};
}

void SessionModule::FileChanges(const QString& thread, const QString& turn, const QString& item,
                                const QJsonValue& changes, bool replace) {
    if (thread.isEmpty() || turn.isEmpty() || item.isEmpty()) return;
    const auto key = qMakePair(turn, item);
    auto& pending = patches_[thread];
    // An older history page or a replayed start cannot overwrite a patch
    // update which already arrived through this connection.
    if (replace || !pending.contains(key)) pending.insert(key, changes.toArray());
}

QJsonArray SessionModule::PendingRequests() const {
    QJsonArray result;
    for (const auto& pending : requests_) {
        auto row = pending.toObject();
        const auto scope = row["params"].toObject();
        const auto thread = scope["threadId"].toString();
        // Keep outstanding replies across project switches, but never copy
        // their text or file changes into the other project's snapshot.
        if (!thread.isEmpty() && !threads_.contains(thread)) continue;
        if (row["method"] == "item/fileChange/requestApproval")
            row["changes"] = patches_.value(thread)
                .value({scope["turnId"].toString(), scope["itemId"].toString()});
        result.append(row);
    }
    return result;
}

void SessionModule::Respond(QJsonValue requestId, QJsonObject result, QString error) {
    if (!adapter_->Ready()) return;
    for (qsizetype i = 0; i < requests_.size(); ++i) {
        const auto pending = requests_.at(i).toObject();
        if (pending["id"] != requestId) continue;
        const auto owner = pending["params"].toObject()["threadId"].toString();
        if (!owner.isEmpty() && owner != current_) return;
        requests_.removeAt(i);
        adapter_->Respond(requestId, std::move(result), std::move(error));
        return Notify();
    }
}

void SessionModule::Disconnected(const QString& message) {
    ++connection_;
    ++view_;
    ++listing_;
    ++skillsRequest_;
    inFlight_ = 0;
    treeVerified_ = refreshDeferred_ = false;
    opening_ = resumed_ = paging_ = loaded_ = false;
    waitingModel_ = planMode_ = checkingQueue_ = false;
    settingsDeadline_.stop();
    pendingSettings_ = {};
    live_.clear();
    releases_.clear();
    searchHits_.clear();
    acceptedSteers_.clear();
    patches_.clear();
    listingPending_ = true;
    renaming_.clear();
    deleting_.clear();
    discovering_.clear();
    if (permission_.startsWith("profile:")) permission_ = QStringLiteral("read-only");
    if (permission_ == "danger-full-access") permission_ = QStringLiteral("workspace-write");
    cursor_.clear();
    requests_ = skills_ = {};
    for (auto& thread : threads_) {
        thread.activity.clear();
        thread.clearReviews();
        thread.readState = thread.modelReroute = {};
        thread.readStamp = thread.readPending = 0;
        thread.reviewer.clear();
        thread.nameUpdated = false;
        thread.activeTurn.clear();
        thread.interrupting.clear();
        thread.status = "notLoaded";
        thread.activeFlags = {};
        thread.queued = {};
        thread.queueFingerprint.clear();
        thread.queueReady = thread.queueLoading = false;
        thread.queueRequest = 0;
        thread.posting = thread.direct = thread.fresh = false;
    }
    for (const auto& change : queueChanges_.values())
        FinishQueueChange(change, QStringLiteral("连接中断，请核对原生待发队列，未重复提交。"));
    for (const auto& op : steering_.values()) {
        if (op->recorded) FinishSteer(op, {});
        else if (op->submission()) FinishSteer(op, QStringLiteral("连接中断，请核对队列和会话。"),
                                              SteerResult::Unconfirmed);
        else if (op->direct()) FinishSteer(op, QStringLiteral("连接中断，请核对原回合的引导结果。"),
                                          SteerResult::Unconfirmed);
        else FinishSteer(op, op->deleted ? QStringLiteral("消息已撤回，连接中断，请核对原回合的引导结果。")
                                       : QStringLiteral("连接中断，撤回未确认，请核对队列和历史。"));
    }
    if (history_) FinishHistory(history_, {}, QStringLiteral("连接已断开，操作结果请重新核对。"));
    Fail(message);
}

void SessionModule::Turn(const QString& id, const QJsonObject& turn) {
    auto it = threads_.find(id);
    const auto turnId = turn["id"].toString(), status = turn["status"].toString();
    if (it == threads_.end() || turnId.isEmpty()) return;
    it->lastEvent = listing_;
    it->fresh = false;
    const bool running = status == "inProgress";
    if (running) {
        if (it->lastFinished == turnId) return;
        if (!stoppedTurns_.take(id).isUndefined()) SavePreferences();
        if (it->interrupting != turnId) it->interrupting.clear();
        it->activity.event("turn/started", {{"turn", turn}});
        if (it->activeTurn != turnId) {
            it->modelReroute = {};
            it->clearReviews();
        }
        it->activeTurn = turnId;
        it->status = "active";
        for (const auto& entry : turn["items"].toArray()) {
            const auto item = entry.toObject();
            if (item["type"] == "fileChange") FileChanges(id, turnId, item["id"].toString(), item["changes"], false);
        }
    } else if (status == "completed" || status == "failed" || status == "interrupted") {
        if (acceptedSteers_.contains(id) && RecoveryFor(id).value("turnId") == turnId)
            acceptedSteers_.remove(id);
        it->activity.event("turn/completed", {{"turn", turn}});
        it->lastFinished = turnId;
        if (status == "interrupted" && it->interrupting == turnId && it->activeTurn == turnId
            && fullAccess_.contains(id)) {
            stoppedTurns_.insert(id, turnId);
            SavePreferences();
        }
        if (it->activeTurn.isEmpty() || it->activeTurn == turnId) {
            it->activeTurn.clear();
            it->clearReviews();
            it->interrupting.clear();
            if (it->status != "systemError") it->status = "idle";
            it->activeFlags = {};
        }
    } else return;
    for (const auto& entry : turn["items"].toArray()) {
        const auto item = entry.toObject();
        CheckSteerReceipt(id, turnId, item);
        if (id == current_) transcript_.item(turnId, item, !running);
    }
    if (id == current_ && !running) transcript_.terminal(turn);
}

void SessionModule::Event(const QString& method, const QJsonObject& params, const QJsonValue& requestId) {
    if (method == "client/disconnected") return Disconnected(params["message"].toString());
    if (method == "client/ready") {
        error_.clear();
        return RefreshListing();
    }
    if (!adapter_->Ready()) return;
    if (method == "client/mcpStatus") return Notify();
    if (!releases_.isEmpty()) {
        const auto cancel = [this](const QString& id) {
            if (auto check = releases_.value(id); check && check->phase != ReleaseCheck::Unsubscribe)
                releases_.remove(id);
        };
        cancel(params["threadId"].toString());
        if (method == "thread/started") {
            const auto native = params["thread"].toObject();
            cancel(native["id"].toString());
            cancel(native["parentThreadId"].toString());
        }
    }
    if (!requestId.isUndefined()) {
        for (const auto& pending : std::as_const(requests_))
            if (pending.toObject()["id"] == requestId) return;
        QJsonObject row{{"id", requestId}, {"method", method}, {"params", params}};
        if (method == "item/tool/requestUserInput" && params["isBlocking"].isBool())
            row["isBlocking"] = params["isBlocking"];
        requests_.append(row);
        return Notify();
    }
    if (method == "skills/changed") return ListSkills(true);
    if (method == "thread/started") {
        const auto thread = params["thread"].toObject();
        if (UpdateThread(thread)) {
            auto& started = threads_[thread["id"].toString()];
            started.lastEvent = listing_;
            started.activity.event(method, params);
            Notify();
        }
        return;
    }

    const auto id = params["threadId"].toString();
    if (id.isEmpty() || removed_.contains(id)) return;
    if (method == "thread/project/updated") {
        // Unassignment preserves the thread and the user's restriction.
        // Invalidate outstanding reads without a thread/deleted tombstone.
        const auto assigned = params["projectId"].toString();
        const auto previous = live_.contains(id) ? live_.value(id).project
            : threads_.contains(id) ? project_.id : QString{};
        if (previous != assigned) live_.remove(id);
        if (customAccess_.contains(id) && (assigned.isEmpty() || (!previous.isEmpty() && previous != assigned)))
            RememberPermission(id, QStringLiteral("read-only"));
        if (fullAccess_.contains(id) && (assigned.isEmpty() || (!previous.isEmpty() && previous != assigned))) {
            fullAccess_.remove(id);
            SavePreferences();
        }
        if (!project_.id.isEmpty() && params["projectId"] == project_.id) return RefreshListing();
        if (!threads_.contains(id)) return;
        HideTree(id);
        return RefreshListing();
    }
    if (method == "thread/deleted") return Removed(Subtree(id));
    if (method == "thread/archived") {
        archived_.insert(id);
        HideTree(id);
        return Notify();
    } else if (method == "thread/unarchived") {
        archived_.remove(id);
    }
    if (method == "thread/closed") {
        acceptedSteers_.remove(id);
        live_.remove(id);
        patches_.remove(id);
    }
    if (method == "thread/readState/changed") return ReadStateChanged(id, params["readState"].toObject());
    if (method == "thread/settings/updated") return SettingsUpdated(id, params["threadSettings"].toObject());
    if (method == "item/started" || method == "item/completed") {
        const auto item = params["item"].toObject();
        if (method == "item/completed") {
            CheckSteerReceipt(id, params["turnId"].toString(), item);
            auto thread = threads_.find(id);
            if (item["type"] == "userMessage" && thread != threads_.end() && thread->preview.isEmpty()) {
                for (const auto& part : item["content"].toArray()) {
                    const auto text = part.toObject()["text"].toString().trimmed();
                    if (!text.isEmpty()) {
                        thread->preview = text.simplified().left(100);
                        PublishEmptyHints();
                        break;
                    }
                }
            }
        }
        if (item["type"] == "fileChange")
            FileChanges(id, params["turnId"].toString(), item["id"].toString(), item["changes"], false);
    } else if (method == "item/fileChange/patchUpdated") {
        FileChanges(id, params["turnId"].toString(), params["itemId"].toString(), params["changes"], true);
    }
    auto it = threads_.find(id);
    if (it != threads_.end()) it->lastEvent = listing_;
    if (it != threads_.end() && method != "turn/started" && method != "turn/completed")
        it->activity.event(method, params);
    if (method == "serverRequest/resolved" || method == "turn/completed" || method == "thread/closed") {
        const auto turnId = params["turn"].toObject()["id"].toString();
        if (method == "turn/completed" && patches_.contains(id)) {
            auto& items = patches_[id];
            for (auto patch = items.begin(); patch != items.end();)
                if (patch.key().first == turnId) patch = items.erase(patch);
                else ++patch;
            if (items.isEmpty()) patches_.remove(id);
        }
        for (qsizetype i = requests_.size(); i-- > 0;) {
            const auto pending = requests_.at(i).toObject();
            const auto scope = pending["params"].toObject();
            if (scope["threadId"] != id) continue;
            if (method == "serverRequest/resolved" && pending["id"] != params["requestId"]) continue;
            if (method == "turn/completed" && (turnId.isEmpty() || scope["turnId"] != turnId)) continue;
            requests_.removeAt(i);
        }
        if (method == "serverRequest/resolved" || !threads_.contains(id)) return Notify();
    }
    if (it == threads_.end()) {
        if (method == "item/fileChange/patchUpdated" || method == "item/started") Notify();
        return;
    }
    // Review and authentication notices can contain prompts, credentials
    // or provider diagnostics. Keep only scoped state, never their bodies.
    if (method == "item/autoApprovalReview/started" || method == "item/autoApprovalReview/completed"
        || method == "autoApprovalReview/strictReviewRequired"
        || method == "modelProvider/authRecoveryStarted" || method == "modelProvider/authRecoveryCompleted") {
        if (it->activeTurn.isEmpty() || params["turnId"] != it->activeTurn) return;
        if (method == "autoApprovalReview/strictReviewRequired") it->strictReview = true;
        else if (method == "modelProvider/authRecoveryStarted") it->authRecovery = true;
        else if (method == "modelProvider/authRecoveryCompleted") it->authRecovery = false;
        else {
            const auto review = params["reviewId"].toString();
            if (review.isEmpty()) return;
            if (method == "item/autoApprovalReview/started") it->reviews.insert(review);
            else it->reviews.remove(review);
        }
        return Notify();
    }
    if (method == "model/rerouted") {
        if (it->activeTurn.isEmpty() || params["turnId"] != it->activeTurn
            || params["fromModel"].toString().isEmpty() || params["toModel"].toString().isEmpty()
            || params["reason"].toString().isEmpty()) return;
        it->modelReroute = {{"threadId", id}, {"turnId", it->activeTurn}, {"fromModel", params["fromModel"]},
                            {"toModel", params["toModel"]}, {"reason", params["reason"]}};
    } else if (method == "thread/status/changed") {
        it->setStatus(params["status"].toObject());
    } else if (method == "thread/queue/changed") {
        if (!it->child) ReadQueue(id);
        return;
    } else if (method == "thread/name/updated") {
        it->name = params["threadName"].toString().trimmed();
        it->nameUpdated = true;
    } else if (method == "thread/tokenUsage/updated") {
        it->usage = params["tokenUsage"].toObject();
    } else if (method == "thread/closed") {
        it->activeTurn.clear();
        it->interrupting.clear();
        it->fresh = false;
        it->modelReroute = {};
        it->clearReviews();
        it->reviewer.clear();
        it->direct = false;
        it->posting = false;
        it->status = "notLoaded";
        it->activeFlags = {};
        if (id == current_) {
            resumed_ = false;
            if (PermissionChanging()) opening_ = false;
            settingsDeadline_.stop();
            pendingSettings_ = {};
        }
    } else if (method == "turn/started" || method == "turn/completed") {
        Turn(id, params["turn"].toObject());
    } else {
        // Core-created agents report activity to the parent without requiring
        // a public thread/start RPC. Read their native metadata, never resume
        // them with the parent client's provider or permissions.
        if (method == "item/started" || method == "item/completed") {
            const auto item = params["item"].toObject();
            const auto child = item["agentThreadId"].toString();
            // An interaction names its recipient, which may be a sibling
            // or grandchild. Only a spawn names a direct child.
            if (item["type"] == "subAgentActivity" && item["kind"] == "started")
                DiscoverAgent(id, child);
        }
        if (id == current_) transcript_.update(method, params);
    }
    Notify();
}

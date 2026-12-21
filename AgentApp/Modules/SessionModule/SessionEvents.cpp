#include "SessionModule.h"

#include <utility>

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
    listingPending_ = true;
    renaming_.clear();
    deleting_.clear();
    discovering_.clear();
    if (permission_ == "danger-full-access") permission_ = QStringLiteral("workspace-write");
    cursor_.clear();
    requests_ = skills_ = {};
    for (auto& thread : threads_) {
        thread.activity.clear();
        thread.nameUpdated = false;
        thread.activeTurn.clear();
        thread.status = "notLoaded";
        thread.posting = thread.direct = thread.fresh = false;
    }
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
        it->activity.event("turn/started", {{"turn", turn}});
        it->activeTurn = turnId;
        it->status = "active";
    } else if (status == "completed" || status == "failed" || status == "interrupted") {
        it->activity.event("turn/completed", {{"turn", turn}});
        it->lastFinished = turnId;
        if (it->activeTurn.isEmpty() || it->activeTurn == turnId) {
            it->activeTurn.clear();
            it->status = "idle";
        }
    } else return;
    if (id != current_) return;
    for (const auto& entry : turn["items"].toArray())
        transcript_.item(turnId, entry.toObject(), !running);
    if (!running) transcript_.terminal(turn);
}

void SessionModule::Event(const QString& method, const QJsonObject& params, const QJsonValue& requestId) {
    if (method == "client/disconnected") return Disconnected(params["message"].toString());
    if (method == "client/ready") {
        settingsChanged_ = false;
        error_.clear();
        return Refresh();
    }
    if (!adapter_->Ready()) return;
    if (!requestId.isUndefined()) {
        for (const auto& pending : std::as_const(requests_))
            if (pending.toObject()["id"] == requestId) return;
        requests_.append(QJsonObject{{"id", requestId}, {"method", method}, {"params", params}});
        return Notify();
    }
    if (method == "skills/changed") return ListSkills();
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
    if (method == "thread/deleted") return Removed(Subtree(id));
    if (method == "thread/archived") {
        archived_.insert(id);
        discovering_.remove(id);
    } else if (method == "thread/unarchived") {
        archived_.remove(id);
    }
    auto it = threads_.find(id);
    if (it != threads_.end()) it->lastEvent = listing_;
    if (it != threads_.end() && method != "turn/started" && method != "turn/completed")
        it->activity.event(method, params);
    if (method == "serverRequest/resolved" || method == "turn/completed" || method == "thread/closed") {
        const auto turnId = params["turn"].toObject()["id"].toString();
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
    if (it == threads_.end()) return;
    if (method == "thread/status/changed") {
        it->status = params["status"].toObject()["type"].toString();
    } else if (method == "thread/name/updated") {
        it->name = params["threadName"].toString().trimmed();
        it->nameUpdated = true;
    } else if (method == "thread/tokenUsage/updated") {
        it->usage = params["tokenUsage"].toObject();
    } else if (method == "thread/closed") {
        it->activeTurn.clear();
        it->direct = false;
        it->status = "notLoaded";
        if (id == current_) resumed_ = false;
    } else if (method == "thread/archived") {
        threads_.erase(it);
        order_.removeAll(id);
        if (id == current_) ClearView();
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

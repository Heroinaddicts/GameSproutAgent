#include "SessionModule.h"
#include "../Shared/NativeGoal.h"
#include "../Shared/NativeQueueCheck.h"

#include <QUuid>
#include <utility>

namespace {
bool inactive(const QString& status) {
    return status == "idle" || status == "notLoaded" || status == "systemError";
}
}

QString SessionModule::Thread::title(const QString& id) const {
    const auto usable = [&id](const QString& text) {
        return !text.isEmpty() && text != id && QUuid::fromString(text).isNull();
    };
    if (usable(name)) return name;
    if (usable(preview)) return preview;
    return child ? QStringLiteral("Agent") : QStringLiteral("新会话");
}

bool SessionModule::CanManage(const QString& id) const {
    const auto it = threads_.constFind(id);
    return adapter_ && adapter_->Ready() && !rootUnavailable_ && projects_->ProjectsReady() && it != threads_.cend()
        && (!history_ || history_->value != id)
        && !it->child && !renaming_.contains(id) && !deleting_.contains(id)
        && !removed_.contains(id) && !(opening_ && (current_.isEmpty() || id == current_));
}

QSet<QString> SessionModule::ProtectedThreads() const {
    QSet<QString> blocked;
    const auto protect = [&](QString id) {
        while (!id.isEmpty() && !blocked.contains(id)) {
            blocked.insert(id);
            const auto it = threads_.constFind(id);
            if (it == threads_.cend()) break;
            id = it->parent;
        }
    };
    if (opening_ || paging_ || PermissionChanging()) protect(current_);
    for (const auto& root : unverifiedRoots_) protect(root);
    // A scope mismatch makes recovery text unavailable, not disposable.
    // Only the roots in this project (and their ancestors) are affected.
    for (auto it = threads_.constBegin(); it != threads_.constEnd(); ++it)
        if (recoveries_.contains(it.key()) || invalidRecoveries_.contains(it.key())
            || !inactive(it->status) || it->busy() || it->posting || it->activity.hasRows()
            || it->activeGoal() || it->goalPending
            || !it->queued.isEmpty() || (it->queueRequest && !it->queueReady)) protect(it.key());
    for (const auto& discovery : discovering_) protect(discovery.parent);
    for (const auto& request : requests_)
        protect(request.toObject()["params"].toObject()["threadId"].toString());
    return blocked;
}

QSet<QString> SessionModule::Subtree(const QString& root) const {
    QMultiHash<QString, QString> children;
    for (auto it = threads_.constBegin(); it != threads_.constEnd(); ++it)
        if (!it->parent.isEmpty()) children.insert(it->parent, it.key());
    QSet<QString> ids;
    QStringList pending{root};
    while (!pending.isEmpty()) {
        const auto id = pending.takeLast();
        if (ids.contains(id)) continue;
        ids.insert(id);
        pending.append(children.values(id));
    }
    return ids;
}

void SessionModule::Removed(QSet<QString> ids) {
    ids.subtract(removed_);
    if (ids.isEmpty()) return;
    // Late list, read and spawn replies cannot recreate a deleted native ID.
    removed_.unite(ids);
    if (ids.contains(current_)) ClearView();
    bool changed = false;
    for (const auto& id : std::as_const(ids)) {
        live_.remove(id);
        patches_.remove(id);
        acceptedSteers_.remove(id);
        // The native ID is permanently deleted. Do not touch any record on
        // disk or invalidate a receipt still being matched by a live action.
        if (!steering_.contains(id) && !queueChanges_.contains(id)) {
            recoveryEvidence_.remove(id);
            invalidRecoveries_.remove(id);
            recoveries_.remove(id);
        }
        threads_.remove(id);
        discovering_.remove(id);
        archived_.remove(id);
        deleting_.remove(id);
        renaming_.remove(id);
        if (readOnly_.remove(id)) changed = true;
        if (fullAccess_.contains(id)) {
            fullAccess_.remove(id);
            changed = true;
        }
        if (customAccess_.contains(id)) {
            customAccess_.remove(id);
            changed = true;
        }
        if (namedEmpty_.remove(id)) changed = true;
    }
    for (auto it = discovering_.begin(); it != discovering_.end();) {
        if (ids.contains(it->parent)) it = discovering_.erase(it);
        else ++it;
    }
    order_.removeIf([&](const QString& id) { return ids.contains(id); });
    for (const auto& project : selected_.keys()) {
        if (ids.contains(selected_.value(project).toString())) {
            selected_.remove(project);
            changed = true;
        }
    }
    for (qsizetype i = requests_.size(); i-- > 0;)
        if (ids.contains(requests_.at(i).toObject()["params"].toObject()["threadId"].toString()))
            requests_.removeAt(i);
    if (changed) SavePreferences();
    Notify();
}

void SessionModule::RenameThread(const QString& id, const QString& name) {
    const auto title = name.trimmed();
    if (title.isEmpty()) return Fail(QStringLiteral("请填写会话名称。"));
    if (!CheckRoot()) return;
    if (!CanManage(id)) return Fail(QStringLiteral("当前无法重命名该会话。"));
    error_.clear();
    renaming_.insert(id);
    const bool empty = threads_.value(id).fresh && threads_.value(id).preview.isEmpty();
    Request("thread/name/set", {{"threadId", id}, {"name", title}},
        [this, id, title, empty, project = project_.id](QJsonObject, const QString& error) {
            if (!renaming_.remove(id)) return;
            if (!error.isEmpty()) {
                if (project == project_.id) Fail(error);
                return;
            }
            auto it = threads_.find(id);
            if (empty && !namedEmpty_.contains(id)
                && (it == threads_.end() || (it->fresh && it->preview.isEmpty()))) {
                namedEmpty_.insert(id);
                SavePreferences();
            }
            if (project != project_.id) return;
            if (it == threads_.end()) return;
            it->name = title;
            it->nameUpdated = true;
            Notify();
        });
    Notify();
}

void SessionModule::DeleteThread(const QString& id) {
    if (!CheckRoot()) return;
    if (!CanManage(id) || listingPending_ || ProtectedThreads().contains(id))
        return Fail(QStringLiteral("请等待会话及其 Agent 的活动、请求和发送完成后再删除。"));
    error_.clear();
    CheckTree(id, [this, id, project = project_.id](QSet<QString> ids, const QString& error) {
        if (!error.isEmpty()) {
            if (project == project_.id && !removed_.contains(id)) Fail(error);
            return;
        }
        // Native delete includes the spawn tree, even for a live empty
        // paginated root. Submit exactly once and never retry on disconnect.
        deleting_.unite(ids);
        Request("thread/delete", {{"threadId", id}}, [this, id, project, ids](QJsonObject, const QString& failure) {
            deleting_.subtract(ids);
            if (!failure.isEmpty()) {
                if (project_.id == project && !removed_.contains(id)) {
                    if (ids.contains(current_) && !resumed_ && !threads_.value(current_).child) RefreshListing();
                    Fail(failure);
                }
                return;
            }
            Removed(ids | Subtree(id));
        });
    });
}

void SessionModule::CheckTree(const QString& id, std::function<void(QSet<QString>, QString)> checked) {
    auto check = std::make_shared<TreeCheck>();
    check->root = id;
    check->project = project_.id;
    check->listing = listing_;
    check->tree = Subtree(id);
    check->queueTargets = check->tree;
    check->checked = std::move(checked);
    deleting_.unite(check->tree);
    CheckDescendants(check);
    Notify();
}

void SessionModule::CheckDescendants(const std::shared_ptr<TreeCheck>& check, QString cursor) {
    // Parent-scoped native listing includes all providers and sources. A cwd
    // or source filter would miss work outside the visible project list.
    QJsonObject params{{"ancestorThreadId", check->root}, {"limit", 100}};
    if (check->archived) params["archived"] = true;
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/list", params, [this, check](const QJsonObject& result, const QString& error) {
        const auto reject = [&](const QString& reason) {
            deleting_.subtract(check->tree);
            check->checked({}, reason);
        };
        const auto changed = QStringLiteral("无法确认会话及其 Agent 均已空闲，已取消操作。");
        if (!error.isEmpty()) return reject(error);
        if (check->listing != listing_ || check->project != project_.id || !result["data"].isArray()
            || !deleting_.contains(check->root)) return reject(changed);
        for (const auto& row : result["data"].toArray()) {
            const auto thread = row.toObject();
            const auto id = thread["id"].toString();
            if (id.isEmpty() || id == check->root || check->descendants.contains(id)
                || !inactive(thread["status"].toObject()["type"].toString())
                || (thread["projectId"].isString() && thread["projectId"] != check->project)
                || (threads_.contains(id) && !check->tree.contains(id))) return reject(changed);
            check->descendants.insert(id);
            if (check->archived || thread["ephemeral"].toBool()) check->queueTargets.remove(id);
            else check->queueTargets.insert(id);
        }
        const auto next = result["nextCursor"];
        if (!next.isNull() && !next.isUndefined()) {
            const auto token = next.toString();
            if (token.isEmpty() || check->cursors.contains(token)) return reject(changed);
            check->cursors.insert(token);
            return CheckDescendants(check, token);
        }

        if (!check->archived) {
            check->archived = true;
            check->cursors.clear();
            return CheckDescendants(check);
        }
        NativeQueueCheck::verify(check->queueTargets.values(),
            [this, check, changed](const QString& method, QJsonObject params, ICodexAdapterModule::Reply reply) {
                if (check->listing != listing_ || check->project != project_.id
                    || !deleting_.contains(check->root)) return reply({}, changed);
                Request(method, std::move(params), std::move(reply));
            },
            [this, check, changed](QString failure) {
                const auto id = check->root;
                if (failure.isEmpty() && (check->listing != listing_ || check->project != project_.id
                    || !deleting_.contains(id) || !threads_.contains(id) || listingPending_
                    || !CheckRoot())) failure = changed;
                if (!failure.isEmpty()) {
                    deleting_.subtract(check->tree);
                    return check->checked({}, failure);
                }
                // The sidebar may never have opened this root. Listing status
                // and an empty queue do not rule out a persistent objective.
                Request("thread/goal/get", {{"threadId", id}},
                    [this, check, id, changed](QJsonObject result, QString error) {
                        const bool pending = deleting_.contains(id);
                        deleting_.subtract(check->tree);
                        const auto goal = result.value("goal");
                        if (!error.isEmpty() || !NativeGoal::valid(id, goal))
                            return check->checked({}, QStringLiteral("无法核实会话目标，已取消操作。"));
                        if (goal.toObject()["status"] == "active")
                            return check->checked({}, QStringLiteral("请先核对并暂停活动目标。"));
                        const auto it = threads_.constFind(id);
                        const auto blocked = ProtectedThreads();
                        if (!pending || check->listing != listing_ || check->project != project_.id || it == threads_.cend()
                            || it->child || listingPending_ || Subtree(id) != check->tree || blocked.contains(id)
                            || blocked.intersects(check->descendants) || !CheckRoot()) return check->checked({}, changed);
                        check->checked(check->tree | check->descendants, {});
                    });
            });
    });
}

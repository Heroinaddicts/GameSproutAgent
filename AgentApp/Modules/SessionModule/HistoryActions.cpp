#include "SessionModule.h"
#include "../Shared/NativePermissions.h"

#include <utility>

void SessionModule::HideTree(const QString& id) {
    const auto ids = Subtree(id);
    if (ids.contains(current_)) ClearView();
    for (const auto& key : ids) {
        live_.remove(key);
        patches_.remove(key);
        threads_.remove(key);
        discovering_.remove(key);
        unverifiedRoots_.remove(key);
    }
    order_.removeIf([&](const QString& key) { return ids.contains(key); });
}

bool SessionModule::CanHistory(const QString& action, const QString& id, const QSet<QString>& blocked) const {
    if (history_ || !adapter_ || !adapter_->Ready() || !projects_->ProjectsReady() || rootUnavailable_
        || project_.id.isEmpty() || project_.id != projects_->ActiveProjectId()) return false;
    if (action == "search" || action == "archived") return true;
    if (id.isEmpty() || !treeVerified_ || listingPending_ || opening_ || paging_ || inFlight_
        || !listingError_.isEmpty() || blocked.contains(id)) return false;
    if (action == "unarchive") return !threads_.contains(id) && !removed_.contains(id);
    if (!CanManage(id)) return false;
    if (action == "compact") return current_ == id && CanSend() && !threads_.value(id).busy();
    if (action == "fork") return !ProfileFor(threads_.value(id).provider).isEmpty();
    return action == "archive";
}

void SessionModule::HistoryAction(const QString& action, const QString& value, ICodexAdapterModule::Reply done) {
    if (!done) return;
    const bool query = action == "search" || action == "archived";
    const bool restore = action == "unarchive";
    if ((!query && !restore && action != "fork" && action != "archive" && action != "compact")
        || (action == "archived" ? !value.isEmpty() : value.trimmed().isEmpty()))
        return done({}, QStringLiteral("会话操作或参数无效。"));
    if (!CanHistory(action, value, ProtectedThreads()) || !CheckRoot())
        return done({}, QStringLiteral("请核对项目和会话状态，等待正在进行的操作完成。"));
    auto op = std::make_shared<HistoryRequest>();
    op->action = action;
    op->value = value;
    op->project = project_.id;
    op->done = std::move(done);
    history_ = op;
    if (query || restore) ListHistory(op);
    else if (action == "archive") {
        // Archive shuts down the native spawn tree just like delete.
        CheckTree(value, [this, op](QSet<QString>, const QString& error) {
            if (!HistoryCurrent(op)) return;
            if (!error.isEmpty()) return FinishHistory(op, {}, error);
            ApplyHistory(op);
        });
    } else ApplyHistory(op);
    Notify();
}

bool SessionModule::HistoryCurrent(const std::shared_ptr<HistoryRequest>& op) {
    if (history_ != op) return false;
    if (adapter_->Ready() && projects_->ProjectsReady() && op->project == project_.id
        && op->project == projects_->ActiveProjectId()) return true;
    FinishHistory(op, {}, QStringLiteral("项目或连接已变化，请重新核对会话。"));
    return false;
}

void SessionModule::FinishHistory(const std::shared_ptr<HistoryRequest>& op, QJsonObject result, QString error) {
    if (history_ != op) return;
    if (op->action == "thread/readState/update" && threads_.contains(op->value))
        threads_[op->value].readPending = 0;
    auto done = std::move(op->done);
    history_.reset();
    done(std::move(result), std::move(error));
    Notify();
}

void SessionModule::SearchBody(const std::shared_ptr<HistoryRequest>& op) {
    // searchOccurrences accepts only a thread ID. Check each candidate against
    // the active project first; a global search could expose unrelated text.
    if (!HistoryCurrent(op)) return;
    const auto changed = QStringLiteral("项目会话已变化，请重新搜索。");
    if (op->generation != listing_ || rootUnavailable_) return FinishHistory(op, {}, changed);
    if (op->candidates.isEmpty() || op->pages >= 64 || op->rows.size() >= 100) {
        if (!CheckRoot()) return FinishHistory(op, {}, changed);
        for (const auto& value : std::as_const(op->rows)) {
            const auto hit = value.toObject();
            const auto id = hit["id"].toString();
            if (!threads_.value(id).projectRoot || archived_.contains(id) || removed_.contains(id))
                return FinishHistory(op, {}, changed);
            searchHits_.insert(hit["hitId"].toString(), hit);
        }
        QJsonObject page{{"data", op->rows}, {"partial", op->partial || !op->candidates.isEmpty()},
                         {"nextCursor", QJsonValue::Null}};
        if (!op->candidates.isEmpty()) {
            // Keep the native cursor scoped to its thread. Callers cannot
            // supply a thread ID or an arbitrary native offset.
            op->continuation = QString::number(++nextToken_);
            page["nextCursor"] = op->continuation;
            op->rows = {};
            nextSearch_ = op;
        }
        return FinishHistory(op, page, {});
    }
    const auto id = op->candidates.first();
    if (!threads_.value(id).projectRoot || archived_.contains(id) || removed_.contains(id))
        return FinishHistory(op, {}, changed);
    if (!op->ids.contains(id)) {
        Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
            [this, op, id](const QJsonObject& result, const QString& error) {
                if (!HistoryCurrent(op)) return;
                const auto row = result["thread"].toObject();
                if (!error.isEmpty() || row["id"] != id || row["ephemeral"] != false || !ProjectRootThread(row)) {
                    ++op->pages;
                    op->partial = true;
                    op->bodyCursor.clear();
                    op->cursors.clear();
                    op->candidates.removeFirst();
                } else op->ids.insert(id);
                SearchBody(op);
            });
        return;
    }
    const int limit = qMin(20, 100 - int(op->rows.size()));
    QJsonObject params{{"threadId", id}, {"searchTerm", op->value}, {"limit", limit}};
    if (!op->bodyCursor.isEmpty()) params["cursor"] = op->bodyCursor;
    ++op->pages;
    Request("thread/searchOccurrences", params, [this, op, id, limit, changed](const QJsonObject& result, const QString& error) {
        if (!HistoryCurrent(op)) return;
        const auto it = threads_.constFind(id);
        if (op->generation != listing_ || it == threads_.cend() || !it->projectRoot
            || removed_.contains(id) || archived_.contains(id)) return FinishHistory(op, {}, changed);
        const auto data = result["data"].toArray();
        if (!error.isEmpty() || !result["data"].isArray() || data.size() > limit) op->partial = true;
        else {
            for (const auto& value : data) {
                const auto match = value.toObject();
                const auto snippet = match["snippet"].toString();
                const auto range = match["snippetMatchRange"].toObject();
                const int start = range["start"].toInt(-1), end = range["end"].toInt(-1);
                if (start < 0 || end <= start || end > snippet.size() || snippet.at(start).isLowSurrogate()
                    || snippet.at(end - 1).isHighSurrogate() || match["turnCursor"].toString().isEmpty()
                    || match["turnId"].toString().isEmpty() || match["itemId"].toString().isEmpty()
                    || (match.contains("threadId") && match["threadId"] != id)) {
                    op->partial = true;
                    continue;
                }
                op->rows.append(QJsonObject{{"id", id}, {"title", it->title(id)}, {"snippet", snippet},
                                            {"hitId", QString::number(++nextToken_)}, {"turnCursor", match["turnCursor"]},
                                            {"snippetMatchRange", QJsonObject{{"start", start}, {"end", end}}},
                                            {"turnId", match["turnId"]}, {"itemId", match["itemId"]}});
            }
            const auto cursor = result["nextCursor"];
            if (!cursor.isNull()) {
                const auto token = cursor.toString();
                if (!token.isEmpty() && !op->cursors.contains(token)) {
                    op->cursors.insert(token);
                    op->bodyCursor = token;
                    return SearchBody(op);
                }
                op->partial = true;
            }
        }
        op->bodyCursor.clear();
        op->cursors.clear();
        op->candidates.removeFirst();
        SearchBody(op);
    });
}

void SessionModule::ListHistory(const std::shared_ptr<HistoryRequest>& op, QString cursor) {
    const bool restore = op->action == "unarchive";
    QJsonObject params{{"projectId", op->project}, {"cwd", project_.path}, {"limit", 100},
                       {"modelProviders", QJsonArray{}}, {"sourceKinds", QJsonArray{"vscode", "appServer"}},
                       {"archived", op->action != "search"}, {"sortKey", "updated_at"}};
    if (restore) params["includedThreadIds"] = QJsonArray{op->value};
    if (op->action == "search") params["searchTerm"] = op->value.trimmed();
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/list", params, [this, op, restore](const QJsonObject& result, const QString& error) {
        if (!HistoryCurrent(op)) return;
        if (!error.isEmpty()) return FinishHistory(op, {}, error);
        if (!result["data"].isArray()) return FinishHistory(op, {}, QStringLiteral("无法核对原生历史列表。"));
        for (const auto& value : result["data"].toArray()) {
            const auto row = value.toObject();
            const auto id = row["id"].toString();
            if (id.isEmpty() || !ProjectRootThread(row) || removed_.contains(id) || op->ids.contains(id)) continue;
            if (restore) {
                const auto status = row["status"].toObject()["type"].toString();
                if (id != op->value || (status != "notLoaded" && status != "idle" && status != "systemError"))
                    return FinishHistory(op, {}, QStringLiteral("归档会话的身份或状态不符。"));
            }
            op->ids.insert(id);
            Thread item;
            item.name = row["name"].toString().trimmed();
            item.preview = row["preview"].toString().simplified().left(100);
            op->rows.append(QJsonObject{{"id", id}, {"title", item.title(id)}});
        }
        const auto cursor = result["nextCursor"];
        if (!cursor.isNull() && !cursor.isUndefined()) {
            const auto token = cursor.toString();
            if (token.isEmpty() || op->cursors.contains(token))
                return FinishHistory(op, {}, QStringLiteral("历史列表分页游标无效。"));
            op->cursors.insert(token);
            return ListHistory(op, token);
        }
        if (!restore) return FinishHistory(op, {{"data", op->rows}}, {});
        if (!op->ids.contains(op->value) || threads_.contains(op->value)
            || ProtectedThreads().contains(op->value) || !CheckRoot())
            return FinishHistory(op, {}, QStringLiteral("当前项目中找不到可恢复的归档会话。"));
        ApplyHistory(op);
    });
}

void SessionModule::ApplyHistory(const std::shared_ptr<HistoryRequest>& op) {
    const auto& id = op->value;
    QJsonObject params{{"threadId", id}};
    QString method;
    if (op->action == "archive") method = "thread/archive";
    else if (op->action == "unarchive") method = "thread/unarchive";
    else if (op->action == "compact") method = "thread/compact/start";
    else if (op->action == "fork") {
        const auto profile = ProfileFor(threads_.value(id).provider);
        if (profile.isEmpty()) return FinishHistory(op, {}, QStringLiteral("无法核对来源会话的模型服务。"));
        method = "thread/fork";
        params["_projectId"] = op->project;
        params["_profileId"] = profile;
        params["cwd"] = project_.path;
        params["excludeTurns"] = true;
        if (!NativePermissions::apply(params, QStringLiteral("read-only")))
            return FinishHistory(op, {}, QStringLiteral("无法确认分支的只读权限。"));
    } else return FinishHistory(op, {}, QStringLiteral("未知会话操作。"));
    Request(method, params, [this, op](const QJsonObject& result, const QString& error) {
        if (!HistoryCurrent(op)) return;
        if (!error.isEmpty()) return FinishHistory(op, {}, error);
        if (op->action == "compact") return FinishHistory(op, {}, {});
        if (op->action == "archive") {
            archived_.insert(op->value);
            HideTree(op->value);
            return FinishHistory(op, {}, {});
        }
        const auto native = result["thread"].toObject();
        const auto id = native["id"].toString();
        const bool fork = op->action == "fork";
        if (id.isEmpty() || !ProjectRootThread(native) || removed_.contains(id)
            || (fork ? id == op->value || native["forkedFromId"] != op->value
                    || native["modelProvider"] != threads_.value(op->value).provider : id != op->value))
            return FinishHistory(op, {}, QStringLiteral("内核返回的会话与原项目或来源不一致。"));
        archived_.remove(id);
        if (!UpdateThread(native)) return FinishHistory(op, {}, QStringLiteral("会话归属未通过核对。"));
        if (fork) RememberPermission(id, QStringLiteral("read-only"));
        if (native["preview"] == "" && !native["name"].toString().trimmed().isEmpty()) {
            namedEmpty_.insert(id);
            SavePreferences();
        }
        // Restore the native descendants without inferring child relationships
        // from forkedFromId. Keep the current selection until the UI changes it.
        RefreshListing();
        FinishHistory(op, {{"id", id}}, {});
    });
}

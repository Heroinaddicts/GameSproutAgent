#include "SessionModule.h"

#include <QDir>
#include <utility>

bool SessionModule::sameRoot(const QString& path, const QString& root) {
    if (path.isEmpty() || root.isEmpty()) return false;
    const auto clean = [](const QString& value) {
        auto normalized = QDir::fromNativeSeparators(value);
#ifdef Q_OS_WIN
        if (normalized.startsWith("//?/UNC/", Qt::CaseInsensitive)) normalized = "//" + normalized.mid(8);
        else if (normalized.startsWith("//?/")) normalized.remove(0, 4);
        normalized = normalized.toCaseFolded();
#endif
        return QDir::cleanPath(normalized);
    };
    return clean(path) == clean(root);
}

namespace {
QString parentId(const QJsonObject& native) {
    const auto spawn = native["source"].toObject()["subAgent"].toObject()["thread_spawn"].toObject();
    const auto parent = native["parentThreadId"].toString();
    return parent.isEmpty() ? spawn["parent_thread_id"].toString() : parent;
}

bool validReadState(const QJsonObject& state) {
    const auto position = state["firstUnread"];
    const auto unread = position.toObject();
    return !state["revision"].toString().trimmed().isEmpty()
        && (position.isNull() || unread["type"] == "threadStart"
            || (unread["type"] == "turn" && !unread["turnId"].toString().isEmpty()));
}

// A request started before a notification cannot undo it on completion.
void readReceipt(auto& thread, quint64 stamp, const QJsonObject& state) {
    if (thread.readStamp >= stamp) return;
    thread.readStamp = stamp;
    thread.readState = thread.projectRoot && !thread.child && validReadState(state) ? state : QJsonObject{};
}
} // namespace

bool SessionModule::ProjectRootThread(const QJsonObject& native) const {
    return !project_.id.isEmpty() && native["projectId"] == project_.id
        && sameRoot(native["cwd"].toString(), project_.path)
        && parentId(native).isEmpty() && native["attachedToThreadId"].toString().isEmpty()
        && (native["source"] == "vscode" || native["source"] == "appServer")
        && !native["ephemeral"].toBool();
}

void SessionModule::ReadStateChanged(const QString& id, const QJsonObject& state) {
    auto it = threads_.find(id);
    if (it == threads_.end() || !it->projectRoot || it->child || removed_.contains(id)
        || archived_.contains(id) || rootUnavailable_ || project_.id != projects_->ActiveProjectId()) return;
    readReceipt(*it, ++nextToken_, state);
    Notify();
}

bool SessionModule::CanSetRead(const QString& id) const {
    const auto it = threads_.constFind(id);
    return it != threads_.cend() && it->projectRoot && !it->child && !it->readPending
        && !it->readState.isEmpty() && !history_ && !listingPending_ && !rootUnavailable_
        && !removed_.contains(id) && !archived_.contains(id) && !deleting_.contains(id)
        && adapter_ && adapter_->Ready() && projects_->ProjectsReady()
        && !project_.id.isEmpty() && project_.id == projects_->ActiveProjectId();
}

void SessionModule::HistoryNativeAction(const QString& action, QJsonObject params, Reply done) {
    if (!done) return;
    if (action == "thread/turns/list") {
        const auto hit = searchHits_.value(params["hitId"].toString());
        const auto id = hit["id"].toString();
        const auto turn = hit["turnId"].toString();
        const auto item = hit["itemId"].toString();
        const auto stale = QStringLiteral("搜索命中已变化或无法核实，请重新搜索。");
        if (id.isEmpty() || hit != params || !CanHistory("search", {}, {}) || !CheckRoot()
            || !treeVerified_ || listingPending_ || !threads_.value(id).projectRoot
            || deleting_.contains(id) || archived_.contains(id) || removed_.contains(id))
            return done({}, stale);
        auto op = std::make_shared<HistoryRequest>();
        op->action = action;
        op->value = id;
        op->project = project_.id;
        op->generation = listing_;
        op->done = std::move(done);
        history_ = op;
        const auto current = [this, op, id, stale, view = view_] {
            if (!HistoryCurrent(op)) return false;
            if (view_ == view && op->generation == listing_ && !rootUnavailable_
                && threads_.value(id).projectRoot && !archived_.contains(id) && !removed_.contains(id)) return true;
            FinishHistory(op, {}, stale);
            return false;
        };
        // An occurrence cursor is inclusive. Verify its anchor without
        // resetting the live transcript or moving its earlier-page cursor.
        Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
            [=, this](const QJsonObject& meta, const QString& failure) {
                if (!current()) return;
                const auto row = meta["thread"].toObject();
                if (!failure.isEmpty() || row["id"] != id || row["ephemeral"] != false || !ProjectRootThread(row))
                    return FinishHistory(op, {}, stale);
                Request("thread/turns/list", {{"threadId", id}, {"cursor", hit["turnCursor"]}, {"limit", 1},
                                              {"sortDirection", "desc"}, {"itemsView", "notLoaded"}},
                    [=, this](const QJsonObject& page, const QString& error) {
                        if (!current()) return;
                        const auto turns = page["data"].toArray();
                        if (!error.isEmpty() || turns.size() != 1 || turns.first().toObject()["id"] != turn)
                            return FinishHistory(op, {}, stale);
                        Request("thread/items/read", {{"threadId", id}, {"turnId", turn}, {"itemIds", QJsonArray{item}}},
                            [=, this](const QJsonObject& result, const QString& problem) {
                                if (!current()) return;
                                const auto data = result["data"].toArray();
                                const auto entry = data.size() == 1 ? data.first().toObject() : QJsonObject{};
                                const auto message = entry["item"].toObject();
                                if (!problem.isEmpty() || entry["turnId"] != turn || message["id"] != item
                                    || (message["type"] != "agentMessage" && message["type"] != "userMessage")
                                    || !CheckRoot()) return FinishHistory(op, {}, stale);
                                Transcript preview;
                                preview.item(turn, message, true);
                                if (preview.rows().size() != 1) return FinishHistory(op, {}, stale);
                                const auto content = preview.rows().first().toObject();
                                // Codex indexes rendered Markdown and normalized whitespace.
                                // Its UTF-16 offsets apply to the occurrence snippet only.
                                FinishHistory(op, {{"threadId", id}, {"turnId", turn}, {"itemId", item},
                                    {"role", content["role"]}, {"text", content["text"]}, {"snippet", hit["snippet"]},
                                    {"snippetMatchRange", hit["snippetMatchRange"]}}, {});
                            });
                    });
            });
        return Notify();
    }
    if (action == "thread/searchOccurrences") {
        const auto term = params.value("searchTerm").toString().trimmed();
        const auto cursor = params.value("cursor").toString();
        if (params.size() != (cursor.isEmpty() ? 1 : 2) || term.isEmpty() || !CanHistory("search", {}, {})
            || !treeVerified_ || listingPending_ || !CheckRoot())
            return done({}, QStringLiteral("请核对当前项目会话列表和搜索内容。"));
        std::shared_ptr<HistoryRequest> op;
        if (!cursor.isEmpty()) {
            if (!nextSearch_ || nextSearch_->continuation != cursor || nextSearch_->value != term
                || nextSearch_->project != project_.id || nextSearch_->generation != listing_)
                return done({}, QStringLiteral("搜索内容或会话列表已变化，请重新搜索。"));
            op = std::move(nextSearch_);
            op->ids.clear(); // Reconfirm the first thread even mid-cursor.
            op->rows = {};
            op->pages = 0;
        } else {
            nextSearch_.reset();
            searchHits_.clear();
            op = std::make_shared<HistoryRequest>();
            op->action = action;
            op->project = project_.id;
            op->generation = listing_;
            op->value = term;
            for (const auto& id : std::as_const(order_)) {
                const auto it = threads_.constFind(id);
                if (it != threads_.cend() && it->projectRoot && !it->child && !it->fresh
                    && !removed_.contains(id) && !archived_.contains(id) && !deleting_.contains(id))
                    op->candidates.append(id);
            }
        }
        op->done = std::move(done);
        history_ = op;
        SearchBody(op);
        return Notify();
    }

    const auto id = params.value("threadId").toString();
    const auto operation = params.value("operation").toObject();
    const auto expected = params.value("expectedRevision").toString();
    if (action != "thread/readState/update" || params.size() != 3 || operation.size() != 1
        || (operation["type"] != "read" && operation["type"] != "unread")
        || expected.isEmpty() || !CanSetRead(id) || threads_.value(id).readState["revision"] != expected
        || !CheckRoot()) return done({}, QStringLiteral("阅读状态已变化或不可用，请核对后重新操作。"));
    auto op = std::make_shared<HistoryRequest>();
    op->action = action;
    op->project = project_.id;
    op->value = id;
    op->done = std::move(done);
    history_ = op;
    const auto stamp = ++nextToken_;
    threads_[id].readPending = stamp;
    Request(action, std::move(params), [this, op, id, stamp](const QJsonObject& result, const QString& error) {
        if (!HistoryCurrent(op)) return;
        auto it = threads_.find(id);
        if (it == threads_.end() || it->readPending != stamp || !it->projectRoot || rootUnavailable_)
            return FinishHistory(op, {}, QStringLiteral("会话归属已变化，请重新核对。"));
        it->readPending = 0;
        const auto state = result["readState"].toObject();
        if (error.isEmpty() && validReadState(state)) {
            readReceipt(*it, stamp, state);
            if (!it->readState.isEmpty())
                return FinishHistory(op, {{"readState", it->readState}}, {});
        }
        if (!error.isEmpty() && result["reason"] == "readStateConflict" && validReadState(state)
            && (it->readStamp > stamp || state["revision"] != it->readState["revision"])) {
            readReceipt(*it, stamp, state);
            return FinishHistory(op, {{"readState", it->readState}},
                                 QStringLiteral("阅读状态已变化，请核对后重新操作。"));
        }
        // A conflict requires a new user action. Re-read metadata once; never
        // resume a thread or issue another update to resolve the conflict.
        const auto refresh = ++nextToken_;
        Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
            [this, op, id, refresh](const QJsonObject& response, const QString& failure) {
                if (!HistoryCurrent(op)) return;
                auto current = threads_.find(id);
                const auto row = response["thread"].toObject();
                if (current != threads_.end() && current->projectRoot) {
                    const bool valid = failure.isEmpty() && row["id"] == id && ProjectRootThread(row);
                    readReceipt(*current, refresh, valid ? response["readState"].toObject() : QJsonObject{});
                }
                FinishHistory(op, {}, QStringLiteral("阅读状态更新未确认，请核对原生状态后重新操作。"));
            });
    });
    Notify();
}

void SessionModule::Refresh() {
    RefreshListing(true);
}

void SessionModule::RefreshListing(bool force) {
    const auto projectId = projects_->ActiveProjectId();
    if (projectId != project_.id) ConsiderRelease();
    searchHits_.clear();
    nextSearch_.reset();
    ++listing_;
    ++skillsRequest_;
    listingPending_ = true;
    treeVerified_ = false;
    // The start or permission confirmation still belongs to the old view.
    // Coalesce project notifications without discarding either receipt.
    refreshDeferred_ = CreatingThread() || PermissionChanging();
    if (refreshDeferred_) return Notify();
    unverifiedRoots_.clear();
    archived_.clear();
    discovering_.clear();
    listingError_.clear();
    skillWarning_.clear();
    rootUnavailable_ = false;
    if (!projects_->ProjectsReady()) return Notify();
    if (projectId != project_.id) {
        if (history_) FinishHistory(history_, {}, QStringLiteral("项目已切换，请重新选择会话。"));
        ClearView();
        threads_.clear();
        order_.clear();
        skills_ = {};
        project_ = {};
    }
    if (projectId.isEmpty()) {
        listingPending_ = false;
        return Notify();
    }
    QString error;
    AgentProject checked;
    if (!projects_->CheckProjectRoot(projectId, checked, error)) {
        // Keep only the native selection for removal. A missing or remapped
        // directory grants no access to history, files, skills or execution.
        for (const auto& project : projects_->Projects()) {
            if (project.id != projectId) continue;
            project_ = project;
            rootUnavailable_ = true;
            break;
        }
        ClearView();
        // Do not drop active operations or approvals just because the
        // directory went offline. They still protect the native membership.
        order_.clear();
        skills_ = {};
        listingPending_ = false;
        return Fail(error);
    }
    project_ = checked;
    if (adapter_->Ready()) {
        listingView_ = view_;
        ListSkills(force);
        ListThreads();
    }
    Notify();
}

void SessionModule::ListSkills(bool force) {
    if (rootUnavailable_ || project_.id.isEmpty() || !adapter_->Ready()) return;
    // A write or change notification can revoke a previous selection before
    // the replacement catalog arrives. Input must not use that stale skill.
    if (force) skills_ = {};
    const auto generation = ++skillsRequest_;
    Request("skills/list", {{"cwds", QJsonArray{project_.path}}, {"forceReload", force}},
        [this, generation](const QJsonObject& result, const QString& error) {
            if (generation != skillsRequest_) return;
            skills_ = {};
            skillWarning_.clear();
            if (!error.isEmpty() || !result["data"].isArray()) {
                skillWarning_ = QStringLiteral("无法获取当前项目的技能列表，请刷新。");
                return Notify();
            }
            qsizetype failures = 0;
            for (const auto& value : result["data"].toArray()) {
                const auto group = value.toObject();
                if (!sameRoot(group["cwd"].toString(), project_.path)) continue;
                failures += group["errors"].toArray().size();
                for (const auto& entry : group["skills"].toArray()) {
                    const auto skill = entry.toObject();
                    if (!skill["enabled"].toBool() || skill["name"].toString().isEmpty()
                        || skill["path"].toString().isEmpty()) continue;
                    skills_.append(QJsonObject{{"name", skill["name"]}, {"description", skill["description"]},
                                               {"path", skill["path"]}});
                }
            }
            if (failures) skillWarning_ = QStringLiteral("有 %1 项技能加载错误，请检查技能配置。").arg(failures);
            Notify();
        });
}

void SessionModule::DiscoverAgent(const QString& parent, const QString& child) {
    if (child.isEmpty() || threads_.contains(child) || removed_.contains(child)
        || archived_.contains(child) || discovering_.contains(child)) return;
    const auto token = ++nextToken_;
    discovering_.insert(child, Discovery{parent, token});
    Request("thread/read", {{"threadId", child}, {"includeTurns", false}},
        [this, parent, child, token](const QJsonObject& result, const QString& error) {
            const auto pending = discovering_.find(child);
            if (pending == discovering_.end() || pending->token != token) return;
            discovering_.erase(pending);
            if (!threads_.contains(parent) || removed_.contains(child) || archived_.contains(child)) return Notify();
            const auto native = result["thread"].toObject();
            if (!error.isEmpty() || native["id"] != child || parentId(native) != parent
                || !UpdateThread(native, false, true)) {
                unverifiedRoots_.insert(parent);
                return Fail(QStringLiteral("无法核对 Agent 的归属或状态，请刷新会话。"));
            }
            Notify();
        });
}

bool SessionModule::UpdateThread(const QJsonObject& native, bool listed, bool descendant) {
    if (rootUnavailable_) return false;
    const auto id = native["id"].toString();
    if (id.isEmpty() || removed_.contains(id) || archived_.contains(id)) return false;
    if (project_.id.isEmpty()) return false;
    const auto source = native["source"].toObject();
    const auto spawn = source["subAgent"].toObject()["thread_spawn"].toObject();
    const auto owner = spawn["parent_thread_id"].toString();
    const auto parent = native["parentThreadId"].toString();
    if (!parent.isEmpty() && !owner.isEmpty() && parent != owner) return false;
    const auto actualParent = parent.isEmpty() ? owner : parent;
    if (!actualParent.isEmpty() && (actualParent == id || removed_.contains(actualParent))) return false;
    const auto known = threads_.constFind(id);
    if (!actualParent.isEmpty() && known != threads_.cend()
        && (!known->child || (!known->parent.isEmpty() && known->parent != actualParent)))
        return false;
    // A root must have the current native project ID. Spawned threads
    // without an assignment require an already verified parent edge.
    const bool verifiedChild = !actualParent.isEmpty() && threads_.contains(actualParent)
        && (descendant || (known != threads_.cend() && known->parent == actualParent));
    if (native["projectId"] != project_.id && !(verifiedChild && native["projectId"].isNull())) return false;
    // A spawned agent can work in another directory. Only an ancestor query
    // rooted in this project or a previously verified edge can attest to it.
    if (!sameRoot(native["cwd"].toString(), project_.path) && !verifiedChild) return false;
    if (!threads_.contains(id)) order_.prepend(id);
    auto& thread = threads_[id];
    thread.provider = native["modelProvider"].toString();
    if (!actualParent.isEmpty()) {
        thread.parent = actualParent;
        discovering_.remove(id);
    }
    thread.child = thread.child || !thread.parent.isEmpty() || source.contains("subAgent")
        || native["source"] == "subAgent" || native["source"] == "subAgentThreadSpawn";
    thread.projectRoot = !thread.child && ProjectRootThread(native);
    if (thread.projectRoot) LoadRecovery(id);
    else thread.readState = {};
    if (native["canAcceptDirectInput"].isBool()) thread.direct = !thread.child && native["canAcceptDirectInput"].toBool();
    if (!thread.nameUpdated && native["name"].isString()) thread.name = native["name"].toString().trimmed();
    const auto preview = native["preview"].toString().simplified().left(100);
    if (!preview.isEmpty()) thread.preview = preview;
    if (thread.child) {
        const auto nickname = native["agentNickname"].toString(spawn["agent_nickname"].toString());
        if (!nickname.isEmpty()) thread.preview = nickname;
    }
    if (thread.activeTurn.isEmpty() && (!listed || thread.lastEvent != listing_))
        thread.setStatus(native["status"].toObject());
    return true;
}

void SessionModule::ListThreads(QString cursor, QStringList ids, QSet<QString> seen) {
    QJsonObject params{{"projectId", project_.id}, {"cwd", project_.path}, {"modelProviders", QJsonArray{}}, {"limit", 100},
                       {"sourceKinds", QJsonArray{"vscode", "appServer", "subAgent", "subAgentThreadSpawn"}},
                       {"sortKey", "updated_at"}};
    if (!cursor.isEmpty()) params.insert("cursor", cursor);
    Request("thread/list", params, [this, generation = listing_, stamp = ++nextToken_, ids = std::move(ids), seen = std::move(seen)]
            (const QJsonObject& result, const QString& error) mutable {
        if (generation != listing_) return;
        if (!error.isEmpty()) return Fail(error);
        if (!result["data"].isArray()) return Fail(QStringLiteral("无法读取原生会话列表。"));
        const auto receipts = result["readStates"].toObject();
        for (const auto& value : result["data"].toArray()) {
            const auto thread = value.toObject();
            if (thread["id"].toString().isEmpty() || thread["cwd"].toString().isEmpty()) {
                listingError_ = QStringLiteral("部分原生会话的项目归属无法核对，请刷新会话。");
                continue;
            }
            if (UpdateThread(thread, true)) {
                const auto id = thread["id"].toString();
                ids.append(id);
                readReceipt(threads_[id], stamp, receipts[id].toObject());
            }
        }
        const auto nextValue = result["nextCursor"];
        if (!nextValue.isNull() && !nextValue.isUndefined()) {
            const auto next = nextValue.toString();
            if (next.isEmpty() || seen.contains(next)) return Fail(QStringLiteral("会话列表游标无效。"));
            seen.insert(next);
            return ListThreads(next, std::move(ids), std::move(seen));
        }
        // Empty-preview agents are absent from the ordinary project list.
        // Publish its roots immediately and resolve each native subtree once.
        ids.removeIf([this](const QString& id) { return removed_.contains(id); });
        ids.removeDuplicates();
        auto listing = std::make_shared<Listing>();
        listing->generation = generation;
        listing->selection = current_.isEmpty() ? selected_.value(project_.id).toString() : current_;
        listing->listed = QSet<QString>(ids.cbegin(), ids.cend());
        const auto before = namedEmpty_.size();
        namedEmpty_.subtract(listing->listed);
        if (before != namedEmpty_.size()) SavePreferences();
        for (const auto& id : std::as_const(namedEmpty_)) {
            const auto it = threads_.constFind(id);
            if ((it == threads_.cend() || !it->fresh) && !deleting_.contains(id)
                && !removed_.contains(id) && !archived_.contains(id)) {
                if (id == listing->selection) listing->hints.prepend(id);
                else listing->hints.append(id);
            }
        }
        for (const auto& id : std::as_const(ids)) {
            const auto it = threads_.constFind(id);
            if (it == threads_.cend() || it->child || deleting_.contains(id)) continue;
            unverifiedRoots_.insert(id);
            if (id == listing->selection) listing->roots.prepend(id);
            else listing->roots.append(id);
        }
        for (const auto& id : std::as_const(order_)) {
            if (listing->listed.contains(id)) continue;
            const auto it = threads_.find(id);
            if (it == threads_.end()) continue;
            if (it->child || it->busy() || it->posting || it->fresh || deleting_.contains(id)
                || renaming_.contains(id) || it->lastEvent == listing_
                || (listingView_ != view_ && id == current_)) ids.append(id);
            else threads_.erase(it);
        }
        order_ = std::move(ids);
        listingPending_ = false;
        Notify();
        ListBranches(listing);
    });
}

void SessionModule::ListBranches(const std::shared_ptr<Listing>& listing) {
    if (listing->generation != listing_) return;
    while (listing->active < 2 && (!listing->roots.isEmpty() || !listing->hints.isEmpty())) {
        ++listing->active;
        if (!listing->hints.isEmpty() && (listing->roots.isEmpty() || listing->hints.first() == listing->selection)) {
            FilterArchived(listing);
        } else {
            auto branch = std::make_shared<Branch>();
            branch->root = listing->roots.takeFirst();
            if (removed_.contains(branch->root) || archived_.contains(branch->root)) {
                --listing->active;
                continue;
            }
            if (!listing->listed.contains(branch->root)) ReadNamedEmpty(listing, branch->root);
            else ListBranch(listing, branch);
        }
        if (listing->generation != listing_) return;
    }
    if (listing->active == 0 && listingError_.isEmpty()) {
        // Keep previous agents visible while paging, and keep live events
        // that arrived after this refresh started.
        order_.removeIf([&](const QString& id) {
            auto it = threads_.find(id);
            if (it == threads_.end()) return true;
            if (!it->child || listing->listed.contains(id) || it->lastEvent == listing_ || it->busy()
                || deleting_.contains(id) || (id == current_ && listingView_ != view_)) return false;
            threads_.erase(it);
            return true;
        });
    }
    treeVerified_ = listing->active == 0 && listingError_.isEmpty() && unverifiedRoots_.isEmpty();
    const auto before = notification_;
    RestoreSelection(*listing);
    if (listing->generation != listing_ || notification_ != before) {
        listing->notifyPending = false;
        return;
    }
    // The roots, selected view and final operation permissions are immediate.
    // Several independent ancestor replies in the same event loop iteration
    // need only one intermediate snapshot of the growing tree.
    if (!listing->active || !listingError_.isEmpty()) {
        listing->notifyPending = false;
        return Notify();
    }
    if (listing->notifyPending) return;
    listing->notifyPending = true;
    QTimer::singleShot(0, &settingsDeadline_, [this, listing, connection = connection_] {
        if (connection != connection_ || listing->generation != listing_ || !listing->notifyPending) return;
        listing->notifyPending = false;
        Notify();
    });
}

void SessionModule::FilterArchived(const std::shared_ptr<Listing>& listing) {
    // thread/read includes archived records. A bounded ID filter lets the
    // native store exclude them without scanning unrelated archived history.
    QStringList ids;
    while (!listing->hints.isEmpty() && ids.size() < 100) ids.append(listing->hints.takeFirst());
    QJsonObject params{{"archived", true}, {"projectId", project_.id}, {"includedThreadIds", QJsonArray::fromStringList(ids)},
                       {"modelProviders", QJsonArray{}}, {"sourceKinds", QJsonArray{"vscode", "appServer"}},
                       {"limit", 100}};
    Request("thread/list", params, [this, listing, ids](const QJsonObject& result, const QString& error) {
        if (listing->generation != listing_) return;
        const auto next = result["nextCursor"];
        bool valid = error.isEmpty() && result["data"].isArray() && (next.isNull() || next.isUndefined());
        QSet<QString> excluded;
        for (const auto& row : result["data"].toArray()) {
            const auto id = row.toObject()["id"].toString();
            if (!ids.contains(id)) valid = false;
            excluded.insert(id);
        }
        if (valid) {
            for (const auto& id : ids) {
                if (excluded.contains(id)) continue;
                if (id == listing->selection) listing->roots.prepend(id);
                else listing->roots.append(id);
            }
        } else listingError_ = QStringLiteral("无法核对空会话的归档状态，请刷新会话。");
        --listing->active;
        ListBranches(listing);
    });
}

void SessionModule::ReadNamedEmpty(const std::shared_ptr<Listing>& listing, const QString& id) {
    Request("thread/read", {{"threadId", id}, {"includeTurns", false}},
        [this, listing, id, stamp = ++nextToken_](const QJsonObject& result, const QString& error) {
            if (listing->generation != listing_) return;
            const auto thread = result["thread"].toObject();
            if (error.isEmpty() && namedEmpty_.contains(id) && ProjectRootThread(thread) && thread["id"] == id
                && !thread["ephemeral"].toBool(true) && thread["historyMode"] == "paginated"
                && !thread["name"].toString().trimmed().isEmpty() && thread["preview"] == ""
                && !deleting_.contains(id) && UpdateThread(thread, true)) {
                readReceipt(threads_[id], stamp, result["readState"].toObject());
                listing->verifiedEmpty.insert(id);
                listing->listed.insert(id);
                unverifiedRoots_.insert(id);
                listing->roots.prepend(id);
            } else if (!error.isEmpty() && !removed_.contains(id) && selected_.value(project_.id) == id) {
                listingError_ = QStringLiteral("无法核对已命名的空会话，请刷新会话。");
            }
            --listing->active;
            ListBranches(listing);
        });
}

void SessionModule::ListBranch(const std::shared_ptr<Listing>& listing, const std::shared_ptr<Branch>& branch,
                               QString cursor) {
    QJsonObject params{{"ancestorThreadId", branch->root}, {"limit", 100}, {"sortKey", "updated_at"}};
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/list", params, [this, listing, branch](const QJsonObject& result, const QString& error) {
        if (listing->generation != listing_) return;
        const auto root = branch->root;
        if (threads_.contains(root) && !removed_.contains(root)) {
            bool valid = error.isEmpty() && result["data"].isArray();
            for (const auto& row : result["data"].toArray()) {
                const auto item = row.toObject();
                const auto parent = parentId(item);
                if (parent.isEmpty() || item["id"].toString().isEmpty()) valid = false;
                else branch->children[parent].append(item);
            }
            const auto next = result["nextCursor"];
            if (valid && !next.isNull() && !next.isUndefined()) {
                const auto token = next.toString();
                if (!token.isEmpty() && !branch->cursors.contains(token)) {
                    branch->cursors.insert(token);
                    return ListBranch(listing, branch, token);
                }
                valid = false;
            }
            // A grandchild can precede its parent, including across pages.
            // Only attach rows reached by walking down from the queried root.
            QStringList pending{root};
            QSet<QString> reached{root};
            while (!pending.isEmpty()) {
                const auto parent = pending.takeFirst();
                const auto children = branch->children.take(parent);
                for (const auto& item : children) {
                    const auto id = item["id"].toString();
                    if (removed_.contains(id) || reached.contains(id)) continue;
                    if (!UpdateThread(item, true, true)) {
                        valid = false;
                        continue;
                    }
                    reached.insert(id);
                    listing->listed.insert(id);
                    pending.append(id);
                }
            }
            if (valid && branch->children.isEmpty()) unverifiedRoots_.remove(root);
            else listingError_ = QStringLiteral("部分 Agent 的归属或状态未能核对，请刷新会话。");
        }
        --listing->active;
        ListBranches(listing);
    });
}

void SessionModule::RestoreSelection(Listing& listing) {
    if (listing.selected || opening_ || PermissionChanging() || listingView_ != view_) return;
    auto chosen = listing.selection;
    if (listing.active && (!listing.listed.contains(chosen) || unverifiedRoots_.contains(chosen))) return;
    listing.selected = true;
    if (chosen.isEmpty()) {
        // A re-import can give the directory a new project ID. An old
        // selection is a hint only after native membership is established.
        for (const auto& entry : std::as_const(selected_)) {
            if (!listing.listed.contains(entry.toString())) continue;
            chosen = entry.toString();
            break;
        }
    }
    if (!order_.contains(chosen)) {
        chosen.clear();
        for (const auto& id : std::as_const(order_)) {
            if (!threads_.value(id).child) { chosen = id; break; }
        }
    }
    if (chosen.isEmpty()) {
        if (!current_.isEmpty()) ClearView();
        return;
    }
    if (deleting_.contains(chosen) || (chosen == current_ &&
        (threads_.value(chosen).posting || paging_ || (resumed_ && threads_.value(chosen).fresh)))) return;
    if (listing.verifiedEmpty.contains(chosen)) {
        if (!CheckRoot()) return;
        ClearView(chosen);
        return OpenSelection();
    }
    SelectThread(chosen);
}

void SessionModule::SelectThread(const QString& threadId) {
    // A pending thread/start has no ID yet. Keep its view and permission
    // selection intact until the reply has bound the new native thread.
    if (CreatingThread())
        return Fail(QStringLiteral("正在创建会话，请等待内核确认后再切换。"));
    if (PermissionChanging()) return;
    if (!adapter_->Ready() || !order_.contains(threadId) || threadId.isEmpty() || deleting_.contains(threadId))
        return Fail(QStringLiteral("当前项目中找不到该原生会话。"));
    if (!CheckRoot()) return;
    if (current_ == threadId && (opening_ || threads_.value(threadId).posting
        || (resumed_ && threads_.value(threadId).fresh))) return;
    ClearView(threadId);
    // The connection already owns this subscription. Reading a thread
    // before its first persisted turn may return a project-less snapshot.
    if (threads_.value(threadId).fresh && live_.contains(threadId)) return OpenSelection();
    opening_ = true;
    Request("thread/read", {{"threadId", threadId}, {"includeTurns", false}},
        [this, view = view_, stamp = ++nextToken_](const QJsonObject& result, const QString& error) {
            if (view != view_) return;
            opening_ = false;
            if (!error.isEmpty()) return Fail(error);
            const auto thread = result["thread"].toObject();
            if (thread["id"] != current_ || !UpdateThread(thread))
                return Fail(QStringLiteral("原生会话与当前项目不匹配。"));
            readReceipt(threads_[current_], stamp, result["readState"].toObject());
            OpenSelection();
        });
    Notify();
}

void SessionModule::OpenSelection() {
    if (WaitForUnsubscribe()) return;
    SaveSelection();
    profile_ = ProfileFor(threads_.value(current_).provider);
    if (threads_.value(current_).child) {
        LoadPage();
    } else if (profile_.isEmpty()) {
        OpenFailure(QStringLiteral("此会话没有已核实的模型配置，仅供查看。"), false);
    } else if (CheckRoot()) Open(profile_, false);
}

void SessionModule::More() {
    if (adapter_->Ready() && !paging_ && !cursor_.isEmpty()) LoadPage();
}

void SessionModule::PageError(const QString& error) {
    paging_ = false;
    Fail(error.isEmpty() ? QStringLiteral("无法核对内核历史分页。") : error);
}

void SessionModule::ReadOutput(const QString& turnId, const QString& itemId) {
    if (current_.isEmpty() || rootUnavailable_ || !adapter_->Ready() || !CheckRoot()
        || !transcript_.loading(turnId, itemId, true)) return;
    Request("thread/items/read", {{"threadId", current_}, {"turnId", turnId}, {"itemIds", QJsonArray{itemId}}},
        [this, view = view_, turnId, itemId](const QJsonObject& result, const QString& error) {
            if (view != view_) return;
            const auto data = result["data"].toArray();
            if (!error.isEmpty() || data.size() != 1
                || !transcript_.output(turnId, itemId, data.first().toObject())) {
                if (transcript_.loading(turnId, itemId, false))
                    Fail(QStringLiteral("无法核对所选工具的原生输出，请重新加载。"));
                return;
            }
            Notify();
        });
    Notify();
}

void SessionModule::LoadPage(const QJsonObject& initialPage) {
    if (paging_) return;
    paging_ = true;
    if (!initialPage.isEmpty()) return AcceptPage(initialPage);
    QJsonObject params{{"threadId", current_}, {"limit", 12},
                       {"sortDirection", "desc"}, {"itemsView", "notLoaded"}};
    if (!cursor_.isEmpty()) params["cursor"] = cursor_;
    Request("thread/turns/list", params, [this, view = view_](const QJsonObject& result, const QString& error) {
        if (view != view_) return;
        if (!error.isEmpty()) return PageError(error);
        AcceptPage(result);
    });
    Notify();
}

struct SessionModule::Page {
    struct Row {
        QJsonObject item;
        QJsonValue completedAtMs;
        bool deferred;
    };
    struct Turn {
        QJsonObject head;
        QString cursor, error;
        QSet<QString> seen;
        QList<Row> buffered;
        bool complete = false;
    };
    QList<Turn> turns;
    QList<qsizetype> ready;
    qsizetype first = 0, firstFailure = 0;
    int active = 0;
    bool pumping = false, failed = false;
    quint64 view = 0;
    QString threadId, sourceCursor, next;
    Transcript history;

    bool current(const SessionModule& owner) const {
        return !failed && owner.paging_ && view == owner.view_ && threadId == owner.current_
            && sourceCursor == owner.cursor_;
    }

    // Preserve serial side effects. Out-of-order batches cannot acknowledge
    // input or update approvals until all earlier turns have succeeded.
    void drain(SessionModule& owner) {
        if (!current(owner)) return;
        const auto thread = owner.threads_.find(threadId);
        while (first < turns.size()) {
            auto& turn = turns[first];
            const auto id = turn.head["id"].toString();
            const bool live = turn.head["status"] == "inProgress" && thread != owner.threads_.end()
                && thread->activeTurn == id && thread->lastFinished != id && !thread->activity.ended(id);
            for (const auto& row : std::as_const(turn.buffered)) {
                const auto& item = row.item;
                const bool finished = row.completedAtMs.isDouble();
                owner.CheckSteerReceipt(threadId, id, item);
                // A native command can still be running after the turn ends.
                history.item(id, item, row.deferred || finished, row.deferred);
                if (!live) continue;
                if (item["type"] == "fileChange" && !finished)
                    owner.FileChanges(threadId, id, item["id"].toString(), item["changes"], false);
                auto activityItem = item;
                if (finished) activityItem["completedAtMs"] = row.completedAtMs;
                thread->activity.history(id, activityItem);
            }
            turn.buffered.clear();
            // A failed response can follow valid pages (or rows) of this
            // turn. Apply that prefix, then report the first error in order.
            if (first == firstFailure) {
                const auto issue = turn.error;
                failed = true;
                turns.clear();
                history = {};
                return owner.PageError(issue);
            }
            if (!turn.complete) break;
            history.terminal(turn.head);
            ++first;
        }
    }
};

void SessionModule::AcceptPage(const QJsonObject& result) {
    if (!result["data"].isArray()) return PageError({});
    auto page = std::make_shared<Page>();
    page->view = view_;
    page->threadId = current_;
    page->sourceCursor = cursor_;
    page->next = result["nextCursor"].toString();
    if (!page->next.isEmpty() && (page->next == cursor_ || visitedPages_.contains(page->next)))
        return PageError(QStringLiteral("历史回合游标重复。"));
    QSet<QString> ids;
    for (const auto& value : result["data"].toArray()) {
        const auto turn = value.toObject();
        const auto id = turn["id"].toString();
        if (id.isEmpty() || ids.contains(id)) return PageError({});
        ids.insert(id);
        page->turns.prepend(Page::Turn{turn});
    }
    page->firstFailure = page->turns.size();
    if (!loaded_ && !page->turns.isEmpty()) {
        const auto latest = page->turns.last().head;
        auto& thread = threads_[current_];
        if (latest["status"] == "inProgress" && thread.activeTurn.isEmpty()
            && latest["id"] != thread.lastFinished) {
            thread.activeTurn = latest["id"].toString();
            thread.status = "active";
            thread.activity.event("turn/started", {{"turn", latest}});
        }
        else if (latest["id"] == thread.activeTurn && (latest["status"] == "completed"
            || latest["status"] == "interrupted" || latest["status"] == "failed")) {
            thread.lastFinished = thread.activeTurn;
            thread.activeTurn.clear();
            thread.interrupting.clear();
            if (thread.status != "systemError") thread.status = "idle";
            thread.activeFlags = {};
            thread.activity.clear();
        }
    }
    // Prefetch the newest turn while reading the contiguous prefix from
    // the oldest end. Only drain() applies the results, in native order.
    if (!page->turns.isEmpty()) {
        page->ready.append(page->turns.size() - 1);
        for (qsizetype i = 0; i + 1 < page->turns.size(); ++i) page->ready.append(i);
    }
    LoadItems(page);
}

void SessionModule::LoadItems(const std::shared_ptr<Page>& page) {
    if (page->pumping || !page->current(*this)) return;
    page->pumping = true;
    // Codex supports concurrent thread/items/list. A turn's opaque cursor
    // chain remains serial, including if Request reports an error inline.
    constexpr int parallelTurns = 3;
    while (page->current(*this) && page->active < parallelTurns && !page->ready.isEmpty()) {
        const auto index = page->ready.takeFirst();
        if (index >= page->firstFailure) continue;
        const auto& turn = page->turns.at(index);
        const auto turnId = turn.head["id"].toString();
        QJsonObject params{{"threadId", current_}, {"turnId", turnId}, {"sortDirection", "asc"}, {"limit", 100},
                           {"deferOutput", QJsonObject{{"commandExecution", true}, {"mcpToolCall", true}}}};
        if (!turn.cursor.isEmpty()) params["cursor"] = turn.cursor;
        ++page->active;
        Request("thread/items/list", params, [this, page, index, turnId](const QJsonObject& result, const QString& error) {
            if (!page->current(*this)) return;
            --page->active;
            if (index >= page->firstFailure) return LoadItems(page);
            auto& slot = page->turns[index];
            const auto fail = [&](const QString& issue) {
                // Keep earlier cursor chains running, even on inline failure
                // of the prefetched newest turn. Later replies are obsolete.
                slot.error = issue;
                page->firstFailure = index;
                if (index == page->first) return page->drain(*this);
                LoadItems(page);
            };
            if (!error.isEmpty() || !result["data"].isArray()) return fail(error);
            const auto rows = result["data"].toArray();
            for (const auto& value : rows) {
                const auto row = value.toObject(), item = row["item"].toObject();
                const bool deferred = row["outputDeferred"].toBool();
                if (row["turnId"] != turnId || item["id"].toString().isEmpty()
                    || (deferred && item["type"] != "commandExecution" && item["type"] != "mcpToolCall"))
                    return fail({});
                slot.buffered.append(Page::Row{item, row["completedAtMs"], deferred});
            }
            slot.cursor = result["nextCursor"].toString();
            slot.complete = slot.cursor.isEmpty();
            if (!slot.complete) {
                if (slot.seen.contains(slot.cursor)) return fail(QStringLiteral("消息分页游标重复。"));
                slot.seen.insert(slot.cursor);
                page->ready.prepend(index);
            }
            if (index == page->first) page->drain(*this);
            LoadItems(page);
        });
    }
    page->pumping = false;
    if (page->current(*this) && !page->active && page->first == page->turns.size()) {
        const auto view = page->view;
        const auto overlaps = transcript_.prepend(std::move(page->history));
        if (!cursor_.isEmpty()) visitedPages_.insert(cursor_);
        cursor_ = page->next;
        auto& thread = threads_[current_];
        if (cursor_.isEmpty() && !thread.child && thread.preview.isEmpty()) {
            for (const auto& row : transcript_.rows()) {
                const auto entry = row.toObject();
                if (entry["role"] != "user") continue;
                thread.preview = entry["text"].toString().section('\n', 0, 0).simplified().left(100);
                break;
            }
        }
        loaded_ = true;
        paging_ = false;
        for (auto it = overlaps.cbegin(); it != overlaps.cend(); ++it) {
            const auto turn = it.key();
            for (qsizetype offset = 0; offset < it.value().size(); offset += 100) {
                if (view != view_) return;
                const auto ids = it.value().mid(offset, 100);
                Request("thread/items/read", {{"threadId", current_}, {"turnId", turn},
                                               {"itemIds", QJsonArray::fromStringList(ids)}},
                    [this, view, turn, ids](const QJsonObject& response, const QString& error) {
                        if (view != view_) return;
                        const auto rows = error.isEmpty() ? response["data"].toArray() : QJsonArray{};
                        if (!transcript_.reconcile(turn, ids, rows))
                            return Fail(QStringLiteral("原生条目尚未核实，已保留历史内容，等待条目完成。"));
                        Notify();
                    });
            }
        }
        return Notify();
    }
}

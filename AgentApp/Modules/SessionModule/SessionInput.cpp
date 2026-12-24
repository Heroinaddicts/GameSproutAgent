#include "SessionModule.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QUuid>
#include <algorithm>
#include <utility>

SessionModule::QueuedInput::QueuedInput(const QJsonObject& entry)
    : id(entry["id"].toString()), message(entry["clientUserMessageId"].toString()) {
    // Retain an opaque identity for fields the composer cannot represent,
    // including attachments, spans and native client metadata.
    if (!id.isEmpty())
        fingerprint = QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(entry).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    // Only offer transfer if a failure after deletion can be represented by
    // the composer without dropping spans, attachments or input ordering.
    const auto parts = entry["input"].toArray();
    const auto metadata = entry["responsesapiClientMetadata"];
    bool recoverable = !message.trimmed().isEmpty() && (metadata.isUndefined() || metadata.isNull()
        || (metadata.isObject() && metadata.toObject().isEmpty()));
    for (qsizetype i = 0; i < parts.size(); ++i) {
        auto part = parts.at(i).toObject();
        if (part["type"] == "text") {
            const auto value = part["text"].toString();
            if (!text.isEmpty()) text += '\n';
            text += value;
            if (part.value("text_elements") == QJsonValue(QJsonArray{})) part.remove("text_elements");
            if (i || part.size() != 2 || value.trimmed().isEmpty()) recoverable = false;
        } else if (part["type"] == "skill") {
            const auto name = part["name"].toString(), path = part["path"].toString();
            if (part.size() != 3 || name.isEmpty() || path.isEmpty()) recoverable = false;
            skills.append(QJsonObject{{"name", name}, {"path", path}});
        } else recoverable = false;
    }
    if (recoverable && !parts.isEmpty()) input = parts;
}

bool SessionModule::QueuedInput::matches(const QueuedInput& other) const {
    // A native response can materialize empty text_elements.
    return !input.isEmpty() && !other.input.isEmpty() && message == other.message
        && text == other.text && skills == other.skills;
}

bool SessionModule::CanSteerEntry(const QueuedInput& entry) const {
    QJsonArray checked;
    return !entry.input.isEmpty() && !entry.text.trimmed().isEmpty() && Input(entry.text, entry.skills, checked).isEmpty();
}

QJsonArray SessionModule::QueueRows(const Thread& thread) const {
    const bool active = CanSteer(), editable = CanSend();
    QJsonArray rows;
    for (const auto& entry : thread.queued) {
        const bool supported = (active || editable) && CanSteerEntry(entry);
        rows.append(QJsonObject{{"id", entry.id}, {"text", entry.text}, {"skills", entry.skills},
                                {"entryFingerprint", entry.fingerprint},
                                {"canSteer", active && supported}, {"canEdit", editable && supported}});
    }
    return rows;
}

void SessionModule::NativeAction(const QString& action, QJsonObject params, Reply done) {
    if (!done) return;
    if (action == "thread/goal/get" || action == "thread/goal/set" || action == "thread/goal/clear"
        || action == "thread/resume" || action == "thread/messageBoard/read"
        || action == "hooks/list" || action == "hooks/trust")
        return CollaborationAction(action, std::move(params), std::move(done));
    if (action == "thread/readState/update" || action == "thread/searchOccurrences" || action == "thread/turns/list")
        return HistoryNativeAction(action, std::move(params), std::move(done));
    if (action == "permissionProfile/list" || action == "thread/backgroundTerminals/list"
        || action == "thread/backgroundTerminals/terminate" || action == "thread/backgroundTerminals/clean"
        || action == "skills/list" || action == "skills/config/write")
        return RuntimeNativeAction(action, std::move(params), std::move(done));
    if (action == "isolateRecovery") return IsolateRecovery(std::move(params), std::move(done));
    const bool edit = action == "thread/queue/update";
    if (!edit && action != "thread/queue/reorder") return done({}, QStringLiteral("不支持此会话操作。"));
    const auto id = params["threadId"].toString();
    if (id.isEmpty() || id != current_ || !CanSend() || !CheckRoot())
        return done({}, QStringLiteral("请先核对原会话和待发队列。"));
    const auto& thread = threads_.constFind(id).value();
    if (thread.queueFingerprint.isEmpty() || params.take("queueFingerprint") != thread.queueFingerprint)
        return done({}, QStringLiteral("原生待发队列已变化，请重新选择。"));
    const auto& before = thread.queued;
    if (edit) {
        const auto text = params.value("text").toString();
        const auto key = params.value("queuedSubmissionId").toString();
        const auto row = std::find_if(before.cbegin(), before.cend(), [&](const auto& e) { return e.id == key; });
        if (params.size() != 3 || text.trimmed().isEmpty() || row == before.cend() || !CanSteerEntry(*row))
            return done({}, QStringLiteral("待发内容无法完整编辑，请核对原消息。"));
        auto input = row->input;
        auto part = input.first().toObject();
        part["text"] = text;
        input[0] = part;
        params = {{"threadId", id}, {"queuedSubmissionId", key}, {"input", input}};
    } else {
        const auto ids = params.value("queuedSubmissionIds").toArray();
        QSet<QString> remaining;
        for (const auto& entry : before) remaining.insert(entry.id);
        if (params.size() != 2 || ids.size() < 2 || ids.size() != remaining.size())
            return done({}, QStringLiteral("待发消息数量已变，请重新核对。"));
        for (const auto& key : ids)
            if (!remaining.remove(key.toString())) return done({}, QStringLiteral("待发消息顺序无效。"));
    }
    CheckQueueChange(action, std::move(params), std::move(done));
}

void SessionModule::CheckQueueChange(const QString& action, QJsonObject params, Reply done) {
    const auto id = current_;
    const auto& thread = threads_.constFind(id).value();
    auto change = std::make_shared<QueueChange>(QueueChange{id, action, permission_, view_, thread.queueFingerprint,
        thread.activeTurn, thread.lastFinished, std::move(params), std::move(done)});
    queueChanges_.insert(id, change);
    threads_[id].posting = true;
    ReadQueue(id);
    Notify();
}

void SessionModule::ApplyQueueChange(const std::shared_ptr<QueueChange>& change) {
    const auto id = change->thread;
    const auto thread = threads_.value(id);
    // Native updates have no compare-and-swap. Re-read the whole queue and
    // compare identities and input before issuing one mutation, never replay.
    const bool isolate = change->action == "isolateRecovery";
    const bool remove = change->action == "thread/queue/delete";
    const bool start = change->action == "thread/queue/start";
    const bool edit = change->action == "thread/queue/update";
    const auto target = change->params.value("queuedSubmissionId").toString();
    if (change->view != view_ || id != current_ || thread.child || !thread.projectRoot
        || !thread.queueReady || !thread.posting || change->fingerprint != thread.queueFingerprint
        || change->turn != thread.activeTurn || change->lastFinished != thread.lastFinished
        || change->permission != permission_ || deleting_.contains(id) || !adapter_->Ready()
        || (!remove && !isolate && !InputBound()) || !CheckRoot()
        || (start && (thread.status != "idle" || thread.busy() || thread.goalPending
                      || !thread.stopAfterGoal.isEmpty() || thread.queued.isEmpty()
                      || thread.queued.first().id != target)))
        return FinishQueueChange(change, QStringLiteral("会话或待发消息已变化，未提交操作。"));
    if (isolate) return Quarantine(change);
    QString message;
    if (edit) {
        const auto row = std::find_if(thread.queued.cbegin(), thread.queued.cend(),
            [&](const auto& entry) { return entry.id == target; });
        if (row == thread.queued.cend() || !CanSteerEntry(*row))
            return FinishQueueChange(change, QStringLiteral("原待发消息或技能已变化。"));
        message = row->message;
    }
    change->checking = false;
    Request(change->action, change->params,
        [this, change, id, target, message, edit, start, remove, before = thread.queueRequest](QJsonObject result, QString error) {
            if (queueChanges_.value(id) != change) return;
            if (error.isEmpty() && start) {
                const auto turn = result["turn"].toObject();
                const auto key = turn["id"].toString();
                const auto owner = threads_.value(id);
                if (key.isEmpty() || (turn["clientTurnId"].isString() && turn["clientTurnId"] != target))
                    error = QStringLiteral("内核未确认启动所选待发项，请核对原生队列。");
                else if (owner.activeTurn.isEmpty() && owner.lastFinished == change->lastFinished)
                    Turn(id, turn);
            }
            if (error.isEmpty() && remove && result["deleted"] != QJsonValue(true))
                error = QStringLiteral("待发消息未撤回，请核对内核队列。");
            if (error.isEmpty() && edit) {
                const QueuedInput actual(result["queuedSubmission"].toObject());
                const QueuedInput expected(QJsonObject{{"clientUserMessageId", message},
                                                       {"input", change->params.value("input")}});
                if (actual.id != target || !actual.matches(expected))
                    error = QStringLiteral("内核未确认所选待发消息的修改，请重新核对。");
            }
            if (threads_.value(id).queueRequest == before && adapter_->Ready()) ReadQueue(id);
            FinishQueueChange(change, error);
        });
}

void SessionModule::FinishQueueChange(const std::shared_ptr<QueueChange>& change, const QString& error) {
    if (queueChanges_.value(change->thread) != change) return;
    queueChanges_.remove(change->thread);
    if (auto it = threads_.find(change->thread); it != threads_.end()) it->posting = false;
    change->done({}, error);
    Notify();
}

void SessionModule::SteerNow(const QString& text, const QJsonArray& skills, ICodexAdapterModule::Reply done) {
    if (!done) return;
    const auto reject = [&](const QString& error) {
        done({{"text", text}, {"skills", skills}}, error);
    };
    if (!CanSteerNow() || !CheckRoot()) return reject(QStringLiteral("请核对会话与当前活动回合。"));
    if (text.trimmed().isEmpty()) return reject(QStringLiteral("立即引导需要输入文字。"));
    QJsonArray input;
    if (const auto reason = Input(text, skills, input); !reason.isEmpty()) return reject(reason);
    const auto message = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QueuedInput entry(QJsonObject{{"clientUserMessageId", message}, {"input", input}});
    auto op = std::make_shared<Steering>(Steering{current_, threads_.value(current_).activeTurn, permission_,
                                                project_, view_, std::move(entry), std::move(done), false});
    steering_.insert(current_, op);
    threads_[current_].posting = true;
    error_.clear();
    if (!PrepareRecovery(*op)) return FinishSteer(op, recoveryWarning_);
    SubmitSteer(op);
    Notify();
}

void SessionModule::SteerQueued(const QString& threadId, const QString& turnId, const QString& id,
                                const QString& fingerprint, Reply done) {
    if (!done) return;
    if (!CanSteer() || threadId != current_ || turnId != threads_.value(current_).activeTurn
        || id.isEmpty() || fingerprint.isEmpty() || !CheckRoot())
        return done({}, QStringLiteral("请核对活动回合与当前队列。"));
    auto& thread = threads_[current_];
    const auto entry = std::find_if(thread.queued.cbegin(), thread.queued.cend(),
        [&](const QueuedInput& row) { return row.id == id; });
    if (entry == thread.queued.cend() || entry->fingerprint != fingerprint || !CanSteerEntry(*entry))
        return done({}, QStringLiteral("排队消息已变化或无法完整还原，请核对队列。"));
    auto op = std::make_shared<Steering>(Steering{current_, thread.activeTurn, permission_, project_, view_,
                                                *entry, std::move(done)});
    steering_.insert(current_, op);
    thread.posting = true;
    error_.clear();
    // queue/update retains clientUserMessageId. Freeze the selection, then
    // read every native page again before touching the chosen submission.
    ReadQueue(op->thread);
    Notify();
}

void SessionModule::Transfer(const std::shared_ptr<Steering>& op) {
    const auto thread = threads_.value(op->thread);
    const auto same = std::count_if(thread.queued.cbegin(), thread.queued.cend(), [&](const auto& entry) {
        return entry.id == op->entry.id && entry.fingerprint == op->entry.fingerprint;
    });
    if (same != 1 || op->cancelled || view_ != op->view || current_ != op->thread || project_ != op->project
        || permission_ != op->permission || !InputBound() || thread.activeTurn != op->turn || thread.status != "active"
        || !CanSteerEntry(op->entry) || !CheckRoot())
        return FinishSteer(op, QStringLiteral("排队消息、原回合或会话设置已变化，未撤回。"));
    if (!PrepareRecovery(*op)) return FinishSteer(op, recoveryWarning_);
    op->checking = false;
    // Native deletion takes the same lock as automatic dispatch. Only a
    // positive receipt establishes that the kernel did not consume the ID.
    Request("thread/queue/delete", {{"threadId", op->thread}, {"queuedSubmissionId", op->entry.id}},
        [this, op, before = thread.queueRequest](const QJsonObject& result, const QString& error) {
            if (steering_.value(op->thread) != op) return;
            op->deleted = error.isEmpty() && result["deleted"] == QJsonValue(true);
            const auto it = threads_.constFind(op->thread);
            if (it != threads_.cend() && it->queueRequest == before && adapter_->Ready()) ReadQueue(op->thread);
            if (!op->deleted)
                return FinishSteer(op, error.isEmpty() ? QStringLiteral("未确认撤回，消息可能已被内核处理。") : error,
                                   error.isEmpty() && result["deleted"] == QJsonValue(false)
                                       ? SteerResult::NotWithdrawn : SteerResult::Unconfirmed);
            auto record = recoveries_.value(op->thread).toObject();
            if (record.isEmpty()) return FinishSteer(op, QStringLiteral("原生回合已收到该消息，未重复引导。"));
            record["state"] = "withdrawn";
            if (!StoreRecovery(op->thread, record))
                return FinishSteer(op, QStringLiteral("已撤回，无法保存回执，未发送引导。"));
            const auto original = threads_.value(op->thread);
            if (op->cancelled || view_ != op->view || current_ != op->thread || project_ != op->project
                || permission_ != op->permission || !InputBound() || original.activeTurn != op->turn
                || original.status != "active" || !CanSteerEntry(op->entry) || !CheckRoot())
                return FinishSteer(op, QStringLiteral("消息已撤回，原回合或会话设置已变化，未发送引导。"));
            SubmitSteer(op);
        });
    Notify();
}

void SessionModule::SubmitSteer(const std::shared_ptr<Steering>& op) {
    Request("turn/steer", {{"threadId", op->thread}, {"expectedTurnId", op->turn},
                           {"clientUserMessageId", op->entry.message}, {"input", op->entry.input}},
        [this, op](const QJsonObject& result, const QString& error) {
            if (steering_.value(op->thread) != op) return;
            if (op->recorded) return FinishSteer(op, {});
            // The adapter maps RPC failures to a safe category. Never
            // persist transport errors, raw bodies or provider details.
            if (!error.isEmpty() && adapter_->Ready() && recoveries_.contains(op->thread)) {
                auto record = recoveries_.value(op->thread).toObject();
                record["refusal"] = error.left(256);
                StoreRecovery(op->thread, record);
                return FinishSteer(op, error);
            }
            if (!error.isEmpty() || result["turnId"] != op->turn)
                return FinishSteer(op, op->direct() ? QStringLiteral("引导结果未确认，请先核对原回合。")
                                                    : QStringLiteral("消息已撤回，引导结果未确认，请先核对原回合。"),
                                   SteerResult::Unconfirmed);
            // Acceptance puts the input in native memory. Wait for
            // its matching userMessage before clearing recovery.
            if (recoveries_.contains(op->thread)) acceptedSteers_.insert(op->thread);
            FinishSteer(op, {});
        });
}

void SessionModule::FinishSteer(const std::shared_ptr<Steering>& op, const QString& error, SteerResult result) {
    if (steering_.value(op->thread) != op) return;
    steering_.remove(op->thread);
    auto it = threads_.find(op->thread);
    if (it != threads_.end()) it->posting = false;
    QJsonObject draft;
    const auto row = recoveries_.value(op->thread).toObject();
    if (result == SteerResult::NotWithdrawn && !row.isEmpty()) StoreRecovery(op->thread, {});
    if (op->submission() && error.isEmpty()) {
        draft["clientUserMessageId"] = op->entry.message;
        if (!row.isEmpty()) StoreRecovery(op->thread, {});
    }
    if (!error.isEmpty() && (op->entry.id.isEmpty() || (result != SteerResult::NotWithdrawn && !op->checking && !row.isEmpty())))
        draft = {{"text", op->entry.text}, {"skills", op->entry.skills}};
    // A late transport failure may arrive after the user switched threads.
    // Acknowledge ownership only for this exact persisted submission.
    if (result == SteerResult::Unconfirmed
        && ((op->direct() && row["state"] == "direct" && row["turnId"] == op->turn)
            || (op->submission() && row["state"] == "submission")) && row["clientUserMessageId"] == op->entry.message
        && row["input"].toArray() == op->entry.input)
        draft["recoveryId"] = row["id"];
    if (op->submission() && !error.isEmpty() && current_ == op->thread) error_ = error;
    if (op->done) op->done(draft, error);
    Notify();
}

void SessionModule::Send(const QString& text, const QJsonArray& skills, ICodexAdapterModule::Reply done) {
    const auto reject = [&](const QString& reason) {
        if (done) done({{"text", text}, {"skills", skills}}, reason);
        Fail(reason);
    };
    if (!CanSend() || !CheckRoot()) return reject(QStringLiteral("请先核对会话权限、队列和待确认输入。"));
    QJsonArray input;
    if (const auto reason = Input(text, skills, input); !reason.isEmpty()) return reject(reason);
    const auto message = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QueuedInput entry(QJsonObject{{"clientUserMessageId", message}, {"input", input}});
    auto op = std::make_shared<Steering>(Steering{current_, {}, permission_, project_, view_,
                                                std::move(entry), std::move(done), false});
    steering_.insert(current_, op);
    auto& thread = threads_[current_];
    thread.posting = true;
    error_.clear();
    if (!PrepareRecovery(*op)) return FinishSteer(op, recoveryWarning_);
    // Acknowledgement, the native queue, and a delivered userMessage may
    // arrive in any order. Only the kernel dispatches this submission.
    Request("thread/queue/add", {{"threadId", op->thread}, {"clientUserMessageId", message}, {"input", input}},
        [this, op, before = thread.queueRequest](const QJsonObject& result, const QString& error) {
            if (steering_.value(op->thread) != op) return;
            const auto it = threads_.constFind(op->thread);
            if (it != threads_.cend() && it->queueRequest == before && adapter_->Ready()) ReadQueue(op->thread);
            const QueuedInput accepted(result["queuedSubmission"].toObject());
            if (op->recorded || (error.isEmpty() && !accepted.id.isEmpty() && op->entry.matches(accepted)))
                return FinishSteer(op, {});
            if (!error.isEmpty() && adapter_->Ready()) {
                StoreRecovery(op->thread, {});
                return FinishSteer(op, error);
            }
            FinishSteer(op, QStringLiteral("未确认原生队列是否已接收输入，请核对队列和会话。"),
                        SteerResult::Unconfirmed);
        });
    Notify();
}

void SessionModule::StartQueued(const QString& threadId, const QString& id, const QString& fingerprint) {
    QueueAction(threadId, id, fingerprint, true);
}

void SessionModule::RemoveQueued(const QString& threadId, const QString& id, const QString& fingerprint) {
    QueueAction(threadId, id, fingerprint, false);
}

void SessionModule::QueueAction(const QString& threadId, const QString& id, const QString& fingerprint, bool start) {
    const auto thread = threads_.value(current_);
    if (threadId != current_ || id.isEmpty() || fingerprint.isEmpty()
        || !(start ? CanStartQueued() : CanRemoveQueued()) || (start && thread.queued.first().id != id)
        || std::none_of(thread.queued.cbegin(), thread.queued.cend(), [&](const auto& row) {
            return row.id == id && row.fingerprint == fingerprint;
        })) return Fail(QStringLiteral("会话或待发消息已变化，请重新核对。"));
    if (!CheckRoot()) return;
    error_.clear();
    CheckQueueChange(start ? "thread/queue/start" : "thread/queue/delete",
                     {{"threadId", threadId}, {"queuedSubmissionId", id}},
                     [this, view = view_](QJsonObject, QString error) {
                         if (view == view_ && !error.isEmpty()) error_ = error;
                     });
}

void SessionModule::ReadQueue(const QString& id, const std::shared_ptr<QueuePage>& previous, QString cursor) {
    auto it = threads_.find(id);
    if (it == threads_.end() || it->child || !adapter_->Ready()) return;
    if (!previous) {
        it->queueReady = false;
        if (it->queueLoading) {
            // A notification supersedes the whole read, not just its current
            // page. Coalesce the burst into one fresh read from the beginning.
            it->queueDirty = true;
            return;
        }
        it->queueDirty = false;
        it->queueLoading = true;
        it->queueRequest = ++nextToken_;
    }
    QJsonObject params{{"threadId", id}, {"limit", 100}};
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/queue/list", params,
        [this, id, token = it->queueRequest, page = previous ? previous : std::make_shared<QueuePage>()]
        (const QJsonObject& result, const QString& error) {
            auto thread = threads_.find(id);
            const auto transfer = steering_.value(id);
            const auto change = queueChanges_.value(id);
            if (thread == threads_.end()) {
                if (change && change->checking) return FinishQueueChange(change, QStringLiteral("会话已切换，未修改待发消息。"));
                if (transfer && transfer->checking) FinishSteer(transfer, QStringLiteral("会话已变化，未撤回。"));
                return;
            }
            if (thread->queueRequest != token) {
                if (change && change->checking && change->view != view_)
                    return FinishQueueChange(change, QStringLiteral("会话已切换，未提交操作。"));
                if (transfer && transfer->checking && transfer->view != view_)
                    FinishSteer(transfer, QStringLiteral("会话已切换，未撤回。"));
                return;
            }
            thread->queueLoading = false;
            if (thread->queueDirty) return ReadQueue(id);
            const auto reject = [&] {
                const auto reason = error.isEmpty() ? QStringLiteral("内核队列状态未确认，请刷新会话。") : error;
                if (change && change->checking) return FinishQueueChange(change, reason);
                if (transfer && transfer->checking) return FinishSteer(transfer, reason);
                if (current_ != id) return;
                if (checkingQueue_) OpenFailure(reason, false);
                else Fail(reason);
            };
            if (!error.isEmpty() || !result["data"].isArray() || result["manualStart"] != QJsonValue(false))
                return reject();
            for (const auto& value : result["data"].toArray()) {
                const auto entry = value.toObject();
                const auto key = entry["id"].toString();
                if (key.isEmpty() || page->ids.contains(key) || !entry["input"].isArray()) return reject();
                page->ids.insert(key);
                page->rows.append(QueuedInput(entry));
            }
            if (!result["nextCursor"].isNull()) {
                const auto next = result["nextCursor"].toString();
                if (next.isEmpty() || page->cursors.contains(next)) return reject();
                thread->queueLoading = true;
                page->cursors.insert(next);
                return ReadQueue(id, page, next);
            }
            thread->queued = page->rows;
            QCryptographicHash hash(QCryptographicHash::Sha256);
            hash.addData(id.toUtf8());
            for (const auto& row : std::as_const(page->rows)) {
                if (transfer && !transfer->entry.id.isEmpty() && row.id == transfer->entry.id
                    && row.fingerprint != transfer->entry.fingerprint) transfer->cancelled = true;
                hash.addData(row.fingerprint.toLatin1());
            }
            thread->queueFingerprint = QString::fromLatin1(hash.result().toHex());
            thread->queueReady = true;
            if (change && change->checking) return ApplyQueueChange(change);
            if (transfer && transfer->checking) return Transfer(transfer);
            CheckSteerQueue(id, page->rows);
            if (id == current_ && checkingQueue_) {
                checkingQueue_ = false;
                return CheckedResume();
            }
            Notify();
        });
}

// A historical "interrupted" alone may be a synthesized status for an
// incomplete turn. Require our observed stop of the same native turn as
// well as a terminal timestamp before relying on Codex's cold idle guard.
void SessionModule::CheckInterruptedQueue() {
    const auto id = current_;
    const auto stopped = stoppedTurns_.value(id).toString();
    const auto message = QStringLiteral("无法核实待发消息的原授权或中断状态，请先撤回再重新打开。");
    const auto thread = threads_.value(id);
    if (stopped.isEmpty() || live_.contains(id) || thread.status != "notLoaded" || thread.busy()
        || !fullAccess_.contains(id) || !thread.projectRoot || permission_ != "danger-full-access")
        return OpenFailure(message, false);
    Request("thread/turns/list", {{"threadId", id}, {"limit", 1}, {"sortDirection", "desc"}, {"itemsView", "notLoaded"}},
        [this, id, stopped, message, view = view_, queue = thread.queueRequest](QJsonObject result, QString error) {
            if (view != view_ || id != current_) return;
            const auto turns = result["data"].toArray();
            const auto latest = turns.size() == 1 ? turns.first().toObject() : QJsonObject{};
            const auto root = threads_.value(id);
            if (!error.isEmpty() || root.goal.isUndefined() || root.activeGoal()
                || latest["id"] != stopped || latest["status"] != "interrupted"
                || latest["completedAt"].toInteger() <= 0 || stoppedTurns_.value(id) != stopped
                || !root.queueReady || root.queueRequest != queue || root.queued.isEmpty()
                || !VerifyProject(error)) return OpenFailure(message, false);
            Open(profile_, false, OpenStage::Interrupted);
        });
}

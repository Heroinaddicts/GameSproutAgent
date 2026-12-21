#include "SessionModule.h"

#include <QUuid>
#include <algorithm>
#include <utility>

SessionModule::QueuedInput::QueuedInput(const QJsonObject& entry)
    : id(entry["id"].toString()), message(entry["clientUserMessageId"].toString()) {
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
    // Steering does not expand skills into instructions mid-turn.
    if (recoverable && !text.trimmed().isEmpty()) input = parts;
}

bool SessionModule::CanSteerEntry(const QueuedInput& entry) const {
    QJsonArray checked;
    return !entry.input.isEmpty() && Input(entry.text, entry.skills, checked).isEmpty();
}

QJsonArray SessionModule::QueueRows(const Thread& thread) const {
    const bool active = CanSteer();
    QJsonArray rows;
    for (const auto& entry : thread.queued)
        rows.append(QJsonObject{{"id", entry.id}, {"text", entry.text}, {"skills", entry.skills},
                                {"canSteer", active && CanSteerEntry(entry)}});
    return rows;
}

void SessionModule::SteerQueued(const QString& id, ICodexAdapterModule::Reply done) {
    if (!done) return;
    if (!CanSteer() || id.isEmpty() || !CheckRoot())
        return done({}, QStringLiteral("请核对活动回合与当前队列。"));
    auto& thread = threads_[current_];
    const auto entry = std::find_if(thread.queued.cbegin(), thread.queued.cend(),
        [&](const QueuedInput& row) { return row.id == id; });
    if (entry == thread.queued.cend() || !CanSteerEntry(*entry))
        return done({}, QStringLiteral("排队消息已变化或无法完整还原，请核对队列。"));
    auto op = std::make_shared<Steering>(Steering{current_, thread.activeTurn, permission_, project_, view_,
                                                *entry, std::move(done)});
    steering_.insert(current_, op);
    thread.posting = true;
    error_.clear();
    // Native deletion takes the same lock as automatic dispatch. Only a
    // positive receipt establishes that the kernel did not consume the ID.
    Request("thread/queue/delete", {{"threadId", op->thread}, {"queuedSubmissionId", id}},
        [this, op, before = thread.queueRequest](const QJsonObject& result, const QString& error) {
            if (steering_.value(op->thread) != op) return;
            op->deleted = error.isEmpty() && result["deleted"] == QJsonValue(true);
            const auto it = threads_.constFind(op->thread);
            if (it != threads_.cend() && it->queueRequest == before && adapter_->Ready()) ReadQueue(op->thread);
            if (!op->deleted)
                return FinishSteer(op, error.isEmpty() ? QStringLiteral("未确认撤回，消息可能已被内核处理。") : error);
            const auto original = threads_.value(op->thread);
            if (op->cancelled || view_ != op->view || current_ != op->thread || project_ != op->project
                || permission_ != op->permission || !InputBound() || original.activeTurn != op->turn
                || original.status != "active" || !CanSteerEntry(op->entry) || !CheckRoot())
                return FinishSteer(op, QStringLiteral("消息已撤回，原回合或会话设置已变化，未发送引导。"));
            Request("turn/steer", {{"threadId", op->thread}, {"expectedTurnId", op->turn},
                                  {"clientUserMessageId", op->entry.message}, {"input", op->entry.input}},
                [this, op](const QJsonObject& result, const QString& error) {
                    if (!error.isEmpty() || result["turnId"] != op->turn)
                        return FinishSteer(op, QStringLiteral("消息已撤回，引导结果未确认，请先核对原回合。"));
                    FinishSteer(op, {});
                });
        });
    Notify();
}

void SessionModule::FinishSteer(const std::shared_ptr<Steering>& op, const QString& error) {
    if (steering_.value(op->thread) != op) return;
    steering_.remove(op->thread);
    auto it = threads_.find(op->thread);
    if (it != threads_.end()) it->posting = false;
    QJsonObject draft;
    if (!error.isEmpty() && op->deleted)
        draft = {{"text", op->entry.text}, {"skills", op->entry.skills}};
    op->done(draft, error);
    Notify();
}

void SessionModule::Enqueue(const QString& text, const QJsonArray& skills) {
    if (!CanQueue()) return Fail(QStringLiteral("当前无法添加排队消息。"));
    if (!CheckRoot()) return;
    QJsonArray input;
    if (const auto reason = Input(text, skills, input); !reason.isEmpty()) return Fail(reason);
    EditQueue(input, {});
}

void SessionModule::RemoveQueued(const QString& id) {
    const auto thread = threads_.value(current_);
    if (CanRemoveQueued() && !id.isEmpty()) {
        for (const auto& row : thread.queued)
            if (row.id == id) {
                if (CheckRoot()) EditQueue({}, id);
                return;
            }
    }
    Fail(QStringLiteral("请核对当前会话的排队消息。"));
}

void SessionModule::EditQueue(const QJsonArray& input, const QString& submission) {
    const auto id = current_;
    const bool add = submission.isEmpty();
    QJsonObject params{{"threadId", id}};
    if (add) {
        params["clientUserMessageId"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
        params["input"] = input;
    } else params["queuedSubmissionId"] = submission;
    auto& thread = threads_[id];
    thread.posting = true;
    error_.clear();
    Request(add ? "thread/queue/add" : "thread/queue/delete", params,
        [this, id, add, message = params.value("clientUserMessageId"), before = thread.queueRequest]
        (const QJsonObject& result, const QString& error) {
            const auto entry = result["queuedSubmission"].toObject();
            const bool confirmed = add ? !entry["id"].toString().isEmpty() && entry["clientUserMessageId"] == message
                                       : result["deleted"].toBool();
            if (confirmed && add && error.isEmpty() && !removed_.contains(id)) ++receipts_[id];
            auto it = threads_.find(id);
            if (it == threads_.end()) return;
            it->posting = false;
            if (current_ == id && (!error.isEmpty() || !confirmed))
                error_ = error.isEmpty() ? QStringLiteral("排队操作未确认，请核对内核队列。") : error;
            // A changed notification can precede the reply. Never locally
            // append, start or retry a submission, including on lost replies.
            if (it->queueRequest == before && adapter_->Ready()) ReadQueue(id);
            Notify();
        });
    Notify();
}

void SessionModule::ReadQueue(const QString& id, const std::shared_ptr<QueuePage>& previous, QString cursor) {
    auto it = threads_.find(id);
    if (it == threads_.end() || it->child || !adapter_->Ready()) return;
    if (!previous) {
        it->queueReady = false;
        it->queueRequest = ++nextToken_;
    }
    QJsonObject params{{"threadId", id}, {"limit", 100}};
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/queue/list", params,
        [this, id, token = it->queueRequest, page = previous ? previous : std::make_shared<QueuePage>()]
        (const QJsonObject& result, const QString& error) {
            auto thread = threads_.find(id);
            if (thread == threads_.end() || thread->queueRequest != token) return;
            const auto reject = [&] {
                if (current_ != id) return;
                const auto reason = error.isEmpty() ? QStringLiteral("内核队列状态未确认，请刷新会话。") : error;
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
                const QueuedInput row(entry);
                if (const auto op = steering_.value(id); op && row.id == op->entry.id
                    && (row.message != op->entry.message || row.input != op->entry.input))
                    op->cancelled = true;
                page->rows.append(row);
            }
            if (!result["nextCursor"].isNull()) {
                const auto next = result["nextCursor"].toString();
                if (next.isEmpty() || page->cursors.contains(next)) return reject();
                page->cursors.insert(next);
                return ReadQueue(id, page, next);
            }
            thread->queued = page->rows;
            thread->queueReady = true;
            if (id == current_ && checkingQueue_) {
                checkingQueue_ = false;
                if (!page->rows.isEmpty())
                    return OpenFailure(QStringLiteral("无法核实已加载会话的权限，请先撤回排队消息再重新打开。"), false);
                if (!CheckRoot()) { opening_ = false; return Notify(); }
                return Open(profile_, false, OpenStage::QueueChecked);
            }
            Notify();
        });
}

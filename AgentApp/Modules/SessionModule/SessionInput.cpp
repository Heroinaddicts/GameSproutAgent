#include "SessionModule.h"

#include <QUuid>

namespace {
QJsonArray textInput(const QString& text) {
    return {QJsonObject{{"type", "text"}, {"text", text}}};
}
}

void SessionModule::Steer(const QString& text) {
    if (!CanSteer() || text.trimmed().isEmpty())
        return Fail(QStringLiteral("请在活动回合中输入补充消息。"));
    if (!CheckRoot()) return;
    const auto id = current_;
    const auto turn = threads_.value(id).activeTurn;
    threads_[id].posting = true;
    error_.clear();
    Request("turn/steer", {{"threadId", id}, {"expectedTurnId", turn}, {"input", textInput(text)}},
        [this, id, turn](const QJsonObject& result, const QString& error) {
            if (error.isEmpty() && result["turnId"] == turn && !removed_.contains(id)) ++receipts_[id];
            auto it = threads_.find(id);
            if (it == threads_.end()) return;
            it->posting = false;
            if (current_ == id && (!error.isEmpty() || result["turnId"] != turn))
                return Fail(error.isEmpty() ? QStringLiteral("内核未确认补充消息的回合，请核对历史。") : error);
            // Only native userMessage items enter the transcript.
            Notify();
        });
    Notify();
}

void SessionModule::Enqueue(const QString& text) {
    if (!CanQueue() || text.trimmed().isEmpty()) return Fail(QStringLiteral("当前无法添加排队消息。"));
    if (CheckRoot()) EditQueue(text, {});
}

void SessionModule::RemoveQueued(const QString& id) {
    const auto thread = threads_.value(current_);
    if (CanRemoveQueued() && !id.isEmpty()) {
        for (const auto& row : thread.queued)
            if (row.toObject()["id"] == id) {
                if (CheckRoot()) EditQueue({}, id);
                return;
            }
    }
    Fail(QStringLiteral("请核对当前会话的排队消息。"));
}

void SessionModule::EditQueue(const QString& text, const QString& submission) {
    const auto id = current_;
    const bool add = submission.isEmpty();
    QJsonObject params{{"threadId", id}};
    if (add) {
        params["clientUserMessageId"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
        params["input"] = textInput(text);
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
                QStringList text;
                for (const auto& part : entry["input"].toArray()) {
                    const auto input = part.toObject();
                    if (input["type"] == "text") text.append(input["text"].toString());
                }
                page->rows.append(QJsonObject{{"id", key}, {"text", text.join('\n')}});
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

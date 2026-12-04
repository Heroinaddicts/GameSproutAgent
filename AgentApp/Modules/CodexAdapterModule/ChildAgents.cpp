#include "CodexAdapterModule.h"
#include "Delegation.h"
#include "TaskReceipt.h"

#include <QJsonDocument>
#include <algorithm>

void CodexAdapterModule::Delegate(const ProjectToolCall& parent, IToolRunModule::Completion done) {
    QString error;
    const auto specs = Delegation::Parse(parent.arguments, error);
    if (!error.isEmpty()) { done(false, error); return; }
    const auto key = Delegation::Identity(parent);
    auto existing = batches_.find(key);
    if (existing != batches_.end()) {
        if (existing->parent.arguments != parent.arguments) {
            done(false, QStringLiteral("重复派单的内容已改变。"));
        } else existing->replies.append(std::move(done));
        return;
    }
    // A retry after the original HTTP response was lost must only read its previous results.
    // Validate the whole batch first, so changing its size cannot append a child to an old call.
    QList<AgentTaskRecord> prior;
    const auto prefix = parent.callId + '/';
    for (const auto& task : tasks_->Records(parent.sessionId)) {
        if (task.parentThreadId == parent.threadId && task.parentTurnId == parent.turnId &&
            task.callId.startsWith(prefix)) prior.append(task);
    }
    if (!prior.isEmpty()) {
        if (prior.size() != specs.size()) {
            done(false, QStringLiteral("历史派单的数量不匹配或已中断。不会再次启动子任务。"));
            return;
        }
        for (qsizetype i = 0; i < specs.size(); ++i) {
            const auto slot = prefix + QString::number(i);
            const auto old = std::find_if(prior.cbegin(),prior.cend(),[&](const auto& r) { return r.callId == slot; });
            if (old == prior.cend() || old->spec != specs[i]) {
                done(false, QStringLiteral("重复派单的任务与历史记录不符。"));
                return;
            }
        }
    }
    batches_.insert(key, {parent, {std::move(done)}, QList<QJsonObject>(specs.size()), specs.size()});
    for (qsizetype i = 0; i < specs.size(); ++i) {
        auto owner = parent;
        owner.callId += '/' + QString::number(i);
        AgentTaskRecord task;
        AgentRunRecord run;
        bool created = false;
        if (!tasks_->Create(owner, specs[i], task, created, error) || !runs_->Begin(task, run, error)) {
            ReturnChild(key, i, {{"status","failed"}, {"result",error}});
            continue;
        }
        if (!created) {
            const auto saved = run.receipt.isEmpty() ? QJsonObject{{"task_id",task.id}, {"status",run.status},
                {"legacy_result",run.result.left(256)}} : run.receipt;
            ReturnChild(key, i, saved);
            continue;
        }
        children_.insert(task.id, {task,run.id,key,i});
        const auto parentWindow = budgets_->Snapshot(parent.sessionId).effectiveTokens;
        const auto share = (parentWindow > 0 ? parentWindow : 8192) / (2 * int(specs.size()));
        children_[task.id].receiptLimit = std::clamp(std::min(share,task.spec.budgetTokens/4),1024,4096);
        const auto ownerSession = sessions_.constFind(parent.sessionId);
        if (!ready_ || ownerSession == sessions_.cend() || ownerSession->interrupting || ownerSession->turnId != parent.turnId) {
            EndChild(task.id,"cancelled",QStringLiteral("主回合在派单期间已结束。"));
            continue;
        }
        const auto parentMode = ownerSession->mode;
        const auto roots = ownerSession->roots;
        if (!budgets_->SetTarget(task.id, task.spec.budgetTokens, error)) {
            EndChild(task.id,"failed",error);
            continue;
        }
        // A fresh Codex thread receives only this assignment. No parent transcript is forked.
        if (children_.contains(task.id)) Open(task.id, roots, {}, parentMode);
    }
}

void CodexAdapterModule::ChildActivity(const QString& id, const QString& status, const QString& activity) {
    const auto child = children_.constFind(id);
    const auto session = sessions_.constFind(id);
    if (child == children_.cend() || session == sessions_.cend() || (child->stopping && status != "stopping")) return;
    QString error;
    if (!runs_->Update(child->runId,session->threadId,session->turnId,status,activity,error))
        qWarning().noquote() << error;
}

void CodexAdapterModule::ChildEvent(const CodexChatEvent& event) {
    const auto id = event.sessionId;
    auto child = children_.find(id);
    if (child == children_.end()) return;
    switch (event.kind) {
    case CodexChatEvent::Snapshot: {
        if (child->stopping) { EndChild(id,"cancelled",QStringLiteral("任务在开始推理前已停止。")); return; }
        const auto prompt = Delegation::Prompt(child->task.spec);
        ChildActivity(id,"starting",QStringLiteral("子线程已就绪"));
        child = children_.find(id);
        if (child != children_.end() && !child->stopping) {
            const auto session = sessions_.value(id);
            Send(id, prompt, session.mode, session.roots);
        }
        break;
    }
    case CodexChatEvent::TurnStarted:
        child->turnId = event.turnId;
        if (child->stopping) Interrupt(id);
        else ChildActivity(id,"running",QStringLiteral("正在处理任务"));
        break;
    case CodexChatEvent::AssistantMessage:
        child->answer = event.text;
        break;
    case CodexChatEvent::TurnFinished: {
        if (event.text == "interrupted") {
            QString rejection;
            if (!child->stopping) {
                const auto commands = approvals_->Records(child->task.sessionId);
                for (auto it = commands.crbegin(); it != commands.crend(); ++it) {
                    if (!it->native || it->threadId != event.threadId || it->turnId != event.turnId) continue;
                    if (it->kind == "autoReview" && (it->status == "denied" || it->status == "timedOut")) {
                        rejection = it->status == "denied" ? QStringLiteral("自动审核拒绝了此次操作。")
                                                           : QStringLiteral("自动审核超时。");
                        break;
                    }
                    if (it->status != "denied") continue;
                    const auto& decisions = it->approvalHistory;
                    if (std::any_of(decisions.cbegin(), decisions.cend(), [](const QJsonValue& prompt) {
                        return prompt.toObject()["decision"] == "decline";
                    })) {
                        rejection = QStringLiteral("用户拒绝执行命令。");
                        break;
                    }
                    rejection = QStringLiteral("此次操作未获准。");
                }
            }
            if (!rejection.isEmpty()) EndChild(id,"failed",rejection);
            else EndChild(id,"cancelled",QStringLiteral("子任务已停止。"));
            return;
        }
        EndChild(id,"completed",{});
        break;
    }
    case CodexChatEvent::Failure:
        EndChild(id,"failed",event.text);
        break;
    case CodexChatEvent::InterruptFailed: {
        child->stopping = false;
        QString error;
        if (!runs_->StopFailed(child->runId,event.text,error)) qWarning().noquote() << error;
        break;
    }
    case CodexChatEvent::UserMessage:
        break;
    }
}

void CodexAdapterModule::EndChild(const QString& id, QString status, QString result) {
    auto it = children_.find(id);
    if (it == children_.end()) return;
    const Child child = it.value();
    children_.erase(it);
    const auto session = sessions_.take(id);
    if (!session.threadId.isEmpty()) {
        CloseReviewerRoute(id, session);
        sessionByThread_.remove(session.threadId);
        if (ready_) Request("thread/unsubscribe", {{"threadId",session.threadId}}, {});
    }
    toolServer_->Forget(id);
    QString error;
    auto receipt = TaskReceipt::Build(child.task,session.threadId,child.turnId,status,child.answer,result,
                tools_->Records(child.task.sessionId),approvals_->Records(child.task.sessionId),child.receiptLimit);
    if (!runs_->Finish(child.runId,receipt.status,receipt.text,error,receipt.json)) {
        receipt.json = {{"task_id",id}, {"status","failed"}, {"message",QStringLiteral("无法保存子任务结果：") + error.left(128)}};
    }
    ReturnChild(child.batch,child.index,receipt.json);
}

void CodexAdapterModule::ReturnChild(const QByteArray& key, qsizetype index, const QJsonObject& result) {
    auto batch = batches_.find(key);
    if (batch == batches_.end() || !batch->results[index].isEmpty()) return;
    batch->results[index] = result;
    if (--batch->remaining != 0) return;
    QJsonArray results;
    for (const auto& entry : batch->results) results.append(entry);
    const auto replies = std::move(batch->replies);
    batches_.erase(batch);
    const auto text = QString::fromUtf8(QJsonDocument(results).toJson(QJsonDocument::Compact));
    for (const auto& reply : replies) reply(true,text);
}

void CodexAdapterModule::InterruptTask(const QString& owner, const QString& id) {
    auto child = children_.find(id);
    if (child == children_.end() || child->task.sessionId != owner || child->stopping) return;
    child->stopping = true;
    ChildActivity(id,"stopping",QStringLiteral("正在停止子任务"));
    const auto s = sessions_.value(id);
    if (!s.turnId.isEmpty()) Interrupt(id);
    // An accepted turn may not yet have produced turn/started. Interrupt once its id arrives.
    else if (!s.startingTurn) EndChild(id,"cancelled",QStringLiteral("任务在启动前已停止。"));
}

void CodexAdapterModule::StopBatch(const ProjectToolCall& parent) {
    const auto key = Delegation::Identity(parent);
    for (const auto& id : children_.keys()) {
        if (children_.value(id).batch == key) InterruptTask(parent.sessionId,id);
    }
}

void CodexAdapterModule::StopOwnedChildren(const QString& owner, const QString& turn) {
    for (const auto& id : children_.keys()) {
        const auto task = children_.value(id).task;
        if (task.sessionId == owner && task.parentTurnId == turn) InterruptTask(owner,id);
    }
}

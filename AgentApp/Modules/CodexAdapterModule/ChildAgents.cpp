#include "CodexAdapterModule.h"
#include "Delegation.h"
#include "TaskReceipt.h"
#include "ModelServiceError.h"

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
    // A retry can reattach unsubmitted slots, and otherwise only reads previous results.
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
    const auto turnKey = qMakePair(parent.sessionId, parent.turnId);
    if (!delegating_.contains(turnKey)) {
        delegating_.insert(turnKey, {});
        const bool canYield = CanYieldParent(parent.sessionId, parent.turnId);
        if (canYield && !execution_->Yield(parent.sessionId, parent.turnId)) {
            delegating_.remove(turnKey);
            const auto batch = batches_.take(key);
            for (const auto& reply : batch.replies) reply(false, QStringLiteral("父回合未取得项目执行位置，无法委派。"));
            return;
        }
        delegating_[turnKey].yielded = canYield;
    }
    for (qsizetype i = 0; i < specs.size(); ++i) {
        auto owner = parent;
        owner.callId += '/' + QString::number(i);
        AgentTaskRecord task;
        AgentRunRecord run;
        bool created = false;
        if (!tasks_->Create(owner, specs[i], task, created, error) || !runs_->Begin(task, run, error)) {
            ReturnChild(key, i, {{"status","failed"}, {"result",modelServiceErrorText(error)}});
            continue;
        }
        if (!run.AwaitingLaunch()) {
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
        if (!budgets_->SetTarget(task.id, task.spec.budgetTokens, error, ChildContextRole(task.spec.kind))) {
            EndChild(task.id,"failed",error);
            continue;
        }
        if (!children_.contains(task.id)) continue;
        const auto project = ProductSession(parent.sessionId).projectId;
        const auto id = task.id;
        if (!execution_->Acquire(project, parent.sessionId, id, {}, [this,id] { StartChild(id); },
                [this,id] { EndChild(id, "cancelled", QStringLiteral("子任务已退出项目队列。")); }))
            EndChild(id, "failed", QStringLiteral("子任务无法加入项目执行队列。"));
    }
}

void CodexAdapterModule::StartChild(const QString& id) {
    auto child = children_.find(id);
    if (child == children_.end() || child->launched || child->stopping) return;
    const auto owner = child->task.sessionId;
    const auto parent = sessions_.value(owner);
    if (!ready_ || parent.turnId != child->task.parentTurnId || parent.interrupting || parent.output.guarded) {
        EndChild(id, "cancelled", QStringLiteral("父回合已结束"));
        return;
    }
    child->launched = true;
    QString error;
    if (!runs_->Update(child->runId, {}, {}, "starting", QStringLiteral("正在创建子 Agent"), error)) {
        EndChild(id, "failed", error);
        return;
    }
    // A temporary grant on a collaboration turn does not flow to its children.
    const auto configured = ProductSession(owner);
    const auto mode = parent.mode == AgentApprovalMode::AutoReview && configured.approvalMode == AgentApprovalMode::Ask
                    ? AgentApprovalMode::Ask : parent.mode;
    if (children_.contains(id)) Open(id, parent.roots, {}, mode);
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
        if (!runs_->StopFailed(child->runId,modelServiceErrorText(event.text),error)) qWarning().noquote() << modelServiceErrorText(error);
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
    // On transport loss the execution journal must reconcile submitted turns with Codex.
    if (ready_) execution_->Release(id, child.turnId);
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
        receipt.json = {{"task_id",id}, {"status","failed"}, {"message",QStringLiteral("无法保存子任务结果：") + modelServiceErrorText(error).left(128)}};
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

bool CodexAdapterModule::HasChildBatch(const QString& owner, const QString& turn) const {
    return std::any_of(batches_.cbegin(), batches_.cend(), [&](const auto& batch) {
        return batch.parent.sessionId == owner && batch.parent.turnId == turn;
    });
}

bool CodexAdapterModule::CanYieldParent(const QString& owner, const QString& turn) const {
    const auto session = sessions_.constFind(owner);
    if (session == sessions_.cend() || session->turnId != turn || !session->patchChanges.isEmpty()) return false;
    const auto thread = session->threadId;
    if (HasNativeApproval(owner,thread,turn)) return false;
    for (const auto& record : tools_->Records(owner)) {
        if (record.call.threadId == thread && record.call.turnId == turn && record.status == "running") return false;
    }
    return std::none_of(nativeItems_.cbegin(), nativeItems_.cend(), [&](const auto& item) {
        return item.item.threadId == thread && item.item.turnId == turn;
    });
}

void CodexAdapterModule::WithParentPermit(const QString& owner, const QString& turn, std::function<void()> ready) {
    const auto session = sessions_.constFind(owner);
    if (!ready_ || session == sessions_.cend() || session->turnId != turn) return;
    auto held = delegating_.find({owner,turn});
    if (held == delegating_.end()) {
        ready();
        return;
    }
    held->replies.append(std::move(ready));
    ResumeDelegation(owner, turn);
}

void CodexAdapterModule::ResumeDelegation(const QString& owner, const QString& turn) {
    const auto key = qMakePair(owner, turn);
    auto held = delegating_.find(key);
    if (held == delegating_.end() || held->resuming || sessions_.value(owner).interrupting) return;
    // Keep the parent's position until ordinary tools it already started have actually finished.
    if (!held->yielded) {
        if (!CanYieldParent(owner,turn) || !execution_->Yield(owner,turn)) return;
        held->yielded = true;
    }
    if (HasChildBatch(owner, turn)) return;
    held->resuming = true;
    if (!execution_->Reacquire(owner, turn, [this,key,owner,turn] {
        auto group = delegating_.find(key);
        if (group == delegating_.end()) return;
        group->resuming = false;
        const auto session = sessions_.constFind(owner);
        if (!ready_ || session == sessions_.cend() || session->turnId != turn) {
            delegating_.erase(group);
            return;
        }
        // Another tool call from the same inference can arrive while the parent is in FIFO.
        if (session->interrupting || HasChildBatch(owner, turn)) {
            execution_->Yield(owner, turn);
            return;
        }
        const auto replies = std::move(group->replies);
        delegating_.erase(group);
        for (const auto& reply : replies) WithParentPermit(owner, turn, reply);
    })) delegating_.remove(key);
}

void CodexAdapterModule::InterruptTask(const QString& owner, const QString& id) {
    auto child = children_.find(id);
    if (child == children_.end()) {
        for (const auto& run : runs_->Records(owner)) {
            if (run.taskId == id && run.AwaitingLaunch()) {
                CancelDetachedChild(run, QStringLiteral("任务在启动前已停止。"));
                break;
            }
        }
        return;
    }
    if (child->task.sessionId != owner || child->stopping) return;
    child->stopping = true;
    if (!child->launched) {
        EndChild(id,"cancelled",QStringLiteral("任务在启动前已停止。"));
        return;
    }
    ChildActivity(id,"stopping",QStringLiteral("正在停止子任务"));
    const auto s = sessions_.value(id);
    if (!s.turnId.isEmpty()) Interrupt(id);
    // An accepted turn may not yet have produced turn/started. Interrupt once its id arrives.
    else if (!s.startingTurn) EndChild(id,"cancelled",QStringLiteral("任务在启动前已停止。"));
}

void CodexAdapterModule::DisconnectChildren(const QString& cause) {
    // Responders belong to the lost connection. A retry must authenticate the original
    // thread, turn, call ID and batch contents again before any queued slot can start.
    delegating_.clear();
    batches_.clear();
    for (const auto& id : children_.keys()) {
        const auto child = children_.value(id);
        if (child.stopping || child.launched) {
            EndChild(id, "interrupted", cause);
        } else {
            children_.remove(id);
            execution_->Release(id, {});
        }
    }
}

void CodexAdapterModule::CancelDetachedChild(const AgentRunRecord& run, const QString& cause) {
    QString error;
    const QJsonObject receipt{{"task_id",run.taskId},{"status","cancelled"},{"message",cause}};
    if (!runs_->Finish(run.id, "cancelled", cause, error, receipt)) qWarning().noquote() << error;
}

void CodexAdapterModule::CancelDetachedChildren(const QString& owner, const QString& thread, const QSet<QString>& ended) {
    if (ended.isEmpty()) return;
    QHash<QString,AgentRunRecord> queued;
    for (const auto& run : runs_->Records(owner))
        if (run.parentThreadId == thread && run.AwaitingLaunch() && !children_.contains(run.taskId)) queued.insert(run.taskId,run);
    if (queued.isEmpty()) return;
    for (const auto& task : tasks_->Records(owner))
        if (queued.contains(task.id) && ended.contains(task.parentTurnId))
            CancelDetachedChild(queued.value(task.id), QStringLiteral("父回合已结束，排队的子任务已取消。"));
}

void CodexAdapterModule::StopBatch(const ProjectToolCall& parent) {
    const auto key = Delegation::Identity(parent);
    for (const auto& id : children_.keys()) {
        if (children_.value(id).batch == key) InterruptTask(parent.sessionId,id);
    }
}

void CodexAdapterModule::StopOwnedChildren(const QString& owner, const QString& turn) {
    if (sessions_.value(owner).turnId != turn) {
        toolServer_->ForgetTurn(owner, turn);
        delegating_.remove({owner,turn});
        for (auto it = batches_.begin(); it != batches_.end();) {
            if (it->parent.sessionId == owner && it->parent.turnId == turn) it = batches_.erase(it);
            else ++it;
        }
    }
    for (const auto& id : children_.keys()) {
        const auto task = children_.value(id).task;
        if (task.sessionId == owner && task.parentTurnId == turn) InterruptTask(owner,id);
    }
    CancelDetachedChildren(owner, sessions_.value(owner).threadId, {turn});
}

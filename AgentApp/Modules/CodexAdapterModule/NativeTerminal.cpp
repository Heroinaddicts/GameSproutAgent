#include "CodexAdapterModule.h"
#include "NativeApproval.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>

namespace {
QByteArray itemKey(const QString& thread, const QString& turn, const QString& item) {
    return QJsonDocument(QJsonArray{thread, turn, item}).toJson(QJsonDocument::Compact);
}

QString boundedOutput(const QString& text) {
    constexpr qsizetype limit = 64 * 1024;
    if (text.size() <= limit) return text;
    return QStringLiteral("〔较早的终端输出已截断〕\n") + text.right(limit);
}
}

QByteArray CodexAdapterModule::NativeRpcKey(const QJsonValue& id) {
    return QJsonDocument(QJsonArray{id}).toJson(QJsonDocument::Compact);
}

bool CodexAdapterModule::NativeRequest(const QString& method, const QJsonValue& id, const QJsonObject& params) {
    if (method != "item/commandExecution/requestApproval" && method != "item/fileChange/requestApproval" &&
        method != "item/permissions/requestApproval") return false;
    const auto thread = params["threadId"].toString();
    const auto turn = params["turnId"].toString();
    const auto itemId = params["itemId"].toString();
    const auto sessionKey = sessionByThread_.value(thread);
    const auto session = sessions_.constFind(sessionKey);
    const auto child = children_.constFind(sessionKey);
    const bool isChild = child != children_.cend();
    const auto changes = session == sessions_.cend() ? QJsonArray{} : session->patchChanges.value(itemId);
    const auto offer = NativeApproval::describe(method, params, changes);
    if (!ready_ || session == sessions_.cend() || thread.isEmpty() || turn.isEmpty() || itemId.isEmpty() ||
        session->threadId != thread || session->turnId != turn || session->interrupting || offer.action.isEmpty() ||
        !CanUseTerminal(sessionKey,*session) || (isChild && child->stopping)) {
        Write({{"id",id},{"result",offer.reply("cancel")}});
        return true;
    }

    const auto owner = isChild ? child->task.sessionId : sessionKey;
    const auto reported = params["cwd"].toString(session->roots.first());
    const auto logical = session->workspace.logical(reported,true);
    if (logical.isEmpty() && (session->workspace.mapped() || QDir::fromNativeSeparators(reported).startsWith("//"))) {
        Write({{"id",id},{"result",offer.reply("cancel")}});
        return true;
    }
    const NativeCommandItem item{owner,thread,turn,itemId,offer.action,logical.isEmpty() ? reported : logical,offer.kind};
    const auto key = NativeRpcKey(id);
    if (nativePrompts_.contains(key)) return true;
    nativePrompts_.insert(key, {thread,turn,{}});
    const auto generation = connectionGeneration_;
    const auto approval = params["approvalId"].toString(QString::number(generation) + ":rpc:" + QString::fromUtf8(key));
    if (isChild) ChildActivity(sessionKey,"waiting_approval",QStringLiteral("等待批准 ") + offer.action);
    const auto reply = [this,id,key,sessionKey,thread,turn,itemId,generation,offer,changes](const QString& decision) {
            if (!ready_ || generation != connectionGeneration_ || !nativePrompts_.remove(key)) return;
            const auto session = sessions_.constFind(sessionKey);
            const auto child = children_.constFind(sessionKey);
            const bool current = session != sessions_.cend() && session->threadId == thread && session->turnId == turn &&
                !session->interrupting && CanUseTerminal(sessionKey,*session) &&
                session->workspace.current(*projects_,ProductSession(ExecutionOwner(sessionKey))) &&
                (child == children_.cend() || !child->stopping) &&
                (offer.kind != "fileChange" || session->patchChanges.value(itemId) == changes);
            Write({{"id",id},{"result",offer.reply(decision == "accept" && !current ? QStringLiteral("cancel") : decision)}});
            ResumeDelegation(sessionKey,turn);
    };
    const auto promptId = approvals_->RequestNativeApproval(item,approval,offer.reason,
        [this,key,sessionKey,generation,reply](const QString& decision) {
            if (generation != connectionGeneration_ || !nativePrompts_.contains(key)) return;
            const auto live = sessions_.constFind(sessionKey);
            if (decision != "accept" || live == sessions_.cend() || !live->workspace.mapped()) return reply(decision);
            // A mapping may have been replaced while the user was deciding.
            workspaceChecks_.Post([expected=live->workspace,owner=ProductSession(ExecutionOwner(sessionKey))] {
                const auto checked = NativeWorkspace::check(expected.project,owner,true);
                return checked.error.isEmpty() && checked.roots == expected.roots &&
                       checked.driveIdentities == expected.driveIdentities;
            }, [reply](bool valid) { reply(valid ? QStringLiteral("accept") : QStringLiteral("cancel")); });
        });
    const auto pending = nativePrompts_.find(key);
    if (pending != nativePrompts_.end()) pending->id = promptId;
    return true;
}

void CodexAdapterModule::NativeFileEvent(const QString& sessionKey,const QString& thread,const QString& turn,
                                         const QJsonObject& raw,bool completed) {
    const auto id = raw["id"].toString();
    auto session = sessions_.find(sessionKey);
    if (id.isEmpty() || turn.isEmpty() || session == sessions_.end() || session->threadId != thread) return;
    const auto changes = raw["changes"].toArray();
    if (!completed) {
        if (session->turnId == turn) session->patchChanges.insert(id,changes);
        return;
    }
    if (session->turnId == turn) session->patchChanges.remove(id);
    const auto child = children_.constFind(sessionKey);
    const auto owner = child == children_.cend() ? sessionKey : child->task.sessionId;
    NativeCommandItem item{owner,thread,turn,id,NativeApproval::patchTargets(changes),session->roots.first(),"fileChange"};
    const auto status = raw["status"].toString();
    approvals_->ObserveNative(item, status == "declined" ? "denied" : status);
}

void CodexAdapterModule::NativeCommandEvent(const QString& sessionKey,const QString& thread,const QString& turn,
                                             const QJsonObject& raw,bool completed) {
    const auto id = raw["id"].toString();
    const auto session = sessions_.constFind(sessionKey);
    if (session == sessions_.cend() || session->threadId != thread || turn.isEmpty() || id.isEmpty()) return;
    const auto child = children_.constFind(sessionKey);
    const bool isChild = child != children_.cend();
    const auto owner = isChild ? child->task.sessionId : sessionKey;
    const auto key = itemKey(thread,turn,id);
    const auto cwd = raw["cwd"].toString();
    const auto logical = session->workspace.logical(cwd,true);
    const NativeCommandItem item{owner,thread,turn,id,raw["command"].toString(),logical.isEmpty() ? cwd : logical};
    const bool current = session->turnId == turn;
    if (!completed) {
        if (!current) return;
        auto& capture = nativeItems_[key];
        capture.item = item;
        approvals_->ObserveNative(item,"running",capture.output);
        if (isChild) ChildActivity(sessionKey,"running",item.command);
        return;
    }
    const auto captured = nativeItems_.take(key);
    const auto aggregate = raw["aggregatedOutput"].toString();
    const QString output = aggregate.isEmpty() ? captured.output : boundedOutput(aggregate);
    const auto exit = raw["exitCode"];
    const auto code = exit.isDouble() ? std::optional<int>(exit.toInt()) : std::nullopt;
    auto status = raw["status"].toString();
    if (status == "declined") status = "denied";
    if (status == "completed" && code && *code != 0) status = "failed";
    if (status == "completed" && !code) status = "unknown";
    if (status != "completed" && status != "failed" && status != "denied") status = "unknown";
    if (captured.terminated && status == "failed") status = "cancelled";
    auto stop = nativeStops_.find(key);
    if (status == "failed" && stop != nativeStops_.end())
        *stop = {item,output,code};
    else
        approvals_->ObserveNative(item,status,output,code);
    if (isChild && current) ChildActivity(sessionKey,"running",QStringLiteral("终端已返回 ") + item.command);
}

void CodexAdapterModule::NativeOutput(const QString& sessionKey,const QString& thread,const QString& turn,
                                     const QJsonObject& params) {
    if (sessionByThread_.value(thread) != sessionKey) return;
    const auto it = nativeItems_.find(itemKey(thread,turn,params["itemId"].toString()));
    if (it == nativeItems_.end()) return;
    it->output = boundedOutput(it->output + params["delta"].toString());
    const auto data = *it;
    approvals_->ObserveNative(data.item,"running",data.output);
}

void CodexAdapterModule::StopNativeCommands(const QString& thread, const QString& turn,
                                           QSet<QString> items, const QString& cursor) {
    QJsonObject params{{"threadId",thread},{"limit",100}};
    if (!cursor.isEmpty()) params["cursor"] = cursor;
    Request("thread/backgroundTerminals/list",params,
        [this,thread,turn,items = std::move(items)](const QJsonObject& result, const QString& error) mutable {
            if (!error.isEmpty()) {
                qWarning().noquote() << "Cannot locate native terminals:" << error;
                return;
            }
            // A thread may retain terminals from previous turns. Only stop items active in the interrupted turn.
            for (const auto entry : result["data"].toArray()) {
                const auto terminal = entry.toObject();
                const auto item = terminal["itemId"].toString();
                const auto process = terminal["processId"].toString();
                if (process.isEmpty() || !items.remove(item)) continue;
                const auto key = itemKey(thread,turn,item);
                if (nativeStops_.contains(key)) continue;
                nativeStops_.insert(key,{});
                Request("thread/backgroundTerminals/terminate",{{"threadId",thread},{"processId",process}},
                    [this,key](const QJsonObject& response,const QString& error) {
                        if (!error.isEmpty()) qWarning().noquote() << "Cannot stop native terminal:" << error;
                        FinishNativeStop(key,response["terminated"].toBool());
                    });
            }
            const auto next = result["nextCursor"].toString();
            if (!items.isEmpty() && !next.isEmpty()) StopNativeCommands(thread,turn,std::move(items),next);
        });
}

void CodexAdapterModule::FinishNativeStop(const QByteArray& key,bool terminated) {
    // Codex can report the process exit before or after replying to terminate.
    const auto stop = nativeStops_.take(key);
    if (!stop.failedItem.itemId.isEmpty()) {
        approvals_->ObserveNative(stop.failedItem,terminated ? "cancelled" : "failed",stop.output,stop.code);
    } else if (auto it = nativeItems_.find(key); it != nativeItems_.end()) {
        it->terminated = terminated;
    }
}

void CodexAdapterModule::ForgetNativeTurn(const QString& thread,const QString& turn) {
    for (auto it = nativeItems_.begin(); it != nativeItems_.end();) {
        if (it->item.threadId == thread && it->item.turnId == turn) it = nativeItems_.erase(it);
        else ++it;
    }
    for (auto it = nativePrompts_.begin(); it != nativePrompts_.end();) {
        if (it->thread == thread && it->turn == turn) it = nativePrompts_.erase(it);
        else ++it;
    }
}

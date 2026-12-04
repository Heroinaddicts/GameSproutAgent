#include "CodexAdapterModule.h"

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
    if (method == "item/permissions/requestApproval") {
        Write({{"id",id},{"result",QJsonObject{{"permissions",QJsonObject{}},{"scope","turn"}}}});
        return true;
    }
    if (method == "item/fileChange/requestApproval") {
        Write({{"id",id},{"result",QJsonObject{{"decision","decline"}}}});
        return true;
    }
    if (method != "item/commandExecution/requestApproval") return false;
    const auto thread = params["threadId"].toString();
    const auto turn = params["turnId"].toString();
    const auto itemId = params["itemId"].toString();
    const auto sessionKey = sessionByThread_.value(thread);
    const auto session = sessions_.constFind(sessionKey);
    const auto child = children_.constFind(sessionKey);
    const bool isChild = child != children_.cend();
    const auto kind = params["kind"].toString("command");
    const auto decisions = params["availableDecisions"].toArray();
    const auto network = params["networkApprovalContext"].toObject();
    auto command = params["command"].toString();
    if (command.isEmpty() && !network.isEmpty()) command = QStringLiteral("访问网络目标 %1").arg(network["host"].toString());
    if (!ready_ || session == sessions_.cend() || thread.isEmpty() || turn.isEmpty() || itemId.isEmpty() ||
        session->threadId != thread || session->turnId != turn || session->interrupting || command.isEmpty() ||
        (isChild && (child->task.spec.kind != "test" || child->stopping)) ||
        (kind != "command" && kind != "humanCommand" && kind != "writeStdin") ||
        (params.contains("availableDecisions") && !decisions.contains("accept"))) {
        Write({{"id",id},{"result",QJsonObject{{"decision","cancel"}}}});
        return true;
    }

    const auto owner = isChild ? child->task.sessionId : sessionKey;
    const NativeCommandItem item{owner,thread,turn,itemId,command,params["cwd"].toString(session->cwd)};
    const auto key = NativeRpcKey(id);
    if (nativePrompts_.contains(key)) return true;
    nativePrompts_.insert(key, {thread,turn,{}});
    const auto generation = connectionGeneration_;
    const auto approval = params["approvalId"].toString(QString::number(generation) + ":rpc:" + QString::fromUtf8(key));
    QStringList details;
    if (kind == "writeStdin") details << QStringLiteral("向已有终端发送输入。");
    else if (kind == "humanCommand") details << QStringLiteral("Codex 请求人工确认此命令。");
    if (const auto reason = params["reason"].toString(); !reason.isEmpty()) details << reason;
    for (const auto& field : {QStringLiteral("networkApprovalContext"), QStringLiteral("additionalPermissions")}) {
        if (params[field].isObject()) {
            const auto description = field == "additionalPermissions" ? QStringLiteral("额外权限") : QStringLiteral("网络目标");
            details << description + " " + QString::fromUtf8(QJsonDocument(params[field].toObject()).toJson(QJsonDocument::Compact));
        }
    }
    if (isChild) ChildActivity(sessionKey,"waiting_approval",QStringLiteral("等待批准 ") + command);
    const auto promptId = approvals_->RequestNativeApproval(item,approval,details.join('\n'),
        [this,id,key,sessionKey,thread,turn,generation,decisions](const QString& decision) {
            if (!ready_ || generation != connectionGeneration_ || !nativePrompts_.remove(key)) return;
            const auto session = sessions_.constFind(sessionKey);
            const auto child = children_.constFind(sessionKey);
            const bool current = session != sessions_.cend() && session->threadId == thread && session->turnId == turn &&
                !session->interrupting && (child == children_.cend() || (!child->stopping && child->task.spec.kind == "test"));
            auto answer = decision;
            if ((decision == "accept" && !current) || (decision == "decline" && !decisions.isEmpty() && !decisions.contains("decline")))
                answer = "cancel";
            Write({{"id",id},{"result",QJsonObject{{"decision",answer}}}});
        });
    const auto pending = nativePrompts_.find(key);
    if (pending != nativePrompts_.end()) pending->id = promptId;
    return true;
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
    const NativeCommandItem item{owner,thread,turn,id,raw["command"].toString(),raw["cwd"].toString()};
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

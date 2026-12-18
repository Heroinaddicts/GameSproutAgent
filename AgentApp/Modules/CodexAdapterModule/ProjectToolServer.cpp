#include "CodexAdapterModule.h"
#include "CollaborationTools.h"
#include "IIsolatedCommand.h"
#include <QJsonDocument>
#include <QPointer>
#include <algorithm>

static bool validPublicNote(const QJsonValue& value) {
    if (value.isUndefined()) return true;
    const auto note = value.toString();
    return value.isString() && note.size() <= DocumentLimits::NoteUnits && note.isValidUtf16() && !note.contains(QChar::Null);
}

QJsonArray NativeProjectTools::Definitions(const QJsonArray& tools) {
    QJsonArray functions;
    QSet<QString> names;
    for (const auto& definition : tools) {
        const auto spec = definition.toObject();
        const auto name = spec.value("name").toString();
        auto schema = spec.value("inputSchema").toObject();
        if (name.isEmpty() || names.contains(name) || schema.isEmpty()) return {};
        names.insert(name);
        auto properties = schema.value("properties").toObject();
        if (name == "export_command") {
            auto path = properties.value("path").toObject();
            path["description"] = "Bare filename only. The host selects this turn's output directory.";
            properties["path"] = path;
        } else {
            if (name == "run_project_command")
                properties["root"] = QJsonObject{{"type","string"},{"description","Exact workspace_labels entry. Defaults to the first assigned directory."}};
            properties["public_note"] = QJsonObject{{"type","string"},{"maxLength",DocumentLimits::NoteUnits},
                {"description","Optional short user-visible activity note in the user's language. Describe intent only. "
                               "Do not include file contents, commands, results or private data."}};
        }
        schema["properties"] = properties;
        functions.append(QJsonObject{{"type","function"},{"name",name},{"description",spec.value("description")},
                                     {"inputSchema",schema}});
    }
    return functions;
}

bool CodexAdapterModule::NativeToolAllowed(const ProjectToolCall& call, const Session& live) const {
    const auto& actor = call.sessionId;
    if (!ready_ || actor.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty() ||
        sessionByThread_.value(call.threadId) != actor || live.threadId != call.threadId || live.turnId != call.turnId ||
        live.opening || live.startingTurn || live.interrupting || live.verifying || !live.bindingError.isEmpty() ||
        live.isolatedDynamicTools != IsNativeReview(actor)) return false;
    return live.isolatedDynamicTools ? NativeChildToolAllowed(call) : ProjectToolAllowed(actor,live,call.name);
}

void CodexAdapterModule::ReplyNativeTool(const QJsonValue& id, bool ok, const QString& text) {
    const QJsonArray content{QJsonObject{{"type","inputText"},{"text",text}}};
    Write({{"id",id},{"result",QJsonObject{{"contentItems",content},{"success",ok}}}});
}

void CodexAdapterModule::NativeToolCall(const QJsonValue& id, const QJsonObject& params) {
    if (!ready_ || (!id.isDouble() && !id.isString())) return;
    const auto thread = params["threadId"].toString();
    const auto actor = sessionByThread_.value(thread);
    const auto turn = params["turnId"].toString();
    const auto name = params["tool"].toString();
    const auto callId = params["callId"].toString();
    const auto args = params["arguments"].toObject();
    ProjectToolCall call{actor,thread,turn,callId,{},name,args};
    auto live = sessions_.find(actor);
    if (live == sessions_.end() || callId.trimmed().isEmpty() || live->dynamicCalls.contains(callId) ||
        (!params["namespace"].isUndefined() && !params["namespace"].isNull()) || !params["arguments"].isObject() ||
        std::none_of(projectTools_.cbegin(),projectTools_.cend(),[&name](const QJsonValue& spec) {
            return spec.toObject().value("name") == name;
        }) || !NativeToolAllowed(call,*live)) {
        ReplyNativeTool(id,false,QStringLiteral("原生工具未授权、身份无效或调用编号重复，未执行。"));
        return;
    }
    live->dynamicCalls.insert(callId);
    const bool section = name == "create_file" && args["part"].isDouble() && args["final"].isBool() &&
        args["path"].toString().startsWith("@output/") && args["content"].isString();
    const auto limit = section ? DocumentLimits::PartCallBytes : DocumentLimits::CallBytes;
    const auto bytes = QJsonDocument(params).toJson(QJsonDocument::Compact).size();
    if (bytes > limit) {
        auto error = QStringLiteral("请求正文为 %1 字节，含 JSON 转义和元数据最多 %2 字节。未执行工具，请缩小请求。")
                         .arg(bytes).arg(limit);
        if (IIsolatedCommand::IsFileWrite(name) &&
            ProjectToolAllowed(actor,*live,"ticket_stage_text"))
            error += QStringLiteral("用 ticket_stage_text 分段保存正文，最后用 draft_id 提交。");
        ReplyNativeTool(id,false,error);
        return;
    }
    if (!validPublicNote(args["public_note"])) {
        ReplyNativeTool(id,false,QStringLiteral("public_note 需要不超过 %1 个字符的简短说明。").arg(DocumentLimits::NoteUnits));
        return;
    }

    const auto key = NativeRpcKey(id);
    const auto generation = connectionGeneration_;
    const auto owner = ExecutionOwner(actor);
    const bool child = live->isolatedDynamicTools;
    // Freeze the host binding before waiting for cold receipts or the workspace queue.
    if (live->isolatedExecutor && IIsolatedCommand::IsTool(name)) {
        call.ticketNumber = live->activeTicket;
        call.ticketRevision = live->activeRevision;
    }
    // Keep the original child identity here. DispatchTool assigns the product
    // session only to the executor's copy of the call.
    if (child) nativeChildren_.find(actor)->calls.insert(callId,name);
    call.cancelled = std::make_shared<std::atomic_bool>(false);
    nativeToolRequests_.insert(key,call);
    auto reply = [this,key,id,child,cancelled=call.cancelled,generation,
                  transport=QPointer<CodexTransport>(transport_.get())]
                 (bool ok, const QString& text) {
        if (!transport || !ready_ || generation != connectionGeneration_) return;
        const auto pending = nativeToolRequests_.constFind(key);
        if (pending == nativeToolRequests_.cend() || pending->cancelled != cancelled) return;
        const auto request = nativeToolRequests_.take(key);
        if (child) {
            if (cancelled->load() || !CurrentNativeChild(request.sessionId,request.threadId,request.turnId))
                return ReplyNativeTool(id,false,QStringLiteral("临时任务已停止或授权已改变。"));
            nativeChildren_.find(request.sessionId)->returned.insert(request.callId);
        }
        ReplyNativeTool(id,ok,text);
    };
    // Inbox and receipt-only actions need no workspace index. All other calls
    // retain their original turn and cancellation token through cold recovery.
    if (name == "delegate_tasks" || (name != "ticket_workflow" && CollaborationTools::IsTool(name) &&
        args["action"] != "deliver")) {
        DispatchTool(std::move(call),std::move(reply));
        return;
    }
    tools_->WhenReady(owner,[this,generation,call=std::move(call),reply=std::move(reply)]() mutable {
        if (call.cancelled->load()) return reply(false,QStringLiteral("调用已取消，未执行项目操作。"));
        if (generation != connectionGeneration_) return;
        DispatchTool(std::move(call),std::move(reply));
    });
}

void CodexAdapterModule::ResolveNativeTool(const QJsonObject& params) {
    const auto key = NativeRpcKey(params["requestId"]);
    const auto pending = nativeToolRequests_.constFind(key);
    if (pending == nativeToolRequests_.cend() || params["threadId"] != pending->threadId) return;
    const auto call = nativeToolRequests_.take(key);
    call.cancelled->store(true);
    if (call.name == "delegate_tasks") StopBatch(call);
    else CancelQueuedWorkspaceCalls(call.sessionId,call.turnId,call.callId);
}

void CodexAdapterModule::ForgetNativeTools(const QString& thread, const QString& turn) {
    for (auto it = nativeToolRequests_.begin(); it != nativeToolRequests_.end();) {
        if ((!thread.isEmpty() && it->threadId != thread) || (!turn.isEmpty() && it->turnId != turn)) {
            ++it;
            continue;
        }
        it->cancelled->store(true);
        it = nativeToolRequests_.erase(it);
    }
}

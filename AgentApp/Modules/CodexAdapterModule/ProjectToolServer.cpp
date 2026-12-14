#include "ProjectToolServer.h"
#include "CollaborationTools.h"
#include "IIsolatedCommand.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QTcpServer>
#include <QUuid>

#include <memory>
#include <algorithm>

namespace {
using Status = QHttpServerResponder::StatusCode;
constexpr qsizetype MaxCallBytes = 64 * 1024;
// A JSON-escaped UTF-16 unit can take six bytes, plus the MCP envelope.
constexpr qsizetype MaxSectionBytes = 256 * 1024;
bool projectEdit(const QString& name) {
    return name == "create_file" || name == "edit_file" || name == "export_command";
}

void reply(QHttpServerResponder& responder, const QJsonValue& id, const QJsonObject& result) {
    responder.write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}));
}
}

bool ProjectToolServer::Start(QJsonArray definitions, Dispatch dispatch, Cancel cancel,
                              std::function<bool(const QString&, const QString&)> toolAvailable) {
    for (const auto definition : definitions) {
        const auto spec = definition.toObject();
        auto schema = spec.value("inputSchema").toObject();
        auto properties = schema.value("properties").toObject();
        if (spec.value("name") == "export_command") {
            auto path = properties.value("path").toObject();
            path["description"] = "Bare filename only. The host selects this turn's output directory.";
            properties["path"] = path;
        } else {
            if (spec.value("name") == "run_project_command")
                properties["root"] = QJsonObject{{"type","string"},{"description","Optional assigned directory label. Defaults to the first assigned directory."}};
            properties["public_note"] = QJsonObject{{"type", "string"}, {"maxLength", 240},
                {"description", "Optional user-visible activity note in the user's language: what action you are taking and its purpose. Keep it short."}};
        }
        schema["properties"] = properties;
        tools_.append(QJsonObject{{"name", spec.value("name")}, {"description", spec.value("description")},
                                  {"inputSchema", schema},
                                  {"annotations", QJsonObject{{"readOnlyHint", spec.value("name") != "delegate_tasks" &&
                                                                             spec.value("name") != "collaboration_request" &&
                                                                             spec.value("name") != "ticket_workflow" &&
                                                                             spec.value("name") != "run_isolated_command" &&
                                                                             spec.value("name") != "run_project_command" &&
                                                                             !projectEdit(spec.value("name").toString()) &&
                                                                             spec.value("name") != "ticket_stage_text" &&
                                                                             spec.value("name") != "ticket_create_file" &&
                                                                             spec.value("name") != "ticket_apply_patch" &&
                                                                             spec.value("name") != "ticket_build"},
                                                             {"openWorldHint", false}}}});
    }
    dispatch_ = std::move(dispatch);
    cancel_ = std::move(cancel);
    toolAvailable_ = std::move(toolAvailable);
    auto config = http_.configuration();
    // Allow one bounded overflow band so a caller gets actionable feedback
    // instead of a dropped HTTP connection. Ordinary calls still have a 64 KiB limit.
    config.setMaximumBodySize(MaxSectionBytes + MaxCallBytes);
    http_.setConfiguration(config);
    http_.route("/mcp", [this](const QHttpServerRequest& request, QHttpServerResponder& responder) {
        Handle(request, responder);
    });
    auto* tcp = new QTcpServer(&http_);
    if (!tcp->listen(QHostAddress::LocalHost, 0) || !http_.bind(tcp)) return false;
    port_ = tcp->serverPort();
    return true;
}

void ProjectToolServer::ForgetTurn(const QString& sessionId, const QString& turnId) {
    for (auto it = pendingCommands_.begin(); it != pendingCommands_.end();) {
        if (it->sessionId == sessionId && it->turnId == turnId) it = pendingCommands_.erase(it);
        else ++it;
    }
}

QJsonObject ProjectToolServer::ConfigFor(const QString& sessionId, const QString& role) {
    const auto token = "Bearer " + QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1();
    Access access{token};
    for (const auto value : tools_) {
        const auto name = value.toObject().value("name").toString();
        if (name == "run_project_command" && role != "main" && role != "test") continue;
        if (role != "main" && (projectEdit(name) || name == "delegate_tasks" || IIsolatedCommand::IsTool(name) || CollaborationTools::IsTool(name))) continue;
        access.tools.append(value);
    }
    tokens_.insert(sessionId, access);
    const QJsonObject headers{{"Authorization", QString::fromLatin1(token)}, {"X-GameSprout-Session", sessionId}};
    return {{"url", QStringLiteral("http://127.0.0.1:%1/mcp").arg(port_)}, {"http_headers", headers},
            {"required", true}, {"supports_parallel_tool_calls", false}, {"tool_timeout_sec", 86400},
            {"default_tools_approval_mode", "approve"}};
}

void ProjectToolServer::Handle(const QHttpServerRequest& request, QHttpServerResponder& responder) {
    const auto session = QString::fromLatin1(request.value("x-gamesprout-session"));
    const auto credential = tokens_.constFind(session);
    if (credential == tokens_.cend() || credential->token != request.value("authorization")) {
        responder.write(Status::Forbidden);
        return;
    }
    if (request.method() != QHttpServerRequest::Method::Post) {
        responder.write(Status::MethodNotAllowed);
        return;
    }
    const auto message = QJsonDocument::fromJson(request.body()).object();
    const auto method = message.value("method").toString();
    if (message.value("jsonrpc") != "2.0" || method.isEmpty()) {
        responder.write(Status::BadRequest);
        return;
    }
    const auto id = message.value("id");
    const auto params = message.value("params").toObject();
    const auto section = params.value("arguments").toObject();
    const bool documentSection = method == "tools/call" && params.value("name") == "create_file" &&
        section.value("part").isDouble() && section.value("final").isBool() &&
        section.value("path").toString().startsWith("@output/") && section.value("content").isString();
    const auto byteLimit = documentSection ? MaxSectionBytes : MaxCallBytes;
    if (request.body().size() > byteLimit) {
        const auto name = params.value("name").toString();
        QString reason = QStringLiteral("请求正文为 %1 字节，含 JSON 转义和元数据最多 %2 字节。未执行工具，请缩小请求。")
                             .arg(request.body().size()).arg(byteLimit);
        if (method == "tools/call" && !id.isUndefined()) {
            if ((name == "ticket_create_file" || name == "ticket_apply_patch" || name == "ticket_stage_text")
                && toolAvailable_(session, "ticket_stage_text"))
                reason += QStringLiteral("用 ticket_stage_text 分段保存正文，每段建议不超过 4096 字符，最后用 draft_id 提交。");
            const QJsonArray content{QJsonObject{{"type","text"},{"text",reason}}};
            reply(responder,id,{{"isError",true},{"content",content}});
        } else {
            responder.write(Status::BadRequest);
        }
        return;
    }
    const auto pendingKey = [&session, &credential](const QJsonValue& requestId) {
        return QJsonDocument(QJsonArray{session, QString::fromLatin1(credential->token), requestId}).toJson(QJsonDocument::Compact);
    };
    if (id.isUndefined()) {
        if (method == "notifications/cancelled") {
            const auto call = pendingCommands_.take(pendingKey(params.value("requestId")));
            if (call.cancelled) call.cancelled->store(true);
            if (!call.callId.isEmpty()) cancel_(call);
        }
        responder.write(Status::Accepted);
        return;
    }
    if (method == "initialize") {
        reply(responder, id, {{"protocolVersion", "2025-06-18"}, {"capabilities", QJsonObject{{"tools", QJsonObject{}}}},
                              {"serverInfo", QJsonObject{{"name", "gamesprout_project"}, {"version", "1"}}}});
    } else if (method == "tools/list") {
        QJsonArray available;
        for (const auto value : credential->tools) {
            if (toolAvailable_(session, value.toObject()["name"].toString()))
                available.append(value);
        }
        reply(responder, id, {{"tools", available}});
    } else if (method == "ping") {
        reply(responder, id, {});
    } else if (method == "tools/call") {
        const auto arguments = params.value("arguments");
        const auto name = params.value("name").toString();
        if (name.isEmpty() || (!arguments.isUndefined() && !arguments.isObject())) {
            const QJsonObject error{{"code", -32602}, {"message", "Expected a tool name and object arguments"}};
            responder.write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"error", error}}));
            return;
        }
        if (!toolAvailable_(session,name) ||
            std::none_of(credential->tools.begin(), credential->tools.end(), [&name](const QJsonValue& tool) {
                return tool.toObject()["name"] == name;
            })) {
            const QJsonObject error{{"code", -32602}, {"message", "Tool unavailable for this agent"}};
            responder.write(QJsonDocument(QJsonObject{{"jsonrpc","2.0"},{"id",id},{"error",error}}));
            return;
        }
        // _meta 由本机 Codex 填充。项目根目录只从适配器绑定的会话取得。
        const auto meta = params.value("_meta").toObject();
        const auto turn = meta.value("x-codex-turn-metadata").toObject();
        ProjectToolCall call{session, meta.value("threadId").toString(), turn.value("turn_id").toString(),
                             meta.value("callId").toString(), {}, name, arguments.toObject()};
        const auto key = pendingKey(id);
        if (pendingCommands_.contains(key)) { responder.write(Status::Conflict); return; }
        const auto cancelled = std::make_shared<std::atomic_bool>(false);
        call.cancelled = cancelled;
        pendingCommands_.insert(key, call);
        auto response = std::make_shared<QHttpServerResponder>(std::move(responder));
        dispatch_(std::move(call), [this, response, id, key, cancelled](bool ok, const QString& text) {
            if (pendingCommands_.value(key).cancelled == cancelled) pendingCommands_.remove(key);
            const QJsonArray content{QJsonObject{{"type", "text"}, {"text", text}}};
            reply(*response, id, {{"content", content}, {"isError", !ok}});
        });
    } else {
        const QJsonObject error{{"code", -32601}, {"message", "Unknown MCP method"}};
        responder.write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"error", error}}));
    }
}

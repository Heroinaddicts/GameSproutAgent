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
        properties["public_note"] = QJsonObject{{"type", "string"}, {"maxLength", 240},
            {"description", "Optional user-visible activity note in the user's language: what action you are taking and its purpose. Keep it short."}};
        schema["properties"] = properties;
        tools_.append(QJsonObject{{"name", spec.value("name")}, {"description", spec.value("description")},
                                  {"inputSchema", schema},
                                  {"annotations", QJsonObject{{"readOnlyHint", spec.value("name") != "delegate_tasks" &&
                                                                             spec.value("name") != "collaboration_request" &&
                                                                             spec.value("name") != "run_isolated_command" &&
                                                                             spec.value("name") != "ticket_create_file" &&
                                                                             spec.value("name") != "ticket_apply_patch" &&
                                                                             spec.value("name") != "ticket_build"},
                                                             {"openWorldHint", false}}}});
    }
    dispatch_ = std::move(dispatch);
    cancel_ = std::move(cancel);
    toolAvailable_ = std::move(toolAvailable);
    auto config = http_.configuration();
    config.setMaximumBodySize(64 * 1024);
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
        if (role != "main" && (name == "delegate_tasks" || IIsolatedCommand::IsTool(name) || CollaborationTools::IsTool(name))) continue;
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
    const auto pendingKey = [&session, &credential](const QJsonValue& requestId) {
        return QJsonDocument(QJsonArray{session, QString::fromLatin1(credential->token), requestId}).toJson(QJsonDocument::Compact);
    };
    if (id.isUndefined()) {
        if (method == "notifications/cancelled") {
            const auto call = pendingCommands_.take(pendingKey(params.value("requestId")));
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
        QByteArray key;
        if (name == "delegate_tasks" || IIsolatedCommand::IsFileQuery(name)) {
            key = pendingKey(id);
            if (pendingCommands_.contains(key)) { responder.write(Status::Conflict); return; }
            pendingCommands_.insert(key, call);
        }
        auto response = std::make_shared<QHttpServerResponder>(std::move(responder));
        dispatch_(std::move(call), [this, response, id, key](bool ok, const QString& text) {
            if (!key.isEmpty()) pendingCommands_.remove(key);
            const QJsonArray content{QJsonObject{{"type", "text"}, {"text", text}}};
            reply(*response, id, {{"content", content}, {"isError", !ok}});
        });
    } else {
        const QJsonObject error{{"code", -32601}, {"message", "Unknown MCP method"}};
        responder.write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"error", error}}));
    }
}

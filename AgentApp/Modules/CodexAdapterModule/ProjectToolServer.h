#pragma once

#include "IToolRunModule.h"

#include <QHash>
#include <QHttpServer>

// Codex 的新建和恢复协议都接受 MCP 配置。仅在这个客户端进程内提供只读项目工具。
class ProjectToolServer {
public:
    using Dispatch = std::function<void(ProjectToolCall, IToolRunModule::Completion)>;
    bool Start(QJsonArray definitions, Dispatch dispatch);
    QJsonObject ConfigFor(const QString& sessionId);
    void InvalidateSessions() { tokens_.clear(); }

private:
    void Handle(const QHttpServerRequest& request, QHttpServerResponder& responder);

    QHttpServer http_;
    quint16 port_ = 0;
    QJsonArray tools_;
    QHash<QString, QByteArray> tokens_;
    Dispatch dispatch_;
};

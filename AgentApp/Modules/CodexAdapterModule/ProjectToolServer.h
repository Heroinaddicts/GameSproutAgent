#pragma once

#include "IToolRunModule.h"

#include <QHash>
#include <QHttpServer>

// Codex 的新建和恢复协议都接入同一本机 MCP，调用归属经会话凭据和回合标识核验。
class ProjectToolServer {
public:
    using Dispatch = std::function<void(ProjectToolCall, IToolRunModule::Completion)>;
    using Cancel = std::function<void(const ProjectToolCall&)>;
    bool Start(QJsonArray definitions, Dispatch dispatch, Cancel cancel);
    QJsonObject ConfigFor(const QString& sessionId, const QString& role);
    void Forget(const QString& sessionId) { tokens_.remove(sessionId); }
    void ForgetTurn(const QString& sessionId, const QString& turnId);
    void InvalidateSessions() { tokens_.clear(); pendingCommands_.clear(); }

private:
    void Handle(const QHttpServerRequest& request, QHttpServerResponder& responder);

    QHttpServer http_;
    quint16 port_ = 0;
    QJsonArray tools_;
    struct Access { QByteArray token; QJsonArray tools; };
    QHash<QString, Access> tokens_;
    QHash<QByteArray, ProjectToolCall> pendingCommands_;
    Dispatch dispatch_;
    Cancel cancel_;
};

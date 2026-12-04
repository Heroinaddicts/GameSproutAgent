#pragma once

#include "IToolRunModule.h"
#include <QStringList>
#include <optional>

struct ProjectCommandRecord {
    QString requestId, sessionId, threadId, turnId, callId;
    QString cwd, reason, status, output;
    QStringList command;
    qint64 startedMs = 0;
    std::optional<int> exitCode;
    bool native = false;
    bool nativeFinal = false;
    QJsonObject approvalHistory;
    QString kind = QStringLiteral("command");
    QString targetItemId, riskLevel; // For an automatic review, callId identifies the review itself.
};

struct NativeCommandItem {
    QString sessionId, threadId, turnId, itemId, command, cwd;
    QString kind = QStringLiteral("command");
};

struct NativeApprovalReview {
    NativeCommandItem item;
    QString targetItemId, status, riskLevel, rationale;
    qint64 startedMs = 0;
};

class IApprovalModule : public AgentApp::IAgentModule {
public:
    using Start = std::function<void(const ProjectCommandRecord&)>;
    virtual QList<ProjectCommandRecord> Records(const QString& sessionId) const = 0;
    virtual bool Decide(const QString& sessionId, const QString& requestId, bool allow, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;

    // 只有对应项目、回合和调用 ID 的一次批准能触发 Start。
    virtual void Submit(const ProjectToolCall& call, const QStringList& command, const QString& reason,
                        Start start, IToolRunModule::Completion reply) = 0;
    virtual void Output(const QString& requestId, const QString& output) = 0;
    virtual void Finish(const QString& requestId, std::optional<int> exitCode, const QString& error) = 0;
    virtual void StopFailed(const QString& requestId, const QString& error) = 0;
    // 返回需要发送 command/exec/terminate 的运行 ID。断线时撤销待批请求并标记状态未知的执行。
    virtual QStringList Cancel(const QString& sessionId, const QString& turnId, bool disconnected,
                               const QString& callId = {}, const QString& threadId = {}) = 0;

    // A Codex item can have several human approval requests. Pending() identifies these
    // requests individually. Records() also retains each automated review by its own ID.
    virtual QList<ProjectCommandRecord> Pending(const QString& sessionId) const = 0;
    using NativeDecision = std::function<void(const QString& decision)>;
    virtual QString RequestNativeApproval(const NativeCommandItem& item, const QString& approvalId,
                                          const QString& reason, NativeDecision reply) = 0;
    virtual void ResolveNativeApproval(const QString& promptId) = 0;
    virtual void ObserveNative(const NativeCommandItem& item, const QString& status, const QString& output = {},
                               std::optional<int> exitCode = {}) = 0;
    virtual void EndNativeTurn(const QString& sessionId, const QString& threadId, const QString& turnId) = 0;
    virtual void ObserveAutoReview(const NativeApprovalReview& review) = 0;
};

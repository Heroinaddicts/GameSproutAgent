#pragma once

#include "AgentLauncherApi.h"
#include <QJsonObject>
#include <QStringList>
#include <optional>

struct ProjectCommandRecord {
    QString requestId, sessionId, threadId, turnId, callId;
    QString cwd, reason, status, output;
    QStringList command;
    qint64 startedMs = 0;
    std::optional<int> exitCode;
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
    virtual QList<ProjectCommandRecord> Records(const QString& sessionId) const = 0;
    virtual bool Decide(const QString& sessionId, const QString& requestId, bool allow, QString& error) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;

    // 撤销指定原生请求。适配器负责发送原生中断，断线时未确认的结果保持未知。
    virtual void Cancel(const QString& sessionId, const QString& turnId, bool disconnected,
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

#pragma once

#include "IAgentHistory.h"
#include "ICodexAdapterModule.h"
#include "ModelServiceError.h"
#include "NativeHistory.h"

#include <QSet>

namespace NativeTurnOutcome {

inline bool validIdentity(const QString& value) {
    static const QRegularExpression identity(QStringLiteral(R"(\A[A-Za-z0-9_.:/-]{1,128}\z)"));
    return identity.match(value).hasMatch();
}

inline void appendFailure(QVector<CodexChatMessage>& messages, const QJsonObject& turn) {
    const auto id = turn.value("id").toString();
    if (id.trimmed().isEmpty() || turn.value("status") != "failed") return;
    messages.append(CodexChatMessage{id + "/turn_failure", QStringLiteral("turn_failure"),
        turnFailureText(turn.value("error").toObject().value("message").toString())});
}

// The app-server preserves the relay's structured message but can drop its
// sibling HTTP error code. Only project known categories, never diagnostic text.
inline QJsonObject cause(const QJsonObject& error) {
    static const QRegularExpression identifier(QStringLiteral(R"(\A[A-Za-z][A-Za-z0-9_]{0,63}\z)"));
    const auto info = error.value("codexErrorInfo");
    const auto details = info.toObject();
    const auto kind = details.size() == 1 ? details.constBegin().key() : info.toString();
    const auto nativeStatus = details.value(kind).toObject().value("httpStatusCode").toInt();
    int status = 0;
    const auto raw = error.value("message").toString();
    const auto body = raw.mid(ModelServiceDiagnostic::prefix(raw,&status).size()).trimmed();
    const auto fields = body.startsWith(u'{') ? ModelServiceDiagnostic::fields(body) : QJsonObject{};
    const auto code = fields.value("code").toString();
    const auto phase = fields.value("phase").toString();
    const auto delivery = fields.value("delivery").toString();
    QJsonObject result{{"phase","unknown"},{"delivery","unknown"},
                       {"code",identifier.match(kind).hasMatch() ? kind : QStringLiteral("unknown")},
                       {"reason",QStringLiteral("原生回合失败，具体阶段及请求送达情况未确认。")}};
    if (nativeStatus >= 100 && nativeStatus <= 599) result["http_status"] = nativeStatus;
    else if (status) result["http_status"] = status;
    if (!identifier.match(code).hasMatch() || (status && nativeStatus && status != nativeStatus)) return result;

    // The delivery fact applies only to the final request, never to earlier
    // inferences, tool effects, or billing for the whole turn.
    if (delivery == "not_sent" && (phase == "connect" || phase == "delivery" || phase == "response"))
        result["reason"] = QStringLiteral("本次推理请求未发送。此结论不涉及之前的请求或工具操作。");
    else if (phase == "delivery" && delivery == "unknown")
        result["reason"] = QStringLiteral("最后一次请求是否送达模型服务尚未确认。");
    else if (phase == "response" && delivery == "response_started")
        result["reason"] = QStringLiteral("最后一次请求已收到响应，但结果不完整。");
    else return result;
    result["phase"] = phase;
    result["delivery"] = delivery;
    result["code"] = code;
    return result;
}

// The kernel preserves an HTTP 400 InvalidRequest body intact, including in
// persisted TurnError. Only the relay can attest to a complete, withheld step.
// A provider code, an incomplete stream or a rendered error is not that proof.
inline CodexRecovery recoveryKind(const QJsonObject& error) {
    if (error.value("codexErrorInfo") != "other" || !error.value("misalignment").toObject().isEmpty())
        return CodexRecovery::None;
    const auto envelope = QJsonDocument::fromJson(error.value("message").toString().toUtf8()).object();
    const auto fields = envelope.value("error").toObject();
    if (envelope.size() != 1 || fields.value("phase") != "response" ||
        fields.value("delivery") != "response_complete" || fields.value("tools_released") != false)
        return CodexRecovery::None;
    const auto code = fields.value("code");
    if (code == "max_output_tokens") return CodexRecovery::OutputLimit;
    if (code == "empty_output") return CodexRecovery::NoUsableOutput;
    return CodexRecovery::None;
}

struct Evidence {
    QJsonObject context;
    CodexRecovery recovery = CodexRecovery::None;
};

// A live completion normally contains only the last assistant message. Match
// issued RPCs with the host's actual callbacks. On cold restore the full native
// items themselves must carry the receipts; a cached trace cannot replace them.
inline Evidence capture(const IAgentHistory* history, const QString& session, const QString& thread,
                        const QJsonObject& turn, const QSet<QString>* issued = nullptr) {
    const auto id = turn.value("id").toString();
    if (session.isEmpty() || turn.value("status") != "failed" || !validIdentity(id) || !validIdentity(thread) ||
        (turn.contains("threadId") && turn.value("threadId") != thread)) return {};
    const auto error = turn.value("error").toObject();
    const auto kind = recoveryKind(error);
    QSet<QString> started, receipts, confirmed;
    bool consistent = true;
    if (history) {
        const auto events = history->Timeline({session,thread,id,{}});
        for (const auto& event : events) {
            if (!event.taskId.isEmpty()) continue;
            if (event.kind == "answer" && !event.text.trimmed().isEmpty()) consistent = false;
            if (event.kind != "tool-start" && event.kind != "tool-result") continue;
            if (!validIdentity(event.itemId)) consistent = false;
            if (event.kind == "tool-start") started.insert(event.itemId);
            else {
                receipts.insert(event.itemId);
                if (event.outcome != "ok" && event.outcome != "delivered") consistent = false;
                else if (issued) confirmed.insert(event.itemId);
            }
        }
    }
    QSet<QString> nativeIds;
    for (const auto value : turn.value("items").toArray()) {
        const auto item = value.toObject();
        const auto itemId = item.value("id").toString();
        const auto type = item.value("type");
        if (itemId.isEmpty() || nativeIds.contains(itemId) ||
            (item.contains("turnId") && item.value("turnId") != id) ||
            (item.contains("threadId") && item.value("threadId") != thread)) consistent = false;
        nativeIds.insert(itemId);
        if (type == "agentMessage" && item.value("phase") != "commentary" &&
            !item.value("text").toString().trimmed().isEmpty()) consistent = false;
        if (type != "dynamicToolCall" && type != "commandExecution" && type != "fileChange") {
            if (item.contains("status") && item.value("status") != "completed") consistent = false;
            continue;
        }
        started.insert(itemId);
        const auto status = item.value("status");
        if (status == "completed" || status == "failed" || status == "declined") receipts.insert(itemId);
        QString body;
        if (!validIdentity(itemId) || !NativeHistory::ProjectResult(item,body)) consistent = false;
        else if (!issued) confirmed.insert(itemId);
    }
    auto outcome = cause(error);
    if (kind != CodexRecovery::None) {
        outcome["phase"] = "response";
        outcome["delivery"] = "response_complete";
        outcome["code"] = kind == CodexRecovery::OutputLimit ? "max_output_tokens" : "empty_output";
        outcome["reason"] = kind == CodexRecovery::OutputLimit
            ? QStringLiteral("最后一次回复达到输出上限，未下发该次回复中的操作。")
            : QStringLiteral("最后一次回复没有可用输出，未下发该次回复中的操作。");
    }
    const bool verified = consistent && !confirmed.isEmpty() && started == confirmed &&
                          receipts == confirmed && (!issued || *issued == confirmed);
    outcome["status"] = "failed";
    outcome["thread_id"] = thread;
    outcome["turn_id"] = id;
    outcome["tool_receipts"] = qint64(receipts.size());
    outcome["tools_without_receipt"] = qint64(started.subtract(receipts).size());
    outcome["task_completion"] = "unconfirmed";
    outcome["scope"] = QStringLiteral("仅用于紧接的这一轮，须与最新 gamesprout_session 的 failure_for_submission 一致。"
        "上轮失败，回执数不代表成功数。先核对已有回执和实际状态，勿重复已执行的操作，勿声称未确认的工作已完成。");
    return {outcome,verified ? kind : CodexRecovery::None};
}

} // namespace NativeTurnOutcome

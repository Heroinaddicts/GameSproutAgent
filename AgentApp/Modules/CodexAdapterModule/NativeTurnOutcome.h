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

// A live completion may carry no items. Conversely a queue probe may have
// restored only chat rows. Count receipts by native item ID across both views.
inline QJsonObject capture(const IAgentHistory* history, const QString& session, const QString& thread,
                           const QJsonObject& turn) {
    const auto id = turn.value("id").toString();
    if (turn.value("status") != "failed" || !validIdentity(id) || !validIdentity(thread) ||
        (turn.contains("threadId") && turn.value("threadId") != thread)) return {};
    QSet<QString> started, receipts;
    if (history) {
        const auto events = history->Timeline({session,thread,id,{}});
        for (const auto& event : events) {
            if (!event.taskId.isEmpty() || event.itemId.isEmpty()) continue;
            if (event.kind == "tool-start") started.insert(event.itemId);
            if (event.kind == "tool-result") receipts.insert(event.itemId);
        }
    }
    for (const auto value : turn.value("items").toArray()) {
        const auto item = value.toObject();
        const auto itemId = item.value("id").toString();
        if (itemId.isEmpty() || (!NativeHistory::ProjectCall(item) &&
            item.value("type") != "commandExecution" && item.value("type") != "fileChange")) continue;
        started.insert(itemId);
        const auto status = item.value("status");
        if (status == "completed" || status == "failed" || status == "declined") receipts.insert(itemId);
    }
    auto outcome = cause(turn.value("error").toObject());
    outcome["status"] = "failed";
    outcome["thread_id"] = thread;
    outcome["turn_id"] = id;
    outcome["tool_receipts"] = qint64(receipts.size());
    outcome["tools_without_receipt"] = qint64(started.subtract(receipts).size());
    outcome["task_completion"] = "unconfirmed";
    outcome["scope"] = QStringLiteral("仅用于紧接的这一轮，须与最新 gamesprout_session 的 failure_for_submission 一致。"
        "上轮失败，回执数不代表成功数。先核对已有回执和实际状态，勿重复已执行的操作，勿声称未确认的工作已完成。");
    return outcome;
}

} // namespace NativeTurnOutcome

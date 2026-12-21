#include "Transcript.h"

#include <QJsonDocument>
#include <QStringList>
#include <utility>

namespace {
// TurnError.message and additionalDetails may contain a provider's entire
// response, including credentials that are no longer in the active profile.
// CodexErrorInfo is an open union, so even its unknown tags are not printable.
QString errorText(QString label, const QJsonObject& error) {
    static const QHash<QString, QString> reasons{
        {"contextWindowExceeded", QStringLiteral("超出上下文窗口")},
        {"sessionBudgetExceeded", QStringLiteral("会话预算已用尽")},
        {"usageLimitExceeded", QStringLiteral("用量已达上限")},
        {"apiKeySpendLimitExceeded", QStringLiteral("密钥费用已达上限")},
        {"projectSpendLimitExceeded", QStringLiteral("项目费用已达上限")},
        {"organizationSpendLimitExceeded", QStringLiteral("组织费用已达上限")},
        {"gatewaySpendLimitExceeded", QStringLiteral("网关费用已达上限")},
        {"rateLimitExceeded", QStringLiteral("请求频率已达上限")},
        {"flexUnavailable", QStringLiteral("弹性服务不可用")},
        {"serverOverloaded", QStringLiteral("服务繁忙")},
        {"modelNotFound", QStringLiteral("找不到模型")},
        {"policyCapacityUnavailable", QStringLiteral("当前策略下服务容量不足")},
        {"inferenceHookDenied", QStringLiteral("工作区拒绝了推理请求")},
        {"cyberPolicy", QStringLiteral("网络安全策略限制")},
        {"bioPolicy", QStringLiteral("生物安全策略限制")},
        {"misalignmentPolicyViolation", QStringLiteral("操作与用户意图不符")},
        {"tooManyDenials", QStringLiteral("拒绝次数过多")},
        {"httpConnectionFailed", QStringLiteral("连接服务失败")},
        {"responseStreamConnectionFailed", QStringLiteral("无法建立响应流")},
        {"responseStreamDisconnected", QStringLiteral("响应流已断开")},
        {"responseTooManyFailedAttempts", QStringLiteral("已达内核重试上限")},
        {"internalServerError", QStringLiteral("服务内部错误")},
        {"unauthorized", QStringLiteral("服务未授权")},
        {"badRequest", QStringLiteral("请求无效")},
        {"threadRollbackFailed", QStringLiteral("会话回滚失败")},
        {"sandboxError", QStringLiteral("沙箱错误")},
        {"activeTurnNotSteerable", QStringLiteral("当前回合不接受追加输入")},
    };
    const auto info = error["codexErrorInfo"];
    const auto object = info.toObject();
    const auto tag = object.size() == 1 ? object.constBegin().key() : info.toString();
    const auto reason = reasons.value(tag);
    if (!reason.isEmpty()) {
        label += QStringLiteral(" · ") + reason;
        const int status = object.value(tag).toObject()["httpStatusCode"].toInt();
        if (status >= 100 && status <= 599) label += QStringLiteral(" · HTTP %1").arg(status);
    }
    return label;
}

QString lines(const QJsonArray& content) {
    QStringList parts;
    for (const auto& value : content) {
        const auto part = value.toObject();
        auto text = value.isString() ? value.toString() : part["text"].toString();
        if (part["type"] == "skill") text = "$" + part["name"].toString();
        if (!text.isEmpty()) parts << text;
    }
    return parts.join('\n');
}

QString toolText(const QJsonObject& item) {
    const auto kind = item["type"].toString();
    const auto name = item["tool"].toString(item["name"].toString(kind));
    QStringList parts{name};
    const auto status = item["status"].toString();
    if (!status.isEmpty()) parts[0] += " · " + status;
    auto add = [&](const QString& text) {
        if (!text.isEmpty()) parts << text;
    };
    add(item["command"].toString());
    add(item["query"].toString());
    add(item["path"].toString());
    if (item["arguments"].isObject())
        add(QString::fromUtf8(QJsonDocument(item["arguments"].toObject()).toJson(QJsonDocument::Compact)));
    for (const auto& change : item["changes"].toArray()) {
        add(change.toObject()["path"].toString());
        add(change.toObject()["diff"].toString());
    }
    for (const auto& child : item["receiverThreadIds"].toArray()) add(child.toString());
    add(item["agentThreadId"].toString());
    if (kind == "subAgentActivity") {
        add(item["agentPath"].toString());
        add(item["kind"].toString());
    }
    add(item["aggregatedOutput"].toString());
    if (item["exitCode"].isDouble()) add(QStringLiteral("退出码 %1").arg(item["exitCode"].toInt()));
    const auto error = item["error"];
    if ((!error.isUndefined() && !error.isNull()) ||
        ((kind == "mcpToolCall" || kind == "dynamicToolCall") &&
         (status == "failed" || !item["success"].toBool(true)))) {
        add(errorText(QStringLiteral("工具调用失败"), error.toObject()));
    } else {
        add(lines(item["contentItems"].toArray()));
        add(item["output"].toString());
        add(lines(item["output"].toArray()));
        add(lines(item["result"].toObject()["content"].toArray()));
    }
    return parts.join('\n');
}
} // namespace

void Transcript::put(const Key& key, const QString& role, const QString& text, bool append) {
    if (key.first.isEmpty() || key.second.isEmpty() || text.isEmpty()) return;
    const auto pos = index_.value(key, -1);
    if (pos < 0) {
        index_.insert(key, rows_.size());
        rows_.append(QJsonObject{{"id", key.second}, {"turnId", key.first}, {"role", role}, {"text", text}});
        return;
    }
    auto row = rows_.at(pos).toObject();
    row["text"] = append ? row["text"].toString() + text : text;
    row["role"] = role;
    rows_.replace(pos, row);
}

void Transcript::item(const QString& turn, const QJsonObject& item, bool complete) {
    const Key key{turn, item["id"].toString()};
    const auto type = item["type"].toString();
    if (key.second.isEmpty() || type.isEmpty() || finished_.contains(key)) return;
    if (!complete && index_.contains(key)) return;
    if (complete) finished_.insert(key);
    if (type == "userMessage") put(key, "user", lines(item["content"].toArray()));
    else if (type == "agentMessage") put(key, "assistant", item["text"].toString());
    else if (type == "reasoning") put(key, "reasoning", lines(item["summary"].toArray()));
    else if (type == "plan") put(key, "system", item["text"].toString());
    else if (type == "contextCompaction") put(key, "system", QStringLiteral("上下文压缩"));
    else if (type == "enteredReviewMode" || type == "exitedReviewMode") put(key, "system", item["review"].toString());
    else put(key, "tool", toolText(item));
}

void Transcript::terminal(const QJsonObject& turn) {
    const auto id = turn["id"].toString(), status = turn["status"].toString();
    const auto error = turn["error"].toObject();
    if (status == "failed")
        put({id, "turn:" + id}, "error", errorText(QStringLiteral("原生回合失败"), error));
    else if (status == "interrupted")
        put({id, "turn:" + id}, "system", errorText(QStringLiteral("原生回合已中断"), error));
}

void Transcript::update(const QString& method, const QJsonObject& params) {
    const auto turn = params["turnId"].toString();
    if (turn.isEmpty()) return;
    if (method == "item/started" || method == "item/completed") {
        item(turn, params["item"].toObject(), method == "item/completed");
        return;
    }
    if (method == "error") {
        const bool retry = params["willRetry"].toBool();
        put({turn, "turn:" + turn}, retry ? "system" : "error",
            errorText(retry ? QStringLiteral("内核将重试") : QStringLiteral("原生回合出错"),
                      params["error"].toObject()));
        return;
    }
    if (method == "turn/plan/updated") {
        QStringList steps;
        const auto explanation = params["explanation"].toString();
        if (!explanation.isEmpty()) steps << explanation;
        for (const auto& entry : params["plan"].toArray()) {
            const auto step = entry.toObject();
            steps << (step["status"].toString() + " · " + step["step"].toString());
        }
        put({turn, "plan:" + turn}, "system", steps.join('\n'));
        return;
    }
    const Key key{turn, params["itemId"].toString()};
    if (finished_.contains(key)) return;
    const auto delta = params["delta"].toString();
    if (method == "item/agentMessage/delta") put(key, "assistant", delta, true);
    else if (method == "item/plan/delta") put(key, "system", delta, true);
    else if (method == "item/reasoning/summaryTextDelta") put(key, "reasoning", delta, true);
    else if (method == "item/commandExecution/outputDelta") put(key, "tool", delta, true);
    else if (method == "item/mcpToolCall/progress") put(key, "tool", "\n" + params["message"].toString(), true);
}

void Transcript::prepend(Transcript page) {
    // Arrival order of a live response may overlap the newest history page.
    // A live completion must win, and an item can occupy only one row.
    for (const auto& value : std::as_const(rows_)) {
        const auto row = value.toObject();
        const Key key{row["turnId"].toString(), row["id"].toString()};
        if (!page.finished_.contains(key) || finished_.contains(key))
            page.put(key, row["role"].toString(), row["text"].toString());
    }
    page.finished_.unite(finished_);
    *this = std::move(page);
}

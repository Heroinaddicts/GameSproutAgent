#pragma once

#include <QHash>
#include <QJsonObject>
#include <QString>

namespace NativeErrors {
// TurnError.message and additionalDetails can echo secrets. CodexErrorInfo
// is an open union, so never display an unrecognized tag or its payload.
inline QString category(const QJsonObject& error) {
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
    if (reason.isEmpty()) return {};
    const int status = object.value(tag).toObject()["httpStatusCode"].toInt();
    if (status >= 100 && status <= 599) return reason + QStringLiteral(" · HTTP %1").arg(status);
    return reason;
}

// ModelProviderError and ConfigWriteErrorCode use different discriminators
// from TurnError. Only local labels are safe to display, even for known tags.
inline QString rpcCategory(const QJsonObject& data) {
    static const QHash<QString, QString> providers{
        {"modelProviderMismatch", QStringLiteral("会话与所选模型服务不匹配")},
        {"modelProviderNotConfigured", QStringLiteral("所选模型服务尚未配置")},
        {"modelProviderPolicyConflict", QStringLiteral("所选模型服务与当前策略冲突")},
    };
    static const QHash<QString, QString> writes{
        {"configLayerReadonly", QStringLiteral("目标配置层只读")},
        {"configRequirementReadonly", QStringLiteral("该配置由策略锁定")},
        {"configVersionConflict", QStringLiteral("配置已变更，请刷新后核对")},
        {"configValidationError", QStringLiteral("配置内容未通过校验")},
        {"configPathNotFound", QStringLiteral("找不到配置项路径")},
        {"configSchemaUnknownKey", QStringLiteral("当前版本不支持该配置项")},
        {"userLayerNotFound", QStringLiteral("找不到用户配置层")},
    };
    if (data.contains("codexErrorInfo")) return category(data);
    if (data.contains("config_write_error_code"))
        return writes.value(data["config_write_error_code"].toString());
    return providers.value(data["type"].toString());
}

inline QString rpcFailure(const QString& method, const QJsonObject& error) {
    const auto code = error.value("code");
    const auto number = code.toInteger();
    if (!code.isDouble() || code != QJsonValue(number))
        return QStringLiteral("Codex 返回了无效的协议响应（%1）。").arg(method);
    auto reason = rpcCategory(error.value("data").toObject());
    if (reason.isEmpty()) {
        switch (number) {
        case -32600: reason = QStringLiteral("请求无效"); break;
        case -32601: reason = QStringLiteral("不支持该方法"); break;
        case -32602: reason = QStringLiteral("请求参数无效"); break;
        case -32603: reason = QStringLiteral("内核内部错误"); break;
        case -32001: reason = QStringLiteral("内核繁忙"); break;
        default: reason = QStringLiteral("请求失败"); break;
        }
    }
    return QStringLiteral("Codex %1（%2，错误码 %3）。").arg(reason,method).arg(number);
}
}

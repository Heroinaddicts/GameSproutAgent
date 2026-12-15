#pragma once

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

inline bool nativeOutputLimit(const QString& error) {
    const auto native = QStringLiteral("Incomplete response returned, reason: max_output_tokens");
    return error == native || error == QStringLiteral("stream disconnected before completion: ") + native;
}

inline bool modelPaymentRequired(const QString& error) {
    static const QRegularExpression status(QStringLiteral(
        R"(^(?:(?:Error running remote compact task|stream disconnected before completion):\s*)*(?:unexpected status|HTTP)\s+402\b)"),
        QRegularExpression::CaseInsensitiveOption);
    return status.match(error).hasMatch();
}

// Only for failure diagnostics. Keep normal answers, tool output and user text verbatim.
inline QString modelServiceErrorText(const QString& error) {
    if (error.isEmpty()) return error;
    if (nativeOutputLimit(error))
        return QStringLiteral("模型达到单次回复的输出上限。续写前请先核对工具回执，跳过已完成的操作。");
    if (modelPaymentRequired(error)) {
        const auto diagnostic = error.section(QStringLiteral(", url:"), 0, 0);
        const auto reason = diagnostic.contains(QStringLiteral("Insufficient Balance"), Qt::CaseInsensitive) ||
                            diagnostic.contains(QStringLiteral("余额不足"))
            ? QStringLiteral("模型服务账户余额不足（HTTP 402）。")
            : QStringLiteral("模型服务要求处理账户账单（HTTP 402）。");
        return reason + QStringLiteral("请检查服务账户，或切换到其他可用的模型配置后继续。");
    }

    // Codex can wrap the response in a turn error and append transport diagnostics.
    static const QRegularExpression prefixPattern(QStringLiteral(
        R"(^(?:(?:Error running remote compact task|stream disconnected before completion):\s*)*(?:(?:unexpected status|HTTP)\s+[1-5]\d{2}(?: [A-Za-z][A-Za-z -]*)?:\s*)?)"));
    static const QRegularExpression metadata(QStringLiteral(
        R"(,\s*(?:url:|cf-ray:|request id:|auth error(?: code)?:))"),
        QRegularExpression::CaseInsensitiveOption);
    const auto prefix = error.left(prefixPattern.match(error).capturedEnd());
    QString body = error.mid(prefix.size());
    const QString fallback = QStringLiteral("模型服务返回了无法读取的错误信息。");

    if (body.trimmed().startsWith(u'{')) {
        const auto bytes = body.toUtf8();
        QJsonParseError parseError;
        auto document = QJsonDocument::fromJson(bytes, &parseError);
        if (parseError.error == QJsonParseError::GarbageAtEnd) {
            const auto suffix = QString::fromUtf8(bytes.sliced(parseError.offset));
            if (metadata.match(suffix).capturedStart() == 0)
                document = QJsonDocument::fromJson(bytes.first(parseError.offset));
        }
        const auto object = document.object();
        const auto diagnostic = object.contains("error") ? object.value("error").toObject() : object;
        if (diagnostic.value("code") == "tool_unavailable")
            return QStringLiteral("当前任务未开放此操作，未执行工具调用。");
        body = diagnostic.value("message").toString().trimmed();
        if (body.isEmpty() && diagnostic.value("code") == "max_output_tokens")
            body = QStringLiteral("模型达到本次回复的输出上限。");
        if (body.isEmpty()) return prefix + fallback;
    }

    const auto suffix = metadata.match(body);
    if (suffix.hasMatch()) body.truncate(suffix.capturedStart());

    // Native HTTP errors may contain a raw response instead of a diagnostic.
    const auto trimmed = body.trimmed();
    if (trimmed.startsWith(u'[') && QJsonDocument::fromJson(trimmed.toUtf8()).isArray())
        return prefix + fallback;
    static const QRegularExpression responseData(QStringLiteral(
        R"(\{\s*"|\[\s*["{\[]|(?:^|\n)\s*<[!?/]?[A-Za-z]|<(?:html|body)\b)"
        R"(|(?:authorization|proxy-authorization|x-api-key|set-cookie|incorrect api key provided):\s*\S)"),
        QRegularExpression::CaseInsensitiveOption);
    if (responseData.match(body).hasMatch()) return prefix + fallback;

    static const QRegularExpression address(QStringLiteral(R"((?:https?|wss?)://\S+)"),
                                             QRegularExpression::CaseInsensitiveOption);
    body.replace(address, QStringLiteral("〔服务地址已隐藏〕"));
    return prefix + body;
}

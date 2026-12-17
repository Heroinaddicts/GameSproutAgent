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

namespace ModelServiceDiagnostic {
inline QString prefix(const QString& error, int* httpStatus = nullptr) {
    // Codex can wrap the response in a turn error and append transport diagnostics.
    static const QRegularExpression prefixPattern(QStringLiteral(
        R"(^(?:(?:Error running remote compact task|stream disconnected before completion):\s*)*(?:(?:unexpected status|HTTP)\s+([1-5]\d{2})(?: [A-Za-z][A-Za-z -]*)?:\s*)?)"));
    const auto match = prefixPattern.match(error);
    if (httpStatus) *httpStatus = match.captured(1).toInt();
    return match.captured();
}

inline qsizetype metadataStart(const QString& body) {
    static const QRegularExpression metadata(QStringLiteral(
        R"(,\s*(?:url:|cf-ray:|request id:|auth error(?: code)?:))"),
        QRegularExpression::CaseInsensitiveOption);
    return metadata.match(body).capturedStart();
}

inline QJsonObject fields(const QString& body) {
    const auto bytes = body.toUtf8();
    QJsonParseError error;
    auto document = QJsonDocument::fromJson(bytes, &error);
    if (error.error == QJsonParseError::GarbageAtEnd &&
        metadataStart(QString::fromUtf8(bytes.sliced(error.offset))) == 0)
        document = QJsonDocument::fromJson(bytes.first(error.offset));
    const auto object = document.object();
    return object.contains("error") ? object.value("error").toObject() : object;
}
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

    const auto prefix = ModelServiceDiagnostic::prefix(error);
    QString body = error.mid(prefix.size());
    const QString fallback = QStringLiteral("模型服务返回了无法读取的错误信息。");

    if (body.trimmed().startsWith(u'{')) {
        const auto diagnostic = ModelServiceDiagnostic::fields(body);
        if (diagnostic.value("code") == "tool_unavailable")
            return QStringLiteral("当前任务未开放此操作，未执行工具调用。");
        body = diagnostic.value("message").toString().trimmed();
        if (body.isEmpty() && diagnostic.value("code") == "max_output_tokens")
            body = QStringLiteral("模型达到本次回复的输出上限。");
        if (body.isEmpty()) return prefix + fallback;
    }

    const auto suffix = ModelServiceDiagnostic::metadataStart(body);
    if (suffix >= 0) body.truncate(suffix);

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

// Shared by live and restored display rows. Never use display text as a model instruction.
inline QString turnFailureText(const QString& error) {
    auto reason = modelServiceErrorText(error).simplified();
    if (reason.isEmpty()) return QStringLiteral("Codex 回合失败。");
    if (reason.size() > 512) {
        reason.truncate(511);
        if (reason.back().isHighSurrogate()) reason.chop(1);
        reason += QChar(0x2026);
    }
    return reason;
}

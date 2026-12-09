#pragma once

#include <QRegularExpression>

inline bool modelPaymentRequired(const QString& error) {
    static const QRegularExpression status(QStringLiteral(
        R"(^(?:(?:Error running remote compact task|stream disconnected before completion):\s*)*(?:unexpected status|HTTP)\s+402\b)"),
        QRegularExpression::CaseInsensitiveOption);
    return status.match(error).hasMatch();
}

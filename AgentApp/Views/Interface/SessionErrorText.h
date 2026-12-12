#pragma once

#include "ModelServiceError.h"

inline QString sessionErrorText(const QString& error) {
    return modelServiceErrorText(error);
}

// TaskReceipt combines the agent's answer, a diagnostic and local evidence.
// Only the diagnostic belongs to the model error channel.
inline QString failedRunText(const QString& result) {
    if (!result.startsWith(QStringLiteral("子 Agent 回复\n"))) return sessionErrorText(result);
    const QString note = QStringLiteral("\n\n执行说明\n");
    const auto pos = result.indexOf(note);
    if (pos < 0) return result;
    const auto start = pos + note.size();
    const auto end = result.indexOf(QStringLiteral("\n\n本机执行证据\n"), start);
    const auto length = (end < 0 ? result.size() : end) - start;
    return result.left(start) + sessionErrorText(result.mid(start, length)) + result.mid(start + length);
}

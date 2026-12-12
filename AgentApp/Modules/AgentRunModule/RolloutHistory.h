#pragma once
#include "IAgentHistory.h"
#include "IIsolatedCommand.h"
#include <QHash>
#include <atomic>

QHash<QString,QList<AgentTraceEvent>> ReadRolloutHistory(const QString& session,const QString& thread,const QString& path,
                                                         const std::atomic_bool* cancelled=nullptr);

// A read page can contain 16K of source plus JSON encoding and per-line metadata.
inline constexpr qsizetype TraceTextLimit = 16384;
inline QString BoundedTraceText(const QString& kind, const QString& text, QJsonObject& metadata,
                                QString tool = {}) {
    const bool receipt = kind == "tool-result";
    const auto prefix = QStringLiteral("mcp__gamesprout_project__");
    if (tool.startsWith(prefix)) tool.remove(0, prefix.size());
    const qsizetype limit = receipt && IIsolatedCommand::IsFileQuery(tool) ? 128 * 1024 : TraceTextLimit;
    if (receipt && text.size() > limit) metadata["receiptTruncated"] = true;
    return text.left(limit);
}

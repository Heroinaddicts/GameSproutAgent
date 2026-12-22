#pragma once

#include <QJsonArray>
#include <QString>

// Only these documentation tools are exposed by the thread's native MCP server.
namespace ReaGuidance {
struct Entry {
    QString name, title, description;
};

inline const Entry entries[] = {
    {"search_guidance","搜索指南","在 Codex 会话中按关键词查找 REA 指南章节。"},
    {"read_guidance_section","阅读指南章节","在 Codex 会话中阅读已定位的指南章节。"},
    {"guided_workflows","工作流指南","在 Codex 会话中查阅操作步骤，不运行分析。"}
};

inline const Entry* find(const QString& name) {
    for (const auto& entry : entries)
        if (entry.name==name) return &entry;
    return nullptr;
}

inline const QJsonArray& tools() {
    static const auto names=[] {
        QJsonArray result;
        for (const auto& entry : entries) result.append(entry.name);
        return result;
    }();
    return names;
}
}

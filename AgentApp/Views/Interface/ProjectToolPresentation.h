#pragma once

#include "IToolRunModule.h"

namespace ProjectToolPresentation {
inline QString action(const ProjectToolCall& call) {
    auto path = call.arguments.value("path").toString(".");
    const auto root = call.arguments.value("root").toString();
    if (!root.isEmpty() && root != ".") path = path == "." ? root : root + '/' + path;
    const auto rootLabel = root == "." ? QStringLiteral("（项目根目录）") : QString{};
    if (call.name == "list_directory") return QStringLiteral("列目录 %1").arg(path) + rootLabel;
    if (call.name == "search_text")
        return QStringLiteral("搜索「%1」 · %2").arg(call.arguments.value("query").toString(), path) + rootLabel;
    if (call.name == "read_file")
        return QStringLiteral("读取 %1:%2").arg(path).arg(call.arguments.value("start_line").toInt(1)) + rootLabel;
    return call.name;
}

inline QString status(const QString& value) {
    if (value == "running") return QStringLiteral("执行中");
    if (value == "completed") return QStringLiteral("已完成");
    if (value == "cancelled") return QStringLiteral("已停止");
    return QStringLiteral("失败");
}
}

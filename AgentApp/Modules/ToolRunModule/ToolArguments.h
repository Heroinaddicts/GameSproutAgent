#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <cmath>

namespace ToolArguments {

// Compare the supplied shape to the very definition published through tools/list.
// Tool-specific constraints (paths, numeric bounds, mode combinations) remain in the executor.
inline QString Check(const QString& name, const QJsonObject& schema, const QJsonObject& args) {
    const auto properties = schema["properties"].toObject();
    QStringList extra, missing, issues;
    for (auto it = args.begin(); it != args.end(); ++it)
        if (!properties.contains(it.key())) extra.append(it.key());
    for (const auto field : schema["required"].toArray())
        if (!args.contains(field.toString())) missing.append(field.toString());
    if (!extra.isEmpty()) issues.append(QStringLiteral("未注册字段 %1").arg(extra.join(", ")));
    if (!missing.isEmpty()) issues.append(QStringLiteral("缺少必填字段 %1").arg(missing.join(", ")));
    for (auto it = args.begin(); it != args.end(); ++it) {
        if (!properties.contains(it.key())) continue;
        const auto spec = properties.value(it.key()).toObject();
        const auto type = spec["type"].toString();
        const auto& value = it.value();
        if ((type == "string" && !value.isString()) ||
            (type == "integer" && (!value.isDouble() || std::trunc(value.toDouble()) != value.toDouble()))) {
            issues.append(QStringLiteral("字段 %1 必须为 %2").arg(it.key(),type));
        } else if (const auto choices = spec["enum"].toArray(); !choices.isEmpty() && !choices.contains(value)) {
            QStringList valid;
            for (const auto choice : choices) valid.append(choice.toString());
            issues.append(QStringLiteral("字段 %1 只接受 %2").arg(it.key(),valid.join(", ")));
        }
    }
    if (issues.isEmpty()) return {};
    return QStringLiteral("%1：%2。允许字段：%3。").arg(name, issues.join(QStringLiteral("；")), properties.keys().join(", "));
}
}

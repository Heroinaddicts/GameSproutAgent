#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>
#include <algorithm>
#include <cmath>

namespace ToolArguments {

struct PageSize {
    int defaultSize;
    int cap;

    QJsonObject schema() const {
        return {{"type","integer"},{"minimum",1},
                {"description",QStringLiteral("Requested page size. Defaults to %1. The host returns at most %2 per call.").arg(defaultSize).arg(cap)}};
    }

    // Only opt in controls whose reader can attest to a boundary on a
    // versioned input. Ticket aliases inherit the same private field role.
    static constexpr auto Metadata = "x-host-page";
    QJsonObject versionedSchema() const {
        auto field = schema();
        field[Metadata] = "quantity";
        return field;
    }

    // Called after Check. Clamp before converting to support large JSON integers.
    int from(const QJsonObject& args, const QString& key) const {
        return static_cast<int>(std::min(args.value(key).toDouble(defaultSize), static_cast<double>(cap)));
    }
};

// Validate against the registered tool definition.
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
        if (type == "string" && value.isString()) {
            const auto text = value.toString();
            if (!text.isValidUtf16() || text.contains(QChar::Null)) {
                issues.append(QStringLiteral("字段 %1 必须是有效文本且不能含 NUL").arg(it.key()));
                continue;
            }
            if (spec.contains("minLength") && text.size() < spec["minLength"].toInt())
                issues.append(QStringLiteral("字段 %1 至少需要 %2 个 UTF-16 单元").arg(it.key()).arg(spec["minLength"].toInt()));
            if (spec.contains("maxLength") && text.size() > spec["maxLength"].toInt())
                issues.append(QStringLiteral("字段 %1 最多允许 %2 个 UTF-16 单元").arg(it.key()).arg(spec["maxLength"].toInt()));
        }
        if ((type == "string" && !value.isString()) ||
            (type == "boolean" && !value.isBool()) ||
            (type == "integer" && (!value.isDouble() || !std::isfinite(value.toDouble()) || std::trunc(value.toDouble()) != value.toDouble()))) {
            issues.append(QStringLiteral("字段 %1 必须为 %2").arg(it.key(),type));
        } else if (type=="integer" && spec.contains("minimum") && value.toDouble()<spec["minimum"].toDouble()) {
            issues.append(QStringLiteral("字段 %1 最小值为 %2").arg(it.key()).arg(spec["minimum"].toDouble()));
        } else if (type=="integer" && spec.contains("maximum") && value.toDouble()>spec["maximum"].toDouble()) {
            issues.append(QStringLiteral("字段 %1 最大值为 %2").arg(it.key()).arg(spec["maximum"].toDouble()));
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

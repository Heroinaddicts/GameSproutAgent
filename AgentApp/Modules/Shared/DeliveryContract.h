#pragma once

#include "IChangeSetModule.h"
#include "ProjectOutputPath.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

namespace DeliveryContract {
inline constexpr int MaxFiles = 32;
inline constexpr qint64 MaxBytes = 8 * 1024 * 1024;

inline bool hasOutput(const QStringList& paths) {
    for (const auto& path : paths)
        if (ProjectOutputPath::isReserved(path)) return true;
    return false;
}

inline QString outputFile(const QString& path) {
    const auto relative = ProjectOutputPath::relative(path);
    return ProjectOutputPath::isReserved(relative) ? QString{} : relative;
}

namespace detail {
inline QString validatePaths(const QStringList& paths) {
    if (paths.isEmpty() || paths.size() > MaxFiles)
        return QStringLiteral("交付文件清单须包含 1 至 %1 个项目文件。").arg(MaxFiles);
    QSet<QString> names;
    for (const auto& path : paths) {
        if (path.isEmpty() || path == "." || path != path.trimmed() || !path.isValidUtf16()
            || !TicketPaths::safeRelative(path) || !TicketPaths::allowedName(path)
            || (ProjectOutputPath::isReserved(path) && outputFile(path).isEmpty()))
            return QStringLiteral("交付文件须使用规范的项目相对路径或 @output/ 文件路径。");
        // Detect aliases even when dispatch and acceptance use different file systems.
        const auto key = path.toCaseFolded().normalized(QString::NormalizationForm_C);
        if (names.contains(key)) return QStringLiteral("交付文件路径重复：") + path;
        names.insert(key);
    }
    for (const auto& name : names)
        for (auto i = name.indexOf('/'); i >= 0; i = name.indexOf('/',i + 1))
            if (names.contains(name.left(i))) return QStringLiteral("交付文件不能同时作为目录使用。");
    return {};
}
}

inline QString validate(const QJsonObject& contract) {
    const auto mode = contract.value("verification").toString();
    if (contract.size() != 2 || !contract.value("files").isArray()
        || (mode != "none" && mode != "build" && mode != "test"))
        return QStringLiteral("交付约定须包含 files 文件清单和 verification 验证要求（none、build 或 test）。");
    const auto files = contract.value("files").toArray();
    if (files.size() > MaxFiles) return QStringLiteral("交付文件清单超过 %1 个文件。").arg(MaxFiles);
    QStringList paths;
    for (const auto& file : files) paths.append(file.toString());
    if (mode != "none" && hasOutput(paths))
        return QStringLiteral("构建或测试约定须指定项目源码，外部输出文件不能作为构建输入。");
    return detail::validatePaths(paths);
}

inline QString check(const QJsonObject& workflow, const QStringList& paths) {
    if (!workflow.contains("deliveryContract")) return hasOutput(paths) ? detail::validatePaths(paths) : QString{};
    const auto contract = workflow.value("deliveryContract").toObject();
    if (const auto error = validate(contract); !error.isEmpty()) return error;
    if (const auto error = detail::validatePaths(paths); !error.isEmpty()) return error;
    for (const auto& file : contract.value("files").toArray())
        if (!paths.contains(file.toString())) return QStringLiteral("缺少约定的交付文件：") + file.toString();
    return {};
}

// The delivery event names the full snapshot, including any supporting attachments.
inline QString checkSnapshot(const QJsonObject& workflow, const QStringList& paths,
                             const QList<ChangeSetFile>& files) {
    if (!workflow.contains("deliveryContract") && !hasOutput(paths)) return {};
    if (const auto error = check(workflow,paths); !error.isEmpty()) return error;
    if (paths.size() != files.size()) return QStringLiteral("交付快照文件数与附件清单不一致。");
    QSet<QString> remaining(paths.cbegin(),paths.cend());
    qint64 budget = MaxBytes;
    for (const auto& file : files) {
        if (!remaining.remove(file.path)) return QStringLiteral("交付快照路径与附件清单不一致。");
        if (file.content.size() > budget || file.sha256 != QString::fromLatin1(
                QCryptographicHash::hash(file.content,QCryptographicHash::Sha256).toHex()))
            return QStringLiteral("交付快照内容或摘要无效：") + file.path;
        budget -= file.content.size();
    }
    return {};
}
} // namespace DeliveryContract

#pragma once

#include "ISessionModule.h"
#include <QDir>

namespace SessionDirectoryPresentation {

inline QString label(const QString& directory, const QString& projectPath = {}) {
    if (!projectPath.isEmpty())
        return QDir::toNativeSeparators(QDir(projectPath).absoluteFilePath(directory));
    return directory == "." ? QStringLiteral("项目根目录") : directory;
}

inline QString summary(const AgentSession& session) {
    const auto primary = label(session.relativeDirectory);
    if (session.relativeDirectories.size() <= 1) return primary;
    return QStringLiteral("%1 个目录 · 默认 %2").arg(session.relativeDirectories.size()).arg(primary);
}

inline QString details(const AgentSession& session, const QString& projectPath = {}) {
    const auto primary = label(session.relativeDirectory, projectPath);
    if (session.relativeDirectories.size() <= 1) return QStringLiteral("目录：%1").arg(primary);
    QStringList others;
    for (const auto& path : session.relativeDirectories.mid(1))
        others.append(label(path, projectPath));
    return QStringLiteral("默认目录：%1\n其他负责目录：%2").arg(primary, others.join(QStringLiteral("、")));
}

}

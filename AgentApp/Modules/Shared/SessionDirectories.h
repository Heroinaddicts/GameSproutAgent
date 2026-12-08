#pragma once

#include "ProjectFileAccess.h"

namespace SessionDirectories {
inline QStringList resolve(const QString& projectPath, const QStringList& relativeDirectories, QString& error) {
    error.clear();
    if (relativeDirectories.isEmpty()) {
        error = QStringLiteral("请至少指定一个职责目录");
        return {};
    }
    if (projectPath.isEmpty()) {
        error = QStringLiteral("未找到该会话的项目");
        return {};
    }
    ProjectFileAccess::Directory root(projectPath);
    if (root.resolved != projectPath || ProjectFileAccess::isLink(QFileInfo(projectPath))) {
        error = QStringLiteral("项目工作区不存在或路径已变化：%1").arg(projectPath);
        return {};
    }
    QStringList directories;
    for (const auto& relative : relativeDirectories) {
        const auto path = ProjectFileAccess::resolve(root.resolved, relative);
        if (!path.isEmpty() && QFileInfo(path).isDir()) {
            ProjectFileAccess::Directory bound(path);
            if (ProjectFileAccess::within(root.resolved, bound.resolved)) {
                directories.append(bound.resolved);
                continue;
            }
        }
        error = QStringLiteral("职责目录必须是项目内已存在的目录：%1").arg(relative);
        return {};
    }
    return directories;
}
}

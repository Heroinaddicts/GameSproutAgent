#pragma once

#include "IProjectModule.h"
#include "ISessionModule.h"
#include "TicketPaths.h"

namespace SessionDirectories {
// Loading the project registry must never wait for a disconnected network drive.
// Use the same lexical rules on load, edit and before opening the workspace.
inline bool normalizeAdditional(QString& path, QString& error) {
    path = QDir::fromNativeSeparators(path.trimmed());
#ifdef Q_OS_WIN
    const bool absolute = path.size() >= 3 && path.at(0).isLetter() && path.at(0).unicode() <= 127
        && path.mid(1, 2) == ":/";
    if (absolute) path[0] = path.at(0).toUpper();
    constexpr int volume = 3;
#else
    const bool absolute = path.startsWith('/') && !path.startsWith("//");
    constexpr int volume = 1;
#endif
    if (!absolute || !path.isValidUtf16() || path.split('/').contains("..")) {
        error = QStringLiteral("附加工作目录请填写完整的绝对路径：%1").arg(path);
        return false;
    }
    path = QDir::cleanPath(path);
    const auto tail = path.mid(volume);
    if (!TicketPaths::safeRelative(tail) || !TicketPaths::allowedName(tail)) {
        error = QStringLiteral("附加工作目录不能是磁盘根目录、受保护目录或无效路径：%1").arg(path);
        return false;
    }
    return true;
}

// Run on a worker. Do not resolve symlinks into new grants. On Windows a
// network share must be bound through its drive letter for the entire check.
inline bool checkAdditional(const QString& path, QString& error, QString* spelling = nullptr) {
    QString normalized = path;
    if (!normalizeAdditional(normalized, error)) return false;
    const auto volume = normalized.left(normalized.indexOf('/') + 1);
    const ProjectFileAccess::DriveBinding drive(volume);
    const auto resolved = drive.available()
        ? ProjectFileAccess::resolve(volume, normalized.mid(volume.size())) : QString{};
    if (!resolved.isEmpty() && QFileInfo(resolved).isDir()) {
        const ProjectFileAccess::Directory dir(resolved, &drive);
#ifdef Q_OS_WIN
        const bool matches = dir.resolved.compare(normalized, Qt::CaseInsensitive) == 0;
#else
        const bool matches = dir.resolved == normalized;
#endif
        if (matches && !ProjectFileAccess::isLink(QFileInfo(resolved))) {
            if (spelling) *spelling = dir.resolved;
            return true;
        }
    }
    error = QStringLiteral("无法访问附加工作目录 %1。请检查目录、驱动器连接和权限，路径不能经过链接。")
        .arg(QDir::toNativeSeparators(path));
    return false;
}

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

inline QStringList workspace(const AgentProject& project, const AgentSession& session, QString& error) {
    if (project.id.isEmpty() || session.projectId != project.id) {
        error = QStringLiteral("未找到该会话的项目");
        return {};
    }
    auto roots = resolve(project.path, session.relativeDirectories, error);
    if (!roots.isEmpty() && session.parentSessionId.isEmpty()) roots.append(project.additionalDirectories);
    return roots;
}

// A root selector stays tied to its directory when another directory is
// removed. Ticket responsibilities remain strictly project-relative.
inline QStringList labels(const AgentSession& session, const QStringList& roots) {
    auto result = session.relativeDirectories;
    if (session.parentSessionId.isEmpty() && roots.size() > result.size()) result.append(roots.mid(result.size()));
    return result;
}
}

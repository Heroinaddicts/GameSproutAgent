#pragma once

#include "IProjectModule.h"
#include "ISessionModule.h"
#include "TicketPaths.h"

namespace SessionDirectories {
// Match the representation returned by QFile::decodeName on Darwin without
// conflating distinct names on case-sensitive volumes.
inline QString normalizedPath(const QString& path) {
#ifdef Q_OS_MACOS
    return path.normalized(QString::NormalizationForm_C);
#else
    return path;
#endif
}

inline bool samePath(const QString& left, const QString& right) {
#ifdef Q_OS_WIN
    return left.compare(right, Qt::CaseInsensitive) == 0;
#else
    return left == right;
#endif
}

inline bool outsideScratch(const QString& path, QString& error) {
    if (!ProjectFileAccess::inScratch(path)) return true;
    error = QStringLiteral("不能选择 AgentApp 临时目录 %1 或其子目录。").arg(ProjectFileAccess::ScratchName);
    return false;
}

// Compare the drive before touching any path in the selected share.
inline bool checkRoot(const QString& path, const ProjectFileAccess::DriveBinding& drive,
                      const QString& expected, QString& error, QString* spelling = nullptr) {
    error.clear();
    if (!outsideScratch(path, error)) return false;
    if (!drive.available()) {
        error = QStringLiteral("无法访问项目驱动器，请检查连接和映射：%1").arg(path);
        return false;
    }
    if (!drive.matches(expected)) {
        error = QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用：%1").arg(path);
        return false;
    }
    const auto volume = path.left(path.indexOf('/') + 1);
    const auto tail = path.mid(volume.size());
    if (tail.isEmpty() || !ProjectFileAccess::resolve(volume, tail).isEmpty()) {
        const ProjectFileAccess::Directory root(path, &drive);
        const QFileInfo info(path);
        bool matches = samePath(root.resolved,path);
#ifdef Q_OS_MACOS
        // Only the initial selection may adopt a different spelling. Opening
        // that entry succeeded and every component was checked for links.
        if (spelling && !root.resolved.isEmpty() && root.current())
            matches = root.resolved.compare(normalizedPath(path),Qt::CaseInsensitive) == 0;
#endif
        if (matches && info.isDir() && !ProjectFileAccess::isLink(info)) {
            if (spelling) *spelling = root.resolved;
            return true;
        }
    }
    error = QStringLiteral("项目根目录不存在、不是目录、经过链接或路径已变化：%1").arg(path);
    return false;
}

inline bool checkRoot(const AgentProject& project, QString& error) {
    const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
    // A detached snapshot can verify an existing grant, never issue a new one.
    return checkRoot(project.path, drive, project.rootDriveIdentity, error);
}

// Obtain the expected identity on the host. Already bound projects need no
// extra filesystem pass before resolve() checks the root and its children.
inline bool boundProject(IProjectModule& projects, const QString& id, AgentProject& project, QString& error,
                         bool includeAdditional = false) {
    for (const auto& item : projects.Projects()) {
        if (item.id != id) continue;
        if (item.rootDriveIdentity.isNull()) {
            if (!projects.CheckProjectRoot(item.id, project, error)) return false;
        } else project = item;
        if (includeAdditional) {
            for (const auto& path : item.additionalDirectories)
                if (project.driveIdentityFor(path).isNull() &&
                    !projects.BindProjectDirectory(item.id,path,project,error)) return false;
        }
        return true;
    }
    error = QStringLiteral("未找到该会话的项目");
    return false;
}

// Loading the project registry must never wait for a disconnected network drive.
// Use the same lexical rules on load, edit and before opening the workspace.
inline bool normalizeAdditional(QString& path, QString& error) {
    path = normalizedPath(QDir::fromNativeSeparators(path.trimmed()));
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
    if (!outsideScratch(path, error)) return false;
    const auto tail = path.mid(volume);
    if (!TicketPaths::safeRelative(tail) || !TicketPaths::allowedName(tail)) {
        error = QStringLiteral("附加工作目录不能是磁盘根目录、受保护目录或无效路径：%1").arg(path);
        return false;
    }
    return true;
}

// Run on a worker. Do not resolve symlinks into new grants. On Windows a
// network share must be bound through its drive letter for the entire check.
inline bool checkAdditional(const QString& path, QString& error, QString* spelling = nullptr, QString* identity = nullptr) {
    QString normalized = path;
    if (!normalizeAdditional(normalized, error)) return false;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(normalized);
    if (drive.available() && checkRoot(normalized,drive,identity && !identity->isNull() ? *identity : drive.identity(),error,spelling)) {
        if (identity) *identity = drive.identity();
        return true;
    }
    error = QStringLiteral("无法访问附加工作目录 %1。请检查目录、驱动器连接和权限，路径不能经过链接。")
        .arg(QDir::toNativeSeparators(path));
    return false;
}

inline QStringList resolveChecked(const QString& projectPath, const QStringList& relativeDirectories, QString& error,
                                  const ProjectFileAccess::DriveBinding& drive) {
    error.clear();
    if (relativeDirectories.isEmpty()) {
        error = QStringLiteral("请至少指定一个职责目录");
        return {};
    }
    if (projectPath.isEmpty()) {
        error = QStringLiteral("未找到该会话的项目");
        return {};
    }
    QStringList directories;
    for (auto relative : relativeDirectories) {
        relative = normalizedPath(relative);
        relative.replace('\\', '/');
        if (!outsideScratch(relative, error)) return {};
        if (relative == ".") {
            directories.append(projectPath);
            continue;
        }
        const auto path = ProjectFileAccess::resolve(projectPath, relative);
        if (!path.isEmpty() && QFileInfo(path).isDir()) {
            ProjectFileAccess::Directory bound(path, &drive);
            if (samePath(path, bound.resolved) && ProjectFileAccess::within(projectPath, bound.resolved)) {
                directories.append(bound.resolved);
                continue;
            }
        }
        error = QStringLiteral("职责目录必须是项目内已存在的目录：%1").arg(relative);
        return {};
    }
    return directories;
}

inline QStringList resolve(const QString& path, const QStringList& directories, QString& error,
                           const QString& rootDriveIdentity = {}) {
    const auto drive = ProjectFileAccess::DriveBinding::forPath(path);
    if (!checkRoot(path, drive, rootDriveIdentity, error)) return {};
    return resolveChecked(path, directories, error, drive);
}

inline QStringList resolve(const AgentProject& project, const QStringList& directories, QString& error) {
    return resolve(project.path, directories, error, project.rootDriveIdentity);
}

inline QStringList workspace(const AgentProject& project, const AgentSession& session, QString& error) {
    if (project.id.isEmpty() || session.projectId != project.id) {
        error = QStringLiteral("未找到该会话的项目");
        return {};
    }
    auto roots = resolve(project, session.relativeDirectories, error);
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

#pragma once

#include "ProjectFileAccess.h"
#include <QSet>
#include <atomic>

namespace TicketPaths {
inline bool allowedName(const QString& path) {
    static const QSet<QString> excluded{
        ProjectFileAccess::ScratchName, ".git", ".hg", ".svn", ".ssh", ".gnupg", ".aws", ".azure", ".kube", ".docker", ".codex", ".codex_diy",
        ".git-credentials", ".netrc", "_netrc", ".npmrc", ".pypirc", ".env", ".credentials", "credentials.json",
        "credentials", "id_rsa", "id_ed25519", "id_ecdsa", "node_modules", "__pycache__"
    };
    for (const QString& part : path.toLower().split('/')) {
        if (excluded.contains(part) || part.startsWith(".env.") || part.endsWith(".pem") || part.endsWith(".key")
            || part.endsWith(".pfx") || part.endsWith(".p12") || part.endsWith(".jks")) return false;
    }
    return true;
}

inline bool safeRelative(const QString& path) {
    return ProjectFileAccess::validRelative(path) && !path.contains('\\')
        && path == QDir::cleanPath(path) && !path.split('/').contains("..");
}

// Pin from the drive root down. Only an authorized output or scratch allocation may create missing directories.
inline QString pinConfiguredDirectory(const QString& configured, ProjectFileAccess::DirectoryPins& pins, const std::atomic_bool* createUnlessCancelled = nullptr,
                                      const std::atomic_bool* rpcCancelled = nullptr) {
    const auto path = QDir::fromNativeSeparators(configured);
#ifdef Q_OS_WIN
    auto current = path.left(3);
#else
    if (!path.startsWith('/') || path.startsWith("//")) return {};
    auto current = QStringLiteral("/");
#endif
    const auto parts = path.mid(current.size());
    if (parts == "." || !parts.isValidUtf16() || !TicketPaths::safeRelative(parts) || !TicketPaths::allowedName(parts)) return {};
    current = current.toUpper();
    if (!pins.drive) pins.drive = std::make_shared<ProjectFileAccess::DriveBinding>(current);
    if (!pins.drive->covers(current)) return {};
    if (!pins.mapped()) {
        pins.directories.push_back(std::make_unique<ProjectFileAccess::Directory>(current));
        if (pins.directories.back()->resolved != current) return {};
    }
    for (const auto& part : parts.split('/')) {
        if ((createUnlessCancelled && createUnlessCancelled->load()) || (rpcCancelled && rpcCancelled->load())) return {};
        if (!pinChild(current, part, createUnlessCancelled != nullptr, pins, true)) return {};
    }
    return current;
}

inline bool inScope(const QStringList& directories, const QString& path) {
    for (const QString& dir : directories)
        if (dir == "." || ProjectFileAccess::within(dir, path)) return true;
    return false;
}
}

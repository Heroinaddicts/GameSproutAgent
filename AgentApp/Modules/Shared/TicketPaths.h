#pragma once

#include "ProjectFileAccess.h"
#include <QSet>

namespace TicketPaths {
inline bool allowedName(const QString& path) {
    static const QSet<QString> excluded{
        ".git", ".hg", ".svn", ".ssh", ".gnupg", ".aws", ".azure", ".kube", ".docker", ".codex", ".codex_diy",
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

inline bool inScope(const QStringList& directories, const QString& path) {
    for (const QString& dir : directories)
        if (dir == "." || ProjectFileAccess::within(dir, path)) return true;
    return false;
}
}

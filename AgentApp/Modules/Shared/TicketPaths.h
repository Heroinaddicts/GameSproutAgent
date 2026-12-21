#pragma once

#include "ProjectFileAccess.h"
#include <QSet>
#include <atomic>

namespace TicketPaths {
inline constexpr qint64 IsolationFileBytes = 512LL * 1024 * 1024;

// The budget relay consumes this same list when checking a live candidate.
struct SourceRules {
    QSet<QString> excluded;
    QStringList prefixes, suffixes, git;
    SourceRules() {
#define EXACT(name) excluded.insert(QStringLiteral(name));
#define PREFIX(name) prefixes.append(QStringLiteral(name));
#define SUFFIX(name) suffixes.append(QStringLiteral(name));
#define GIT_ARG(arg) git.append(QStringLiteral(arg));
#include "TicketSourceRules.def"
#undef GIT_ARG
#undef SUFFIX
#undef PREFIX
#undef EXACT
    }
};

inline const SourceRules& sourceRules() {
    static const SourceRules rules;
    return rules;
}

inline bool allowedName(const QString& path) {
    const auto& rules=sourceRules();
    for (const QString& part : path.toLower().split('/')) {
        if (rules.excluded.contains(part)) return false;
        for (const auto& prefix : rules.prefixes) if (part.startsWith(prefix)) return false;
        for (const auto& suffix : rules.suffixes) if (part.endsWith(suffix)) return false;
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

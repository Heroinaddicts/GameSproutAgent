#pragma once

#include "ProjectOutputPath.h"

namespace DocumentOutput {
namespace detail {
inline bool accessibleOutput(const QString& root, const QString& relative, const ProjectFileAccess::DriveBinding& drive) {
    // A missing suffix is created only by the authorized writer.
    auto current = root;
    for (const auto& part : relative.split('/')) {
        if (part == ".") continue;
        current = QDir(current).filePath(part);
        const QFileInfo info(current);
        if (ProjectFileAccess::isLink(info) || (info.exists() && !info.isDir())) return false;
        if (!info.exists()) break;
        if (ProjectFileAccess::Directory(current, &drive).resolved != current) return false;
    }
    return true;
}

inline QString externalPrefix(const QString& project, const QString& output, const QStringList& scope,
                              const ProjectFileAccess::DriveBinding& drive, const QString& configured,
                              const QString* expected = nullptr) {
    if (configured.isEmpty() || scope.isEmpty() || !drive.covers(project) ||
        !ProjectFileAccess::within(configured,output) || !output.isValidUtf16() ||
        !QDir::isAbsolutePath(configured) || configured.startsWith("//") || QDir::cleanPath(configured) != configured)
        return {};
    for (const auto& dir : scope)
        if (!TicketPaths::safeRelative(dir) || !TicketPaths::allowedName(dir) || ProjectOutputPath::isReserved(dir)) return {};
    const auto volume = configured.left(configured.indexOf('/') + 1);
    const auto tail = output.mid(volume.size());
    if (configured == volume || !TicketPaths::safeRelative(tail) || !TicketPaths::allowedName(tail)) return {};
    const auto prefix = ProjectOutputPath::Prefix.chopped(1).toString() + output.mid(configured.size());
    if (output != configured) {
        const auto suffix = ProjectOutputPath::relative(prefix);
        if (suffix.isEmpty() || ProjectOutputPath::isReserved(suffix)) return {};
    }
    const auto check = [&](const ProjectFileAccess::DriveBinding& binding) {
        if (!binding.covers(output) || (expected && (expected->isNull() || !binding.matches(*expected)))) return false;
        // A different drive letter or spelling must not bypass project responsibilities.
        auto source = drive.physicalPath(project), external = binding.physicalPath(configured);
#ifdef Q_OS_WIN
        source = source.toCaseFolded();
        external = external.toCaseFolded();
#endif
        if (ProjectFileAccess::within(source,external) || ProjectFileAccess::within(external,source)) return false;
        return accessibleOutput(volume,tail,binding) && binding.current();
    };
    const bool valid = drive.covers(output) ? check(drive) : check(ProjectFileAccess::DriveBinding::forPath(configured));
    return valid ? prefix : QString{};
}
} // namespace detail

inline QString ticketOutputDirectory(const QString& project, const QString& output, const QStringList& scope,
                                     const ProjectFileAccess::DriveBinding& drive, const QString& configuredOutput = {}) {
    if (project.isEmpty() || !output.isValidUtf16()) return {};
    if (!ProjectFileAccess::within(project,output))
        return detail::externalPrefix(project,output,scope,drive,configuredOutput);
    const auto relative = output == project ? QStringLiteral(".") : QDir(project).relativeFilePath(output);
    if (!TicketPaths::safeRelative(relative) || !TicketPaths::allowedName(relative) ||
        !TicketPaths::inScope(scope, relative) || ProjectOutputPath::isReserved(relative)) return {};
    return detail::accessibleOutput(project,relative,drive) ? relative : QString{};
}
} // namespace DocumentOutput

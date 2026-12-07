#pragma once

#include "TicketPaths.h"
#include <QDirIterator>
#include <QProcess>

namespace TicketSource {
using TicketPaths::allowedName;
using TicketPaths::safeRelative;
inline bool fail(QString& error, const QString& message) { error = message; return false; }
inline bool transfer(QFile& input, QFileDevice& output, QString& error) {
    while (!input.atEnd()) {
        const auto bytes = input.read(128 * 1024);
        if (input.error() != QFileDevice::NoError) return fail(error,input.errorString());
        if (output.write(bytes) != bytes.size()) return fail(error,output.errorString());
    }
    return true;
}

inline bool copyFile(const QString& source, const QString& destination, const QString& path, QString& error) {
    const auto from = ProjectFileAccess::resolve(source, path);
    if (from.isEmpty()) return fail(error, QStringLiteral("快照文件在读取前已变化：") + path);
    QFile input(from);
    if (!input.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(source, input))
        return fail(error, QStringLiteral("无法读取快照源文件：") + path);
    const auto outputPath = QDir(destination).filePath(path);
    if (!QDir().mkpath(QFileInfo(outputPath).absolutePath())) return fail(error, QStringLiteral("无法建立文件目录：") + path);
    QFile output(outputPath);
    if (!output.open(QIODevice::NewOnly | QIODevice::WriteOnly)) return fail(error, output.errorString());
    if (!transfer(input,output,error)) return false;
    output.close();
    if (output.error() != QFileDevice::NoError) return fail(error, output.errorString());
#ifndef Q_OS_WIN
    if (!output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
              (input.permissions() & (QFileDevice::ExeOwner | QFileDevice::ExeGroup | QFileDevice::ExeOther))))
        return fail(error, output.errorString());
#endif
    return true;
}

inline bool copyTree(const QString& source, const QString& destination, const QString& relative, QString& error) {
    const auto folder = relative.isEmpty() ? source : ProjectFileAccess::resolve(source, relative);
    ProjectFileAccess::Directory opened(folder);
    if (folder.isEmpty() || opened.resolved != folder || !QDir(destination).mkpath(relative.isEmpty() ? "." : relative))
        return fail(error, QStringLiteral("无法建立独立目录：") + relative);
    for (const auto& info : QDir(folder).entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        const auto path = relative.isEmpty() ? info.fileName() : relative + "/" + info.fileName();
        if (!safeRelative(path) || !allowedName(path) || ProjectFileAccess::isLink(info)) continue;
        if (info.isDir()) {
            if (!copyTree(source, destination, path, error)) return false;
        } else if (info.isFile() && !copyFile(source, destination, path, error)) return false;
    }
    return true;
}

inline bool copySource(const QString& source, const QString& destination, QString& error) {
    QDir probe(source);
    while (!QFileInfo::exists(probe.filePath(".git"))) {
        if (!probe.cdUp()) return copyTree(source, destination, {}, error);
    }
    // Read the working bytes, including untracked, non-ignored files. No checkout, hooks or source writes.
    QProcess git;
    git.start("git", {"--no-optional-locks", "-c", "core.fsmonitor=false", "-C", source,
                      "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--"});
    if (!git.waitForFinished(30000) || git.exitStatus() != QProcess::NormalExit || git.exitCode() != 0)
        return fail(error, QStringLiteral("Git 无法枚举工作树：") + QString::fromUtf8(git.readAllStandardError()).left(512));
    QSet<QString> seen;
    const auto listed = git.readAllStandardOutput();
    if (listed.isEmpty() && probe.absolutePath() != source
        && !QDir(source).isEmpty(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden))
        return fail(error, QStringLiteral("父 Git 仓库未列出该非空项目的任何文件。请检查忽略规则或在该项目建立独立仓库。"));
    for (const auto& bytes : listed.split('\0')) {
        const auto path = QString::fromUtf8(bytes);
        if (path.isEmpty() || !allowedName(path) || seen.contains(path)) continue;
        if (path.toUtf8() != bytes || !safeRelative(path))
            return fail(error, QStringLiteral("项目内含不支持的文件路径：") + path);
        seen.insert(path);
        const auto actual = ProjectFileAccess::resolve(source, path);
        if (actual.isEmpty() || !QFileInfo(actual).isFile()) continue; // Deleted working files, links and submodules.
        if (!copyFile(source, destination, path, error)) return false;
    }
    return true;
}

#ifndef Q_OS_WIN
// The outer ticket directory stays private. The guest uses a separate UID and must
// be able to traverse the mounted workspace and read the other components' sources.
inline bool guestReadable(const QString& path, bool directory, QString& error) {
    constexpr auto read = QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther;
    constexpr auto exec = QFileDevice::ExeOwner | QFileDevice::ExeGroup | QFileDevice::ExeOther;
    const bool executable = directory || (QFile::permissions(path) & exec);
    auto permissions = read | QFileDevice::WriteOwner;
    if (executable) permissions |= exec;
    return QFile::setPermissions(path,permissions) || fail(error,QStringLiteral("无法设置隔离副本的读取权限：") + path);
}
#endif

} // namespace TicketSource

#pragma once

#include "TicketPaths.h"
#include "ManagedProcess.h"
#include "CommandScratch.h"
#ifdef Q_OS_WIN
#include "NativeCommandEnvironment.h"
#endif
#include <QDirIterator>
#include <QProcess>
#include <functional>
#include <utility>

namespace TicketSource {
using TicketPaths::allowedName;
using TicketPaths::safeRelative;
enum class Enumeration { Default, RequireComplete };
inline bool fail(QString& error, const QString& message) { error = message; return false; }
inline bool current(const ProjectFileAccess::DriveBinding* drive, QString& error) {
    return !drive || drive->current() || fail(error,QStringLiteral("源码驱动器已变化或无法访问。"));
}
inline bool transfer(QFile& input, QFileDevice& output, QString& error, const std::function<bool()>& stop = {}) {
    while (!input.atEnd()) {
        if (stop && stop()) return fail(error,QStringLiteral("已取消复制。"));
        const auto bytes = input.read(128 * 1024);
        if (input.error() != QFileDevice::NoError) return fail(error,input.errorString());
        if (output.write(bytes) != bytes.size()) return fail(error,output.errorString());
    }
    return true;
}

inline bool copyFile(const QString& source, const QString& destination, const QString& path, QString& error,
                     const std::function<bool()>& stop = {}, const ProjectFileAccess::DriveBinding* drive = nullptr) {
    const auto from = ProjectFileAccess::resolve(source, path);
    if (from.isEmpty()) return fail(error, QStringLiteral("快照文件在读取前已变化：") + path);
    QFile input(from);
    if (!input.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(source, input, drive))
        return fail(error, QStringLiteral("无法读取快照源文件：") + path);
    const auto outputPath = QDir(destination).filePath(path);
    if (!QDir().mkpath(QFileInfo(outputPath).absolutePath())) return fail(error, QStringLiteral("无法建立文件目录：") + path);
    QFile output(outputPath);
    if (!output.open(QIODevice::NewOnly | QIODevice::WriteOnly)) return fail(error, output.errorString());
    if (!transfer(input,output,error,stop)) return false;
    output.close();
    if (output.error() != QFileDevice::NoError) return fail(error, output.errorString());
#ifndef Q_OS_WIN
    if (!output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner |
              (input.permissions() & (QFileDevice::ExeOwner | QFileDevice::ExeGroup | QFileDevice::ExeOther))))
        return fail(error, output.errorString());
#endif
    return true;
}

template<class Visitor>
inline bool visitTree(const QString& source, const QString& relative, const Visitor& visit, QString& error,
                      const ProjectFileAccess::DriveBinding* drive = nullptr,
                      Enumeration enumeration = Enumeration::Default) {
    const auto folder = relative.isEmpty() ? source : ProjectFileAccess::resolve(source, relative);
    ProjectFileAccess::Directory opened(folder, drive);
    if (folder.isEmpty() || opened.resolved != folder)
        return fail(error, QStringLiteral("无法读取源码目录：") + relative);
#ifdef Q_OS_UNIX
    // On Windows the directory handle already requires FILE_LIST_DIRECTORY.
    // A canonical Unix path alone does not guarantee listing and traversal.
    if (enumeration == Enumeration::RequireComplete) {
        const QFileInfo directory(folder);
        if (!directory.isReadable() || !directory.isExecutable())
            return fail(error,QStringLiteral("无法完整枚举源码目录。"));
    }
#endif
    if (!visit(relative,true)) return false;
    for (const auto& info : QDir(folder).entryInfoList(QDir::Dirs | QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot)) {
        const auto path = relative.isEmpty() ? info.fileName() : relative + "/" + info.fileName();
        if (!safeRelative(path) || !allowedName(path) || ProjectFileAccess::isLink(info)) continue;
        if (info.isDir()) {
            if (!visitTree(source, path, visit, error, drive, enumeration)) return false;
        } else if (info.isFile() && !visit(path,false)) return false;
    }
    return true;
}

inline QString repositoryRoot(const QString& source) {
    QDir probe(source);
    while (!QFileInfo::exists(probe.filePath(".git"))) {
        if (!probe.cdUp()) return {};
    }
    return probe.absolutePath();
}

#ifdef Q_OS_WIN
// Match build_tools._system_git and execution_facts._git_command. Never
// expand user variables or resolve a bare program against PATH/the cwd.
inline QString machineGit() {
    const auto directory = [](const wchar_t* key, const wchar_t* name) -> QString {
        for (const DWORD view : {RRF_SUBKEY_WOW6464KEY, RRF_SUBKEY_WOW6432KEY}) {
            wchar_t buffer[32768]{};
            DWORD bytes = sizeof(buffer);
            if (RegGetValueW(HKEY_LOCAL_MACHINE,key,name,view | RRF_RT_REG_SZ | RRF_NOEXPAND,
                             nullptr,buffer,&bytes) != ERROR_SUCCESS) continue;
            const auto path = QDir::fromNativeSeparators(QString::fromWCharArray(buffer));
            if (QDir::isAbsolutePath(path) && (path.mid(1,2) == ":/" || path.startsWith("//"))) return path;
        }
        return {};
    };
    QStringList roots{directory(L"SOFTWARE\\GitForWindows", L"InstallPath")};
    for (const auto* value : {L"ProgramFilesDir", L"ProgramFilesDir (x86)"}) {
        const auto base = directory(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion",value);
        if (!base.isEmpty()) roots.append(QDir(base).filePath("Git"));
    }
    for (const auto& root : std::as_const(roots)) {
        if (root.isEmpty()) continue;
        for (const auto* relative : {"cmd/git.exe", "bin/git.exe"}) {
            const auto program = QDir(root).filePath(relative);
            if (QFileInfo(program).isFile()) return program;
        }
    }
    return {};
}
#endif

inline bool listGitFiles(const QString& source, const QStringList& paths, QByteArray& listed, QString& error,
                         Enumeration enumeration = Enumeration::Default,
                         const CommandScratch::Target& target = {}) {
    // Read the working bytes, including untracked, non-ignored files. No checkout, hooks or source writes.
    QStringList args{"-C",source};
    args += TicketPaths::sourceRules().git;
    // The archive worker queries all attachments together, with a short timeout.
    // For unusually long batches use the same full listing as copySource instead of exceeding argv limits.
    qsizetype length = source.size();
    for (const auto& path : paths) length += path.size() + 3;
    if (length < 30000) args += paths;
    CommandScratch scratch(target);
    if (!scratch.pinForExecution()) return fail(error, QStringLiteral("无法在指定输出目录创建 Git 枚举临时区。"));
    QProcess git;
#ifdef Q_OS_WIN
    const auto program = machineGit();
    if (program.isEmpty()) return fail(error,QStringLiteral("无法定位受控的 Git 程序。"));
    const auto system = NativeCommandEnvironment::detail::systemDirectory();
    if (system.isEmpty()) return fail(error,QStringLiteral("无法定位 Windows 系统目录。"));
    QProcessEnvironment environment;
    // QProcess copies the parent's PATH and SystemRoot if left unset.
    const auto systemPaths = NativeCommandEnvironment::detail::systemPaths(environment,system);
    environment.insert("PATH",systemPaths.join(';'));
    environment.insert("GIT_CONFIG_NOSYSTEM","1");
    environment.insert("GIT_CONFIG_GLOBAL","NUL");
    environment.insert("GIT_ATTR_NOSYSTEM","1");
    environment.insert("GIT_NO_REPLACE_OBJECTS","1");
#else
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto& key : environment.keys())
        if (key.startsWith("GIT_",Qt::CaseInsensitive)) environment.remove(key);
#endif
    environment.insert("GIT_TERMINAL_PROMPT","0");
    scratch.apply(environment);
    git.setProcessEnvironment(environment);
    git.setWorkingDirectory(scratch.path());
#ifdef Q_OS_MACOS
    if (!ManagedProcess::prepare(git)) return fail(error,QStringLiteral("无法管理 Git 枚举进程。"));
    git.start("/usr/bin/git",args);
#elif defined(Q_OS_WIN)
    git.start(program,args);
#else
    git.start("git", args);
#endif
    if (!git.waitForFinished(paths.isEmpty() ? 30000 : 1500)) {
        const auto reason = git.errorString();
        if (!ManagedProcess::stop(git,1000)) {
            scratch.preserve();
            return fail(error,QStringLiteral("无法确认 Git 枚举进程树已停止。"));
        }
        return fail(error, QStringLiteral("Git 枚举工作树失败或超时：") + reason);
    }
    if (!ManagedProcess::stop(git,1000)) {
        scratch.preserve();
        return fail(error,QStringLiteral("无法确认 Git 枚举进程树已停止。"));
    }
    const auto diagnostics = git.readAllStandardError();
    const bool failed = git.exitStatus() != QProcess::NormalExit || git.exitCode() != 0;
    // ls-files may exit successfully with an incomplete listing. Do not
    // interpret or expose diagnostics when evidence requires a complete view.
    if (enumeration == Enumeration::RequireComplete && (failed || !diagnostics.isEmpty()))
        return fail(error,QStringLiteral("无法确认 Git 工作树枚举完整。"));
    if (failed)
        return fail(error, QStringLiteral("Git 无法枚举工作树：") + QString::fromUtf8(diagnostics).left(512));
    if (!scratch.current()) return fail(error,QStringLiteral("Git 枚举期间临时区已变化。"));
    listed = git.readAllStandardOutput();
    return true;
}

inline bool checkIncluded(const QString& root, const QStringList& paths, QString& error,
                          const ProjectFileAccess::DriveBinding* drive = nullptr,
                          const CommandScratch::Target& target = {}) {
    if (paths.isEmpty()) return true;
    const QFileInfo project(root);
    const ProjectFileAccess::Directory opened(root,drive);
    if (root.isEmpty() || root.startsWith("//") || !project.isDir() || opened.resolved != root || ProjectFileAccess::isLink(project))
        return fail(error, QStringLiteral("无法核对构建源码根目录。"));
    for (const auto& path : paths) {
        if (!safeRelative(path) || !allowedName(path) || path == ".")
            return fail(error, QStringLiteral("构建源码不允许该附件路径：") + path);
    }
    if (!repositoryRoot(root).isEmpty()) {
        QByteArray listed;
        if (!listGitFiles(root,paths,listed,error,Enumeration::Default,target)) return false;
        const auto names = listed.split('\0');
        const QSet<QByteArray> included(names.cbegin(),names.cend());
        for (const auto& path : paths) {
            if (!included.contains(path.toUtf8()))
                return fail(error, QStringLiteral("构建源码未包含该附件，请检查 Git 忽略规则或子模块：") + path);
        }
    }
    for (const auto& path : paths) {
        const auto actual = ProjectFileAccess::resolve(root,path);
        QFile file(actual);
        if (actual.isEmpty() || !QFileInfo(actual).isFile() || !file.open(QIODevice::ReadOnly)
                || !ProjectFileAccess::openedWithin(root,file,drive))
            return fail(error, QStringLiteral("附件不是可读取的构建源文件：") + path);
    }
    return current(drive,error);
}

// Keep build staging and delivery revalidation on exactly the same source filters.
template<class Visitor>
inline bool visitSource(const QString& source, const Visitor& visit, QString& error,
                        const ProjectFileAccess::DriveBinding* drive = nullptr,
                        Enumeration enumeration = Enumeration::Default,
                        const CommandScratch::Target& target = {}) {
    if (source.isEmpty() || source.startsWith("//") || ProjectFileAccess::inScratch(source) || (drive && !drive->covers(source))
        || ProjectFileAccess::isLink(QFileInfo(source)))
        return fail(error,QStringLiteral("无法确认源码目录。"));
    const ProjectFileAccess::Directory pinned(source,drive);
    if (pinned.resolved != source) return fail(error,QStringLiteral("源码工作区已变化。"));
    const auto repository = repositoryRoot(source);
    if (repository.isEmpty())
        return visitTree(source, {}, visit, error, drive, enumeration) && current(drive,error);
    QByteArray listed;
    if (!listGitFiles(source,{},listed,error,enumeration,target)) return false;
    QSet<QString> seen;
    if (listed.isEmpty() && repository != source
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
        if (!visit(path,false)) return false;
    }
    return current(drive,error);
}

inline bool copySource(const QString& source, const QString& destination, QString& error,
                       const ProjectFileAccess::DriveBinding* drive = nullptr,
                       const CommandScratch::Target& target = {}) {
    return visitSource(source, [&](const QString& path, bool directory) {
        if (!directory) return copyFile(source, destination, path, error, {}, drive);
        return QDir(destination).mkpath(path.isEmpty() ? "." : path)
            || fail(error, QStringLiteral("无法建立独立目录：") + path);
    }, error, drive, Enumeration::Default, target);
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

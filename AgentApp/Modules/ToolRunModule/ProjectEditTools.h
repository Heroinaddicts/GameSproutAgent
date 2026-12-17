#pragma once

#include "ProjectReadTools.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketPaths.h"
#include "../Shared/WorkspaceAccess.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QStringConverter>
#include <QUuid>
#include <cstdio>
#include <memory>
#include <vector>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ProjectEditTools {
using ProjectReadTools::Result;

inline Result result(bool ok, QJsonObject body) {
    body["ok"] = ok;
    return {ok, QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact)), body};
}

inline Result error(const QString& code, const QString& message, const QString& path) {
    return result(false, {{"code", code}, {"message", message}, {"path", path}});
}

inline Result unverified(const QString& path) {
    auto receipt = error("WRITE_OUTCOME_UNKNOWN",
        "The mapped file could not be verified after publication. Reconnect and check the current contents before editing.",path);
    receipt.publicationUnverified = true;
    return receipt;
}

inline QString version(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

// Require a writable regular file with no other directory entries, including hard links.
inline bool load(const QString& root, const QString& path, int limit, QByteArray& bytes,
                 const ProjectFileAccess::DriveBinding* drive) {
    const QFileInfo info(path);
    QFile file(path);
    if (!info.isFile() || !info.isWritable() || ProjectFileAccess::isLink(info)
        || !file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly) || !ProjectFileAccess::openedWithin(root, file, drive)
        || file.size() > limit) return false;
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION metadata{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (!GetFileInformationByHandle(handle, &metadata) || metadata.nNumberOfLinks != 1
        || ProjectFileAccess::handlePath(handle, drive) != path) return false;
#else
    struct stat metadata{};
    if (::fstat(file.handle(), &metadata) || !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1
        || !(metadata.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH))) return false;
#endif
    bytes = file.read(limit + 1);
    return file.error() == QFile::NoError && bytes.size() <= limit && bytes.size() == file.size();
}

#ifdef Q_OS_WIN
// A share can permit sibling renames without allowing a client to merge
// security descriptors. Use rename for replacement only when the staged
// file already has the target's owner, group and discretionary permissions.
inline QByteArray filePermissions(const std::wstring& path) {
    constexpr auto flags = OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD required = 0;
    QByteArray security(4096, '\0');
    if (!GetFileSecurityW(path.c_str(), flags, security.data(), DWORD(security.size()), &required)) {
        const auto code = GetLastError();
        if (code != ERROR_INSUFFICIENT_BUFFER || !required || required > 1024 * 1024) return {};
        security.resize(required, '\0');
        if (!GetFileSecurityW(path.c_str(), flags, security.data(), DWORD(security.size()), &required)) return {};
    }
    if (!IsValidSecurityDescriptor(security.data())) return {};
    const auto length = GetSecurityDescriptorLength(security.data());
    if (!length || length > security.size()) return {};
    security.resize(length);
    return security;
}
#endif

inline bool publish(const QString& staged, const QString& path, bool create, bool mapped) {
#ifdef Q_OS_WIN
    const auto from = ProjectFileAccess::nativeFileName(staged).toStdWString();
    const auto to = ProjectFileAccess::nativeFileName(path).toStdWString();
    if (create) return MoveFileW(from.c_str(), to.c_str());
    if (mapped) {
        const auto permissions = filePermissions(to);
        const auto stagedPermissions = filePermissions(from);
        if (!permissions.isEmpty() && stagedPermissions == permissions)
            return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    return ReplaceFileW(to.c_str(), from.c_str(), nullptr, 0, nullptr, nullptr);
#else
    Q_UNUSED(mapped);
    const auto from = QFile::encodeName(staged), to = QFile::encodeName(path);
    // link atomically fails if a competing creator has published the target.
    return create ? ::link(from.constData(), to.constData()) == 0 : ::rename(from.constData(), to.constData()) == 0;
#endif
}

struct Pins {
    std::shared_ptr<const ProjectFileAccess::DriveBinding> drive;
    std::vector<std::unique_ptr<ProjectFileAccess::Directory>> directories;

    bool mapped() const { return drive && drive->mapped(); }
    bool current() const { return !drive || drive->current(); }
    QString lockPath(const QString& path) const { return drive ? drive->physicalPath(path) : path; }
};

inline bool matchesPublication(const QString& root, const QString& path, const QString& hash, int limit, const Pins& pins) {
    const QFileInfo info(path);
    QFile file(path);
    if (path.isEmpty() || !info.isFile() || ProjectFileAccess::isLink(info)
        || !file.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(root, file, pins.drive.get())
        || file.size() > limit) return false;
    const auto bytes = file.read(limit + 1);
    return file.error() == QFile::NoError && bytes.size() <= limit && bytes.size() == file.size()
        && version(bytes) == hash;
}

inline bool singleOutputName(const QString& relative) {
    return !relative.isEmpty() && !relative.contains('/') && !ProjectOutputPath::isReserved(relative);
}

inline bool pinChild(QString& directory, const QString& part, bool create, Pins& pins, bool configured = false) {
    using namespace ProjectFileAccess;
    const auto next = QDir(directory).filePath(part);
    if (isLink(QFileInfo(next))) return false;
    if (create && !QFileInfo::exists(next)) {
        if (!pins.current()) return false;
        QDir(directory).mkdir(part);
    }
    pins.directories.push_back(std::make_unique<Directory>(next, pins.drive.get()));
    const auto& physical = pins.directories.back()->resolved;
#ifdef Q_OS_WIN
    // A user-entered existing directory can differ in case. Keep the spelling from its handle.
    if (physical.compare(next, configured ? Qt::CaseInsensitive : Qt::CaseSensitive) != 0) return false;
#else
    Q_UNUSED(configured);
    if (physical != next) return false;
#endif
    if (!QFileInfo(next).isDir() || isLink(QFileInfo(next))) return false;
    directory = physical;
    return true;
}

// Pin from the drive root down. Only new output files can authorize creating missing directories.
inline QString pinConfiguredDirectory(const QString& configured, Pins& pins, const std::atomic_bool* createUnlessCancelled = nullptr,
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

// The host supplies one resolved directory, never a selector from tool arguments.
// Keep its handle and (for a mapped workspace) the share binding for the whole operation.
inline bool pinWorkspace(const QString& root, Pins& pins, bool allowMapped, const QString& expected = {}) {
    using namespace ProjectFileAccess;
    if (root.isEmpty() || !QDir::isAbsolutePath(root) || root.startsWith("//")) return false;
    if (allowMapped) {
        pins.drive = std::make_shared<DriveBinding>(DriveBinding::forPath(root));
        if (!pins.drive->available() || (!expected.isNull() && !pins.drive->matches(expected))) return false;
        if (pins.mapped() && !QDir(root).isRoot()) return pinConfiguredDirectory(root, pins) == root;
    }
    if (!QFileInfo(root).isDir() || isLink(QFileInfo(root))) return false;
    pins.directories.push_back(std::make_unique<Directory>(root,pins.drive.get()));
    return pins.directories.back()->resolved == root;
}

// Resolve the destination volume before preparing an export. This only pins
// the drive, so a cancelled or failed command never creates output folders.
inline bool bindOutput(const QString& directory, const QString& expected, const Pins& project, Pins& destination) {
    using ProjectFileAccess::DriveBinding;
    const auto path = QDir::fromNativeSeparators(directory);
    destination.drive = project.drive && project.drive->covers(path)
        ? project.drive : std::make_shared<DriveBinding>(DriveBinding::forPath(path));
    return destination.drive->available() && (expected.isNull() || destination.drive->matches(expected));
}

// Called only after the host has selected the physical root and checked the published argument schema.
inline Result execute(const QString& projectRoot, const QString& name, const QJsonObject& args,
                      const std::atomic_bool& cancelled, int limit, Pins projectPins, const QString& outputDirectory = {},
                      const QByteArray* commandOutput = nullptr, const std::atomic_bool* rpcCancelled = nullptr,
                      Pins destination = {}) {
    using namespace ProjectFileAccess;
    const bool create = name == "create_file" || name == "export_command";
    const auto cancelledNow = [&] { return cancelled.load() || (rpcCancelled && rpcCancelled->load()); };
    const auto requested = args["path"].toString();
    const bool exporting = !outputDirectory.isEmpty();
    const auto rel = exporting ? ProjectOutputPath::relative(requested) : requested;
    const auto previous = create ? QStringLiteral("absent") : args["expected_version"].toString();
    const auto reject = [&](const QString& code, const QString& message) { return error(code, message, requested); };
    const auto stopped = [&] { return reject("CANCELLED", "Operation cancelled before publication."); };
    const auto invalid = [&] { return reject("INVALID_PATH", "Use a project-relative file path without links or sensitive names."); };
    const auto changed = [&] { return reject("VERSION_CHANGED", "File changed or disappeared. Read it again before editing."); };
    const auto exists = [&] { return reject("ALREADY_EXISTS", exporting ? "Choose another output file name."
        : "Use read_file then edit_file to change an existing file."); };
    if (name == "export_command") {
        if (!exporting || !singleOutputName(rel) || !commandOutput || commandOutput->isEmpty() || commandOutput->size() > limit)
            return reject("INVALID_OUTPUT", "Expected a complete, non-empty export up to 8 MiB.");
    } else if (commandOutput) return invalid();
    if (exporting) {
        if (!create || args.contains("root") || rel.isEmpty()) return invalid();
    } else if (ProjectOutputPath::isReserved(rel) || rel == "." || !TicketPaths::safeRelative(rel)
               || !TicketPaths::allowedName(rel)) return invalid();
    static const QRegularExpression sha(QStringLiteral("\\A[a-f0-9]{64}\\z"));
    auto before = args["old_text"].toString();
    auto after = args[create ? "content" : "new_text"].toString();
    if (exporting && !commandOutput && after.size() > DocumentLimits::DocumentUnits)
        return reject("INVALID_ARGUMENT", QStringLiteral("文档最多 %1 个 UTF-16 单元。").arg(DocumentLimits::DocumentUnits));
    if ((!create && !sha.match(previous).hasMatch()) || before.size() > limit || after.size() > limit
        || !DocumentLimits::validText(before) || !DocumentLimits::validText(after))
        return reject("INVALID_ARGUMENT", "Supply bounded UTF-8 text and, when editing, the SHA-256 from read_file.");

    if (cancelledNow()) return stopped();
    auto& pins = exporting ? destination : projectPins;
    if (!projectPins.current() || (exporting && (!destination.drive || !destination.current())))
        return reject("INVALID_WORKSPACE",QStringLiteral("项目或输出目录的驱动器映射已变化。"));
    const auto root = exporting ? pinConfiguredDirectory(outputDirectory, pins, &cancelled, rpcCancelled) : projectRoot;
    if (root.isEmpty()) return cancelledNow() ? stopped()
        : reject("INVALID_WORKSPACE", "Expected an available, non-root output directory without links or sensitive names.");
    const auto path = QDir(root).filePath(rel);
    WorkspaceAccess access;
    if (!access.acquire(pins.lockPath(path),WorkspaceAccess::Write,cancelledNow,WorkspaceAccess::WriteWaitMs))
        return cancelledNow() ? stopped() : reject(access.busy() ? "WORKSPACE_BUSY" : "LOCK_UNAVAILABLE",access.reason());
    if (cancelledNow()) return stopped();
    const auto parent = QFileInfo(path).absolutePath();
    const auto saved = [&](const QString& status, const QString& hash) {
        QJsonObject body{{"path", requested}, {"base_version", previous}, {"version", hash}, {"status", status}};
        if (exporting) body["output_path"] = path;
        if (commandOutput) {
            body["bytes"] = qint64(commandOutput->size());
            body["exit_code"] = 0;
        }
        auto receipt = result(true, body);
        if (pins.mapped()) receipt.publicationDriveIdentity = pins.drive->identity();
        return receipt;
    };
    auto directory = root;
    const auto parts = rel.split('/');
    for (qsizetype i = 0; i + 1 < parts.size(); ++i) {
        if (cancelledNow()) return stopped();
        if (!pinChild(directory, parts[i], create, pins)) return invalid();
    }
    if (directory != parent || isLink(QFileInfo(path))) return invalid();
    QByteArray original, updated;
    if (create) {
        if (QFileInfo::exists(path)) return exists();
        updated = commandOutput ? *commandOutput : after.toUtf8();
    } else {
        if (!QFileInfo::exists(path)) return changed();
        if (!load(root, path, limit, original, pins.drive.get()))
            return reject("UNREADABLE", "Expected a writable, unlinked regular file up to 8 MiB.");
        if (version(original) != previous) return changed();
        QStringDecoder decoder(QStringConverter::Utf8, QStringConverter::Flag::Stateless);
        QString content = decoder(original);
        if (decoder.hasError() || !DocumentLimits::validText(content)) return reject("NON_TEXT", "Editing requires valid UTF-8 text.");
        // Model-visible lines omit CR. Match uniform LF and CRLF files in their native style.
        const auto crlf = content.count("\r\n");
        if (!crlf || crlf == content.count('\n')) {
            for (QString* part : {&before, &after}) {
                part->replace("\r\n", "\n");
                if (crlf) part->replace("\n", "\r\n");
            }
        }
        const auto index = content.indexOf(before);
        if (index < 0 || (before.isEmpty() ? !content.isEmpty() : content.indexOf(before, index + 1) >= 0))
            return reject("CONTEXT_MISMATCH", "old_text must identify exactly one occurrence in the current file.");
        content.replace(index, before.size(), after);
        updated = content.toUtf8();
        if (original.startsWith("\xef\xbb\xbf")) updated.prepend("\xef\xbb\xbf");
        if (cancelled.load()) return stopped();
        if (updated == original) return saved("unchanged", previous);
    }
    if (updated.size() > limit) return reject("SIZE_OR_ENCODING", "Result exceeds 8 MiB.");
    const auto hash = version(updated);
    if (cancelledNow()) return stopped();
    const auto temporary = QDir(parent).filePath(".agentapp-" + QUuid::createUuid().toString(QUuid::Id128));
    QFile output(temporary);
    // A remote server may not recognize this machine's owner SID. Inherit the
    // destination's ACL for mapped files, keeping exclusive creation everywhere.
    const auto mode = QIODevice::NewOnly | QIODevice::WriteOnly;
    const bool opened = pins.mapped() ? output.open(mode)
                                      : output.open(mode, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    if (!opened) return reject("WRITE_FAILED", output.errorString());
    auto cleanup = qScopeGuard([&] { output.close(); if (pins.current()) QFile::remove(temporary); });
    if (!openedWithin(root, output, pins.drive.get()) || output.write(updated) != updated.size() || !output.flush())
        return reject("WRITE_FAILED", output.errorString());
#ifndef Q_OS_WIN
    if (!create && !output.setPermissions(QFile::permissions(path))) return reject("WRITE_FAILED", output.errorString());
#endif
    output.close();
    if (output.error() != QFile::NoError) return reject("WRITE_FAILED", output.errorString());
    if (resolve(root, QFileInfo(rel).path()) != parent
        || isLink(QFileInfo(path)) || isLink(QFileInfo(temporary))) return invalid();
    QByteArray current;
    if (!create && (!load(root, path, limit, current, pins.drive.get()) || current != original)) return changed();
    if (cancelledNow()) return stopped();
    if (!pins.current() || (exporting && !projectPins.current())) return invalid();
    if (!publish(temporary, path, create, pins.mapped())) {
#ifdef Q_OS_WIN
        const auto reason = QStringLiteral("Could not publish the staged file (Windows %1).").arg(GetLastError());
#else
        const auto reason = QStringLiteral("Could not publish the staged file.");
#endif
        return create && QFileInfo::exists(path) ? exists() : reject("WRITE_FAILED", reason);
    }
#ifdef Q_OS_WIN
    cleanup.dismiss();
    if (pins.mapped() && !matchesPublication(root, path, hash, limit, pins)) return unverified(requested);
#else
    if (!create) cleanup.dismiss();
#endif
    return saved(create ? "added" : "modified", hash);
}
}

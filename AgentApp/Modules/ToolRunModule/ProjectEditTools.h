#pragma once

#include "ProjectReadTools.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketPaths.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QStringConverter>
#include <QUuid>
#include <cstdio>
#include <memory>
#include <mutex>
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

inline QString version(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

inline bool validText(const QString& text) {
    if (!text.isValidUtf16()) return false;
    for (const auto c : text)
        if (c.unicode() < 32 && c != '\n' && c != '\r' && c != '\t' && c != '\f') return false;
    return true;
}

// Require a writable regular file with no other directory entries, including hard links.
inline bool load(const QString& root, const QString& path, int limit, QByteArray& bytes) {
    const QFileInfo info(path);
    QFile file(path);
    if (!info.isFile() || !info.isWritable() || ProjectFileAccess::isLink(info)
        || !file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly) || !ProjectFileAccess::openedWithin(root, file)
        || file.size() > limit) return false;
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION metadata{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (!GetFileInformationByHandle(handle, &metadata) || metadata.nNumberOfLinks != 1
        || ProjectFileAccess::handlePath(handle) != path) return false;
#else
    struct stat metadata{};
    if (::fstat(file.handle(), &metadata) || !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1
        || !(metadata.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH))) return false;
#endif
    bytes = file.read(limit + 1);
    return file.error() == QFile::NoError && bytes.size() <= limit && bytes.size() == file.size();
}

inline bool publish(const QString& staged, const QString& path, bool create) {
#ifdef Q_OS_WIN
    const auto from = ProjectFileAccess::nativeFileName(staged).toStdWString();
    const auto to = ProjectFileAccess::nativeFileName(path).toStdWString();
    // No overwrite for creation. ReplaceFile carries the original ACL across an edit.
    return create ? MoveFileW(from.c_str(), to.c_str())
                  : ReplaceFileW(to.c_str(), from.c_str(), nullptr, 0, nullptr, nullptr);
#else
    const auto from = QFile::encodeName(staged), to = QFile::encodeName(path);
    // link atomically fails if a competing creator has published the target.
    return create ? ::link(from.constData(), to.constData()) == 0 : ::rename(from.constData(), to.constData()) == 0;
#endif
}

using Pins = std::vector<std::unique_ptr<ProjectFileAccess::Directory>>;

inline bool singleOutputName(const QString& relative) {
    return !relative.isEmpty() && !relative.contains('/') && !ProjectOutputPath::isReserved(relative);
}

inline bool pinChild(QString& directory, const QString& part, bool create, Pins& pins, bool configured = false) {
    using namespace ProjectFileAccess;
    const auto next = QDir(directory).filePath(part);
    if (isLink(QFileInfo(next))) return false;
    if (create && !QFileInfo::exists(next)) QDir(directory).mkdir(part);
    pins.push_back(std::make_unique<Directory>(next));
    const auto& physical = pins.back()->resolved;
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

// Pin from the local volume down, including ancestors of a not-yet-created output directory.
// Receipt recovery passes no creation permit and must never recreate missing directories.
inline QString outputRoot(const QString& configured, Pins& pins, const std::atomic_bool* createUnlessCancelled = nullptr,
                          const std::atomic_bool* rpcCancelled = nullptr) {
    const auto path = QDir::fromNativeSeparators(configured);
#ifdef Q_OS_WIN
    static const QRegularExpression localDrive(QStringLiteral("^[A-Za-z]:/"));
    if (!localDrive.match(path).hasMatch()) return {};
    auto current = path.left(3).toUpper();
#else
    if (!path.startsWith('/') || path.startsWith("//")) return {};
    auto current = QStringLiteral("/");
#endif
    const auto parts = path.mid(current.size());
    if (parts == "." || !parts.isValidUtf16() || !TicketPaths::safeRelative(parts) || !TicketPaths::allowedName(parts)) return {};
#ifdef Q_OS_WIN
    const auto volume = QDir::toNativeSeparators(current);
    const auto type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(volume.utf16()));
    if (type == DRIVE_REMOTE || type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR) return {};
#endif
    pins.push_back(std::make_unique<ProjectFileAccess::Directory>(current));
    if (pins.back()->resolved != current) return {};
    for (const auto& part : parts.split('/')) {
        if ((createUnlessCancelled && createUnlessCancelled->load()) || (rpcCancelled && rpcCancelled->load())) return {};
        if (!pinChild(current, part, createUnlessCancelled != nullptr, pins, true)) return {};
    }
    return current;
}

// Called only after the host has selected the physical root and checked the published argument schema.
inline Result execute(const QString& projectRoot, const QString& name, const QJsonObject& args,
                      const std::atomic_bool& cancelled, int limit, const QString& outputDirectory = {},
                      const QByteArray* commandOutput = nullptr, const std::atomic_bool* rpcCancelled = nullptr) {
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
    if ((!create && !sha.match(previous).hasMatch()) || before.size() > limit || after.size() > limit
        || !validText(before) || !validText(after))
        return reject("INVALID_ARGUMENT", "Supply bounded UTF-8 text and, when editing, the SHA-256 from read_file.");

    // Serialize ordinary writes across the worker pool, including aliases of the same root.
    static std::mutex writes;
    const std::lock_guard lock(writes);
    if (cancelledNow()) return stopped();
    Pins pins;
    const auto root = exporting ? outputRoot(outputDirectory, pins, &cancelled, rpcCancelled) : projectRoot;
    if (root.isEmpty()) return cancelledNow() ? stopped()
        : reject("INVALID_WORKSPACE", "Expected a local, non-root output directory without links or sensitive names.");
    const auto path = QDir(root).filePath(rel);
    const auto parent = QFileInfo(path).absolutePath();
    const auto saved = [&](const QString& status, const QString& hash) {
        QJsonObject body{{"path", requested}, {"base_version", previous}, {"version", hash}, {"status", status}};
        if (exporting) body["output_path"] = path;
        if (commandOutput) {
            body["bytes"] = qint64(commandOutput->size());
            body["exit_code"] = 0;
        }
        return result(true, body);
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
        if (!load(root, path, limit, original)) return reject("UNREADABLE", "Expected a writable, unlinked regular file up to 8 MiB.");
        if (version(original) != previous) return changed();
        QStringDecoder decoder(QStringConverter::Utf8, QStringConverter::Flag::Stateless);
        QString content = decoder(original);
        if (decoder.hasError() || !validText(content)) return reject("NON_TEXT", "Editing requires valid UTF-8 text.");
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
    if (!output.open(QIODevice::NewOnly | QIODevice::WriteOnly, QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        return reject("WRITE_FAILED", output.errorString());
    auto cleanup = qScopeGuard([&] { output.close(); QFile::remove(temporary); });
    if (!openedWithin(root, output) || output.write(updated) != updated.size() || !output.flush())
        return reject("WRITE_FAILED", output.errorString());
#ifndef Q_OS_WIN
    if (!create && !output.setPermissions(QFile::permissions(path))) return reject("WRITE_FAILED", output.errorString());
#endif
    output.close();
    if (output.error() != QFile::NoError) return reject("WRITE_FAILED", output.errorString());
    if (resolve(root, QFileInfo(rel).path()) != parent
        || isLink(QFileInfo(path)) || isLink(QFileInfo(temporary))) return invalid();
    QByteArray current;
    if (!create && (!load(root, path, limit, current) || current != original)) return changed();
    if (cancelledNow()) return stopped();
    if (!publish(temporary, path, create))
        return create && QFileInfo::exists(path) ? exists() : reject("WRITE_FAILED", "Could not publish the staged file.");
#ifdef Q_OS_WIN
    cleanup.dismiss();
#else
    if (!create) cleanup.dismiss();
#endif
    return saved(create ? "added" : "modified", hash);
}
}

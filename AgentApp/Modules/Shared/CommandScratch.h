#pragma once

#include "ProjectFileAccess.h"
#include <QDebug>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QThread>
#include <QUuid>

#ifndef Q_OS_WIN
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Own this on the worker running the command. Keep the lease until the process
// tree has stopped and the host has read any receipts it needs to publish.
class CommandScratch final {
public:
    explicit CommandScratch(const QString& projectRoot = {}) {
        const QString root = scratchRoot(projectRoot, true);
        if (root.isEmpty()) return;
        ProjectFileAccess::Directory anchor(root);
        if (anchor.resolved != root) return;
        const auto name = QUuid::createUuid().toString(QUuid::Id128);
        const auto path = QDir(root).filePath(name);
        lease_.setFileName(path + ".lease");
        if (!lease_.open(QIODevice::ReadWrite | QIODevice::NewOnly)) return;
        const auto rollback = qScopeGuard([&] {
            if (path_.isEmpty()) lease_.remove();
        });
        if (!lock(lease_) || !makeDirectory(path)) return;
        identity_ = directoryId(path);
        const auto record = stamp(name, identity_);
        if (identity_.isEmpty() || lease_.write(record) != record.size() || !lease_.flush()) {
            QDir().rmdir(path); // Empty, newly created directory only.
            return;
        }
        path_ = path;
    }

    CommandScratch(const CommandScratch&) = delete;
    CommandScratch& operator=(const CommandScratch&) = delete;
    ~CommandScratch() {
        if (!cleanup()) qWarning() << "Deferred cleanup of command scratch" << path_;
    }

    bool isValid() const { return !path_.isEmpty(); }
    QString path() const { return path_; }
    QString filePath(const QString& name) const {
        if (!isValid() || !ProjectFileAccess::validRelative(name)) return {};
        return QDir(path_).filePath(name);
    }

    // Only change the command's environment. Other sessions may be running in parallel.
    void apply(QProcessEnvironment& env) const {
        if (!isValid()) return;
        const auto native = QDir::toNativeSeparators(path_);
        for (const auto* key : {"TEMP", "TMP", "TMPDIR", "AGENTAPP_SCRATCH"}) env.insert(key, native);
    }

    bool cleanup() {
        if (!isValid()) return true;
        const auto root = QFileInfo(path_).absolutePath();
        ProjectFileAccess::Directory anchor(root);
        if (anchor.resolved != root || ProjectFileAccess::isLink(QFileInfo(root))) return false;
        // A WSL mount or child working-directory handle can outlive its launcher briefly.
        for (const auto delay : {0u, 15u, 30u, 60u, 120u, 240u, 480u}) {
            if (delay) QThread::msleep(delay);
            if (removeOwned(path_, identity_)) {
                path_.clear();
                return lease_.remove();
            }
        }
        return false;
    }

    // Inspect only sibling lease records. No recursive search for files by
    // suffix, no path read from a lease, no age-based guesses about liveness.
    static void recover() {
        const auto root = scratchRoot({}, false);
        if (root.isEmpty()) return;
        ProjectFileAccess::Directory anchor(root);
        if (anchor.resolved != root) return;
        const auto records = QDir(root).entryInfoList({"*.lease"}, QDir::Files | QDir::NoSymLinks, QDir::Unsorted);
        static const QRegularExpression validName(QStringLiteral("^[0-9a-f]{32}\\z"));
        for (const auto& info : records) {
            const auto name = info.completeBaseName();
            if (!validName.match(name).hasMatch() || ProjectFileAccess::isLink(info)) continue;
            QFile lease(info.absoluteFilePath());
            if (!lease.open(QIODevice::ReadOnly) || !lock(lease) || lease.size() > 256
                || !ProjectFileAccess::openedWithin(root, lease)) continue;
            const auto record = lease.readAll();
            const auto prefix = stamp(name, {});
            if (!record.startsWith(prefix) || record.size() <= prefix.size()) continue;
            if (removeOwned(QDir(root).filePath(name), record.mid(prefix.size()))) lease.remove();
        }
    }

private:
    static bool makeDirectory(const QString& path) {
#ifdef Q_OS_WIN
        return QDir().mkdir(path);
#else
        return ::mkdir(QFile::encodeName(path).constData(), 0700) == 0;
#endif
    }

    static QString scratchRoot(const QString& projectRoot, bool create) {
        const auto temp = QFileInfo(QDir::tempPath()).canonicalFilePath();
        if (temp.isEmpty() || temp.startsWith("//") || QDir(temp).isRoot()) return {};
        auto root = QDir(temp).filePath("GameSprout-AgentApp-command-scratch");
#ifndef Q_OS_WIN
        root += "-" + QString::number(::geteuid());
#endif
        if (!projectRoot.isEmpty()) {
            auto project = QFileInfo(projectRoot).canonicalFilePath();
            if (project.isEmpty()) project = QDir::cleanPath(QFileInfo(projectRoot).absoluteFilePath());
            if (ProjectFileAccess::within(project.toCaseFolded(), root.toCaseFolded()) ||
                ProjectFileAccess::within(root.toCaseFolded(), project.toCaseFolded())) return {};
        }
        if (create && !QFileInfo::exists(root)) makeDirectory(root);
        if (ProjectFileAccess::isLink(QFileInfo(root)) || directoryId(root).isEmpty()) return {};
        return root;
    }

    static QByteArray stamp(const QString& name, const QByteArray& identity) {
        return "AgentApp.CommandScratch/1:" + name.toLatin1() + ':' + identity;
    }

    // A kernel lock is released on abnormal process exit, including when the
    // PID is immediately re-used. The file lives outside the writable scratch.
    static bool lock(QFile& file) {
#ifdef Q_OS_WIN
        OVERLAPPED range{};
        const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
        return LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range);
#else
        return ::flock(file.handle(), LOCK_EX | LOCK_NB) == 0;
#endif
    }

#ifdef Q_OS_WIN
    static QByteArray id(const BY_HANDLE_FILE_INFORMATION& info) {
        return QByteArray::number(info.dwVolumeSerialNumber) + ':' + QByteArray::number(info.nFileIndexHigh)
            + ':' + QByteArray::number(info.nFileIndexLow) + ':' + QByteArray::number(info.ftCreationTime.dwHighDateTime)
            + ':' + QByteArray::number(info.ftCreationTime.dwLowDateTime);
    }

    static QByteArray directoryId(const QString& path) {
        const auto native = ProjectFileAccess::nativeFileName(path);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return {};
        const auto guard = qScopeGuard([&] { CloseHandle(handle); });
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
        return id(info);
    }

    static bool removeOwned(const QString& path, const QByteArray& expected) {
        // Open the link itself, never its target. Pin every ancestor throughout
        // enumeration, and delete by handle instead of reopening a path.
        const auto native = ProjectFileAccess::nativeFileName(path);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),
            FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
        const auto guard = qScopeGuard([&] { CloseHandle(handle); });
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info)) return false;
        const bool link = info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;
        const bool directory = info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        if (!expected.isEmpty() && (link || !directory || id(info) != expected)) return false;
        if (directory && !link) {
            const QDir dir(path);
            const auto entries = dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                                                QDir::Unsorted);
            for (const auto& child : entries)
                if (!removeOwned(dir.filePath(child), {})) return false;
        }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
            if (link || info.nNumberOfLinks != 1) return false;
            FILE_BASIC_INFO attr{};
            attr.FileAttributes = FILE_ATTRIBUTE_NORMAL;
            if (!SetFileInformationByHandle(handle, FileBasicInfo, &attr, sizeof(attr))) return false;
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }
#else
    static QByteArray id(const struct stat& info) {
        return QByteArray::number(qulonglong(info.st_dev)) + ':' + QByteArray::number(qulonglong(info.st_ino));
    }

    static QByteArray directoryId(const QString& path) {
        struct stat info{};
        if (::lstat(QFile::encodeName(path).constData(), &info) || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0077)) return {};
        return id(info);
    }

    static bool removeDirectory(int parent, const char* name, const QByteArray& expected, dev_t device) {
        const int fd = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT;
        DIR* dir = ::fdopendir(fd);
        if (!dir) { ::close(fd); return false; }
        const auto guard = qScopeGuard([&] { ::closedir(dir); });
        struct stat info{};
        if (::fstat(fd, &info) || id(info) != expected || info.st_dev != device) return false;
        while (const auto* entry = ::readdir(dir)) {
            const auto* child = entry->d_name;
            if (!qstrcmp(child, ".") || !qstrcmp(child, "..")) continue;
            struct stat item{};
            if (::fstatat(fd, child, &item, AT_SYMLINK_NOFOLLOW)) return false;
            if (S_ISDIR(item.st_mode)) {
                if (!removeDirectory(fd, child, id(item), device)) return false;
            } else if (::unlinkat(fd, child, 0)) return false;
        }
        return !::fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW)
            && id(info) == expected && !::unlinkat(parent, name, AT_REMOVEDIR);
    }

    static bool removeOwned(const QString& path, const QByteArray& expected) {
        const QFileInfo info(path);
        const auto parent = ::open(QFile::encodeName(info.absolutePath()).constData(),
                                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (parent < 0) return false;
        const auto guard = qScopeGuard([&] { ::close(parent); });
        struct stat data{};
        return !::fstat(parent, &data)
            && removeDirectory(parent, QFile::encodeName(info.fileName()).constData(), expected, data.st_dev);
    }
#endif
    QString path_;
    QByteArray identity_;
    QFile lease_;
};

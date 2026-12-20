#pragma once

#include "PlatformCapabilities.h"
#include "ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QSet>
#include <QThread>
#include <QtEndian>
#include <functional>
#include <utility>
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
#include <cerrno>
#include <sys/stat.h>
#endif

// All host plugins and processes of this account use the same empty lock file.
// Each path owns one byte range. Shared ancestors permit concurrent siblings,
// but a proposed file and a child of that file cannot both be published.
// Locks belong to an open handle, so closing it or losing the process releases
// every reservation. Never unlink the lock file while other handles may exist.
class WorkspaceAccess final {
public:
    enum Mode { Read, Write };
    static constexpr int WriteWaitMs = 750;
    WorkspaceAccess() = default;
    WorkspaceAccess(const WorkspaceAccess&) = delete;
    WorkspaceAccess& operator=(const WorkspaceAccess&) = delete;
    ~WorkspaceAccess() {
#ifdef Q_OS_WIN
        for (auto offset : std::as_const(held_)) {
            auto position = at(offset);
            UnlockFileEx(handle(),0,1,0,&position);
        }
#endif
    }

    bool acquire(QString path, Mode mode, const std::function<bool()>& cancelled = {}, int waitMs = 0) {
        if (cancelled && cancelled()) return false;
        path = QDir::cleanPath(QDir::fromNativeSeparators(path));
        if (!QDir::isAbsolutePath(path)) return false;
        if (!file_.isOpen() && !open()) return false;
#ifdef Q_OS_WIN
        path = path.toCaseFolded();
#elif defined(Q_OS_MACOS)
        // A lock can conservatively conflict across aliases. Never fold a
        // grant or the path opened for I/O, even on a case-insensitive volume.
        path = path.normalized(QString::NormalizationForm_D).toCaseFolded();
#endif
        QDeadlineTimer deadline(waitMs);
        for (qsizetype i = 0; i < path.size(); ) {
            const auto slash = path.indexOf('/',i);
            const bool leaf = slash < 0;
            const auto part = leaf ? path : path.left(slash);
            i = slash + 1;
            if (!leaf && (part.isEmpty() || part.endsWith(':'))) continue;
            const auto digest = QCryptographicHash::hash(part.toUtf8(),QCryptographicHash::Sha256);
            const auto key = qFromBigEndian<quint64>(digest.constData()) & 0x3fffffffffffffffULL;
            if (held_.contains(key)) {
                // A repeated read needs no new lock. Never silently upgrade a
                // shared ancestor to an exclusive target on this handle.
                if (leaf && mode == Write) { busy_ = true; return false; }
            } else {
                while (!tryLock(key,leaf && mode == Write)) {
                    if (!busy_ || deadline.hasExpired() || (cancelled && cancelled())) return false;
                    QThread::msleep(5);
                }
                held_.insert(key);
            }
            if (leaf) return true;
        }
        return false;
    }

    bool busy() const { return busy_; }
    QString reason() const {
        if (busy_) return QStringLiteral("目标路径正被其他操作占用，请等待完成后重新读取当前版本。");
        const auto capability = PlatformCapabilities::files();
        return capability.available ? QStringLiteral("无法取得工作区锁，请检查当前账户的缓存目录权限和文件系统支持。")
                                    : capability.reason;
    }

private:
    QFile file_;
    QSet<quint64> held_;
    bool busy_ = false;

    bool open() {
        if (!PlatformCapabilities::files().available) return false;
        const auto directory = PlatformCapabilities::lockDirectory();
        if (directory.isEmpty() || !QDir().mkpath(directory) || ProjectFileAccess::isLink(QFileInfo(directory))) return false;
        const ProjectFileAccess::Directory cache(directory);
        if (cache.resolved.isEmpty()) return false;
        const auto path = QDir(cache.resolved).filePath("workspace.lock");
        file_.setFileName(path);
        const QFileInfo info(path);
        if (ProjectFileAccess::isLink(info) || (info.exists() && !info.isFile())
            || !file_.open(QIODevice::ReadWrite, QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || !ProjectFileAccess::openedWithin(cache.resolved,file_)) return false;
#ifdef Q_OS_WIN
        BY_HANDLE_FILE_INFORMATION metadata{};
        return GetFileInformationByHandle(handle(),&metadata) && metadata.nNumberOfLinks == 1;
#elif defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
        struct stat metadata{};
        return !::fstat(file_.handle(),&metadata) && S_ISREG(metadata.st_mode)
            && metadata.st_nlink == 1 && metadata.st_uid == ::geteuid();
#else
        return false;
#endif
    }

#ifdef Q_OS_WIN
    HANDLE handle() const { return reinterpret_cast<HANDLE>(_get_osfhandle(file_.handle())); }
    static OVERLAPPED at(quint64 key) {
        OVERLAPPED position{};
        position.Offset = DWORD(key);
        position.OffsetHigh = DWORD(key >> 32);
        return position;
    }
#endif
    bool tryLock(quint64 key, bool exclusive) {
        busy_ = false;
#ifdef Q_OS_WIN
        auto position = at(key);
        const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
        if (LockFileEx(handle(),flags,0,1,0,&position)) return true;
        busy_ = GetLastError() == ERROR_LOCK_VIOLATION;
#elif (defined(Q_OS_LINUX) || defined(Q_OS_MACOS)) && defined(F_OFD_SETLK)
        struct flock lock{};
        lock.l_type = exclusive ? F_WRLCK : F_RDLCK;
        lock.l_whence = SEEK_SET;
        lock.l_start = off_t(key);
        lock.l_len = 1;
        if (!::fcntl(file_.handle(),F_OFD_SETLK,&lock)) return true;
        busy_ = errno == EAGAIN || errno == EACCES;
#endif
        return false;
    }
};

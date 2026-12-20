#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <memory>
#include <vector>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
#elif defined(Q_OS_MACOS)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ProjectFileAccess {
#ifdef Q_OS_WIN
inline QString nativeFileName(const QString& path) {
    auto absolute = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (absolute.startsWith("//") && !absolute.startsWith("//?/")) absolute = "//?/UNC/" + absolute.mid(2);
    else if (!absolute.startsWith("//?/")) absolute.prepend("//?/");
    return QDir::toNativeSeparators(absolute);
}
#endif

inline bool within(const QString& root, const QString& path) {
    const auto prefix = root.endsWith('/') ? root : root + '/';
    return path == root || path.startsWith(prefix);
}

inline bool isLink(const QFileInfo& info) {
#ifdef Q_OS_WIN
    const auto name = nativeFileName(info.absoluteFilePath());
    const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(name.utf16()));
    return (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) || info.isSymLink();
#else
    return info.isSymLink();
#endif
}

#ifdef Q_OS_WIN
inline QString handlePath(HANDLE handle) {
    if (!handle || handle == INVALID_HANDLE_VALUE) return {};
    const DWORD size = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
    if (!size) return {};
    std::wstring buffer(size, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, buffer.data(), size, FILE_NAME_NORMALIZED);
    if (!written || written >= size) return {};
    auto path = QDir::fromNativeSeparators(QString::fromWCharArray(buffer.data(), written));
    if (path.startsWith("//?/UNC/")) return "//" + path.mid(8);
    if (path.startsWith("//?/")) path.remove(0, 4);
    return path;
}
#endif

#ifdef Q_OS_MACOS
// Resolve the descriptor, then prove the directory entry still names it.
// Darwin may return decomposed names. Qt's filesystem decoder returns NFC.
inline QString handlePath(int fd) {
    char name[PATH_MAX]{};
    struct stat opened{}, current{};
    if (fd < 0 || ::fcntl(fd, F_GETPATH, name) || ::fstat(fd,&opened) || ::lstat(name,&current)
        || opened.st_dev != current.st_dev || opened.st_ino != current.st_ino || S_ISLNK(current.st_mode))
        return {};
    return QFile::decodeName(name);
}
#endif

class DriveBinding;

// Keep the enumerated directory in place on Windows and verify the opened target.
class Directory {
public:
    Directory(const QString& path, const DriveBinding* drive);
    explicit Directory(const QString& path) {
#ifdef Q_OS_WIN
        const auto name = nativeFileName(path);
        handle_ = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        resolved = handlePath(handle_);
#elif defined(Q_OS_MACOS)
        handle_ = ::open(QFile::encodeName(path).constData(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
        resolved = handlePath(handle_);
#else
        resolved = QFileInfo(path).canonicalFilePath();
#endif
    }
    ~Directory() {
#ifdef Q_OS_WIN
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#elif defined(Q_OS_MACOS)
        if (handle_ >= 0) ::close(handle_);
#endif
    }
#ifdef Q_OS_MACOS
    bool current() const { return !resolved.isEmpty() && handlePath(handle_) == resolved; }
#endif
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    QString resolved;
private:
#ifdef Q_OS_WIN
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#elif defined(Q_OS_MACOS)
    int handle_ = -1;
#endif
};

// Only explicitly selected project and output roots opt in. Private stores
// continue to compare the unmodified handle path.
class DriveBinding {
public:
    static DriveBinding forPath(const QString& absolutePath) {
        const auto path = QDir::fromNativeSeparators(absolutePath);
        if (path.isEmpty() || path.contains(QChar::Null) || path.startsWith("//")
            || !QDir::isAbsolutePath(path) || QDir::cleanPath(path) != path)
            return DriveBinding(QString{});
#ifdef Q_OS_WIN
        return DriveBinding(path.left(3));
#else
        return DriveBinding(path.startsWith('/') ? QStringLiteral("/") : QString{});
#endif
    }

    explicit DriveBinding(const QString& root) {
#ifdef Q_OS_WIN
        static const QRegularExpression drive(QStringLiteral("\\A[A-Za-z]:/\\z"));
        if (!drive.match(root).hasMatch()) return;
        const auto volume = QDir::toNativeSeparators(root);
        const auto type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(volume.utf16()));
        if (type == DRIVE_REMOTE) {
            if (isLink(QFileInfo(root))) return;
            anchor_ = std::make_unique<Directory>(root);
            auto& share = anchor_->resolved;
            if (share.endsWith('/')) share.chop(1);
            if (!share.startsWith("//") || share.indexOf('/', 2) < 3 || share.endsWith('/')) return;
        } else if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK) {
            return;
        }
        root_ = root.toUpper();
#else
        if (root == "/") root_ = root;
#endif
    }

    bool available() const { return !root_.isEmpty(); }
    bool mapped() const { return available() && anchor_ != nullptr; }
    QString identity() const { return mapped() ? anchor_->resolved : QStringLiteral(""); }
    bool matches(const QString& expected) const {
        return available() && identity().compare(expected,Qt::CaseInsensitive) == 0;
    }
    bool covers(const QString& logical) const {
        return available() && within(root_,logical) && !logical.contains(QChar::Null) && QDir::cleanPath(logical) == logical;
    }
    bool current() const {
        if (!available()) return false;
#ifdef Q_OS_WIN
        return DriveBinding(root_).matches(identity());
#else
        return true;
#endif
    }

    // For coordinating operations on the same share via different letters.
    // Never use this name in place of the selected path for file I/O.
    QString physicalPath(const QString& logical) const {
        if (!covers(logical)) return {};
        if (!mapped()) return logical;
        return root_ == logical ? identity() : identity() + '/' + logical.mid(root_.size());
    }

    QString drivePath(const QString& physical) const {
        if (!available()) return {};
        if (!mapped()) return within(root_, physical) ? physical : QString{};
        const auto& share = anchor_->resolved;
        if (!within(share, physical)) return {};
        return root_ + physical.mid(share.size() + 1);
    }

private:
    QString root_;
    std::unique_ptr<Directory> anchor_;
};

inline Directory::Directory(const QString& path, const DriveBinding* drive) : Directory(path) {
    if (drive) resolved = drive->drivePath(resolved);
}

#ifdef Q_OS_WIN
inline QString handlePath(HANDLE handle, const DriveBinding* drive) {
    const auto physical = handlePath(handle);
    return drive ? drive->drivePath(physical) : physical;
}
#endif

struct DirectoryPins {
    std::shared_ptr<const ProjectFileAccess::DriveBinding> drive;
    std::vector<std::unique_ptr<ProjectFileAccess::Directory>> directories;

    bool mapped() const { return drive && drive->mapped(); }
    bool current() const {
#ifdef Q_OS_MACOS
        for (const auto& dir : directories) if (!dir->current()) return false;
#endif
        return !drive || drive->current();
    }
    QString lockPath(const QString& path) const { return drive ? drive->physicalPath(path) : path; }
};

inline bool pinChild(QString& directory, const QString& part, bool create, DirectoryPins& pins, bool configured = false) {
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

inline const QString ScratchName = QStringLiteral(".agentapp-scratch");

inline bool inScratch(const QString& path) {
    return path.contains(ScratchName, Qt::CaseInsensitive) &&
           QString(path).replace('\\', '/').split('/').contains(ScratchName, Qt::CaseInsensitive);
}

inline bool validRelative(QString path) {
    if (path.isEmpty() || path.size() > 4096) return false;
    path.replace('\\', '/');
    if (path.startsWith('/') || path.contains(QChar::Null)) return false;
    static const QRegularExpression invalid(QStringLiteral(R"([<>:"|?*\x00-\x1f])"));
    static const QRegularExpression device(
        QStringLiteral(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|CLOCK\$|(COM|LPT)[0-9¹²³])\s*(\.|$))"),
        QRegularExpression::CaseInsensitiveOption);
    for (const auto& part : path.split('/')) {
        if (part.isEmpty() || part == ".") continue;
        if (part.endsWith('.') || part.endsWith(' ') || part.contains(invalid) || part.contains(device)) return false;
    }
    return true;
}

inline QString resolve(const QString& root, QString path) {
    if (!validRelative(path)) return {};
    path.replace('\\', '/');
    auto current = root;
    for (const auto& part : path.split('/', Qt::SkipEmptyParts)) {
        if (part == ".") continue;
        QFileInfo next(QDir(current).filePath(part));
        if (isLink(next) || !next.exists()) return {};
        current = next.absoluteFilePath();
    }
    return current;
}

inline bool openedWithin(const QString& root, const QFile& file, const DriveBinding* drive = nullptr) {
#ifdef Q_OS_WIN
    const auto resolved = handlePath(reinterpret_cast<HANDLE>(_get_osfhandle(file.handle())), drive);
    if (drive && drive->mapped() && resolved != file.fileName()) return false;
#else
    Q_UNUSED(drive);
#ifdef Q_OS_MACOS
    const auto resolved = handlePath(file.handle());
    struct stat info{};
    if (resolved.isEmpty() || resolved != file.fileName().normalized(QString::NormalizationForm_C)
        || ::fstat(file.handle(),&info) || !S_ISREG(info.st_mode) || info.st_nlink != 1) return false;
#elif defined(Q_OS_LINUX)
    const auto resolved = QFileInfo(QStringLiteral("/proc/self/fd/%1").arg(file.handle())).canonicalFilePath();
#else
    const auto resolved = QFileInfo(file.fileName()).canonicalFilePath();
#endif
#endif
    return within(root, resolved) && (!inScratch(resolved) || inScratch(root));
}
}

#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <io.h>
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

// Keep the enumerated directory in place on Windows and verify the opened target.
class Directory {
public:
    explicit Directory(const QString& path) {
#ifdef Q_OS_WIN
        const auto name = nativeFileName(path);
        handle_ = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        resolved = handlePath(handle_);
#else
        resolved = QFileInfo(path).canonicalFilePath();
#endif
    }
    ~Directory() {
#ifdef Q_OS_WIN
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#endif
    }
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;
    QString resolved;
private:
#ifdef Q_OS_WIN
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#endif
};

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

inline bool openedWithin(const QString& root, const QFile& file) {
#ifdef Q_OS_WIN
    const auto resolved = handlePath(reinterpret_cast<HANDLE>(_get_osfhandle(file.handle())));
#elif defined(Q_OS_LINUX)
    const auto resolved = QFileInfo(QStringLiteral("/proc/self/fd/%1").arg(file.handle())).canonicalFilePath();
#else
    const auto resolved = QFileInfo(file.fileName()).canonicalFilePath();
#endif
    return within(root, resolved);
}
}

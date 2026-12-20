#pragma once

#include "../Shared/ProjectFileAccess.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <atomic>
#include <memory>
#include <vector>

#ifdef Q_OS_WIN
#include <QScopeGuard>
#include <bcrypt.h>
#include <fcntl.h>
#else
#include <sys/stat.h>
#endif

namespace CodexExecutable {

inline QStringList programs() {
#ifdef Q_OS_WIN
    return {"codex.exe", "codex-code-mode-host.exe", "codex-exec-server.exe",
            "codex-command-runner.exe", "codex-windows-sandbox-setup.exe"};
#else
    return {"codex"};
#endif
}

#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
inline bool directExecutable(const QString& path) {
    struct stat status{};
    const QFileInfo info(path);
    return ::lstat(QFile::encodeName(path).constData(),&status) == 0 &&
           S_ISREG(status.st_mode) && status.st_nlink == 1 && info.isExecutable() &&
           info.canonicalFilePath() == path;
}
#endif

// The bundle's sealed resource tree is the only installation location.
// Resolve the same path for launcher verification and every transport start.
inline QString runtimeDirectory(const QString& applicationDir) {
    if (!QDir::isAbsolutePath(applicationDir)) return {};
#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
    if (!applicationDir.endsWith(".app/Contents/MacOS") ||
        QDir::cleanPath(applicationDir) != applicationDir) return {};
    const auto host = applicationDir + "/AgentApp";
    if (QCoreApplication::applicationFilePath() != host || !directExecutable(host)) return {};
    const auto runtime = QDir::cleanPath(applicationDir + "/../Resources/codex-runtime");
    const QFileInfo directory(runtime);
    if (!directory.isDir() || directory.canonicalFilePath() != runtime) return {};
    return runtime;
#else
    return QDir(applicationDir).filePath("codex-runtime");
#endif
}

inline QString bundledPath(const QString& applicationDir) {
    const auto directory = runtimeDirectory(applicationDir);
    return directory.isEmpty() ? QString{} : QDir(directory).filePath(programs().first());
}

// Path selection never reads the environment. Full verification belongs on the IO thread.
inline QString resolve(const QString& applicationDir) {
    const auto path = bundledPath(applicationDir);
    if (path.isEmpty()) return {};
#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
    if (!directExecutable(path)) return {};
#else
    const QFileInfo binary(path), directory(binary.absolutePath());
    if (!directory.isDir() || ProjectFileAccess::isLink(directory) ||
        !binary.isFile() || ProjectFileAccess::isLink(binary) || !binary.isExecutable()) return {};
#endif
    return path;
}

namespace Detail {

// Hash the already opened, pinned file. Windows CNG avoids running Qt's
// unoptimized software SHA-256 over the entire package in Debug builds.
inline bool matchesDigest(QFile& file, QByteArray& buffer, const QByteArray& expected,
                          const std::atomic_bool& cancelled) {
#ifdef Q_OS_WIN
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return false;
    const auto close = qScopeGuard([&] { BCryptCloseAlgorithmProvider(algorithm, 0); });
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0))) return false;
    const auto destroy = qScopeGuard([&] { BCryptDestroyHash(hash); });
#else
    QCryptographicHash hash(QCryptographicHash::Sha256);
#endif
    while (!cancelled.load()) {
        const auto count = file.read(buffer.data(), buffer.size());
        if (count < 0) return false;
        if (!count) break;
#ifdef Q_OS_WIN
        if (!BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()),
                                           static_cast<ULONG>(count), 0))) return false;
#else
        hash.addData(QByteArrayView(buffer.constData(), count));
#endif
    }
    if (cancelled.load()) return false;
#ifdef Q_OS_WIN
    QByteArray digest(32, Qt::Uninitialized);
    if (file.error() != QFileDevice::NoError || file.pos() != file.size() ||
        !BCRYPT_SUCCESS(BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(digest.data()), 32, 0))) return false;
    return digest.toHex() == expected;
#else
    return hash.result().toHex() == expected;
#endif
}

class PackageFile {
public:
    explicit PackageFile(const QString& path) : file(path) {}

    bool open() {
        const QFileInfo info(file.fileName());
        if (!info.isFile() || ProjectFileAccess::isLink(info)) return false;
#ifdef Q_OS_WIN
        // Hold this exact file without write/delete sharing through child exit.
        const auto name = ProjectFileAccess::nativeFileName(file.fileName());
        HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION status{};
        if (!GetFileInformationByHandle(handle, &status) || status.nNumberOfLinks != 1 ||
            (status.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
            CloseHandle(handle);
            return false;
        }
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
        if (fd == -1) { CloseHandle(handle); return false; }
        if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
            _close(fd);
            return false;
        }
        return true;
#else
        return file.open(QIODevice::ReadOnly) && ::fstat(file.handle(), &opened_) == 0 && matches();
#endif
    }

    bool matches() const {
#ifdef Q_OS_WIN
        return file.isOpen();
#else
        struct stat current{};
        if (::lstat(QFile::encodeName(file.fileName()).constData(), &current) ||
            !S_ISREG(current.st_mode) || current.st_nlink != 1 || current.st_dev != opened_.st_dev ||
            current.st_ino != opened_.st_ino || current.st_size != opened_.st_size) return false;
#ifdef Q_OS_MACOS
        return current.st_ctimespec.tv_sec == opened_.st_ctimespec.tv_sec &&
               current.st_ctimespec.tv_nsec == opened_.st_ctimespec.tv_nsec;
#else
        return current.st_ctim.tv_sec == opened_.st_ctim.tv_sec && current.st_ctim.tv_nsec == opened_.st_ctim.tv_nsec;
#endif
#endif
    }

    QFile file;
#ifndef Q_OS_WIN
private:
    struct stat opened_{};
#endif
};

} // namespace Detail

// deploy.py owns provenance checks. The host pins the raw manifest bytes. Recheck
// the exact installed names and contents at each launch, without caching by commit.
class Package {
public:
    explicit Package(const QString& applicationDir)
        : directory_(runtimeDirectory(applicationDir)), lock_(directory_.path()) {}

    bool check(const QByteArray& manifestSha256, QString& error, const std::atomic_bool& cancelled,
               bool requireAnchor = true) {
        error = QStringLiteral("Codex 配套目录缺失或不安全，请重新部署完整的 codex-runtime。");
        if (!validDirectory()) return false;
        error = QStringLiteral("Codex 文件清单缺失或与当前应用不匹配，请重新部署配套程序。");
        auto* manifest = open("manifest.json");
        if (!manifest || manifest->size() <= 0 || manifest->size() > 1024 * 1024) return false;
        const auto bytes = manifest->readAll();
        if (bytes.size() != manifest->size() || manifest->error() != QFileDevice::NoError ||
            ((requireAnchor || !manifestSha256.isEmpty()) &&
             QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != manifestSha256)) return false;
        const auto document = QJsonDocument::fromJson(bytes).object();
        const auto files = document.value("files").toObject();
        auto names = programs();
        names.sort();
        if (document.value("schema") != "agentapp-codex-runtime-v2" || files.keys() != names) return false;

        error = QStringLiteral("Codex 配套文件不完整或包含多余文件，请重新部署完整的 codex-runtime。");
        auto expected = names;
        expected.append("manifest.json");
        expected.sort();
        if (entries() != expected) return false;
        QByteArray buffer(1024 * 1024, Qt::Uninitialized);
        for (const auto& name : names) {
            if (cancelled.load()) return false;
            error = QStringLiteral("Codex 配套程序 %1 缺失、损坏或不可执行，请重新部署。").arg(name);
            auto* file = open(name);
            if (!file || !QFileInfo(directory_.filePath(name)).isExecutable() || file->size() <= 0) return false;
            if (!Detail::matchesDigest(*file, buffer, files.value(name).toString().toLatin1(), cancelled)) return false;
        }
        error = QStringLiteral("Codex 配套文件在校验期间发生变化，请重新打开会话。");
        if (!validDirectory() || entries() != expected) return false;
        for (const auto& item : opened_) if (!item->matches()) return false;
        error.clear();
        return true;
    }

private:
    bool validDirectory() const {
        if (!directory_.isAbsolute() || !directory_.exists() || lock_.resolved.isEmpty() ||
            ProjectFileAccess::isLink(QFileInfo(directory_.absolutePath()))) return false;
#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
        return lock_.resolved == directory_.path() && lock_.current() &&
               QFileInfo(directory_.path()).canonicalFilePath() == directory_.path();
#else
        return true;
#endif
    }

    QFile* open(const QString& name) {
        auto& item = opened_.emplace_back(std::make_unique<Detail::PackageFile>(directory_.filePath(name)));
        return item->open() ? &item->file : nullptr;
    }

    QStringList entries() const {
        // QDir caches directory listings, so take a fresh view for both checks.
        return QDir(directory_.absolutePath()).entryList(
            QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    }

    QDir directory_;
    ProjectFileAccess::Directory lock_;
    std::vector<std::unique_ptr<Detail::PackageFile>> opened_;
};

inline bool verify(const QString& applicationDir, const QByteArray& manifestSha256, QString& error) {
    if (!QDir::isAbsolutePath(applicationDir)) {
        error = QStringLiteral("无法确定 Codex 配套程序所在目录。");
        return false;
    }
    return Package(applicationDir).check(manifestSha256, error, std::atomic_bool{false});
}

} // namespace CodexExecutable

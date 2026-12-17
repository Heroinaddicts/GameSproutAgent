#pragma once

#include <QCoreApplication>
#include <QProcessEnvironment>

#ifdef Q_OS_WIN
#include "ProjectFileAccess.h"
#include <QScopeGuard>
#endif

namespace NativeCommandEnvironment {
#ifdef Q_OS_WIN
namespace detail {
inline QString systemDirectory() {
    wchar_t buffer[MAX_PATH + 1]{};
    const auto size = GetSystemDirectoryW(buffer, MAX_PATH + 1);
    if (!size || size > MAX_PATH) return {};
    return QDir::fromNativeSeparators(QString::fromWCharArray(buffer, int(size)));
}

inline QString powershell(const QString& system) {
    return system + QStringLiteral("/WindowsPowerShell/v1.0/powershell.exe");
}

inline bool localDirectory(const QString& path) {
    if (!QDir::isAbsolutePath(path) || path.startsWith("//") || path.contains(';') ||
        ProjectFileAccess::isLink(QFileInfo(path))) return false;
    const ProjectFileAccess::Directory directory(path);
    return !directory.resolved.isEmpty() && directory.resolved.compare(path, Qt::CaseInsensitive) == 0;
}

// GameSproutCodex will discover another shell when the supplied image is
// invalid. Reject it before app-server starts, without executing a probe.
inline bool validHost(const QString& path) {
    const auto native = ProjectFileAccess::nativeFileName(path);
    const auto file = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto close = qScopeGuard([&] { CloseHandle(file); });
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        ProjectFileAccess::handlePath(file).compare(path, Qt::CaseInsensitive) != 0) return false;
    const auto image = CreateFileMappingW(file, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr);
    if (!image) return false;
    CloseHandle(image);
    return true;
}

inline QStringList systemPaths(QProcessEnvironment& env, const QString& system) {
    const auto windows = QFileInfo(system).absolutePath();
    const auto root = QDir::toNativeSeparators(windows);
    env.insert("SystemRoot", root);
    env.insert("SystemDrive", root.left(2));
    env.insert("WINDIR", root);
    env.insert("ComSpec", QDir::toNativeSeparators(system + "/cmd.exe"));
    env.insert("PATHEXT", ".COM;.EXE;.BAT;.CMD");
    return {QDir::toNativeSeparators(system), root, QDir::toNativeSeparators(system + "/Wbem"),
            QDir::toNativeSeparators(QFileInfo(powershell(system)).absolutePath())};
}
} // namespace detail
#endif

inline bool configure(QProcessEnvironment& env, QString& error) {
#ifdef Q_OS_WIN
    const auto app = QDir::fromNativeSeparators(QCoreApplication::applicationDirPath());
    const auto folder = app + "/GameSproutCommandHost";
    const auto host = folder + "/powershell.exe";
    const auto system = detail::systemDirectory();
    if (!detail::localDirectory(app) || !detail::localDirectory(folder) || !detail::validHost(host)) {
        error = QStringLiteral("内置 Windows 命令入口缺失或无效，请重新部署：%1").arg(host);
        return false;
    }
    if (system.isEmpty() || !detail::localDirectory(system) || !QFileInfo(detail::powershell(system)).isFile()) {
        error = QStringLiteral("无法定位系统 Windows PowerShell。");
        return false;
    }
    auto paths = detail::systemPaths(env, system);
    paths.append(QDir::toNativeSeparators(app));
    env.insert("PATH", paths.join(';'));
    env.insert("CODEX_POWERSHELL_PATH", QDir::toNativeSeparators(host));
#else
    Q_UNUSED(env);
    Q_UNUSED(error);
#endif
    return true;
}
} // namespace NativeCommandEnvironment

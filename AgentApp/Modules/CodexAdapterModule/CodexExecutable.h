#pragma once

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QString>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <appmodel.h>
#include <vector>
#endif

namespace CodexExecutable {

// A present but incomplete deployment must not select a different system CLI.
inline QString bundledPath(const QString& applicationDir) {
    if (!QDir::isAbsolutePath(applicationDir)) return {};
    const QFileInfo runtime(QDir(applicationDir).filePath("codex-runtime"));
    if (!runtime.exists() && !runtime.isSymLink()) return {};
#ifdef Q_OS_WIN
    return QDir(runtime.filePath()).filePath("codex.exe");
#else
    return QDir(runtime.filePath()).filePath("codex");
#endif
}

inline QString resolve(const QString& applicationDir) {
    const QString override = qEnvironmentVariable("AGENTAPP_CODEX_EXE");
    if (!override.isEmpty()) return override;
    const QString bundled = bundledPath(applicationDir);
    if (!bundled.isEmpty()) {
        const QFileInfo executable(bundled);
        return executable.isFile() && executable.isExecutable() ? bundled : QString{};
    }

    const QString path = QStandardPaths::findExecutable("codex");
    if (!path.isEmpty()) return path;
#ifdef Q_OS_WIN
    // MSIX 桌面安装的命令行程序有独立目录，在资源管理器双击启动时通常不在 PATH。
    const wchar_t* family = L"OpenAI.Codex_2p2nqsd0c76g0";
    UINT32 count = 0, characters = 0;
    if (GetPackagesByPackageFamily(family, &count, nullptr, &characters, nullptr) == ERROR_INSUFFICIENT_BUFFER) {
        std::vector<PWSTR> names(count);
        std::vector<wchar_t> backing(characters);
        if (GetPackagesByPackageFamily(family, &count, names.data(), &characters, backing.data()) == ERROR_SUCCESS) {
            for (const auto* name : names) {
                UINT32 size = 0;
                if (GetPackagePathByFullName(name, &size, nullptr) != ERROR_INSUFFICIENT_BUFFER) continue;
                std::vector<wchar_t> location(size);
                if (GetPackagePathByFullName(name, &size, location.data()) != ERROR_SUCCESS) continue;
                const QString binary = QDir(QString::fromWCharArray(location.data())).filePath("app/resources/codex.exe");
                if (QFileInfo(binary).isFile()) return binary;
            }
        }
    }
#elif defined(Q_OS_MACOS) || defined(Q_OS_LINUX)
    // Desktop launchers may omit the Codex installer's default per-user bin directory from PATH.
    return QStandardPaths::findExecutable("codex", {QDir::home().filePath(".local/bin")});
#endif
    return {};
}

} // namespace CodexExecutable

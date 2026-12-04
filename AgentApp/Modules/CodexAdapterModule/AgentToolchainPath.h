#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>

// Each line of this optional user-level file names one executable directory.
// Never read executable search paths from the project being inspected.
inline bool AddLocalToolPaths(QProcessEnvironment& environment, const QString& data, QString& error) {
    QFile file(QDir(data).filePath("toolchain-paths.txt"));
    if (!file.exists()) return true;
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        error = file.errorString() + QStringLiteral(" · ") + file.fileName();
        return false;
    }
    const auto separator = QDir::listSeparator();
    auto paths = environment.value("PATH").split(separator, Qt::SkipEmptyParts);
    for (const auto& line : QString::fromUtf8(file.readAll()).split('\n')) {
        const auto path = line.trimmed();
        if (path.isEmpty() || path.startsWith('#')) continue;
        if (!QDir::isAbsolutePath(path) || path.contains(separator)) {
            error = QStringLiteral("%1 中的工具目录必须是独立的绝对路径：%2").arg(file.fileName(), path);
            return false;
        }
        // A removed optional toolchain must not prevent other projects or chat from starting.
        if (QFileInfo(path).isDir()) {
            const auto native = QDir::toNativeSeparators(QDir::cleanPath(path));
            if (!paths.contains(native)) paths.append(native);
        }
    }
    environment.insert("PATH", paths.join(separator));
    return true;
}

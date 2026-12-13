#include "CodexExecutable.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>

namespace {
// Only path resolution is exercised. None of these files contain a program.
bool placeholder(const QString& path) {
    QFile file(path);
    if (!QDir().mkpath(QFileInfo(path).absolutePath()) || !file.open(QIODevice::WriteOnly)) return false;
    file.close();
#ifndef Q_OS_WIN
    if (!file.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner)) return false;
#endif
    return true;
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir temp;
    if (!temp.isValid()) return 1;
#ifdef Q_OS_WIN
    const QString name = "codex.exe";
#else
    const QString name = "codex";
#endif
    const auto application = temp.filePath("installed app");
    const auto bundle = application + "/codex-runtime";
    const auto packaged = bundle + "/" + name;
    const auto project = temp.filePath("project");
    const auto systemBin = temp.filePath("system bin");
    const auto fallback = systemBin + "/" + name;
    const auto custom = temp.filePath("explicit override") + "/" + name;
    const auto original = QDir::currentPath();
    const auto restore = qScopeGuard([&] { QDir::setCurrent(original); });
    if (!QDir().mkpath(application) || !placeholder(fallback) || !placeholder(custom) ||
        !placeholder(project + "/codex-runtime/" + name) || !QDir::setCurrent(project) ||
        !qputenv("PATH", QFile::encodeName(QDir::toNativeSeparators(systemBin))) ||
        !qunsetenv("AGENTAPP_CODEX_EXE")) {
        qCritical() << "Cannot prepare isolated executable paths";
        return 1;
    }
    const auto expect = [&](const char* scenario, const QString& expected) {
        const auto actual = CodexExecutable::resolve(application);
        if (expected.isEmpty() ? actual.isEmpty() :
            (QFileInfo(actual).isAbsolute() && QFileInfo(actual) == QFileInfo(expected))) return true;
        qCritical() << scenario << "expected" << expected << "got" << actual;
        return false;
    };

    if (!expect("No package: use PATH, ignore the project's codex-runtime", fallback)) return 1;
    if (!QDir().mkpath(bundle) || !expect("Empty package must block PATH", {})) return 1;
    if (!QDir().mkpath(packaged) || !expect("A directory cannot stand in for the binary", {})) return 1;
    if (!QDir().rmdir(packaged) || !placeholder(packaged) ||
        !expect("Application package takes precedence over PATH", packaged)) return 1;
#ifndef Q_OS_WIN
    if (!QFile::setPermissions(packaged, QFileDevice::ReadOwner) ||
        !expect("Non-executable package must block PATH", {}) ||
        !QFile::setPermissions(packaged, QFileDevice::ReadOwner | QFileDevice::ExeOwner)) return 1;
#endif
    if (!qputenv("AGENTAPP_CODEX_EXE", QFile::encodeName(custom)) ||
        !expect("Explicit override takes precedence over the package and PATH", custom)) return 1;
    if (!QFile::remove(packaged) || !expect("Explicit override with an incomplete package", custom)) return 1;
    if (!qunsetenv("AGENTAPP_CODEX_EXE") || !expect("Missing packaged binary after override removal", {})) return 1;
    return 0;
}

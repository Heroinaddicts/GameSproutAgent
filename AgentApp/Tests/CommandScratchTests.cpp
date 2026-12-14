#include "../Modules/Shared/CommandScratch.h"

#include <QCoreApplication>
#include <QProcess>
#include <QTemporaryDir>
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

namespace {
bool writeFile(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::NewOnly) && f.write("test") == 4;
}

bool directoryLink(const QString& link, const QString& target) {
#ifdef Q_OS_WIN
    return QProcess::execute("cmd.exe", {"/d", "/c", "mklink", "/J", QDir::toNativeSeparators(link),
                                        QDir::toNativeSeparators(target)}) == 0;
#else
    return QFile::link(target, link);
#endif
}

int exercise(const QString& exe) {
    const auto base = QFileInfo(QDir::tempPath()).canonicalFilePath();
    CHECK(!base.isEmpty());
    CHECK(!CommandScratch(base).isValid()); // The entire scratch root would be inside this project.
    const auto project = QDir(base).filePath("project");
    CHECK(QDir().mkdir(project) && writeFile(project + "/keep"));
    CommandScratch live(project);
    CHECK(live.isValid() && writeFile(live.filePath("keep")));
    const auto root = QFileInfo(live.path()).absolutePath();
    CHECK(root.startsWith(base + "/"));
    CHECK(!CommandScratch(root + "/other").isValid());
    CHECK(live.filePath("../outside").isEmpty());
    CHECK(live.filePath(project).isEmpty());
    const auto foreign = root + "/01111111111111111111111111111111";
    CHECK(QDir().mkdir(foreign) && writeFile(foreign + "/keep") && writeFile(foreign + ".lease"));
    QString path;
    {
        CommandScratch scratch;
        path = scratch.path();
        CHECK(scratch.isValid() && path != live.path());
        auto env = QProcessEnvironment::systemEnvironment();
        scratch.apply(env);
        for (const auto* key : {"TEMP", "TMP", "TMPDIR", "AGENTAPP_SCRATCH"})
            CHECK(QDir::fromNativeSeparators(env.value(key)) == path);
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(exe, {"--child"});
        CHECK(process.waitForFinished() && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0);
        CHECK(QFile::exists(path + "/child.tmp"));
        CHECK(QDir().mkpath(path + "/nested/.hidden") && writeFile(path + "/nested/.hidden/temporary"));
        CHECK(QFile::setPermissions(path + "/child.tmp", QFileDevice::ReadOwner));
        CHECK(directoryLink(path + "/nested/link", project));
        CommandScratch::recover();
        CHECK(QFile::exists(path + "/child.tmp"));
    }
    CHECK(!QFile::exists(path) && !QFile::exists(path + ".lease") && QFile::exists(project + "/keep"));
    {
        // A build script may clear its own scratch at exit.
        CommandScratch emptied;
        const auto emptyPath = emptied.path();
        CHECK(emptied.isValid() && QDir().rmdir(emptyPath));
        CHECK(emptied.cleanup() && !QFile::exists(emptyPath + ".lease"));
    }

    // An independent process in this same temp root must be left alone until its lease closes.
    QProcess other;
    other.start(exe, {"--hold"});
    CHECK(other.waitForReadyRead());
    const auto abandoned = QString::fromUtf8(other.readLine().trimmed());
    CHECK(abandoned.startsWith(root + "/") && QFile::exists(abandoned + "/temporary"));
    CommandScratch::recover();
    CHECK(QFile::exists(abandoned + "/temporary"));
    other.kill();
    CHECK(other.waitForFinished());
#ifdef Q_OS_WIN
    QFile busy(abandoned + "/temporary");
    CHECK(busy.open(QIODevice::ReadOnly));
    CommandScratch::recover();
    CHECK(QFile::exists(abandoned + "/temporary") && QFile::exists(abandoned + ".lease"));
    busy.close();
#endif
    CommandScratch::recover();
    CHECK(!QFile::exists(abandoned) && !QFile::exists(abandoned + ".lease"));
    CHECK(QFile::exists(foreign + "/keep") && QFile::exists(foreign + ".lease"));
    CHECK(QFile::exists(live.filePath("keep")));

    // Replacing a crashed command's directory, even with another ordinary directory,
    // must not transfer the lease to the replacement.
    other.start(exe, {"--hold"});
    CHECK(other.waitForReadyRead());
    const auto swapped = QString::fromUtf8(other.readLine().trimmed());
    other.kill();
    CHECK(other.waitForFinished() && swapped.startsWith(root + "/"));
    CHECK(QDir().rename(swapped, swapped + "-original") && QDir().mkdir(swapped));
    CHECK(writeFile(swapped + "/keep"));
    CommandScratch::recover();
    CHECK(QFile::exists(swapped + "/keep") && QFile::exists(swapped + "-original/temporary"));
    CHECK(QFile::remove(swapped + "/keep") && QDir().rmdir(swapped));
    CHECK(directoryLink(swapped, project));
    CommandScratch::recover();
    CHECK(QFile::exists(project + "/keep"));
#ifdef Q_OS_WIN
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(swapped).utf16())));
#else
    CHECK(QFile::remove(swapped));
#endif
    CHECK(QDir().rename(swapped + "-original", swapped));
    CommandScratch::recover();
    CHECK(!QFile::exists(swapped));
    CHECK(live.cleanup() && live.cleanup() && !live.isValid());
    return 0;
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto mode = app.arguments().value(1);
    const auto exe = app.applicationFilePath();
    if (mode == "--child") return writeFile(QDir::temp().filePath("child.tmp")) ? 0 : 1;
    if (mode == "--hold") {
        CommandScratch scratch;
        CHECK(scratch.isValid() && writeFile(scratch.filePath("temporary")));
        std::puts(scratch.path().toUtf8().constData());
        std::fflush(stdout);
        std::getchar();
        return 0;
    }
    if (mode == "--exercise") return exercise(exe);

    // Never enumerate the real application scratch directory during tests.
    QTemporaryDir temp(QDir::temp().filePath("scratch test-XXXXXX"));
    CHECK(temp.isValid());
    QProcess test;
    auto env = QProcessEnvironment::systemEnvironment();
    for (const auto* key : {"TEMP", "TMP", "TMPDIR"}) env.insert(key, QDir::toNativeSeparators(temp.path()));
    test.setProcessEnvironment(env);
    test.setProcessChannelMode(QProcess::ForwardedChannels);
    test.start(exe, {"--exercise"});
    CHECK(test.waitForFinished() && test.exitStatus() == QProcess::NormalExit);
    return test.exitCode();
}

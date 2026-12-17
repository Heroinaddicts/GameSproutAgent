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
    const auto project = QDir(base).filePath("project");
    CHECK(QDir().mkdir(project) && writeFile(project + "/keep"));
    using Target = CommandScratch::Target;
    const auto data = base + "/private-data", otherData = base + "/other-data";
    CHECK(QDir().mkdir(data) && QDir().mkdir(otherData));
    const Target target{project + "/Output", QStringLiteral(""),data};
    CHECK(!CommandScratch(Target{}).isValid());
    CHECK(!CommandScratch(Target{target.directory,target.driveIdentity,{}}).isValid());
    CHECK(!CommandScratch(Target{"relative",target.driveIdentity,data}).isValid());
    CHECK(!CommandScratch(Target{project + "/keep",target.driveIdentity,data}).isValid());
    CHECK(!CommandScratch(Target{project + "/../other",target.driveIdentity,data}).isValid());
    CHECK(!QFile::exists(base + "/other"));
    const Target redirected{base + "/redirected",target.driveIdentity,data};
    const auto link = redirected.directory + "/.agentapp-scratch";
    CHECK(QDir().mkdir(redirected.directory) && directoryLink(link,project));
    CHECK(!CommandScratch(redirected).isValid());
    CommandScratch::recover(redirected);
    CHECK(QFile::exists(project + "/keep"));
#ifdef Q_OS_WIN
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(link).utf16())));
#else
    CHECK(QFile::remove(link));
#endif
    CommandScratch live(target);
    CHECK(live.isValid() && writeFile(live.filePath("keep")));
    const auto root = QFileInfo(live.path()).absolutePath();
    CHECK(root == target.directory + "/.agentapp-scratch");
    CHECK(!CommandScratch(Target{root,target.driveIdentity,data}).isValid());
    CHECK(!CommandScratch(Target{root + "/other",target.driveIdentity,data}).isValid());
    CHECK(writeFile(target.directory + "/keep"));
    const Target custom{base + QStringLiteral("/外部 目录 & outputs"),target.driveIdentity,data};
    {
        CommandScratch separate(custom);
        CHECK(separate.isValid() && QFileInfo(separate.path()).absolutePath() == custom.directory + "/.agentapp-scratch");
        CHECK(writeFile(separate.filePath("keep")));
        CommandScratch::recover(target);
        CHECK(QFile::exists(separate.filePath("keep")));
    }
    CHECK(live.filePath("../outside").isEmpty());
    CHECK(live.filePath(project).isEmpty());
    const auto foreign = root + "/01111111111111111111111111111111";
    CHECK(QDir().mkdir(foreign) && writeFile(foreign + "/keep") && writeFile(foreign + ".lease"));
    QString path;
    {
        CommandScratch scratch(target);
        path = scratch.path();
        CHECK(scratch.isValid() && path != live.path());
        auto env = QProcessEnvironment::systemEnvironment();
        scratch.apply(env);
        for (const auto* key : {"TEMP", "TMP", "TMPDIR", "AGENTAPP_SCRATCH", "HOME", "USERPROFILE",
                                "LOCALAPPDATA", "APPDATA", "XDG_CACHE_HOME", "DOTNET_CLI_HOME"})
            CHECK(QDir::fromNativeSeparators(env.value(key)) == path);
        for (const auto* key : {"GOCACHE","GOPATH","CARGO_HOME","NUGET_PACKAGES","PIP_CACHE_DIR"})
            CHECK(QFileInfo(env.value(key)).absolutePath() == path);
        for (const auto& value : env.toStringList())
            CHECK(!QDir::fromNativeSeparators(value).contains(data));
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(exe, {"--child"});
        CHECK(process.waitForFinished() && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0);
        CHECK(QFile::exists(path + "/child.tmp"));
        CHECK(QDir().mkpath(path + "/nested/.hidden") && writeFile(path + "/nested/.hidden/temporary"));
        CHECK(QFile::setPermissions(path + "/child.tmp", QFileDevice::ReadOwner));
        CHECK(directoryLink(path + "/nested/link", project));
        CommandScratch::recover(target);
        CHECK(QFile::exists(path + "/child.tmp"));
    }
    CHECK(!QFile::exists(path) && !QFile::exists(path + ".lease") && QFile::exists(project + "/keep"));
    {
        // A build script may clear its own scratch at exit.
        CommandScratch emptied(target);
        const auto emptyPath = emptied.path();
        CHECK(emptied.isValid() && QDir().rmdir(emptyPath));
        CHECK(emptied.cleanup() && !QFile::exists(emptyPath + ".lease"));
    }

    // The old one-off output is no longer the project's selected output. Only
    // the two private registries know which of its leases they can recover.
    QProcess other;
    QStringList crashed;
    for (const auto& profile : {data,otherData}) {
        other.start(exe, {"--hold",custom.directory,profile});
        CHECK(other.waitForReadyRead());
        const auto path = QString::fromUtf8(other.readLine().trimmed());
        CHECK(path.startsWith(custom.directory + "/.agentapp-scratch/") && QFile::exists(path + "/temporary"));
        CommandScratch::recoverRegistered(profile);
        CHECK(QFile::exists(path + "/temporary") && QFile::exists(path + ".lease"));
        other.kill();
        CHECK(other.waitForFinished());
        crashed.append(path);
    }
    CHECK(crashed[0] != crashed[1] && writeFile(custom.directory + "/keep"));
    CommandScratch::recoverRegistered(data);
    CHECK(!QFile::exists(crashed[0]) && !QFile::exists(crashed[0] + ".lease"));
    CHECK(QFile::exists(crashed[1] + "/temporary") && QFile::exists(crashed[1] + ".lease"));
    CHECK(QFile::exists(custom.directory + "/keep") && QFile::exists(live.filePath("keep")));
    CommandScratch::recoverRegistered(otherData);
    CHECK(!QFile::exists(crashed[1]) && !QFile::exists(crashed[1] + ".lease"));

    // A concurrent task in the same output must be left alone until its lease closes.
    other.start(exe, {"--hold",target.directory,data});
    CHECK(other.waitForReadyRead());
    const auto abandoned = QString::fromUtf8(other.readLine().trimmed());
    CHECK(abandoned.startsWith(root + "/") && QFile::exists(abandoned + "/temporary"));
    CommandScratch::recover(target);
    CHECK(QFile::exists(abandoned + "/temporary"));
    other.kill();
    CHECK(other.waitForFinished());
#ifdef Q_OS_WIN
    QFile busy(abandoned + "/temporary");
    CHECK(busy.open(QIODevice::ReadOnly));
    CommandScratch::recover(target);
    CHECK(QFile::exists(abandoned + "/temporary") && QFile::exists(abandoned + ".lease"));
    busy.close();
#endif
    CommandScratch::recover(custom);
    CHECK(QFile::exists(abandoned + "/temporary"));
    CommandScratch::recover(target);
    CHECK(!QFile::exists(abandoned) && !QFile::exists(abandoned + ".lease"));
    CHECK(QFile::exists(foreign + "/keep") && QFile::exists(foreign + ".lease"));
    CHECK(QFile::exists(live.filePath("keep")));

    // Replacing a crashed command's directory, even with another ordinary directory,
    // must not transfer the lease to the replacement.
    other.start(exe, {"--hold",target.directory,data});
    CHECK(other.waitForReadyRead());
    const auto swapped = QString::fromUtf8(other.readLine().trimmed());
    other.kill();
    CHECK(other.waitForFinished() && swapped.startsWith(root + "/"));
    CHECK(QDir().rename(swapped, swapped + "-original") && QDir().mkdir(swapped));
    CHECK(writeFile(swapped + "/keep"));
    CommandScratch::recover(target);
    CHECK(QFile::exists(swapped + "/keep") && QFile::exists(swapped + "-original/temporary"));
    CHECK(QFile::remove(swapped + "/keep") && QDir().rmdir(swapped));
    CHECK(directoryLink(swapped, project));
    CommandScratch::recover(target);
    CHECK(QFile::exists(project + "/keep"));
#ifdef Q_OS_WIN
    CHECK(RemoveDirectoryW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(swapped).utf16())));
#else
    CHECK(QFile::remove(swapped));
#endif
    CHECK(QDir().rename(swapped + "-original", swapped));
    CommandScratch::recover(target);
    CHECK(!QFile::exists(swapped));
    CHECK(live.cleanup() && live.cleanup() && !live.isValid());
    for (const auto& profile : {data,otherData})
        CHECK(QDir(profile + "/command-scratch").entryList({"*.json"},QDir::Files).isEmpty());
    CHECK(QFile::exists(target.directory + "/keep") && QFile::exists(foreign + "/keep"));
    CHECK(QDir(base).entryList({"GameSprout-AgentApp-command-scratch*"},QDir::Dirs|QDir::Hidden).isEmpty());
    return 0;
}
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const auto mode = app.arguments().value(1);
    const auto exe = app.applicationFilePath();
    if (mode == "--child") return writeFile(QDir::temp().filePath("child.tmp")) ? 0 : 1;
    if (mode == "--hold") {
        CommandScratch scratch(CommandScratch::Target{app.arguments().value(2),QStringLiteral(""),app.arguments().value(3)});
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

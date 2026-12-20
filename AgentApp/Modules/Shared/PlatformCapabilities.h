#pragma once

#include "ManagedProcess.h"
#include "ProjectFileAccess.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <functional>
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace PlatformCapabilities {
struct Capability {
    bool available;
    QString backend, reason;
    QJsonObject json() const {
        return {{"available",available},{"backend",backend},{"reason",reason}};
    }
};

inline QString lockDirectory() {
    const auto cache = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    return QDir::isAbsolutePath(cache) ? QDir(cache).filePath("AgentApp") : QString{};
}

inline Capability files() {
#if defined(Q_OS_WIN) || ((defined(Q_OS_LINUX) || defined(Q_OS_MACOS)) && defined(F_OFD_SETLK))
    if (lockDirectory().isEmpty()) return {false,{},QStringLiteral("无法定位当前用户的工作区锁目录。")};
#ifdef Q_OS_WIN
    return {true,"win32",QStringLiteral("支持句柄校验及范围锁，写入时还需核对目标目录和文件版本。")};
#elif defined(Q_OS_MACOS)
    return {true,"macos-ofd",QStringLiteral("支持文件句柄核验及范围锁，每次操作仍需核对文件系统支持。")};
#else
    return {true,"linux-ofd",QStringLiteral("支持本地文件和打开文件描述锁，写入时还需核对文件系统支持。")};
#endif
#else
    return {false,{},QStringLiteral("当前平台缺少受支持的工作区写入锁，仅可读取文件。")};
#endif
}

inline Capability process() {
#if QT_CONFIG(process) && (defined(Q_OS_WIN) || defined(Q_OS_LINUX) || defined(Q_OS_MACOS))
    return {true,"QProcess",QStringLiteral("支持宿主启动并管理受控子进程。")};
#else
    return {false,{},QStringLiteral("当前平台没有受支持的受控子进程后端。")};
#endif
}

// Resolving a launcher is a prerequisite only. The guest checks its privileges,
// namespace setup and requested build tools for each real invocation.
inline Capability launcher(QString& program) {
    program.clear();
    const auto host = process();
    if (!host.available) return host;
#ifdef Q_OS_WIN
    const auto system = QDir::fromNativeSeparators(qEnvironmentVariable("SystemRoot"));
    if (QDir::isAbsolutePath(system)) program = QDir(system).filePath("System32/wsl.exe");
    if (program.isEmpty() || !QFileInfo(program).isFile() || !QFileInfo(program).isExecutable())
        return {false,"wsl",QStringLiteral("无法定位可执行的系统 WSL 启动程序。")};
    return {true,"wsl",QStringLiteral("需在运行时验证 WSL 发行版及 Linux 隔离权限。")};
#elif defined(Q_OS_MACOS)
    const auto root = QCoreApplication::applicationDirPath();
    const auto candidate = QDir(root).filePath("AgentIsolationHost");
    const QFileInfo info(candidate);
    QFile image(candidate);
    if (!QDir::isAbsolutePath(root) || !info.isFile() || !info.isExecutable()
        || info.canonicalFilePath()!=candidate || info.isSymLink() || !image.open(QIODevice::ReadOnly)
        || !ProjectFileAccess::openedWithin(root,image))
        return {false,"macos-vm",QStringLiteral("缺少随包的受控 Linux 客体启动器 AgentIsolationHost，未执行命令。")};
    program = candidate;
    return {true,"macos-vm",QStringLiteral("需在受控 Linux 客体内核验命名空间、权限和构建工具。")};
#elif defined(Q_OS_LINUX)
    program = QStringLiteral("/usr/bin/python3");
    if (::geteuid() != 0) return {false,"linux",QStringLiteral("隔离监督器缺少挂载及命名空间所需的权限。")};
    for (const auto& path : {program,QStringLiteral("/usr/bin/unshare"),QStringLiteral("/bin/sh")})
        if (!QFileInfo(path).isFile() || !QFileInfo(path).isExecutable())
            return {false,"linux",QStringLiteral("缺少隔离运行依赖 %1。").arg(path)};
    return {true,"linux",QStringLiteral("需在运行时验证 Linux 命名空间和挂载权限。")};
#else
    return {false,{},QStringLiteral("当前平台没有可用的命令隔离后端。")};
#endif
}

inline Capability credentials() {
#ifdef Q_OS_WIN
    return {true,"dpapi",QStringLiteral("使用当前账户的 Windows DPAPI，实际保存时仍需加密成功。")};
#else
    return {false,"owner-only",QStringLiteral("仅有账户文件权限限制，未提供系统级凭据加密。")};
#endif
}

inline Capability modelDeployment() {
    return {false,"external",QStringLiteral("宿主只接入已配置的模型服务，部署及启动由外部管理。")};
}

// A host query never starts WSL, a compiler or a model. Unverified guest
// capabilities must not be advertised as available merely because an executable exists.
inline QJsonObject query() {
    QString program;
    const auto entry = launcher(program);
    auto isolation = entry.json();
    isolation["available"] = false;
    isolation["requiresProbe"] = entry.available;
    auto tools = isolation;
    if (entry.available) tools["reason"] = QStringLiteral("需在隔离环境中验证所选构建工具及其依赖。");
    return {{"files",files().json()},{"commandIsolation",isolation},{"process",process().json()},
            {"toolchain",tools},{"credentials",credentials().json()},{"modelDeployment",modelDeployment().json()}};
}

// Optional worker-only check. Run the bundled supervisor with an empty guest
// directory, no user command, no project, no model and no build. A successful
// probe is informational: it never replaces checks on a subsequent invocation.
inline QJsonObject probe(std::function<bool()> cancelled = {}) {
    auto result = query();
    QString program;
    const auto entry = launcher(program);
    if (!entry.available) return result;
    const auto failed = [&](const QString& reason) {
        const Capability unavailable{false,entry.backend,reason};
        result["commandIsolation"] = unavailable.json();
        result["toolchain"] = unavailable.json();
        return result;
    };
    QFile resource(":/gamesprout/isolation/isolated_exec.py");
    if (!resource.open(QIODevice::ReadOnly))
        return failed(QStringLiteral("宿主尚未装载隔离监督器资源。"));
    auto source = resource.readAll();
    if (source.isEmpty() || resource.error() != QFile::NoError)
        return failed(QStringLiteral("无法读取隔离监督器。"));
    // The supervisor re-executes its own file inside the namespace. Keep
    // this probe's copy in a private guest directory, independent of drives.
    QStringList args;
#ifdef Q_OS_WIN
    args << "--cd" << "/" << "--exec" << "/usr/bin/python3";
#endif
#ifdef Q_OS_MACOS
    args << "--probe";
    QFile limits(":/gamesprout/isolation/DocumentLimits.def");
    if (!limits.open(QIODevice::ReadOnly)) return failed(QStringLiteral("缺少隔离执行限制。"));
    const auto data = limits.readAll();
    if (data.isEmpty() || limits.error()!=QFile::NoError) return failed(QStringLiteral("无法读取隔离执行限制。"));
    source = QByteArray::number(source.size()) + '\n' + source + QByteArray::number(data.size()) + '\n' + data;
#else
    args << "-I" << "-B" << "-c" << QStringLiteral(
        "import sys\n"
        "source=sys.stdin.buffer.read()\n"
        "sys.argv=['isolated_exec.py','--probe']\n"
        "exec(compile(source,sys.argv[0],'exec'),dict(__name__='__main__',__file__=sys.argv[0],_HOST_SOURCE=source))\n");
#endif
    QProcess child;
#ifdef Q_OS_MACOS
    QProcessEnvironment env;
    env.insert("LANG","en_US.UTF-8");
    child.setProcessEnvironment(env);
#endif
    if (!ManagedProcess::prepare(child)) return failed(QStringLiteral("无法管理隔离探测进程。"));
    child.setWorkingDirectory(QFileInfo(program).absolutePath());
    child.setStandardErrorFile(QProcess::nullDevice());
    const auto revoked = [&] { return cancelled && cancelled(); };
    const auto cancelledText = QStringLiteral("已取消隔离环境检查。");
    if (revoked()) return failed(cancelledText);
    const auto finish = [&](const QString& reason) {
#ifdef Q_OS_MACOS
        // Ask the host to remove its VM exchange before falling back to
        // terminating the session. The helper must outlive the guest.
        if (child.state()==QProcess::Running) child.terminate();
#endif
        if (!ManagedProcess::stop(child,1500,3000)) {
            while (!ManagedProcess::stop(child,1000)) QThread::msleep(100);
            return failed(QStringLiteral("隔离探测进程回收超时，已确认全部退出。"));
        }
        return failed(reason);
    };
    child.start(program,args);
    const QDeadlineTimer launch(5000);
    while (child.state()==QProcess::Starting && !launch.hasExpired()) {
        if (revoked()) return finish(cancelledText);
        child.waitForStarted(50);
    }
    if (revoked()) return finish(cancelledText);
    if (child.state()!=QProcess::Running || child.write(source)!=source.size())
        return finish(QStringLiteral("无法启动隔离能力检查。"));
#ifndef Q_OS_MACOS
    // The Linux Python bootstrap consumes its source until EOF. The macOS
    // host reads bounded frames and retains the pipe as the owner's lease.
    child.closeWriteChannel();
#endif
    const QDeadlineTimer deadline(30000);
    while (child.state()!=QProcess::NotRunning) {
        if (revoked()) return finish(cancelledText);
        if (deadline.hasExpired()) return finish(QStringLiteral("隔离环境检查超时。"));
        child.waitForFinished(50);
    }
    if (!ManagedProcess::stop(child,1500)) return finish(QStringLiteral("隔离探测进程回收超时。"));
    if (revoked()) return failed(cancelledText);
    const auto report = QJsonDocument::fromJson(child.readAllStandardOutput()).object();
    if (child.exitStatus()!=QProcess::NormalExit || child.exitCode()!=0 || report["isolation"]!=true)
        return failed(QStringLiteral("未能在受限环境执行检查，请核对 Linux 发行版、挂载与命名空间权限。"));
    result["commandIsolation"] = Capability{true,entry.backend,QStringLiteral("已在空工作区完成隔离执行检查。")}.json();
    const bool go = report["go"].toBool(), cmake = report["cmake"].toBool();
    auto tools = Capability{go || cmake,entry.backend,go || cmake
        ? QStringLiteral("已检查隔离环境的构建工具入口，项目依赖仍需实际构建确认。")
        : QStringLiteral("隔离环境中未找到 Go 或带生成器的 CMake。")}.json();
    tools["go"] = go;
    tools["cmake"] = cmake;
    tools["ctest"] = cmake && report["ctest"].toBool();
    result["toolchain"] = tools;
    return result;
}
} // namespace PlatformCapabilities

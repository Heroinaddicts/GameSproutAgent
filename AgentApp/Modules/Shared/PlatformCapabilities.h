#pragma once

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#ifdef Q_OS_LINUX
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
#if defined(Q_OS_WIN) || (defined(Q_OS_LINUX) && defined(F_OFD_SETLK))
    if (lockDirectory().isEmpty()) return {false,{},QStringLiteral("无法定位当前用户的工作区锁目录。")};
#ifdef Q_OS_WIN
    return {true,"win32",QStringLiteral("支持句柄校验及范围锁，写入时还需核对目标目录和文件版本。")};
#else
    return {true,"linux-ofd",QStringLiteral("支持本地文件和打开文件描述锁，写入时还需核对文件系统支持。")};
#endif
#else
    return {false,{},QStringLiteral("当前平台缺少受支持的工作区写入锁，仅可读取文件。")};
#endif
}

inline Capability process() {
#if QT_CONFIG(process) && (defined(Q_OS_WIN) || defined(Q_OS_LINUX))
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
inline QJsonObject probe() {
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
    const auto source = resource.readAll();
    if (source.isEmpty() || resource.error() != QFile::NoError)
        return failed(QStringLiteral("无法读取隔离监督器。"));
    // The supervisor re-executes its own file inside the namespace. Keep
    // this probe's copy in a private guest directory, independent of drives.
    QStringList args;
#ifdef Q_OS_WIN
    args << "--cd" << "/" << "--exec" << "/usr/bin/python3";
#endif
    args << "-I" << "-c" << QStringLiteral(
        "import pathlib,runpy,sys,tempfile\n"
        "with tempfile.TemporaryDirectory(dir='/var/tmp') as base:\n"
        "    script=pathlib.Path(base,'isolated_exec.py')\n"
        "    script.write_bytes(sys.stdin.buffer.read())\n"
        "    sys.argv=[str(script),'--probe']\n"
        "    runpy.run_path(str(script),run_name='__main__')\n");
    QProcess child;
    child.setWorkingDirectory(QFileInfo(program).absolutePath());
    child.setStandardErrorFile(QProcess::nullDevice());
    child.start(program,args);
    if (!child.waitForStarted(5000) || child.write(source) != source.size())
        return failed(QStringLiteral("无法启动隔离能力检查。"));
    child.closeWriteChannel();
    if (!child.waitForFinished(30000)) {
        child.kill();
        child.waitForFinished(1000);
        return failed(QStringLiteral("隔离环境检查超时。"));
    }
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

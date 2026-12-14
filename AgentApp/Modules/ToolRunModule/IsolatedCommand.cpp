#include "IsolatedCommand.h"
#include "ProjectEditTools.h"
#include "../Shared/CommandScratch.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/TicketSource.h"
#include "TicketBuildTool.h"
#include "ToolArguments.h"
#include "WslDiagnostics.h"
#include <functional>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStorageInfo>
#ifdef Q_OS_WIN
#include <QSettings>
#endif

namespace {
using Result = ProjectReadTools::Result;
constexpr int timeoutSeconds = 180;
constexpr qsizetype outputLimit = 48 * 1024;
constexpr int exportLimit = 8 * 1024 * 1024;

QProcessEnvironment supervisorEnvironment(const CommandScratch& scratch) {
    auto environment = QProcessEnvironment::systemEnvironment();
    scratch.apply(environment);
#ifdef Q_OS_WIN
    environment.insert("WSL_UTF8","1");
#endif
    return environment;
}

#ifdef Q_OS_WIN
Result guestPath(const QString& wsl, const QString& host, const QString& role, const CommandScratch& scratch) {
    constexpr int timeoutMs = 10000;
    QProcess converter;
    converter.setProcessEnvironment(supervisorEnvironment(scratch));
    converter.start(wsl, {"--cd", "/", "--exec", "/usr/bin/wslpath", "-a", "-u", QDir::toNativeSeparators(host)});
    QJsonObject detail{{"ok", false}, {"code", "WSL_PATH_CONVERSION_FAILED"}, {"path_role", role}};
    QString failure;
    QByteArray output;
    if (!converter.waitForFinished(timeoutMs)) {
        if (converter.error() == QProcess::Timedout) {
            failure = QStringLiteral("wslpath 转换超时（%1 ms）").arg(timeoutMs);
            detail["timeout_ms"] = timeoutMs;
            converter.kill();
            converter.waitForFinished(3000);
        } else {
            failure = converter.error() == QProcess::FailedToStart ? QStringLiteral("无法启动 wsl.exe") : QStringLiteral("wsl.exe 进程出错");
            failure += QStringLiteral("：") + converter.errorString();
        }
        if (converter.isOpen()) output = converter.readAllStandardOutput();
    } else {
        output = converter.readAllStandardOutput();
        detail["wsl_exit_code"] = converter.exitCode();
        if (converter.exitStatus() == QProcess::CrashExit) {
            failure = QStringLiteral("wsl.exe 异常退出（%1）").arg(converter.exitCode());
        } else if (converter.exitCode() != 0) {
            failure = QStringLiteral("wslpath 调用退出码为 %1").arg(converter.exitCode());
        } else {
            const auto path = QString::fromUtf8(output).trimmed();
            if (path.startsWith('/') && !path.contains('\n') && !path.contains('\r') && !path.contains(QChar::Null))
                return {true, path};
            failure = QStringLiteral("wslpath 未返回有效的绝对路径");
        }
    }
    const QSettings registry(QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Lxss"),
                             QSettings::NativeFormat);
    const auto id = registry.value("DefaultDistribution").toString();
    const auto distro = id.isEmpty() ? QString{} : registry.value(id + "/DistributionName").toString();
    if (!distro.isEmpty()) detail["default_distribution"] = distro;
    const auto label = role == "workspace" ? QStringLiteral("工作区") :
                       role == "ticket" ? QStringLiteral("工单目录") : QStringLiteral("隔离工具脚本");
    detail["message"] = QStringLiteral("WSL 默认发行版%1无法转换%2路径：%3")
                            .arg(distro.isEmpty() ? QString{} : " " + distro + " ", label, failure);
    if (!output.isEmpty()) detail["stdout"] = WslDiagnostics(output).trimmed().left(1000);
    const auto errors = converter.isOpen() ? converter.readAllStandardError() : QByteArray{};
    if (!errors.isEmpty()) detail["stderr"] = WslDiagnostics(errors).trimmed().left(1000);
    return {false, QString::fromUtf8(QJsonDocument(detail).toJson(QJsonDocument::Compact)), detail};
}
#endif

Result supervisor(const CommandScratch& scratch, const QString& sourcePath, QString& program, QStringList& args,
                  QString ticketDirectory = {}) {
    QString workspacePath = sourcePath, scriptPath = scratch.filePath("isolated_exec.py");
    if (!QFile::copy(":/gamesprout/isolation/isolated_exec.py",scriptPath))
        return {false,QStringLiteral("无法提取隔离执行程序。")};
#ifdef Q_OS_WIN
    const auto systemRoot = qEnvironmentVariable("SystemRoot");
    if (systemRoot.isEmpty()) return {false,QStringLiteral("无法定位系统的 WSL 程序。")};
    program = QDir(systemRoot).filePath("System32/wsl.exe");
    const auto workspace = guestPath(program, sourcePath, "workspace", scratch);
    if (!workspace.success) return workspace;
    const auto tool = guestPath(program, scriptPath, "tool_script", scratch);
    if (!tool.success) return tool;
    workspacePath = workspace.text;
    scriptPath = tool.text;
    if (!ticketDirectory.isEmpty()) {
        const auto ticket = guestPath(program, ticketDirectory, "ticket", scratch);
        if (!ticket.success) return ticket;
        ticketDirectory = ticket.text;
    }
    args << "--cd" << "/" << "--exec" << "/usr/bin/python3";
#elif defined(Q_OS_LINUX)
    program = "/usr/bin/python3";
#else
    return {false,QStringLiteral("此平台还没有可用的工单隔离后端。")};
#endif
    args << "-I" << scriptPath << "--workspace" << workspacePath;
    if (!ticketDirectory.isEmpty()) args << "--live-view" << ticketDirectory;
    return {true,{}};
}

bool sourceView(const QString& root, const QString& view, const QStringList& directories, QString& error,
                const std::function<bool()>& stop) {
    if (!QDir().mkdir(view)) return false;
    QStorageInfo volume(view);
    qint64 available = volume.bytesAvailable();
    const auto copy = [&](const QString& path, bool directory) {
        if (stop()) return false;
        if (ProjectOutputPath::isReserved(path)) return true;
        if (directory) return path.isEmpty() || QDir(view).mkpath(path);
        const auto size = QFileInfo(QDir(root).filePath(path)).size();
        if (available >= 0 && size > available) {
            volume.refresh();
            available = volume.bytesAvailable();
            if (available >= 0 && size > available) {
                error = QStringLiteral("临时目录所在磁盘空间不足，无法创建本次项目副本。");
                return false;
            }
        }
        if (available >= 0) available -= size;
        return TicketSource::copyFile(root,view,path,error,stop);
    };
    if (!TicketSource::visitSource(root,copy,error)) return false;
    for (const auto& dir : directories)
        if (!TicketPaths::safeRelative(dir) || ProjectOutputPath::isReserved(dir) || !QDir(view).mkpath(dir)) return false;
#ifndef Q_OS_WIN
    if (!TicketSource::guestReadable(view,true,error)) return false;
    QDirIterator files(view,QDir::Dirs|QDir::Files|QDir::Hidden|QDir::NoDotAndDotDot,QDirIterator::Subdirectories);
    while (files.hasNext()) {
        if (stop()) return false;
        const auto entry = files.nextFileInfo();
        if (!TicketSource::guestReadable(entry.absoluteFilePath(),entry.isDir(),error)) return false;
    }
#endif
    return !stop();
}

void startSupervisor(QProcess& process, const CommandScratch& scratch, const QString& program, const QStringList& args) {
#ifdef Q_OS_WIN
    // WSL can hold its Windows cwd open briefly after the launcher exits.
    process.setWorkingDirectory(QFileInfo(program).absolutePath());
#else
    process.setWorkingDirectory(scratch.path());
#endif
    process.setProcessEnvironment(supervisorEnvironment(scratch));
    process.start(program,args);
}
}

QJsonObject IsolatedCommand::ExportDefinition() {
    return {{"name","export_command"},
            {"description","Run /bin/sh in isolated Linux with a filtered read-only /workspace and fresh private /tmp. "
             "Supply the requested bare filename only, for example report.pdf. The host selects the output directory "
             "and creates one new file from successful, nonempty stdout (binary allowed, up to 8 MiB). "
             "For generated files, write to /tmp and cat the result to stdout. Send diagnostics to stderr."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"path","command"}},
                {"properties",QJsonObject{{"path",QJsonObject{{"type","string"},{"description","Bare filename only. No directories, prefixes or separators."}}},
                                          {"command",QJsonObject{{"type","string"},{"minLength",1},{"maxLength",16000}}}}}}}};
}

Result IsolatedCommand::Export(const ProjectToolCall& call, const std::atomic_bool& cancelled) {
    const auto requested = call.arguments.value("path").toString();
    const auto reject = [&](const QString& code, const QString& message) {
        return ProjectEditTools::error(code,message,requested);
    };
    const auto stop = [&] { return cancelled.load() || (call.cancelled && call.cancelled->load()); };
    const auto stopped = [&] { return reject("CANCELLED",QStringLiteral("已停止本次命令导出。")); };
    if (stop()) return stopped();
    const auto fileName = ProjectOutputPath::relative(requested);
    if (call.name!="export_command" || call.outputDirectory.isEmpty() || call.ticketNumber || call.ticketRevision
        || !call.ticketDirectory.isEmpty() || !ProjectEditTools::singleOutputName(fileName))
        return reject("OUT_OF_SCOPE",QStringLiteral("命令导出只接受本轮已授权输出目录下的单个文件名。"));
    static const auto schema = ExportDefinition()["inputSchema"].toObject();
    const auto invalid = ToolArguments::Check(call.name,schema,call.arguments);
    if (!invalid.isEmpty()) return reject("INVALID_ARGUMENT",invalid);
    const auto command = call.arguments.value("command").toString();
    if (command.trimmed().isEmpty() || command.size()>16000 || command.contains(QChar::Null) || !command.isValidUtf16())
        return reject("INVALID_ARGUMENT",QStringLiteral("command 需要 1 到 16000 字符的非空命令文本，不能包含 NUL。"));

    // The guest sees only a disposable copy. It never receives the configured destination.
    if (!QDir::isAbsolutePath(call.cwd) || QDir::fromNativeSeparators(call.cwd).startsWith("//")
        || QDir(call.cwd).isRoot() || ProjectFileAccess::isLink(QFileInfo(call.cwd)))
        return reject("INVALID_WORKSPACE",QStringLiteral("命令导出需要已绑定的本地项目目录。"));
    ProjectFileAccess::Directory root(call.cwd);
    if (root.resolved!=call.cwd) return reject("INVALID_WORKSPACE",QStringLiteral("项目目录已变化。"));
    CommandScratch staging(call.cwd);
    if (!staging.isValid()) return reject("INVALID_WORKSPACE",QStringLiteral("无法创建项目外的隔离临时目录。"));
    const auto view = staging.filePath("workspace");
    QString error;
    if (!sourceView(root.resolved,view,{},error,stop))
        return stop() ? stopped() : reject("INVALID_WORKSPACE",QStringLiteral("无法创建命令所需的只读项目副本。"));
    QString program;
    QStringList args;
    const auto prepared = supervisor(staging,view,program,args);
    if (!prepared.success) return reject("ISOLATION_UNAVAILABLE",QStringLiteral("无法为命令导出准备 Linux 隔离执行器。"));
    if (stop()) return stopped();
    args << "--export" << "--export-receipt" << "--watch-stdin" << "--timeout" << QString::number(timeoutSeconds)
         << "--" << "/bin/sh" << "-c" << command;
    QProcess process;
    process.setStandardErrorFile(QProcess::nullDevice());
    startSupervisor(process,staging,program,args);
    if (!process.waitForStarted(10000))
        return reject("ISOLATION_UNAVAILABLE",QStringLiteral("无法启动 Linux 隔离执行器。"));
    QElapsedTimer elapsed;
    elapsed.start();
    QByteArray output;
    for (;;) {
        if (process.state()!=QProcess::NotRunning) process.waitForReadyRead(50);
        output += process.readAllStandardOutput();
        if (stop() || elapsed.elapsed() >= (timeoutSeconds + 30) * 1000 || output.size()>exportLimit) {
            process.closeWriteChannel();
            if (!process.waitForFinished(8000)) { process.kill(); process.waitForFinished(3000); }
            if (stop()) return stopped();
            return output.size()>exportLimit ? reject("OUTPUT_LIMIT",QStringLiteral("命令输出超过 8 MiB。"))
                                             : reject("TIMEOUT",QStringLiteral("命令导出超时。"));
        }
        if (process.state()==QProcess::NotRunning) break;
    }
    QFile proof(staging.filePath("export-result.json"));
    QJsonObject receipt;
    if (proof.open(QIODevice::ReadOnly) && proof.size()<=1024)
        receipt = QJsonDocument::fromJson(proof.readAll()).object();
    if (process.exitStatus()!=QProcess::NormalExit || receipt["kind"]!="export"
        || receipt["exit_code"].toInt(-1)!=process.exitCode())
        return reject("ISOLATION_UNAVAILABLE",QStringLiteral("隔离执行器未提供有效的退出回执。"));
    if (process.exitCode()!=0) {
        const auto code = receipt.value("code").toString();
        if (code=="CANCELLED") return stopped();
        if (code=="TIMEOUT") return reject(code,QStringLiteral("命令导出超时。"));
        if (code=="OUTPUT_LIMIT") return reject(code,QStringLiteral("命令输出超过 8 MiB。"));
        if (code=="EMPTY_OUTPUT") return reject(code,QStringLiteral("命令没有生成标准输出。"));
        return ProjectEditTools::result(false,{{"path",requested},{"code","COMMAND_FAILED"},{"exit_code",process.exitCode()},
            {"message",QStringLiteral("隔离环境或命令执行失败，未生成输出文件。")}});
    }
    if (output.isEmpty() || receipt.contains("code")
        || receipt["bytes"].toInteger()!=output.size() || receipt["sha256"]!=ProjectEditTools::version(output))
        return reject("INVALID_OUTPUT",QStringLiteral("无法核实命令输出的完整性，未生成输出文件。"));
    return ProjectEditTools::execute(root.resolved,call.name,call.arguments,cancelled,exportLimit,call.outputDirectory,
                                     &output,call.cancelled.get());
}

QJsonObject IsolatedCommand::Definition() {
    return {{"name","run_isolated_command"},
            {"description","Run /bin/sh in isolated Linux. Writes in assigned directories and /tmp are disposable. Use structured file tools for lasting edits. Use a project-relative cwd; "
             "it defaults to your first assigned directory. Each invocation starts a fresh shell. Return exit status and output."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"command"}},
                {"properties",QJsonObject{{"command",QJsonObject{{"type","string"}}},{"cwd",QJsonObject{{"type","string"}}}}}}}};
}

QJsonObject IsolatedCommand::ProjectCommandDefinition() {
    auto tool = Definition();
    tool["name"] = "run_project_command";
    tool["description"] = "Run a build, test or development command with /bin/sh in isolated Linux. "
                          "cwd is project-relative and defaults to the project root. "
                          "The filtered /workspace copy and /tmp are fresh and writable only for this invocation. "
                          "Combine dependent steps in one command. Use structured tools for permanent edits and exports.";
    return tool;
}

Result IsolatedCommand::Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                const std::atomic_bool& cancelled) {
    const auto stop = [&] { return cancelled.load() || (call.cancelled && call.cancelled->load()); };
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    const bool project = call.name == "run_project_command";
    const bool build = call.name == "ticket_build";
    if (!project && !build && call.name != "run_isolated_command") return {false,QStringLiteral("未注册的隔离命令。")};
    static const auto buildSchema = TicketBuildTool::Definition()["inputSchema"].toObject();
    static const auto shellSchema = Definition()["inputSchema"].toObject();
    const auto rejectArguments = [](const QString& message) -> Result {
        const QJsonObject detail{{"ok",false},{"code","INVALID_ARGUMENT"},{"message",message}};
        return {false,QString::fromUtf8(QJsonDocument(detail).toJson(QJsonDocument::Compact)),detail};
    };
    const auto invalid = ToolArguments::Check(call.name,build ? buildSchema : shellSchema,call.arguments);
    if (!invalid.isEmpty()) return rejectArguments(invalid);
    const auto system = call.arguments.value("system").toString();
    const auto mode = call.arguments.value("mode").toString("default");
    const bool fresh = mode == "test" || call.arguments.value("fresh").toBool();
    const auto command = call.arguments.value("command").toString();
    const auto cwd = call.arguments.value("cwd").toString(project ? QStringLiteral(".") : writable.value(0));
    if (project && (!ticket.isEmpty() || call.ticketNumber || call.ticketRevision || !call.ticketDirectory.isEmpty()))
        return rejectArguments(QStringLiteral("项目命令不可在工单中使用。"));
    if (!project && (writable.isEmpty() || ticket.isEmpty())) return {false,QStringLiteral("工单尚未绑定有效的可写工作区。")};
    if (!call.outputDirectory.isEmpty() || ProjectOutputPath::isReserved(cwd)
        || !ProjectFileAccess::validRelative(cwd) || cwd.contains('\\') || !cwd.isValidUtf16()) {
        return rejectArguments(QStringLiteral("cwd 必须是有效的项目相对路径。"));
    }
    if (build) {
        if (call.arguments.contains("mode") && system != "go" && mode != "test")
            return rejectArguments(QStringLiteral("仅 Go 接受 mode=default 或 plugin。CMake 测试请使用 mode=test。"));
    } else if (command.trimmed().isEmpty() || command.size() > 16000 || command.contains(QChar::Null) || !command.isValidUtf16()) {
        return rejectArguments(QStringLiteral("command 需要 1 到 16000 字符的非空命令文本，不能包含 NUL。"));
    }
    if (!QDir::isAbsolutePath(call.cwd) || QDir::fromNativeSeparators(call.cwd).startsWith("//")
        || QDir(call.cwd).isRoot() || ProjectFileAccess::isLink(QFileInfo(call.cwd)))
        return {false,QStringLiteral("隔离命令需要已绑定的本地工作区。")};
    ProjectFileAccess::Directory root(call.cwd);
    if (root.resolved != call.cwd) return {false,QStringLiteral("工作区已变化。")};
    CommandScratch staging(call.cwd);
    if (!staging.isValid()) return {false,QStringLiteral("无法创建受信工具临时目录。")};
    const bool live = !call.ticketDirectory.isEmpty() && QFileInfo(call.cwd).absolutePath()!=call.ticketDirectory;
    QString sourcePath = call.cwd;
    if (project || live) {
        sourcePath = staging.filePath("workspace");
        QString error;
        if (!sourceView(root.resolved,sourcePath,live ? writable : QStringList{},error,stop))
            return {false,stop() ? QStringLiteral("隔离命令已取消。") : QStringLiteral("无法准备本次命令的源码副本：")+error};
    }
    QString program;
    QStringList args;
    const auto prepared = supervisor(staging,sourcePath,program,args,live ? call.ticketDirectory : QString{});
    if (!prepared.success) return prepared;
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    if (project) args << "--project";
    else {
        args << "--ticket" << ticket;
        for (const auto& dir : writable) args << "--writable" << dir;
    }
    args << "--watch-stdin" << "--timeout" << QString::number(timeoutSeconds) << "--cwd" << cwd;
    if (build) args << "--build-system" << system << "--build-revision" << QString::number(call.ticketRevision)
                    << "--build-call" << call.callId << "--build-owner" << call.sessionId;
    else args << "--command-receipt" << "--" << "/bin/sh" << "-c" << command;
    if (build && (system == "go" || mode == "test")) args << "--build-mode" << mode;
    if (build && fresh) args << "--build-fresh";
    QProcess process;
    startSupervisor(process,staging,program,args);
    if (!process.waitForStarted(10000)) return {false,QStringLiteral("无法启动隔离执行程序：") + process.errorString()};
    QElapsedTimer elapsed;
    elapsed.start();
    QByteArray output, errors;
    bool truncated = false;
    auto append = [&](QByteArray& buffer, const QByteArray& chunk) {
        buffer += chunk;
        if (buffer.size() > outputLimit) { buffer.remove(0,buffer.size()-outputLimit); truncated = true; }
    };
    auto collect = [&] {
        append(output,process.readAllStandardOutput());
        append(errors,process.readAllStandardError());
    };
    // The trusted guest supervisor holds a lease on stdin. Its EOF cancels the
    // entire process namespace, including children that the shell left running.
    while (process.state() != QProcess::NotRunning) {
        if (stop() || elapsed.elapsed() >= (timeoutSeconds + 30) * 1000) {
            process.closeWriteChannel();
            if (!process.waitForFinished(8000)) { process.kill(); process.waitForFinished(3000); }
            return {false,QStringLiteral("隔离命令已取消或超时。")};
        }
        process.waitForReadyRead(100);
        collect();
    }
    collect();
    const bool ok = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    auto diagnostic =
#ifdef Q_OS_WIN
        WslDiagnostics(errors);
#else
        QString::fromUtf8(errors);
#endif
    QString text = QString::fromUtf8(output);
    if (!diagnostic.isEmpty()) text += (text.isEmpty() ? QString{} : QStringLiteral("\n[stderr]\n")) + diagnostic;
    if (text.size() > outputLimit) { text = text.right(outputLimit); truncated = true; }
    if (build) {
        QFile file(staging.filePath("build-result.json"));
        QJsonObject receipt;
        if (file.open(QIODevice::ReadOnly)) receipt = QJsonDocument::fromJson(file.readAll()).object();
        // The supervisor's file inventory is private host evidence, including on reused builds.
        const auto manifest = receipt.take("input_files").toObject();
        const bool freshPlugin = ok && mode == "plugin" && !receipt.value("reused").toBool();
        const QString artifactDir = receipt.value("artifact_dir").toString();
        if (process.exitStatus() != QProcess::NormalExit || receipt.value("kind") != "build"
                || !receipt.value("ok").isBool() || receipt.value("ok").toBool() != ok
                || receipt.value("exit_code").toInt(-1) != process.exitCode()
                || receipt.value("system") != system || receipt.value("cwd") != cwd || receipt.value("mode") != mode
                || !receipt.value("reused").isBool() || receipt.value("original_call_id").toString().isEmpty()
                || (receipt.value("reused").toBool()
                    ? (fresh || !ok || receipt.value("evidence_kind") != "prior_success"
                       || receipt.contains("artifact_dir") || receipt.contains("artifact_path"))
                    : (receipt.value("original_call_id") != call.callId || receipt.value("evidence_kind") != "executed"))
                || (freshPlugin ? (!artifactDir.startsWith("/tmp/build-") || artifactDir.indexOf('/',5) >= 0
                                   || receipt.value("artifact_path") != artifactDir + "/plugin.so")
                                : receipt.contains("artifact_path"))
                || !TicketBuildEvidence::digest(receipt.value("candidate_version").toString()))
            return {false,QStringLiteral("隔离构建未产生可验证的退出回执。\n") + text};
        if (ok) {
            QString error;
            if (!TicketBuildEvidence::record(call,receipt,manifest,error))
                return {false,QStringLiteral("无法保存本次构建的输入证据：") + error};
        }
        receipt["output"] = text;
        receipt["truncated"] = truncated;
        return {ok,QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Compact))};
    }
    QJsonObject details;
    QFile proof(staging.filePath("command-result.json"));
    if (process.exitStatus() == QProcess::NormalExit && proof.open(QIODevice::ReadOnly) && proof.size() <= 1024) {
        const auto receipt = QJsonDocument::fromJson(proof.readAll()).object();
        if (receipt.value("exit_code").toInt(-1) == process.exitCode() && receipt.value("workspaceChanged") == false)
            details.insert("workspaceChanged", false);
    }
    if (ok && details.isEmpty())
        return {false,QStringLiteral("隔离命令未产生可验证的退出回执。")};
    return {ok,QStringLiteral("exit_code=%1\n").arg(process.exitCode())
            + (truncated ? QStringLiteral("[早期输出已截断]\n") : QString{}) + text, details};
}

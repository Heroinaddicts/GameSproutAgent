#include "IsolatedCommand.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/TicketSource.h"
#include <optional>
#include "TicketBuildTool.h"
#include "ToolArguments.h"
#include "WslDiagnostics.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#ifdef Q_OS_WIN
#include <QSettings>
#endif

namespace {
using Result = ProjectReadTools::Result;
constexpr int timeoutSeconds = 180;
constexpr qsizetype outputLimit = 48 * 1024;

#ifdef Q_OS_WIN
Result guestPath(const QString& wsl, const QString& host, const QString& role) {
    constexpr int timeoutMs = 10000;
    QProcess converter;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("WSL_UTF8","1");
    converter.setProcessEnvironment(environment);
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
    const auto label = role == "workspace" ? QStringLiteral("工单工作区") : QStringLiteral("隔离工具脚本");
    detail["message"] = QStringLiteral("WSL 默认发行版%1无法转换%2路径：%3")
                            .arg(distro.isEmpty() ? QString{} : " " + distro + " ", label, failure);
    if (!output.isEmpty()) detail["stdout"] = WslDiagnostics(output).trimmed().left(1000);
    const auto errors = converter.isOpen() ? converter.readAllStandardError() : QByteArray{};
    if (!errors.isEmpty()) detail["stderr"] = WslDiagnostics(errors).trimmed().left(1000);
    return {false, QString::fromUtf8(QJsonDocument(detail).toJson(QJsonDocument::Compact)), detail};
}
#endif
}

QJsonObject IsolatedCommand::Definition() {
    return {{"name","run_isolated_command"},
            {"description","Run /bin/sh in isolated Linux against the current source. Use structured file tools for project edits and this ticket's /tmp for command output. Use a project-relative cwd; "
             "it defaults to your first assigned directory. Each invocation starts a fresh shell. Return exit status and output."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"command"}},
                {"properties",QJsonObject{{"command",QJsonObject{{"type","string"}}},{"cwd",QJsonObject{{"type","string"}}}}}}}};
}

Result IsolatedCommand::Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                const std::atomic_bool& cancelled) {
    if (cancelled.load()) return {false,QStringLiteral("隔离命令已取消。")};
    const bool build = call.name == "ticket_build";
    if (!build && call.name != "run_isolated_command") return {false,QStringLiteral("未注册的工单命令。")};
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
    const auto cwd = call.arguments.value("cwd").toString(writable.value(0));
    if (writable.isEmpty() || ticket.isEmpty()) return {false,QStringLiteral("工单尚未绑定有效的可写工作区。")};
    if (cwd.isEmpty() || cwd.contains(QChar::Null)
            || cwd.startsWith('/') || cwd.contains('\\') || cwd.contains(':') || cwd.split('/').contains("..")) {
        return rejectArguments(QStringLiteral("cwd 必须是有效的项目相对路径。"));
    }
    if (build) {
        if (call.arguments.contains("mode") && system != "go" && mode != "test")
            return rejectArguments(QStringLiteral("仅 Go 接受 mode=default 或 plugin。CMake 测试请使用 mode=test。"));
    } else if (command.trimmed().isEmpty() || command.size() > 16000 || command.contains(QChar::Null)) {
        return rejectArguments(QStringLiteral("command 需要 1 到 16000 字符的非空命令文本，不能包含 NUL。"));
    }
    QTemporaryDir staging;
    if (!staging.isValid()) return {false,QStringLiteral("无法创建受信工具临时目录。")};
    const auto script = staging.filePath("isolated_exec.py");
    if (!QFile::copy(":/gamesprout/isolation/isolated_exec.py",script)) return {false,QStringLiteral("无法提取隔离执行程序。")};
    // Verification commands see current source through a read-only filtered view, never a writable host mount.
    std::optional<QTemporaryDir> verification;
    QString sourcePath = call.cwd;
    if (!call.ticketDirectory.isEmpty() && QFileInfo(call.cwd).absolutePath()!=call.ticketDirectory) {
        verification.emplace(QDir(call.ticketDirectory).filePath("verify-XXXXXX"));
        sourcePath = verification->filePath("workspace");
        QString error;
        if (!verification->isValid() || !QDir().mkpath(sourcePath) || !TicketSource::copySource(call.cwd,sourcePath,error))
            return {false,QStringLiteral("无法准备本次命令的只读源码视图：")+error};
        for (const auto& dir : writable) if (!QDir(sourcePath).mkpath(dir)) return {false,QStringLiteral("无法准备职责目录。")};
#ifndef Q_OS_WIN
        QDirIterator files(sourcePath,QDir::Dirs|QDir::Files|QDir::Hidden|QDir::NoDotAndDotDot,QDirIterator::Subdirectories);
        while (files.hasNext()) {
            const auto entry=files.nextFileInfo();
            if (!TicketSource::guestReadable(entry.absoluteFilePath(),entry.isDir(),error)) return {false,error};
        }
#endif
    }
    QString workspacePath = sourcePath, scriptPath = script, program;
    QStringList args;
#ifdef Q_OS_WIN
    const auto systemRoot = qEnvironmentVariable("SystemRoot");
    if (systemRoot.isEmpty()) return {false,QStringLiteral("无法定位系统的 WSL 程序。")};
    program = QDir(systemRoot).filePath("System32/wsl.exe");
    const auto workspace = guestPath(program, sourcePath, "workspace");
    if (!workspace.success) return workspace;
    const auto tool = guestPath(program, script, "tool_script");
    if (!tool.success) return tool;
    workspacePath = workspace.text;
    scriptPath = tool.text;
    args << "--cd" << "/" << "--exec" << "/usr/bin/python3";
#elif defined(Q_OS_LINUX)
    program = "/usr/bin/python3";
#else
    return {false,QStringLiteral("此平台还没有可用的工单隔离后端。")};
#endif
    args << "-I" << scriptPath << "--workspace" << workspacePath << "--ticket" << ticket
         << "--watch-stdin" << "--timeout" << QString::number(timeoutSeconds) << "--cwd" << cwd;
    if (verification) args << "--live-view";
    for (const auto& dir : writable) args << "--writable" << dir;
    if (build) args << "--build-system" << system << "--build-revision" << QString::number(call.ticketRevision)
                    << "--build-call" << call.callId << "--build-owner" << call.sessionId;
    else args << "--command-receipt" << "--" << "/bin/sh" << "-c" << command;
    if (build && (system == "go" || mode == "test")) args << "--build-mode" << mode;
    if (build && fresh) args << "--build-fresh";
    QProcess process;
    process.setWorkingDirectory(staging.path());
#ifdef Q_OS_WIN
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("WSL_UTF8","1");
    process.setProcessEnvironment(environment);
#endif
    process.start(program,args);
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
        if (cancelled.load() || elapsed.elapsed() >= (timeoutSeconds + 30) * 1000) {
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
    if (process.exitStatus() == QProcess::NormalExit && proof.open(QIODevice::ReadOnly)) {
        const auto receipt = QJsonDocument::fromJson(proof.readAll()).object();
        if (receipt.value("exit_code").toInt(-1) == process.exitCode() && receipt.value("workspaceChanged").isBool())
            details.insert("workspaceChanged", receipt.value("workspaceChanged"));
    }
    return {ok,QStringLiteral("exit_code=%1\n").arg(process.exitCode())
            + (truncated ? QStringLiteral("[早期输出已截断]\n") : QString{}) + text, details};
}

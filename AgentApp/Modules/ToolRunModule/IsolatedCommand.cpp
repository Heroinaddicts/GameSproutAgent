#include "IsolatedCommand.h"
#include "../Shared/BuildCandidate.h"
#include "../Shared/TicketCapabilities.h"
#include "ProjectEditTools.h"
#include "ToolProcess.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/PlatformCapabilities.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/TicketSource.h"
#include "TicketBuildTool.h"
#include "TicketFileTools.h"
#include "ToolArguments.h"
#include "WslDiagnostics.h"
#include <functional>
#include <algorithm>

#include <QDir>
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
using ToolProcess::Budget;
using ToolProcess::Outcome;
using ToolProcess::Phase;
using ToolProcess::Trace;
constexpr int timeoutSeconds = 180;
constexpr qsizetype outputLimit = 48 * 1024;
constexpr int exportLimit = 8 * 1024 * 1024;
constexpr qint64 automaticViewBytes = 512LL * 1024 * 1024;
constexpr int automaticViewEntries = 20000;

QProcessEnvironment supervisorEnvironment(const CommandScratch& scratch) {
#ifdef Q_OS_MACOS
    // Neither the VM runtime nor the source of its image is caller-selectable.
    QProcessEnvironment environment;
    environment.insert("LANG","en_US.UTF-8");
#else
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto& key : environment.keys())
        if (key.startsWith("AGENTAPP_",Qt::CaseInsensitive)) environment.remove(key);
#endif
    scratch.apply(environment);
#ifdef Q_OS_WIN
    environment.remove("WSLENV");
    environment.insert("WSL_UTF8","1");
#endif
    return environment;
}

#ifdef Q_OS_WIN
quint64 creationTime(HANDLE process) {
    FILETIME created{},exit{},kernel{},user{};
    if (!GetProcessTimes(process,&created,&exit,&kernel,&user)) return 0;
    return (quint64(created.dwHighDateTime)<<32) | created.dwLowDateTime;
}

QString launcherStart(const QProcess& process) {
    const auto pid=process.processId();
    if (pid<=0 || pid>MAXDWORD) return {};
    const auto handle=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,FALSE,DWORD(pid));
    if (!handle) return {};
    const auto close=qScopeGuard([&]{ CloseHandle(handle); });
    const auto created=creationTime(handle);
    if (!created || WaitForSingleObject(handle,0)!=WAIT_TIMEOUT) return {};
    return QString::number(created);
}

Result guestPath(const QString& wsl, const QString& host, const QString& role, const CommandScratch& scratch,
                 const std::function<bool()>& stop, const Trace& trace) {
    // The first conversion also starts the distribution. Poll against a single
    // deadline so an interrupt stays responsive even during a cold WSL start.
    const int timeoutMs = role == "workspace" ? 30000 : 10000;
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    QProcess converter;
    converter.setWorkingDirectory(QFileInfo(wsl).absolutePath());
    converter.setProcessEnvironment(supervisorEnvironment(scratch));
    const Budget budget(timeoutMs);
    Phase phase(trace,role=="workspace" ? "wsl_workspace" : role=="ticket" ? "wsl_ticket" : "wsl_script",budget);
    converter.start(wsl, {"--cd", "/", "--exec", "/usr/bin/wslpath", "-a", "-u", QDir::toNativeSeparators(host)});
    QJsonObject detail{{"ok", false}, {"code", "WSL_PATH_CONVERSION_FAILED"}, {"path_role", role}};
    QString failure;
    QByteArray output;
    const auto timedOut = [&] {
        phase.finish(Outcome::Timeout);
        detail["detail_code"] = "WSL_PATH_TIMEOUT";
        failure = QStringLiteral("wslpath 转换超时（%1 ms）").arg(timeoutMs);
        detail["timeout_ms"] = timeoutMs;
    };
    bool finished = false;
    for (;;) {
        if (stop()) {
            phase.finish(Outcome::Cancelled);
            if (!ToolProcess::stop(converter,trace,3000))
                return ProjectEditTools::error("PROCESS_STOP_FAILED",QStringLiteral("无法确认 WSL 路径转换进程已退出。"),{});
            return {false,QStringLiteral("隔离命令已取消。")};
        }
        if (budget.deadline.hasExpired()) { finished=false; break; }
        if (finished || converter.state()==QProcess::NotRunning) break;
        finished = converter.waitForFinished(budget.slice(100));
        if (!finished && converter.error()!=QProcess::Timedout) break;
    }
    if (!finished) {
        if (budget.deadline.hasExpired()) {
            timedOut();
        } else {
            detail["detail_code"] = converter.error() == QProcess::FailedToStart ? "WSL_LAUNCH_FAILED" : "WSL_PROCESS_ERROR";
            failure = converter.error() == QProcess::FailedToStart ? QStringLiteral("无法启动 wsl.exe") : QStringLiteral("wsl.exe 进程出错");
            failure += QStringLiteral("：") + converter.errorString();
        }
        if (!ToolProcess::stop(converter,trace,3000))
            return ProjectEditTools::error("PROCESS_STOP_FAILED",QStringLiteral("无法确认 WSL 路径转换进程已退出。"),{});
        if (converter.isOpen()) output = converter.readAllStandardOutput();
    } else {
        output = converter.readAllStandardOutput();
        detail["wsl_exit_code"] = converter.exitCode();
        if (converter.exitStatus() == QProcess::CrashExit) {
            detail["detail_code"] = "WSL_PROCESS_CRASHED";
            failure = QStringLiteral("wsl.exe 异常退出（%1）").arg(converter.exitCode());
        } else if (converter.exitCode() != 0) {
            failure = QStringLiteral("wslpath 调用退出码为 %1").arg(converter.exitCode());
        } else {
            const auto path = QString::fromUtf8(output).trimmed();
            if (path.startsWith('/') && !path.contains('\n') && !path.contains('\r') && !path.contains(QChar::Null)) {
                if (phase.finish()==Outcome::End) return {true,path};
                timedOut();
            } else {
                detail["detail_code"] = "WSL_INVALID_PATH";
                failure = QStringLiteral("wslpath 未返回有效的绝对路径");
            }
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
                  const std::function<bool()>& stop, const Trace& trace, QString ticketDirectory = {}) {
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    if (sourcePath!=scratch.filePath("workspace"))
        return {false,QStringLiteral("隔离命令必须使用专用副本。")};
    const auto launcher = PlatformCapabilities::launcher(program);
    if (!launcher.available)
        return {false,launcher.reason,{{"code",launcher.backend=="wsl" ? "WSL_NOT_FOUND" : "ISOLATION_UNAVAILABLE"}}};
#ifdef Q_OS_MACOS
    Q_UNUSED(trace);
    if (!scratch.current() || stop()) return {false,QStringLiteral("隔离临时区已变化，未执行命令。")};
    args << "--scratch" << scratch.path() << "--workspace" << sourcePath;
    QString guestTicket;
    if (!ticketDirectory.isEmpty()) {
        QJsonObject identity;
        QString error;
        if (!WorkspaceBinding::load(ticketDirectory,identity,error))
            return {false,QStringLiteral("工单隔离目录或身份无效。")};
        const auto number = identity["number"].toInteger();
        const auto project = identity["projectId"].toString();
        const auto data = QFileInfo(ticketDirectory+"/../../../..").canonicalFilePath();
        if (number<1 || project.isEmpty() || data.isEmpty()
            || ticketDirectory!=WorkspaceBinding::ticket(data,project,number))
            return {false,QStringLiteral("工单隔离路径不匹配。")};
        args << "--ticket-dir" << ticketDirectory;
        guestTicket = WorkspaceBinding::ticket("/agent/data",project,number);
    }
    args << "--" << "--workspace" << "/agent/run/workspace";
    if (!guestTicket.isEmpty()) args << "--live-view" << guestTicket;
    return {true,{}};
#else
    QString workspacePath = sourcePath, scriptPath = scratch.filePath("isolated_exec.py");
#ifdef Q_OS_WIN
    wchar_t system[MAX_PATH];
    const auto length=GetSystemDirectoryW(system,MAX_PATH);
    if (!length || length>=MAX_PATH || program.compare(QDir::fromNativeSeparators(
        QString::fromWCharArray(system,int(length)))+"/wsl.exe",Qt::CaseInsensitive)!=0)
        return {false,QStringLiteral("无法核实系统 WSL 启动程序。")};
    // These two fixed children of a fresh host-owned directory share one
    // translation. Never derive a path for an independent ticket or project.
    const auto workspace = guestPath(program, scratch.path(), "workspace", scratch, stop, trace);
    if (!workspace.success) return workspace;
    workspacePath = workspace.text + "/workspace";
    scriptPath = workspace.text + "/isolated_exec.py";
    if (!ticketDirectory.isEmpty()) {
        const auto ticket = guestPath(program, ticketDirectory, "ticket", scratch, stop, trace);
        if (!ticket.success) return ticket;
        ticketDirectory = ticket.text;
    }
    args << "--cd" << "/" << "--exec" << "/usr/bin/python3";
#else
    Q_UNUSED(trace);
#endif
    // An output drive can be shared. Never execute a script read from it.
    // Consume exactly one host frame; the open pipe then remains the lifetime signal.
    args << "-I" << "-B" << "-c" << QStringLiteral(
        "import sys\n"
        "stream=sys.stdin.buffer\n"
        "def read_block():\n"
        "    length=int(stream.readline())\n"
        "    data=stream.read(length)\n"
        "    if len(data)!=length: sys.exit(125)\n"
        "    return data\n"
        "source,limits=read_block(),read_block()\n"
        "sys.argv=sys.argv[1:]\n"
        "exec(compile(source,sys.argv[0],'exec'),dict(__name__='__main__',__file__=sys.argv[0],_HOST_SOURCE=source,_HOST_LIMITS=limits))\n")
         << scriptPath << "--workspace" << workspacePath;
    if (!ticketDirectory.isEmpty()) args << "--live-view" << ticketDirectory;
    return {true,{}};
#endif
}

// A requested subset must pass the same Git/name/link filters as a complete view.
// Reject hard links and Windows short-name aliases as well.
bool ordinaryInput(const QString& root, const QString& path, const ProjectFileAccess::DriveBinding* drive) {
    const auto resolved = ProjectFileAccess::resolve(root,path);
    QFile file(resolved);
    if (resolved.isEmpty() || !QFileInfo(resolved).isFile() || !file.open(QIODevice::ReadOnly)
        || !ProjectFileAccess::openedWithin(root,file,drive)) return false;
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION info{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    return GetFileInformationByHandle(handle,&info) && info.nNumberOfLinks == 1
           && ProjectFileAccess::handlePath(handle,drive) == resolved;
#else
    struct stat info{};
    return !::fstat(file.handle(),&info) && S_ISREG(info.st_mode) && info.st_nlink == 1;
#endif
}

struct ViewEntry { QString path; bool directory; };

bool sourceView(const QString& root, const QString& view, const QStringList& directories, QString& error,
                const std::function<bool()>& stop, const CommandScratch::Target& target, const QList<ViewEntry>* entries = nullptr,
                const ProjectFileAccess::DriveBinding* drive = nullptr,
                TicketSource::Enumeration enumeration = TicketSource::Enumeration::Default,
                const QStringList& readScope = {}, bool build = false) {
    QStorageInfo volume(view);
    qint64 available = volume.bytesAvailable();
    const auto copy = [&](const QString& path, bool directory) {
        if (stop()) return false;
        if (ProjectOutputPath::isReserved(path) || (!readScope.isEmpty() && !TicketPaths::inScope(readScope,path))) return true;
        // Only files and their parents form the signed build candidate.
        // Shell mirrors and exports preserve their directory semantics.
        if (directory) return build || path.isEmpty() || QDir(view).mkpath(path);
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
        return TicketSource::copyFile(root,view,path,error,stop,drive);
    };
    if (entries) {
        for (const auto& entry : *entries)
            if (!copy(entry.path,entry.directory)) return false;
    } else if (!TicketSource::visitSource(root,copy,error,drive,enumeration,target)) return false;
    for (const auto& dir : directories)
        if (!TicketPaths::safeRelative(dir) || ProjectFileAccess::inScratch(dir) || ProjectOutputPath::isReserved(dir)
            || (!build && !QDir(view).mkpath(dir))) return false;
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

QJsonObject commandSchema() {
    return {{"type","string"},{"minLength",1},{"maxLength",DocumentLimits::CommandUnits}};
}

bool openReceipt(const CommandScratch& scratch, QFile& file) {
    return scratch.current() && !ProjectFileAccess::isLink(QFileInfo(file))
        && file.open(QIODevice::ReadOnly) && ProjectFileAccess::openedWithin(scratch.path(),file,scratch.drive());
}

enum class Run { Exited, StartFailed, StartTimeout, Cancelled, Timeout, OutputLimit, StopFailed, Refused };

template<class Collect>
Run runSupervisor(QProcess& process, const CommandScratch& scratch, const QString& program, const QStringList& args,
                  const std::function<bool()>& stop, const Trace& trace, int pollMs, Collect collect,
                  const std::function<bool(const QByteArray&)>& authorize = {}) {
#ifdef Q_OS_WIN
    // WSL can hold its Windows cwd open briefly after the launcher exits.
    process.setWorkingDirectory(QFileInfo(program).absolutePath());
#else
    process.setWorkingDirectory(scratch.path());
#endif
    QFile script(":/gamesprout/isolation/isolated_exec.py");
    QFile limits(":/gamesprout/isolation/DocumentLimits.def");
    if (!scratch.current() || !script.open(QIODevice::ReadOnly) || !limits.open(QIODevice::ReadOnly))
        return Run::StartFailed;
    const auto source = script.readAll();
    const auto contract = limits.readAll();
    if (source.isEmpty() || contract.isEmpty() || script.error() != QFile::NoError || limits.error() != QFile::NoError)
        return Run::StartFailed;
    process.setProcessEnvironment(supervisorEnvironment(scratch));
    const auto started = ToolProcess::start(process,program,args,stop,trace,"command_start",10000);
    if (started!=Outcome::End) {
        if (!ToolProcess::stop(process,trace,3000,process.state()==QProcess::Running ? 8000 : 0)) return Run::StopFailed;
        if (started==Outcome::Cancelled) return Run::Cancelled;
        return started==Outcome::Timeout ? Run::StartTimeout : Run::StartFailed;
    }
    const auto frame = QByteArray::number(source.size()) + '\n' + source
                     + QByteArray::number(contract.size()) + '\n' + contract;
    if (process.write(frame) != frame.size()) {
        if (!ToolProcess::stop(process,trace,3000,8000)) return Run::StopFailed;
        return Run::StartFailed;
    }
    const Budget budget((timeoutSeconds+30)*1000);
    Phase phase(trace,"command_run",budget);
    bool authorized = !authorize;
    for (;;) {
        if (!stop() && process.state()!=QProcess::NotRunning)
            process.waitForReadyRead(budget.slice(pollMs));
        if (!authorized && !stop() && !budget.deadline.hasExpired()) {
            if (!process.canReadLine() && process.state()!=QProcess::NotRunning && process.bytesAvailable()<96)
                continue;
            if (!authorize(process.readLine(96))) {
                if (!ToolProcess::stop(process,trace,3000,8000)) return Run::StopFailed;
                return Run::Refused;
            }
            authorized = true;
        }
        const bool bounded = collect(phase);
        const bool cancelled = stop();
        if (cancelled || !bounded || budget.deadline.hasExpired()) {
            phase.finish(cancelled ? Outcome::Cancelled : !bounded ? Outcome::Failed : Outcome::Timeout);
            // Closing the supervisor's stdin revokes its lease on the whole
            // guest process namespace, including descendants left by a shell.
            if (!ToolProcess::stop(process,trace,3000,8000)) return Run::StopFailed;
            return cancelled ? Run::Cancelled : !bounded ? Run::OutputLimit : Run::Timeout;
        }
        if (process.state()==QProcess::NotRunning) {
            if (!ManagedProcess::stop(process,3000)) {
                trace.stopFailed = true;
                return Run::StopFailed;
            }
            const bool ok=process.exitStatus()==QProcess::NormalExit && process.exitCode()==0;
            return phase.finish(ok ? Outcome::End : Outcome::Failed)==Outcome::Timeout ? Run::Timeout : Run::Exited;
        }
    }
}
}

#ifdef Q_OS_WIN
// Only observe the recorded launcher. Never enumerate, signal or wait on a
// replacement process. The separate Linux witness is required even on reboot.
bool IsolatedCommand::launcherRetired(const QJsonObject& lease) {
    const auto pid=lease["launcher"].toInteger();
    const auto started=lease["created"].toString().toULongLong();
    if (pid<=0 || pid>MAXDWORD || !started) return false;
    const auto handle=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,FALSE,DWORD(pid));
    if (!handle) return GetLastError()==ERROR_INVALID_PARAMETER;
    const auto close=qScopeGuard([&]{ CloseHandle(handle); });
    const auto current=creationTime(handle);
    return current>started || (current==started && WaitForSingleObject(handle,0)==WAIT_OBJECT_0);
}

bool IsolatedCommand::guestRetired(const QJsonObject& lease,const QString& witness) {
    const auto digest=lease["guest"].toString();
    return TicketBuildEvidence::digest(witness) && TicketBuildEvidence::digest(digest) &&
        QCryptographicHash::hash(QByteArray::fromHex(witness.toLatin1()),QCryptographicHash::Sha256).toHex()==digest.toLatin1();
}
#endif

QJsonObject IsolatedCommand::ExportDefinition() {
    const QJsonObject inputs{{"type","array"},{"maxItems",DocumentLimits::ExportInputs},{"uniqueItems",true},
        {"items",QJsonObject{{"type","string"},{"minLength",1}}},
        {"description","List the exact project-relative files needed, or [] for an empty workspace. "
                       "All modes limit each input file to 512 MiB. Omit for an automatic filtered view up to "
                       "512 MiB total / 20000 entries. [\".\"] requests the full filtered view without the automatic aggregate limits."}};
    return {{"name","export_command"},
            {"description","Run /bin/sh in isolated Linux with a filtered read-only /workspace and fresh private /tmp. "
             "Supply the requested bare filename only, for example report.pdf. The host selects the output directory "
             "and creates one new file from successful, nonempty stdout (binary allowed, up to 8 MiB). "
             "For generated files, write to /tmp and cat the result to stdout. Send diagnostics to stderr."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"path","command"}},
                {"properties",QJsonObject{{"inputs",inputs},{"path",QJsonObject{{"type","string"},{"description","Bare filename only. No directories, prefixes or separators."}}},
                                          {"command",commandSchema()}}}}}};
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
    if (call.verificationOnly || call.name!="export_command" || call.outputDirectory.isEmpty() || call.ticketNumber || call.ticketRevision
        || !call.ticketDirectory.isEmpty() || !ProjectEditTools::singleOutputName(fileName))
        return reject("OUT_OF_SCOPE",QStringLiteral("命令导出只接受本轮已授权输出目录下的单个文件名。"));
    static const auto schema = ExportDefinition()["inputSchema"].toObject();
    const auto invalid = ToolArguments::Check(call.name,schema,call.arguments);
    if (!invalid.isEmpty()) return reject("INVALID_ARGUMENT",invalid);
    const auto command = call.arguments.value("command").toString();
    if (!DocumentLimits::validCommand(command))
        return reject("INVALID_ARGUMENT",QStringLiteral("command 需要 1 到 %1 个 UTF-16 单元的非空命令文本，不能包含 NUL。").arg(DocumentLimits::CommandUnits));
    const auto inputValue = call.arguments.value("inputs");
    const auto inputs = inputValue.toArray();
    const bool automatic = inputValue.isUndefined();
    const bool complete = inputs == QJsonArray{"."};
    if ((!automatic && !inputValue.isArray()) || inputs.size() > DocumentLimits::ExportInputs)
        return reject("INVALID_ARGUMENT",QStringLiteral("inputs 必须是最多 %1 个项目相对文件路径组成的数组。").arg(DocumentLimits::ExportInputs));
    QStringList paths;
    if (!complete) {
        for (const auto& value : inputs) {
            const auto path = value.toString();
            if (path.isEmpty() || !path.isValidUtf16() || path=="." || paths.contains(path))
                return reject("INVALID_ARGUMENT",QStringLiteral("inputs 只接受不重复的文件路径，完整项目请单独指定 [\".\"]。"));
            if (!TicketPaths::safeRelative(path) || !TicketPaths::allowedName(path) || ProjectOutputPath::isReserved(path))
                return reject("OUT_OF_SCOPE",QStringLiteral("inputs 包含未授权的项目路径。"));
            paths.append(path);
        }
    }

    // Forward only stable host diagnostics. Never return the WSL command, raw
    // streams, project/scratch paths or the user-specific distribution name.
    const auto isolationError = [&](const QString& stage, const QString& detail, const QString& message,
                                    const QJsonObject& metadata = {}) {
        QJsonObject body{{"code","ISOLATION_UNAVAILABLE"},{"path",requested},{"stage",stage},
                         {"detail_code",detail},{"message",message}};
        if (metadata["path_role"].isString()) body["path_role"] = metadata["path_role"];
        if (metadata["wsl_exit_code"].isDouble()) body["exit_code"] = metadata["wsl_exit_code"];
        if (metadata["timeout_ms"].isDouble()) body["timeout_ms"] = metadata["timeout_ms"];
        return ProjectEditTools::result(false,body);
    };

    // The guest sees only a disposable copy. It never receives the configured destination.
    if (!QDir::isAbsolutePath(call.cwd) || QDir::fromNativeSeparators(call.cwd).startsWith("//")
        || QDir(call.cwd).isRoot() || ProjectFileAccess::isLink(QFileInfo(call.cwd)))
        return reject("INVALID_WORKSPACE",QStringLiteral("命令导出需要已绑定的本地项目目录。"));
    ProjectEditTools::Pins pins;
    if (!ProjectEditTools::pinWorkspace(call.cwd,pins,true,call.rootDriveIdentity))
        return reject("INVALID_WORKSPACE",QStringLiteral("项目目录已变化。"));
    ProjectEditTools::Pins destination;
    if (!ProjectEditTools::bindOutput(call.outputDirectory,call.outputDriveIdentity,pins,destination))
        return reject("INVALID_WORKSPACE",QStringLiteral("输出目录的驱动器已变化或无法访问。"));
    const auto* drive = pins.drive.get();
    const Trace trace("export");
    Phase prepare(trace,"prepare");
    const CommandScratch::Target target{call.scratchDirectory,call.scratchDriveIdentity,call.scratchDataDirectory};
    ToolProcess::Scratch storage(trace,target);
    const auto& staging=storage.get();
    const auto preparedOnExit=qScopeGuard([&] { prepare.finish(stop() ? Outcome::Cancelled : Outcome::Failed); });
    if (!staging.current()) return reject("INVALID_WORKSPACE",QStringLiteral("无法在指定输出目录创建隔离临时区。"));
    const auto view = staging.filePath("workspace");
    if (!QDir().mkdir(view)) return reject("INVALID_WORKSPACE",QStringLiteral("无法建立命令工作区。"));
    QString program;
    QStringList args;
    const auto prepared = supervisor(staging,view,program,args,stop,trace);
    if (stop()) return stopped();
    if (!prepared.success) {
        const auto& data = prepared.details;
        const auto code = data["detail_code"].toString(data["code"].toString());
        const auto hint = code=="WSL_PATH_TIMEOUT" ? QStringLiteral("WSL 路径转换超时，请检查默认发行版是否可启动。")
                        : data.contains("path_role") ? QStringLiteral("WSL 无法转换工作区或隔离脚本路径，请检查默认发行版及磁盘挂载。")
                        : prepared.text;
        return isolationError("prepare",code,hint,data);
    }

    // Collect an exact, bounded manifest before copying anything. No partial
    // workspace is exposed when an automatic export would be too expensive.
    QString error;
    QList<ViewEntry> entries;
    const auto oversized = [&](const QString& path) {
        return ProjectEditTools::result(false,{{"path",requested},{"code","INPUT_TOO_LARGE"},
            {"input",path},{"limit_bytes",TicketPaths::IsolationFileBytes},
            {"message",QStringLiteral("导出输入 %1 超过单文件 512 MiB 限制，未执行命令。请用 inputs 排除该文件。").arg(path)}});
    };
    if (automatic || complete) {
        qint64 remaining = automaticViewBytes;
        bool exceeded = false;
        QString tooLarge;
        const auto measure = [&](const QString& path, bool directory) {
            if (stop()) return false;
            if (path.isEmpty() || ProjectOutputPath::isReserved(path)) return true;
            if (!directory) {
                const auto size=QFileInfo(QDir(call.cwd).filePath(path)).size();
                if (size>TicketPaths::IsolationFileBytes) { tooLarge=path; return false; }
                if (automatic) remaining-=size;
            }
            if (automatic && (entries.size() >= automaticViewEntries || remaining < 0)) {
                exceeded = true;
                return false;
            }
            entries.append(ViewEntry{path,directory});
            return true;
        };
        if (!TicketSource::visitSource(call.cwd,measure,error,drive,TicketSource::Enumeration::Default,target)) {
            if (stop()) return stopped();
            if (!tooLarge.isEmpty()) return oversized(tooLarge);
            if (exceeded) return reject("WORKSPACE_TOO_LARGE",QStringLiteral(
                "自动副本超过 512 MiB 或 20000 个条目，尚未复制项目或运行命令。请用 inputs 列出所需文件；"
                "无需项目文件请传 []。确需完整项目时才传 [\".\"]。"));
            return reject("INVALID_WORKSPACE",QStringLiteral("无法核对导出命令所需的项目文件。"));
        }
    } else {
        if (!TicketSource::checkIncluded(call.cwd,paths,error,drive,target))
            return reject("OUT_OF_SCOPE",QStringLiteral("inputs 中有文件不存在、不可读取或被项目过滤规则排除。"));
        for (const auto& path : paths) {
            if (stop()) return stopped();
            if (!ordinaryInput(call.cwd,path,drive))
                return reject("OUT_OF_SCOPE",QStringLiteral("inputs 必须指向项目内的普通文件，不允许链接或别名。"));
            if (QFileInfo(QDir(call.cwd).filePath(path)).size()>TicketPaths::IsolationFileBytes) return oversized(path);
            entries.append(ViewEntry{path,false});
        }
    }
    if (!sourceView(call.cwd,view,{},error,stop,target,&entries,drive) || !pins.current())
        return stop() ? stopped() : reject("INVALID_WORKSPACE",QStringLiteral("无法创建命令所需的只读项目副本。"));
    args << "--export" << "--export-receipt" << "--watch-stdin" << "--timeout" << QString::number(timeoutSeconds)
         << "--" << "/bin/sh" << "-c" << command;
    QProcess process;
    process.setStandardErrorFile(QProcess::nullDevice());
    prepare.finish();
    QByteArray output;
    const auto run = runSupervisor(process,staging,program,args,stop,trace,50,[&](Phase&) {
        output += process.readAllStandardOutput();
        return output.size()<=exportLimit;
    });
    if (run==Run::StopFailed) return reject("PROCESS_STOP_FAILED",QStringLiteral("无法确认命令进程树已停止。"));
    if (run==Run::Cancelled) return stopped();
    if (run==Run::OutputLimit) return reject("OUTPUT_LIMIT",QStringLiteral("命令输出超过 8 MiB。"));
    if (run==Run::Timeout) return reject("TIMEOUT",QStringLiteral("命令导出超时。"));
    if (run!=Run::Exited)
        return isolationError("start",run==Run::StartTimeout ? "START_TIMEOUT" : "START_FAILED",
                              QStringLiteral("无法启动 Linux 隔离执行器。"));
    Phase proofCheck(trace,"receipt");
    QFile proof(staging.filePath("export-result.json"));
    QJsonObject receipt;
    if (openReceipt(staging,proof) && proof.size()<=1024)
        receipt = QJsonDocument::fromJson(proof.readAll()).object();
    if (process.exitStatus()!=QProcess::NormalExit || receipt["kind"]!="export"
        || receipt["exit_code"].toInt(-1)!=process.exitCode())
        return isolationError("receipt",process.exitStatus()!=QProcess::NormalExit ? "SUPERVISOR_CRASHED"
                              : !proof.isOpen() ? "RECEIPT_MISSING" : "RECEIPT_INVALID",
                              QStringLiteral("隔离执行器未提供有效的退出回执。"),{{"wsl_exit_code",process.exitCode()}});
    if (process.exitCode()!=0) {
        proofCheck.finish();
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
    proofCheck.finish();
    return ProjectEditTools::execute(call.cwd,call.name,call.arguments,cancelled,exportLimit,std::move(pins),call.outputDirectory,
                                     &output,call.cancelled.get(),std::move(destination));
}

QJsonObject IsolatedCommand::Definition() {
    return {{"name","run_isolated_command"},
            {"description","Run /bin/sh in isolated Linux. Writes in assigned directories and /tmp are disposable. Use structured file tools for lasting edits. Use a project-relative cwd; "
             "it defaults to your first assigned directory. Each invocation starts a fresh shell. Return exit status and output."},
            {"inputSchema",QJsonObject{{"type","object"},{"additionalProperties",false},{"required",QJsonArray{"command"}},
                {"properties",QJsonObject{{"command",commandSchema()},{"cwd",QJsonObject{{"type","string"}}}}}}}};
}

QJsonObject IsolatedCommand::ProjectCommandDefinition() {
    auto tool = Definition();
    tool["name"] = "run_project_command";
    tool["description"] = "Run a build, test or development command with /bin/sh in isolated Linux. "
                          "cwd is relative to the selected root and defaults to that directory. "
                          "The filtered /workspace copy and /tmp are fresh and writable only for this invocation. "
                          "Combine dependent steps in one command. Use structured tools for permanent edits and exports.";
    return tool;
}

Result IsolatedCommand::Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                const std::atomic_bool& cancelled, const ChildTestGrant* child, bool contracted, const Reserve& reserve) {
    const auto stop = [&] { return cancelled.load() || (call.cancelled && call.cancelled->load()); };
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    const bool project = call.name == "run_project_command";
    const auto kind = TicketCapabilities::handler(call.name);
    const bool build = kind == TicketCapabilities::Handler::Build;
    if (call.verificationOnly && (!build || !TicketBuildTool::IsTest(call.arguments)))
        return {false,QStringLiteral("验证任务仅可在隔离副本上运行已有 Go 或 CMake 测试。")};
    if (!project && !TicketCapabilities::isProcess(kind)) return {false,QStringLiteral("未注册的隔离命令。")};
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
    const bool fresh = contracted || mode == "test" || call.arguments.value("fresh").toBool();
    const auto command = call.arguments.value("command").toString();
    const auto cwd = call.arguments.value("cwd").toString(project ? QStringLiteral(".") : writable.value(0));
    if (project && (!ticket.isEmpty() || call.ticketNumber || call.ticketRevision || !call.ticketDirectory.isEmpty()))
        return rejectArguments(QStringLiteral("项目命令不可在工单中使用。"));
    if (child) {
        if (!call.verificationOnly || !build || !TicketBuildEvidence::digest(child->execution) || writable.isEmpty()
            || !ticket.isEmpty() || call.ticketNumber || call.ticketRevision || !call.ticketDirectory.isEmpty()
            || !TicketPaths::safeRelative(cwd) || !TicketPaths::allowedName(cwd) || !TicketPaths::inScope(writable,cwd))
            return rejectArguments(QStringLiteral("临时测试仅可使用当前职责目录内的已有测试目标。"));
        for (const auto& dir : writable)
            if (!TicketPaths::safeRelative(dir) || !TicketPaths::allowedName(dir) || ProjectOutputPath::isReserved(dir)
                || !QFileInfo(ProjectFileAccess::resolve(call.cwd,dir)).isDir())
                return rejectArguments(QStringLiteral("临时测试目录已变化。"));
    } else if (!project && (writable.isEmpty() || ticket.isEmpty())) return {false,QStringLiteral("工单尚未绑定有效的可写工作区。")};
    if (!call.outputDirectory.isEmpty() || ProjectOutputPath::isReserved(cwd) || ProjectFileAccess::inScratch(cwd)
        || !ProjectFileAccess::validRelative(cwd) || cwd.contains('\\') || !cwd.isValidUtf16()) {
        return rejectArguments(QStringLiteral("cwd 必须是有效的项目相对路径。"));
    }
    if (build) {
        if (call.arguments.contains("mode") && system != "go" && mode != "test")
            return rejectArguments(QStringLiteral("仅 Go 接受 mode=default 或 plugin。CMake 测试请使用 mode=test。"));
    } else if (!DocumentLimits::validCommand(command)) {
        return rejectArguments(QStringLiteral("command 需要 1 到 %1 个 UTF-16 单元的非空命令文本，不能包含 NUL。").arg(DocumentLimits::CommandUnits));
    }
    if (!QDir::isAbsolutePath(call.cwd) || QDir::fromNativeSeparators(call.cwd).startsWith("//")
        || QDir(call.cwd).isRoot() || ProjectFileAccess::isLink(QFileInfo(call.cwd)))
        return {false,QStringLiteral("隔离命令需要已绑定的本地工作区。")};
    TicketFileTools::Binding binding;
    if (!project && !child && (call.ticketNumber <= 0 || call.ticketRevision <= 0
        || !binding.load(call,ticket,&writable)))
        return {false,QStringLiteral("无法确认本次命令所属的工单、职责或工作区。")};
    const bool boundTicket = !project && !child;
    ProjectEditTools::Pins pins;
    const auto expected = boundTicket ? binding.identity.value("rootDriveIdentity").toString(QStringLiteral("")) : call.rootDriveIdentity;
    if (!ProjectEditTools::pinWorkspace(call.cwd,pins,true,expected))
        return {false,QStringLiteral("工作区已变化。")};
    if (call.verificationOnly && !boundTicket && !child)
        return {false,QStringLiteral("无法为本次验证确认独立的项目源码副本。")};
    const Trace trace(build ? "build" : "command");
    Phase prepare(trace,"prepare");
    const CommandScratch::Target target{call.scratchDirectory,call.scratchDriveIdentity,call.scratchDataDirectory};
    ToolProcess::Scratch storage(trace,target);
    auto& staging=storage.get();
    const auto preparedOnExit=qScopeGuard([&] { prepare.finish(stop() ? Outcome::Cancelled : Outcome::Failed); });
    if (!staging.current()) return {false,QStringLiteral("无法在指定输出目录创建受信工具临时区。")};
    const auto sourcePath = staging.filePath("workspace");
    if (!QDir().mkdir(sourcePath)) return {false,QStringLiteral("无法建立命令工作区。")};
    QString program;
    QStringList args;
    const auto prepared = supervisor(staging,sourcePath,program,args,stop,trace,call.ticketDirectory);
    if (!prepared.success) return prepared;
    if (stop()) return {false,QStringLiteral("隔离命令已取消。")};
    {
        QString error;
        const auto enumeration = call.verificationOnly ? TicketSource::Enumeration::RequireComplete
                                                       : TicketSource::Enumeration::Default;
        if (!sourceView(call.cwd,sourcePath,project ? QStringList{} : writable,error,stop,target,nullptr,pins.drive.get(),
                        enumeration,child ? writable : QStringList{},build))
            return {false,stop() ? QStringLiteral("隔离命令已取消。") : QStringLiteral("无法准备本次命令的源码副本：")+error};
    }
    if (!pins.current()) return {false,QStringLiteral("工作区驱动器已变化。")};
    const auto directory = ProjectFileAccess::resolve(sourcePath,cwd);
    if (directory.isEmpty() || !QFileInfo(directory).isDir())
        return rejectArguments(QStringLiteral("cwd 必须指向隔离工作区中的现有目录。"));
    if (project) args << "--project";
    else if (child) {
        args << "--verification-only" << "--child-test" << child->execution;
        for (const auto& dir : writable) args << ("--test-scope=" + dir);
    }
    else {
        if (call.verificationOnly) args << "--verification-only";
        args << "--ticket" << ticket;
        for (const auto& dir : writable) args << "--writable" << dir;
    }
#ifdef AGENT_TEST_TICKET_WRITES
    const auto seconds=commandSeconds;
#else
    const auto seconds=timeoutSeconds;
#endif
    args << "--await-owner" << "--watch-stdin" << "--timeout" << QString::number(seconds) << "--cwd" << cwd;
#ifdef Q_OS_WIN
    if (boundTicket) args << "--wsl-retirement";
#endif
    if (build) {
        args << "--build-system" << system << "--build-call" << call.callId << "--build-owner" << call.sessionId;
        if (!child) args << "--build-revision" << QString::number(call.ticketRevision);
    }
    else args << "--command-receipt" << "--" << "/bin/sh" << "-c" << command;
    if (build && (system == "go" || mode == "test")) args << "--build-mode" << mode;
    if (build && fresh) args << "--build-fresh";
    // The execution identity uses the exact filtered view and effective
    // defaults, never the raw function JSON, a model-supplied version or ID.
    QJsonObject files;
    QString refusal;
    const auto collectInput = [&](const QString& path,const QString& sha) {
        files.insert(path,sha);
        return !stop();
    };
    if (!TicketBuildEvidence::scanInputs(sourcePath,false,collectInput,refusal,TicketSource::Enumeration::RequireComplete))
        return {false,refusal.isEmpty() ? QStringLiteral("无法核对本次命令的源码副本。") : refusal};
    QJsonObject action{{"cwd",QDir::cleanPath(cwd)},{"candidate",BuildCandidate::version(files)}};
    if (build) {
        action["system"] = system;
        action["mode"] = mode;
        action["fresh"] = fresh;
    } else action["command"] = command.trimmed();
    if (!reserve(action,Reservation::Check,refusal)) return {false,refusal};
    QProcess process;
    bool granted=false;
    const auto grant = [&] {
#ifdef AGENT_TEST_TICKET_WRITES
        if (beforeGrant) beforeGrant(process);
#endif
        granted = !stop() && pins.current() && staging.current() && process.state()==QProcess::Running
            && process.write("G",1)==1;
        return granted;
    };
    const auto authorize = [&](const QByteArray& ready) {
#ifdef Q_OS_WIN
        if (boundTicket) {
            const QByteArray prefix="AGENTAPP_READY ";
            if (!ready.startsWith(prefix) || !ready.endsWith('\n')) return false;
            const auto guest=QString::fromLatin1(ready.sliced(prefix.size()).chopped(1));
            const auto created=launcherStart(process);
            if (!TicketBuildEvidence::digest(guest) || created.isEmpty()) return false;
            action["lease"]=QJsonObject{{"name",QFileInfo(staging.path()).fileName()},
                {"directory",target.directory},{"drive",target.driveIdentity},
                {"launcher",process.processId()},{"created",created},{"guest",guest}};
        } else
#endif
        if (ready!="AGENTAPP_READY\n") return false;
#ifdef Q_OS_MACOS
        if (call.ticketNumber>0) {
            const auto boot=ManagedProcess::bootId();
            const auto pid=process.processId();
            if (boot.isEmpty() || pid<=1 || pid!=process.property(ManagedProcess::Session).toLongLong()
                || ::getsid(pid)!=pid) return false;
            action["lease"]=QJsonObject{{"name",QFileInfo(staging.path()).fileName()},
                {"directory",target.directory},{"drive",target.driveIdentity},
                {"session",pid},{"boot",QString::fromLatin1(boot)}};
        }
#endif
        if (stop() || !pins.current() || !staging.current()) return false;
#ifdef Q_OS_WIN
        // A committed reservation must never point at a sweepable lease,
        // including the gap between the durable write and the pipe grant.
        if (boundTicket && !staging.fenceProcess(true)) return false;
        const auto unclaimed=qScopeGuard([&] {
            if (boundTicket && !granted) staging.fenceProcess(false);
        });
#endif
        if (!reserve(action,Reservation::Commit,refusal)) return false;
        bool accepted;
        if (call.verificationOnly && !child)
            accepted = TicketBuildEvidence::setPending(call,binding.identity["workspaceId"].toString(),true,refusal,grant);
        else if (build && contracted)
            accepted = TicketBuildEvidence::beginExecution(call,binding.identity,refusal,grant);
        else accepted = grant();
        if (!accepted) reserve(action,Reservation::Withdraw,refusal);
        return accepted;
    };
    prepare.finish();
    QByteArray output, errors;
    bool truncated = false;
    auto append = [&](QByteArray& buffer, const QByteArray& chunk) {
        buffer += chunk;
        if (buffer.size() > outputLimit) { buffer.remove(0,buffer.size()-outputLimit); truncated = true; }
    };
    const auto run = runSupervisor(process,staging,program,args,stop,trace,100,[&](Phase& phase) {
        const auto chunk=process.readAllStandardOutput();
        if (!build && output.isEmpty() && !chunk.isEmpty()) phase.output();
        append(output,chunk);
        append(errors,process.readAllStandardError());
        return true;
    },authorize);
#ifdef Q_OS_WIN
    if (boundTicket && granted) {
        const auto lease=action["lease"].toObject();
        const auto witness=CommandScratch::retirementWitness(target,lease["name"].toString());
        // Commit proof before destroying the only copy. An owner loss before
        // this write leaves the fenced lease for the next admission.
        action["retirement"]=witness;
        if (run==Run::StopFailed || !guestRetired(lease,witness) || !reserve(action,Reservation::Retire,refusal)) {
            trace.stopFailed=true;
            return ProjectEditTools::error("PROCESS_STOP_FAILED",QStringLiteral("无法核实隔离执行实例及子进程已停止。"),{});
        }
        staging.fenceProcess(false);
    }
#endif
    if (run==Run::StopFailed)
        return ProjectEditTools::error("PROCESS_STOP_FAILED",QStringLiteral("无法确认命令进程树已停止。"),{});
    if (run==Run::Refused) {
        if (!refusal.isEmpty()) return {false,refusal};
        return ProjectEditTools::error("START_FAILED",QStringLiteral("隔离执行器未就绪，未放行本次命令。") +
            QString::fromUtf8(process.readAllStandardError().right(2048)),{});
    }
    if (run==Run::StartTimeout)
        return ProjectEditTools::error("START_TIMEOUT",QStringLiteral("隔离执行程序启动超时，未放行本次命令。"),{});
    if (run==Run::StartFailed)
        return ProjectEditTools::error("START_FAILED",QStringLiteral("无法启动隔离执行程序：") + process.errorString(),{});
    const auto timeout = [&]() -> Result {
        if (!build || !granted) return ProjectEditTools::error("TIMEOUT",QStringLiteral("隔离执行超时。"),{});
        return ProjectEditTools::result(false,{{"code","TIMEOUT"},{"kind","build"},{"exit_code",124},
            {"system",system},{"mode",mode},{"cwd",cwd},{"candidate_version",action["candidate"]},
            {"message",QStringLiteral("隔离构建超时。")}});
    };
    if (run==Run::Timeout) return timeout();
    if (run!=Run::Exited) return {false,QStringLiteral("隔离命令已取消。")};
    Phase proofCheck(trace,"receipt");
    if (!pins.current()) return {false,QStringLiteral("工作区驱动器已变化，请重新验证。")};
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
    const auto timedOut = [&](const QJsonObject& receipt) {
        return process.exitStatus()==QProcess::NormalExit && process.exitCode()==124
            && receipt["exit_code"]==124 && receipt["code"]=="TIMEOUT";
    };
    if (build) {
        QFile file(staging.filePath("build-result.json"));
        QJsonObject receipt;
        if (openReceipt(staging,file)) receipt = QJsonDocument::fromJson(file.readAll()).object();
        if (timedOut(receipt)) return timeout();
        // The supervisor's file inventory is private host evidence, including on reused builds.
        const auto manifest = receipt.take("input_files").toObject();
        const auto childId = receipt.take("child_test");
        const bool freshPlugin = ok && mode == "plugin" && !receipt.value("reused").toBool();
        const QString artifactDir = receipt.value("artifact_dir").toString();
        if (process.exitStatus() != QProcess::NormalExit || receipt.value("kind") != "build"
                || (child ? childId != child->execution : !childId.isUndefined())
                || !receipt.value("ok").isBool() || receipt.value("ok").toBool() != ok
                || receipt.value("exit_code").toInt(-1) != process.exitCode()
                || receipt.value("system") != system || receipt.value("cwd") != cwd || receipt.value("mode") != mode
                || (mode == "test" && receipt.value("source_read_only") != true)
                || !receipt.value("reused").isBool() || receipt.value("original_call_id").toString().isEmpty()
                || (receipt.value("reused").toBool()
                    ? (fresh || !ok || receipt.value("evidence_kind") != "prior_success"
                       || receipt.contains("artifact_dir") || receipt.contains("artifact_path"))
                    : (receipt.value("original_call_id") != call.callId || receipt.value("evidence_kind") != "executed"))
                || (ok && mode == "plugin" && !TicketBuildEvidence::digest(receipt["plugin_sha256"].toString()))
                || (freshPlugin ? (artifactDir != "/tmp/build-" + receipt["plugin_sha256"].toString()
                                   || receipt.value("artifact_path") != artifactDir + "/plugin.so")
                                : receipt.contains("artifact_path"))
                || manifest!=files || receipt.value("candidate_version")!=action["candidate"])
            return {false,QStringLiteral("隔离构建未产生可验证的退出回执。\n") + text};
        if (stop()) { proofCheck.finish(Outcome::Cancelled); return {false,QStringLiteral("隔离命令已取消。")}; }
        QJsonObject details;
        if (child) {
            if (manifest.isEmpty()) return {false,QStringLiteral("临时测试缺少可核验的输入。")};
            for (auto it = manifest.begin(); it != manifest.end(); ++it)
                if (!TicketPaths::safeRelative(it.key()) || !TicketPaths::allowedName(it.key()) ||
                    ProjectOutputPath::isReserved(it.key()) || !TicketPaths::inScope(writable,it.key()) ||
                    !TicketBuildEvidence::digest(it.value().toString()))
                    return {false,QStringLiteral("临时测试输入与职责范围不符。")};
            details["input_files"] = manifest;
        } else if (ok) {
            QString error;
            if (!TicketBuildEvidence::record(call,receipt,manifest,error,binding.identity))
                return {false,QStringLiteral("无法保存本次构建的输入证据：") + error};
        }
        details["reused"] = receipt.value("reused");
        receipt["output"] = text;
        receipt["truncated"] = truncated;
        proofCheck.finish();
        return {ok,QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Compact)),details};
    }
    QJsonObject details;
    QFile proof(staging.filePath("command-result.json"));
    if (process.exitStatus() == QProcess::NormalExit && openReceipt(staging,proof) && proof.size() <= 1024) {
        const auto receipt = QJsonDocument::fromJson(proof.readAll()).object();
        if (receipt.value("exit_code").toInt(-1) == process.exitCode() && receipt.value("workspaceChanged") == false)
            details.insert("workspaceChanged", false);
        if (timedOut(receipt)) {
            auto failure = ProjectEditTools::error("TIMEOUT",QStringLiteral("隔离命令超时。"),{});
            if (!details.isEmpty()) failure.details.insert("workspaceChanged",false);
            return failure;
        }
    }
    if (ok && details.isEmpty())
        return {false,QStringLiteral("隔离命令未产生可验证的退出回执。")};
    if (!details.isEmpty()) proofCheck.finish();
    return {ok,QStringLiteral("exit_code=%1\n").arg(process.exitCode())
            + (truncated ? QStringLiteral("[早期输出已截断]\n") : QString{}) + text, details};
}

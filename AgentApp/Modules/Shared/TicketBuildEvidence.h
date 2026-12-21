#pragma once

#include "AgentStateFile.h"
#include "BuildCandidate.h"
#include "DeliveryContract.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "IToolRunModule.h"
#include "ProjectOutputPath.h"
#include "TicketSource.h"
#include "WorkspaceBinding.h"
#include "WorkspaceAccess.h"
#include "WorkflowRules.h"
#include <QCryptographicHash>

// An input manifest proves which files were in the isolated source view. It
// does not imply the compiler consumed each file. Only mode=test runs tests.
namespace TicketBuildEvidence {
// Bind on the host before handing the source check to a worker.
inline bool bindTarget(IProjectModule& projects, const AgentProject& project, CommandScratch::Target& target,
                       QString& error) {
    const auto& output = project.outputDirectory;
    auto identity = project.driveIdentityFor(output);
    if (!output.isEmpty() && identity.isNull()) {
        AgentProject checked;
        if (!projects.BindProjectDirectory(project.id,output,checked,error)) return false;
        if (checked.outputDirectory == output) identity = checked.driveIdentityFor(output);
    }
    if (output.isEmpty() || identity.isNull())
        return TicketSource::fail(error,QStringLiteral("无法确认项目输出目录的驱动器绑定。"));
    target = {output,identity,projects.DataDirectory()};
    return true;
}

inline QString path(const QString& ticket, int revision) {
    return QDir(ticket).filePath(QStringLiteral("build-inputs-%1.json").arg(revision));
}

inline bool identity(const QString& ticket, const QString& root, const QString& actor,
                     qint64 number, QJsonObject& binding, QString& error) {
    if (!WorkspaceBinding::load(ticket,binding,error)) return false;
    if (root.isEmpty() || binding["projectRoot"] != root
        || binding["actorId"] != actor || binding["number"].toInteger() != number)
        return TicketSource::fail(error, QStringLiteral("无法核对本次构建所属的工单工作区。"));
    return true;
}

inline bool digest(const QString& value) {
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}\\z"));
    return hex.match(value).hasMatch();
}

// A revision may require several independent test targets. Keep the small
// execution barrier separate from the last (potentially large) input manifest.
inline QString barrierPath(const QString& ticket, int revision) {
    return QDir(ticket).filePath(QStringLiteral("verification-pending-%1.json").arg(revision));
}

inline bool pendingTargets(const QString& ticket, int revision, const QString& workspace,
                           QJsonObject& pending, QString& error) {
    const auto file = barrierPath(ticket,revision);
    QJsonObject state;
    if (ProjectFileAccess::isLink(QFileInfo(file)) || !AgentApp::StateFile::Load(file,state,error) ||
        (!state.isEmpty() && (state["revision"].toInt() != revision || state["workspaceId"] != workspace ||
                              !state["pending"].isObject())))
        return TicketSource::fail(error,QStringLiteral("无法核对本次验证的执行状态。"));
    pending = state["pending"].toObject();
    return true;
}

inline bool settled(const QString& ticket, int revision, QString& error) {
    QJsonObject binding, pending;
    if (revision < 1 || !WorkspaceBinding::load(ticket,binding,error) ||
        !pendingTargets(ticket,revision,binding["workspaceId"].toString(),pending,error)) return false;
    return pending.isEmpty() || TicketSource::fail(error,QStringLiteral("当前修订仍有未通过或中断的测试，请重新验证。"));
}

inline QString testTarget(const ProjectToolCall& call) {
    return WorkflowRules::detail::fingerprint({call.arguments["system"],call.arguments["mode"],call.arguments["cwd"]});
}

inline QString executionId(const ProjectToolCall& call) {
    return WorkflowRules::detail::fingerprint({call.sessionId,call.threadId,call.turnId,call.callId});
}

// Hold the caller's write reservation from the previous snapshot through
// the one-byte grant. Once the pipe accepts the byte, a later transport
// error cannot prove that the guest did not execute.
inline bool publishPending(const ProjectToolCall& call, const QString& file, const QJsonObject& binding,
                           QJsonObject marker, QString& error, const std::function<bool()>& grant) {
    if (!grant) return AgentApp::StateFile::Save(file,marker,error);
    const auto read = [&](QByteArray& bytes) {
        QFile input(file);
        if (ProjectFileAccess::isLink(QFileInfo(input)) || !input.open(QIODevice::ReadOnly)
            || !ProjectFileAccess::openedWithin(call.ticketDirectory,input)) return false;
        bytes = input.readAll();
        return input.error() == QFile::NoError;
    };
    QByteArray previous;
    const bool existed = QFileInfo::exists(file);
    if (existed && !read(previous))
        return TicketSource::fail(error,QStringLiteral("无法保存执行前的验证依据，未放行。"));
    marker["version"] = 1;
    const auto pending = QJsonDocument(marker).toJson(QJsonDocument::Indented);
    if (!AgentApp::StateFile::SaveBytes(file,pending,error)) return false;
    if (grant()) return true;

    QByteArray current;
    QJsonObject bound;
    if (!WorkspaceBinding::load(call.ticketDirectory,bound,error) || bound != binding
        || !read(current) || current != pending
        || !(existed ? AgentApp::StateFile::SaveBytes(file,previous,error) : QFile::remove(file)))
        return TicketSource::fail(error,QStringLiteral("命令未放行，原验证依据无法安全恢复，请核对工单。"));
    error.clear();
    return false;
}

inline bool setPending(const ProjectToolCall& call, const QString& workspace, bool starting, QString& error,
                       const std::function<bool()>& grant = {}) {
    const auto file = barrierPath(call.ticketDirectory,call.ticketRevision);
    WorkspaceAccess lock;
    QJsonObject binding, pending;
    if (!call.verificationOnly || call.name != "ticket_build" || call.arguments["mode"] != "test" ||
        call.ticketRevision < 1 || call.threadId.isEmpty() || call.turnId.isEmpty() || call.callId.isEmpty() ||
        !lock.acquire(file,WorkspaceAccess::Write) ||
        !identity(call.ticketDirectory,call.cwd,call.sessionId,call.ticketNumber,binding,error) ||
        binding["workspaceId"] != workspace || !pendingTargets(call.ticketDirectory,call.ticketRevision,workspace,pending,error))
        return TicketSource::fail(error,QStringLiteral("无法安全更新本次验证的执行状态。"));
    const auto target = testTarget(call);
    const auto execution = executionId(call);
    if (starting) pending[target] = execution;
    else if (pending.value(target) == execution) pending.remove(target);
    else return TicketSource::fail(error,QStringLiteral("测试执行身份已变化，未确认过期结果。"));
    return publishPending(call,file,binding,{{"workspaceId",workspace},{"revision",call.ticketRevision},{"pending",pending}},
                          error,grant);
}

// Contracted deliveries consume the latest execution of this revision. Retire
// its old manifest before launching a replacement, including across host loss
// before the new result can reach the workflow journal.
inline bool beginExecution(const ProjectToolCall& call, const QJsonObject& startedBinding, QString& error,
                           const std::function<bool()>& grant = {}) {
    const auto target = path(call.ticketDirectory,call.ticketRevision);
    WorkspaceAccess lock;
    QJsonObject binding;
    if (call.ticketRevision < 1 || call.callId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty()
        || !lock.acquire(target,WorkspaceAccess::Write) || ProjectFileAccess::isLink(QFileInfo(target))
        || !identity(call.ticketDirectory,call.cwd,call.sessionId,call.ticketNumber,binding,error)
        || binding != startedBinding)
        return TicketSource::fail(error,QStringLiteral("无法核对本次交付验证的工作区。"));
    return publishPending(call,target,binding,{{"workspaceId",binding["workspaceId"]},
        {"revision",call.ticketRevision},{"callId",call.callId},{"pending",true}},error,grant);
}

// Called only after the host has authenticated the supervisor receipt, never on
// model-supplied arguments or on a project program's stdout.
inline bool record(const ProjectToolCall& call, const QJsonObject& receipt, const QJsonObject& files, QString& error,
                   const QJsonObject& startedBinding = {}) {
    if (call.name != "ticket_build" || call.ticketNumber < 1 || call.ticketRevision < 1
        || call.callId.isEmpty() || receipt["kind"] != "build" || !receipt["ok"].toBool()
        || receipt["exit_code"].toInt(-1) != 0 || !digest(receipt["candidate_version"].toString()) || files.isEmpty())
        return TicketSource::fail(error, QStringLiteral("构建回执缺少可核验的输入清单。"));
    if (call.verificationOnly && (receipt["source_read_only"] != true || receipt["mode"] != "test"
        || !WorkflowRules::detail::fresh(receipt,call.callId,true)))
        return TicketSource::fail(error, QStringLiteral("缺少本次隔离只读测试的执行证明。"));
    if (receipt["mode"] == "plugin" && !digest(receipt["plugin_sha256"].toString()))
        return TicketSource::fail(error,QStringLiteral("构建回执缺少可核验的插件摘要。"));
    QJsonObject binding;
    if (!identity(call.ticketDirectory, call.cwd, call.sessionId, call.ticketNumber, binding, error)) return false;
    if (!startedBinding.isEmpty() && binding != startedBinding)
        return TicketSource::fail(error, QStringLiteral("构建期间工单工作区身份已变化，请重新验证。"));
    const auto target = path(call.ticketDirectory, call.ticketRevision);
    WorkspaceAccess lock;
    if (!lock.acquire(target,WorkspaceAccess::Write) || ProjectFileAccess::isLink(QFileInfo(target)))
        return TicketSource::fail(error, QStringLiteral("无法安全更新工单构建清单。"));
    const auto execution = call.threadId.isEmpty() || call.turnId.isEmpty() ? QString{}
        : executionId(call);
    return AgentApp::StateFile::Save(target, {{"workspaceId",binding["workspaceId"]}, {"root",call.cwd},
        {"revision",call.ticketRevision}, {"callId",call.callId},
        {"execution",execution},
        {"system",receipt["system"]}, {"mode",receipt["mode"]}, {"cwd",receipt["cwd"]},
        {"source_read_only",receipt["source_read_only"]},
        {"reused",receipt["reused"]}, {"originalCallId",receipt["original_call_id"]}, {"evidenceKind",receipt["evidence_kind"]},
        {"pluginSha256",receipt["plugin_sha256"]},
        {"candidate",receipt["candidate_version"]}, {"files",files}}, error);
}

// Stream files in place on the archive worker, including dependencies outside
// the writable scope. A group of deliveries shares one scan of the live project.
template<class Visitor>
inline bool scanInputs(const QString& root, bool live, const Visitor& visit, QString& error,
                       TicketSource::Enumeration enumeration = TicketSource::Enumeration::Default,
                       const ProjectFileAccess::DriveBinding* drive = nullptr,
                       const CommandScratch::Target& target = {}) {
    const QFileInfo project(root);
    if (!live) drive = nullptr;
    const ProjectFileAccess::Directory opened(root,drive);
    if (root.isEmpty() || root.startsWith("//") || opened.resolved != root || ProjectFileAccess::isLink(project)
        || !project.isDir())
        return TicketSource::fail(error, QStringLiteral("构建源码根目录无效。"));
    const auto check = [&](const QString& path, bool directory) {
        if (directory) return true;
        // IsolatedCommand::sourceView excludes the reserved output namespace.
        if (live && ProjectOutputPath::isReserved(path)) return true;
        const auto source = ProjectFileAccess::resolve(root,path);
        QFile input(source);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (source.isEmpty() || !QFileInfo(source).isFile() || !input.open(QIODevice::ReadOnly)
            || !ProjectFileAccess::openedWithin(root,input,drive) || !hash.addData(&input) || input.error() != QFile::NoError)
            return TicketSource::fail(error, QStringLiteral("无法核对构建输入：") + path);
        return visit(path,QString::fromLatin1(hash.result().toHex()));
    };
    return live ? TicketSource::visitSource(root,check,error,drive,enumeration,target)
                : TicketSource::visitTree(root,{},check,error,nullptr,enumeration);
}

enum class InputStatus { Current, Changed, Unknown };

inline InputStatus compareInputs(const QString& root, bool live, const QJsonObject& inputs, QString& error,
                                 TicketSource::Enumeration enumeration = TicketSource::Enumeration::Default,
                                 const ProjectFileAccess::DriveBinding* drive = nullptr,
                                 const CommandScratch::Target& target = {}) {
    error.clear();
    if (inputs.isEmpty()) {
        error = QStringLiteral("构建输入清单无效。");
        return InputStatus::Unknown;
    }
    for (auto it = inputs.constBegin(); it != inputs.constEnd(); ++it) {
        const auto path = it.key();
        if (path == "." || !path.isValidUtf16() || !TicketPaths::safeRelative(path) || !TicketPaths::allowedName(path)
            || (live && ProjectOutputPath::isReserved(path)) || !digest(it.value().toString())) {
            error = QStringLiteral("构建输入清单中的路径或摘要无效。");
            return InputStatus::Unknown;
        }
    }
    qsizetype matched = 0;
    QString difference;
    const auto match = [&](const QString& path, const QString& actual) {
        const auto expected = inputs.value(path).toString();
        if (difference.isEmpty() && expected.isEmpty())
            difference = QStringLiteral("源码文件未包含在验证清单中，请重新验证：") + path;
        else if (difference.isEmpty() && actual != expected)
            difference = QStringLiteral("验证后源码已变化，请重新验证：") + path;
        if (!expected.isEmpty()) ++matched;
        return true;
    };
    // Do not report a partial scan as a conclusive comparison.
    if (!scanInputs(root,live,match,error,enumeration,drive,target)) return InputStatus::Unknown;
    if (difference.isEmpty() && matched != inputs.size())
        difference = QStringLiteral("验证后源码文件已删除或被排除，请重新验证。");
    error = difference;
    return difference.isEmpty() ? InputStatus::Current : InputStatus::Changed;
}

inline bool verifyInputs(const QString& root, bool live, const QJsonObject& inputs, QString& error,
                         const ProjectFileAccess::DriveBinding* drive = nullptr,
                         const CommandScratch::Target& target = {}) {
    return compareInputs(root,live,inputs,error,TicketSource::Enumeration::Default,drive,target) == InputStatus::Current;
}

// The inventory covers the whole project even when the selected build runs
// in just one subdirectory. Bind the actual execution separately.
inline bool verifyExecution(const CollaborationRequest& request, const QJsonObject& evidence, QString& error) {
    const auto& workflow = request.workflow;
    const auto contract = workflow.value("deliveryContract").toObject();
    const auto build = workflow.value("build").toObject();
    const auto call = build.value("callId").toString();
    const auto checks = workflow.value("integrationChecks").toArray();
    const auto last = checks.isEmpty() ? QJsonObject{} : checks.last().toObject();
    const auto key = WorkflowRules::detail::executionKey(last,call);
    const auto seen = workflow.value("verificationReceipts").toObject().value(key).toArray();
    if (!WorkflowRules::detail::fresh(build,call,true) || !WorkflowRules::detail::sameTarget(build,evidence)
        || !WorkflowRules::detail::sameTarget(build,last) || last["revision"].toInt() != request.revision
        || evidence["callId"] != call || evidence["candidate"] != build["candidate_version"]
        || last["callId"] != call || last["candidate_version"] != build["candidate_version"]
        || key.isEmpty() || !digest(evidence["execution"].toString()) || last["_host_execution"] != evidence["execution"]
        || seen.size() != 1
        || seen.first() != WorkflowRules::detail::testObservation(build,request.revision,call,0))
        return TicketSource::fail(error,QStringLiteral("交付缺少与本次修订、目标和候选一致的实际执行证明。"));
    // The supervised test runner disables reuse and fails an empty suite or
    // a suite with no passing case. A plain command cannot issue this proof.
    if ((contract["verification"] == "test" && build["mode"] != "test")
        || (build["mode"] == "test" && (build["source_read_only"] != true || evidence["source_read_only"] != true)))
        return TicketSource::fail(error,QStringLiteral("交付需要本次候选的只读隔离测试通过证明。"));
    const auto cwd = build["cwd"].toString();
    if (!cwd.isValidUtf16() || !TicketPaths::safeRelative(cwd) || !TicketPaths::allowedName(cwd)
        || ProjectOutputPath::isReserved(cwd))
        return TicketSource::fail(error,QStringLiteral("无法核实交付验证目录。"));
    for (const auto& file : contract["files"].toArray())
        if (cwd != "." && !file.toString().startsWith(cwd + '/'))
            return TicketSource::fail(error,QStringLiteral("验证目标目录未覆盖约定的交付文件：") + file.toString());
    return true;
}

inline bool load(const QString& ticket, const QString& root, const CollaborationRequest& request,
                 const QString& requiredCallId, const QString& requiredCandidate,
                 QJsonObject& evidence, bool& live, QString& error,
                 const ProjectFileAccess::DriveBinding* drive = nullptr) {
    evidence = {};
    live = false;
    // Reports and other deliveries without a successful build have no build claim.
    const bool contracted = WorkflowRules::requiresBuild(request.workflow);
    const bool required = contracted || !requiredCallId.isEmpty() || !requiredCandidate.isEmpty();
    const QFileInfo proof(path(ticket, request.revision));
    if (ProjectFileAccess::isLink(proof))
        return TicketSource::fail(error, QStringLiteral("工单构建清单路径无效。"));
    if (!proof.exists()) return !required || TicketSource::fail(error, QStringLiteral("缺少本次验证清单，请重新验证。"));
    if (!proof.isFile()) return TicketSource::fail(error,QStringLiteral("工单构建清单不是普通文件。"));
    QJsonObject binding;
    if (!identity(ticket, root, request.responderId, request.number, binding, error)
        || !AgentApp::StateFile::Load(proof.filePath(), evidence, error)) return false;
    QJsonObject pending;
    if (!pendingTargets(ticket,request.revision,binding["workspaceId"].toString(),pending,error) || !pending.isEmpty())
        return TicketSource::fail(error,QStringLiteral("当前修订的测试尚未全部通过，请重新验证。"));
    if (binding["projectId"] != request.projectId || evidence["workspaceId"] != binding["workspaceId"] || evidence["root"] != root
        || evidence["revision"].toInt() != request.revision || evidence["callId"].toString().isEmpty()
        || evidence["files"].toObject().isEmpty()
        || evidence["candidate"] != BuildCandidate::version(evidence["files"].toObject()))
        return TicketSource::fail(error, QStringLiteral("构建输入清单与当前工单不符，请重新构建。"));
    if (required && (requiredCallId.isEmpty() || evidence["callId"] != requiredCallId
        || evidence["reused"] != false || evidence["evidenceKind"] != "executed" || evidence["originalCallId"] != requiredCallId
        || (!requiredCandidate.isEmpty() && evidence["candidate"] != requiredCandidate)))
        return TicketSource::fail(error, QStringLiteral("缺少与当前候选版本一致的实际执行回执，请重新验证。"));
    live = true;
    const auto expected = binding.value("rootDriveIdentity").toString();
    if (drive ? !drive->covers(root) || !drive->matches(expected) || !drive->current()
              : !expected.isEmpty() || root.startsWith("//") || ProjectFileAccess::Directory(root).resolved != root)
        return TicketSource::fail(error,QStringLiteral("项目驱动器映射已变化，无法核对本次构建。"));
    if (WorkflowRules::verificationOnly(request.workflow) && (evidence["mode"] != "test"
        || evidence["source_read_only"] != true || evidence["reused"] != false || evidence["evidenceKind"] != "executed"))
        return TicketSource::fail(error, QStringLiteral("本次验证缺少只读隔离测试证明，请重新验证。"));
    return !contracted || verifyExecution(request,evidence,error);
}

inline bool validate(const QString& ticket, const QString& root, const CollaborationRequest& request,
                     const QList<ChangeSetFile>& files, QString& error, const QString& requiredCallId = {},
                     const QString& requiredCandidate = {}, const ProjectFileAccess::DriveBinding* drive = nullptr,
                     const CommandScratch::Target& target = {}) {
    auto call = requiredCallId, candidate = requiredCandidate;
    const bool contracted = WorkflowRules::requiresBuild(request.workflow);
    if (request.workflow.contains("deliveryContract")) {
        QStringList paths;
        for (const auto& file : files) paths.append(file.path);
        error = DeliveryContract::checkSnapshot(request.workflow,paths,files);
        if (!error.isEmpty()) return false;
        if (contracted) {
            const auto build = request.workflow.value("build").toObject();
            call = build["callId"].toString();
            candidate = build["candidate_version"].toString();
            if (call.isEmpty() || !digest(candidate) || (!requiredCallId.isEmpty() && requiredCallId != call)
                || (!requiredCandidate.isEmpty() && requiredCandidate != candidate))
                return TicketSource::fail(error,QStringLiteral("缺少交付约定所需的本次构建或测试回执。"));
        }
    }
    QJsonObject evidence;
    bool live = false;
    if (!load(ticket,root,request,call,candidate,evidence,live,error,drive)) return false;
    const bool required = !call.isEmpty() || !candidate.isEmpty();
    if (WorkflowRules::verificationOnly(request.workflow)) {
        if (!required || !files.isEmpty())
            return TicketSource::fail(error, QStringLiteral("验证任务只接受本次测试回执，不能交付文件。"));
        return verifyInputs(root,live,evidence["files"].toObject(),error,drive,target);
    }
    if (evidence.isEmpty()) return true; // A report without a build claim.
    if (required && files.isEmpty())
        return TicketSource::fail(error, QStringLiteral("请附上本次验证覆盖的文件。"));
    const auto inputs = evidence["files"].toObject();
    for (const auto& file : files) {
        if (!inputs.contains(file.path))
            return TicketSource::fail(error, QStringLiteral("上次成功构建未包含此附件，请重新构建：") + file.path);
        if (!digest(file.sha256) || inputs[file.path] != file.sha256)
            return TicketSource::fail(error, QStringLiteral("此附件与上次成功构建的文件版本不一致，请重新构建：") + file.path);
    }
    return !required || compareInputs(root,live,inputs,error,contracted ? TicketSource::Enumeration::RequireComplete
        : TicketSource::Enumeration::Default,drive,target) == InputStatus::Current;
}
} // namespace TicketBuildEvidence

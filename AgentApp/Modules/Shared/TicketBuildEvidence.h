#pragma once

#include "AgentStateFile.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IToolRunModule.h"
#include "ProjectOutputPath.h"
#include "TicketSource.h"
#include "WorkspaceBinding.h"
#include <QCryptographicHash>

// An input manifest proves which files were in the isolated source view. It
// does not imply the compiler consumed each file. Only mode=test runs tests.
namespace TicketBuildEvidence {
inline QString path(const QString& ticket, int revision) {
    return QDir(ticket).filePath(QStringLiteral("build-inputs-%1.json").arg(revision));
}

inline bool identity(const QString& ticket, const QString& root, const QString& actor,
                     qint64 number, QJsonObject& binding, QString& error) {
    if (!WorkspaceBinding::load(ticket,binding,error)) return false;
    if (root.isEmpty() || (binding.contains("projectRoot") && binding["projectRoot"] != root)
        || binding["actorId"] != actor || binding["number"].toInteger() != number)
        return TicketSource::fail(error, QStringLiteral("无法核对本次构建所属的工单工作区。"));
    return true;
}

inline bool digest(const QString& value) {
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}\\z"));
    return hex.match(value).hasMatch();
}

// Called only after the host has authenticated the supervisor receipt, never on
// model-supplied arguments or on a project program's stdout.
inline bool record(const ProjectToolCall& call, const QJsonObject& receipt, const QJsonObject& files, QString& error,
                   const QJsonObject& startedBinding = {}) {
    if (call.name != "ticket_build" || call.ticketNumber < 1 || call.ticketRevision < 1
        || call.callId.isEmpty() || receipt["kind"] != "build" || !receipt["ok"].toBool()
        || receipt["exit_code"].toInt(-1) != 0 || !digest(receipt["candidate_version"].toString()) || files.isEmpty())
        return TicketSource::fail(error, QStringLiteral("构建回执缺少可核验的输入清单。"));
    QJsonObject binding;
    if (!identity(call.ticketDirectory, call.cwd, call.sessionId, call.ticketNumber, binding, error)) return false;
    if (!startedBinding.isEmpty() && binding != startedBinding)
        return TicketSource::fail(error, QStringLiteral("构建期间工单工作区身份已变化，请重新验证。"));
    const auto target = path(call.ticketDirectory, call.ticketRevision);
    if (ProjectFileAccess::isLink(QFileInfo(target)))
        return TicketSource::fail(error, QStringLiteral("工单构建清单路径无效。"));
    return AgentApp::StateFile::Save(target, {{"workspaceId",binding["workspaceId"]}, {"root",call.cwd},
        {"revision",call.ticketRevision}, {"callId",call.callId},
        {"system",receipt["system"]}, {"mode",receipt["mode"]}, {"cwd",receipt["cwd"]},
        {"reused",receipt["reused"]}, {"originalCallId",receipt["original_call_id"]}, {"evidenceKind",receipt["evidence_kind"]},
        {"candidate",receipt["candidate_version"]}, {"files",files}}, error);
}

// Stream files in place on the archive worker, including dependencies outside
// the writable scope. A group of deliveries shares one scan of the live project.
template<class Visitor>
inline bool scanInputs(const QString& root, bool live, const Visitor& visit, QString& error,
                       TicketSource::Enumeration enumeration = TicketSource::Enumeration::Default) {
    const QFileInfo project(root);
    if (root.isEmpty() || project.canonicalFilePath() != root || ProjectFileAccess::isLink(project)
        || (enumeration == TicketSource::Enumeration::RequireComplete && !project.isDir()))
        return TicketSource::fail(error, QStringLiteral("构建源码根目录无效。"));
    const auto check = [&](const QString& path, bool directory) {
        if (directory) return true;
        // IsolatedCommand::sourceView excludes the reserved output namespace.
        if (live && enumeration == TicketSource::Enumeration::RequireComplete && ProjectOutputPath::isReserved(path))
            return true;
        const auto source = ProjectFileAccess::resolve(root,path);
        QFile input(source);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (source.isEmpty() || !QFileInfo(source).isFile() || !input.open(QIODevice::ReadOnly)
            || !ProjectFileAccess::openedWithin(root,input) || !hash.addData(&input) || input.error() != QFile::NoError)
            return TicketSource::fail(error, QStringLiteral("无法核对构建输入：") + path);
        return visit(path,QString::fromLatin1(hash.result().toHex()));
    };
    return live ? TicketSource::visitSource(root,check,error,nullptr,enumeration)
                : TicketSource::visitTree(root,{},check,error,nullptr,enumeration);
}

enum class InputStatus { Current, Changed, Unknown };

inline InputStatus compareInputs(const QString& root, bool live, const QJsonObject& inputs, QString& error,
                                 TicketSource::Enumeration enumeration = TicketSource::Enumeration::Default) {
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
    if (!scanInputs(root,live,match,error,enumeration)) return InputStatus::Unknown;
    if (difference.isEmpty() && matched != inputs.size())
        difference = QStringLiteral("验证后源码文件已删除或被排除，请重新验证。");
    error = difference;
    return difference.isEmpty() ? InputStatus::Current : InputStatus::Changed;
}

inline bool verifyInputs(const QString& root, bool live, const QJsonObject& inputs, QString& error) {
    return compareInputs(root,live,inputs,error) == InputStatus::Current;
}

inline bool load(const QString& ticket, const QString& root, const CollaborationRequest& request,
                 const QString& requiredCallId, const QString& requiredCandidate,
                 QJsonObject& evidence, bool& live, QString& error) {
    evidence = {};
    live = false;
    // Reports and other deliveries without a successful build have no build claim.
    const bool required = !requiredCallId.isEmpty() || !requiredCandidate.isEmpty();
    const QFileInfo proof(path(ticket, request.revision));
    if (ProjectFileAccess::isLink(proof))
        return TicketSource::fail(error, QStringLiteral("工单构建清单路径无效。"));
    if (!proof.exists()) return !required || TicketSource::fail(error, QStringLiteral("缺少本次验证清单，请重新验证。"));
    if (!proof.isFile()) return TicketSource::fail(error,QStringLiteral("工单构建清单不是普通文件。"));
    QJsonObject binding;
    if (!identity(ticket, root, request.responderId, request.number, binding, error)
        || !AgentApp::StateFile::Load(proof.filePath(), evidence, error)) return false;
    if (binding["projectId"] != request.projectId || evidence["workspaceId"] != binding["workspaceId"] || evidence["root"] != root
        || evidence["revision"].toInt() != request.revision || evidence["callId"].toString().isEmpty()
        || !digest(evidence["candidate"].toString()) || !evidence["files"].isObject())
        return TicketSource::fail(error, QStringLiteral("构建输入清单与当前工单不符，请重新构建。"));
    if (required && (requiredCallId.isEmpty() || evidence["callId"] != requiredCallId
        || evidence["reused"] != false || evidence["evidenceKind"] != "executed" || evidence["originalCallId"] != requiredCallId
        || (!requiredCandidate.isEmpty() && evidence["candidate"] != requiredCandidate)))
        return TicketSource::fail(error, QStringLiteral("缺少与当前候选版本一致的实际执行回执，请重新验证。"));
    live = binding.contains("projectRoot");
    return true;
}

inline bool validate(const QString& ticket, const QString& root, const CollaborationRequest& request,
                     const QList<ChangeSetFile>& files, QString& error, const QString& requiredCallId = {},
                     const QString& requiredCandidate = {}) {
    QJsonObject evidence;
    bool live = false;
    if (!load(ticket,root,request,requiredCallId,requiredCandidate,evidence,live,error)) return false;
    if (evidence.isEmpty()) return true; // A report without a build claim.
    const bool required = !requiredCallId.isEmpty() || !requiredCandidate.isEmpty();
    if (required && files.isEmpty())
        return TicketSource::fail(error, QStringLiteral("请附上本次验证覆盖的文件。"));
    const auto inputs = evidence["files"].toObject();
    for (const auto& file : files) {
        if (!inputs.contains(file.path))
            return TicketSource::fail(error, QStringLiteral("上次成功构建未包含此附件，请重新构建：") + file.path);
        if (!digest(file.sha256) || inputs[file.path] != file.sha256)
            return TicketSource::fail(error, QStringLiteral("此附件与上次成功构建的文件版本不一致，请重新构建：") + file.path);
    }
    return !required || verifyInputs(root,live,inputs,error);
}
} // namespace TicketBuildEvidence

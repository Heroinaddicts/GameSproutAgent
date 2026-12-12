#pragma once

#include "AgentStateFile.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IToolRunModule.h"
#include "TicketSource.h"
#include <QUuid>

// A successful ticket_build proves which files were in its isolated source view.
// It does not prove that the compiler consumed every file, or that tests passed.
namespace TicketBuildEvidence {
inline QString path(const QString& ticket, int revision) {
    return QDir(ticket).filePath(QStringLiteral("build-inputs-%1.json").arg(revision));
}

inline bool identity(const QString& ticket, const QString& root, const QString& actor,
                     qint64 number, QJsonObject& binding, QString& error) {
    const auto file = ProjectFileAccess::resolve(ticket, "identity.json");
    if (ticket.isEmpty() || root.isEmpty() || QFileInfo(ticket).canonicalFilePath() != ticket || file.isEmpty()
        || !AgentApp::StateFile::Load(file, binding, error)
        || binding["projectId"].toString().isEmpty() || (binding.contains("projectRoot") && binding["projectRoot"] != root)
        || binding["actorId"] != actor || binding["number"].toInteger() != number
        || QUuid(binding["workspaceId"].toString()).isNull())
        return TicketSource::fail(error, QStringLiteral("无法核对本次构建所属的工单工作区。"));
    return true;
}

inline bool digest(const QString& value) {
    static const QRegularExpression hex(QStringLiteral("^[0-9a-f]{64}\\z"));
    return hex.match(value).hasMatch();
}

// Called only after the host has authenticated the supervisor receipt, never on
// model-supplied arguments or on a project program's stdout.
inline bool record(const ProjectToolCall& call, const QJsonObject& receipt, const QJsonObject& files, QString& error) {
    if (call.name != "ticket_build" || call.ticketNumber < 1 || call.ticketRevision < 1
        || call.callId.isEmpty() || receipt["kind"] != "build" || !receipt["ok"].toBool()
        || receipt["exit_code"].toInt(-1) != 0 || !digest(receipt["candidate_version"].toString()) || files.isEmpty())
        return TicketSource::fail(error, QStringLiteral("构建回执缺少可核验的输入清单。"));
    QJsonObject binding;
    if (!identity(call.ticketDirectory, call.cwd, call.sessionId, call.ticketNumber, binding, error)) return false;
    const auto target = path(call.ticketDirectory, call.ticketRevision);
    if (ProjectFileAccess::isLink(QFileInfo(target)))
        return TicketSource::fail(error, QStringLiteral("工单构建清单路径无效。"));
    return AgentApp::StateFile::Save(target, {{"workspaceId",binding["workspaceId"]}, {"root",call.cwd},
        {"revision",call.ticketRevision}, {"callId",call.callId},
        {"candidate",receipt["candidate_version"]}, {"files",files}}, error);
}

inline bool validate(const QString& ticket, const QString& root, const CollaborationRequest& request,
                     const QList<ChangeSetFile>& files, QString& error) {
    // Reports and other deliveries without a successful build have no build claim.
    const QFileInfo proof(path(ticket, request.revision));
    if (ProjectFileAccess::isLink(proof))
        return TicketSource::fail(error, QStringLiteral("工单构建清单路径无效。"));
    if (!proof.exists()) return true;
    QJsonObject binding, evidence;
    if (!identity(ticket, root, request.responderId, request.number, binding, error)
        || !AgentApp::StateFile::Load(proof.filePath(), evidence, error)) return false;
    if (binding["projectId"] != request.projectId || evidence["workspaceId"] != binding["workspaceId"] || evidence["root"] != root
        || evidence["revision"].toInt() != request.revision || evidence["callId"].toString().isEmpty()
        || !digest(evidence["candidate"].toString()) || !evidence["files"].isObject())
        return TicketSource::fail(error, QStringLiteral("构建输入清单与当前工单不符，请重新构建。"));
    const auto inputs = evidence["files"].toObject();
    for (const auto& file : files) {
        if (!inputs.contains(file.path))
            return TicketSource::fail(error, QStringLiteral("上次成功构建未包含此附件，请重新构建：") + file.path);
        if (!digest(file.sha256) || inputs[file.path] != file.sha256)
            return TicketSource::fail(error, QStringLiteral("此附件与上次成功构建的文件版本不一致，请重新构建：") + file.path);
    }
    return true;
}
} // namespace TicketBuildEvidence

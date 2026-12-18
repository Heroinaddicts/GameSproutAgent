#pragma once

#include "SessionDirectories.h"
#include "TicketBuildEvidence.h"
#include "WorkflowRules.h"

namespace RequirementWorkspace {
struct Input {
    CollaborationRequest ticket; // Frozen at the execution revision, before delivery and signature.
    QString directory;
    QJsonObject check; // The adopted build or the last adopted check for this ticket.
};

// Worker only. The caller supplies just the checks used by the accepted candidate.
// An empty list is reserved for requirements with no source verification obligation.
inline QJsonObject verify(const QString& root, const QList<Input>& inputs, const QString& rootDriveIdentity,
                          const CommandScratch::Target& target) {
    const auto result = [](const QString& status, const QString& reason) {
        return QJsonObject{{"workspaceStatus",status},{"workspaceReason",reason}};
    };
    if (inputs.isEmpty()) return result("not_applicable",QStringLiteral("此需求无需核对源码输入。"));
    const auto unknown = [&](const QString& reason) { return result("unknown",reason); };
    const auto project = inputs.first().ticket.projectId;
    const auto candidate = inputs.first().check.value("candidate_version").toString();
    if (project.trimmed().isEmpty() || !TicketBuildEvidence::digest(candidate) || root.isEmpty())
        return unknown(QStringLiteral("缺少有效的项目、工作区或已验收候选标识。"));

    QJsonObject expected;
    QString error;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(root);
    if (!SessionDirectories::checkRoot(root,drive,rootDriveIdentity,error)) return unknown(error);
    for (const auto& input : inputs) {
        const auto& ticket = input.ticket;
        const auto& check = input.check;
        const auto call = check.value("callId").toString();
        const auto cwd = check.value("cwd").toString();
        const auto system = check.value("system"), mode = check.value("mode");
        if (ticket.projectId != project || ticket.revision < 1 || ticket.number < 1 || ticket.responderId.trimmed().isEmpty()
            || input.directory.isEmpty() || check["candidate_version"] != candidate
            || (check.contains("ticket") && check["ticket"].toInteger() != ticket.number)
            || (check.contains("revision") && check["revision"].toInt() != ticket.revision)
            || WorkflowRules::detail::executionKey(check,call).isEmpty()
            || (system != "go" && system != "cmake")
            || (mode != "test" && mode != "default" && !(system == "go" && mode == "plugin"))
            || !cwd.isValidUtf16() || cwd.contains('\\') || !ProjectFileAccess::validRelative(cwd)
            || !TicketPaths::allowedName(cwd) || ProjectOutputPath::isReserved(cwd))
            return unknown(QStringLiteral("执行范围、修订或构建目标与已验收候选不符。"));

        // Integration checks are compact. Their execution provenance is supplied
        // by the private manifest. Full build receipts must also agree on it.
        const bool full = check.contains("kind") || check.contains("ok") || check.contains("exit_code")
            || check.contains("reused") || check.contains("evidence_kind") || check.contains("original_call_id");
        if (full && !WorkflowRules::detail::fresh(check,call,true))
            return unknown(QStringLiteral("构建回执不能证明本次实际执行成功。"));
        QJsonObject evidence;
        bool live = false;
        if (!TicketBuildEvidence::load(input.directory,root,ticket,call,candidate,evidence,live,error,&drive)
            || !live || !WorkflowRules::detail::sameTarget(check,evidence))
            return unknown(QStringLiteral("无法核对工单 %1 的工作区身份、构建回执或输入清单。").arg(ticket.number));
        // A signed verifier contributes its compact check without the ticket workflow.
        const auto isolation = check.value("source_read_only");
        if ((check.contains("source_read_only") && !isolation.isBool()) ||
            ((isolation == true || WorkflowRules::verificationOnly(ticket.workflow)) &&
             (mode != "test" || isolation != true || evidence["source_read_only"] != true)))
            return unknown(QStringLiteral("无法核对工单 %1 的只读隔离测试证明。").arg(ticket.number));
        const auto files = evidence.value("files").toObject();
        if (files.isEmpty() || (!expected.isEmpty() && files != expected))
            return unknown(QStringLiteral("已验收候选的构建输入清单为空或互相矛盾。"));
        if (WorkflowRules::requiresBuild(ticket.workflow)) {
            // load() authenticated the contracted build and its execution key.
            // The project input manifest can include many more files than the delivery.
            if (!WorkflowRules::validStage(ticket.workflow) ||
                (full && ticket.workflow.value("build").toObject() != check) ||
                (!full && evidence["executionKey"] != WorkflowRules::detail::executionKey(check,call)))
                return unknown(QStringLiteral("工单 %1 的交付约定与本次执行证明不一致。").arg(ticket.number));
            const auto contract = ticket.workflow.value("deliveryContract").toObject();
            for (const auto& file : contract.value("files").toArray())
                if (!files.contains(file.toString()))
                    return unknown(QStringLiteral("工单 %1 的构建输入未覆盖约定的交付文件。").arg(ticket.number));
        } else if (!ticket.workflow.isEmpty() && (!WorkflowRules::canDeliver(ticket.workflow,files.keys()).isEmpty()
            || ticket.workflow.value("build").toObject() != check)) {
            return unknown(QStringLiteral("直接任务的构建证据与验收条件不一致。"));
        }
        expected = files;
    }

    // candidate_version also covers directories. Only the file map is directly
    // comparable to the current source view, and it needs one shared scan.
    const auto status = TicketBuildEvidence::compareInputs(root,true,expected,error,
                                                           TicketSource::Enumeration::RequireComplete,&drive,target);
    if (!drive.current())
        return unknown(QStringLiteral("项目驱动器映射在核对期间已变化，请恢复原映射后重新核对。"));
    if (status == TicketBuildEvidence::InputStatus::Current)
        return result("current",QStringLiteral("本次核对的源码文件与已验收候选的构建输入一致。"));
    if (status == TicketBuildEvidence::InputStatus::Changed) return result("changed",error);
    return unknown(QStringLiteral("构建输入清单无效或无法完整读取当前源码，请检查工作区后重新核对。"));
}
} // namespace RequirementWorkspace

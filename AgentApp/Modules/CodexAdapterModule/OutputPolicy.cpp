#include "OutputPolicy.h"
#include "CollaborationTools.h"
#include "IIsolatedCommand.h"
#include "OutputDraft.h"
#include "../Shared/DeliveryContract.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/OutputIntent.h"
#include "../Shared/ProjectOutputPath.h"

#include <algorithm>

namespace DocumentOutput {
namespace {
bool ticketInspection(const QString& name) {
    const auto handler = TicketCapabilities::handler(name);
    return handler == TicketCapabilities::Handler::File || TicketCapabilities::isInspection(handler);
}

bool validExportInputs(const QJsonValue& value) {
    if (!value.isArray()) return false;
    const auto inputs = value.toArray();
    if (inputs.size() > DocumentLimits::ExportInputs) return false;
    QSet<QString> seen;
    for (const auto& entry : inputs) {
        const auto path = entry.toString();
        if (!path.isValidUtf16() || !TicketPaths::safeRelative(path) || !TicketPaths::allowedName(path) ||
            ProjectOutputPath::isReserved(path) || (path == "." && inputs.size() != 1) || seen.contains(path))
            return false;
        seen.insert(path);
    }
    return true;
}
} // namespace

QString failure(const QString& code, const QString& message) {
    const QJsonObject body{{"ok",false},{"code",code},{"message",message}};
    return QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void Policy::restrictToVerification() {
    verificationOnly = readOnly = true;
    projectCommands = parts = partsRequired = hostBound = false;
    directory.clear();
    ticketPrefix.clear();
}

bool Policy::writable(const QString& project, const QStringList& roots, AgentApprovalMode mode, bool externalCreate) const {
    if (readOnly || roots.isEmpty() || directory.isEmpty() || projectId != project ||
        directory.startsWith("//") || !QFileInfo(directory).filesystemFilePath().is_absolute() || QDir::cleanPath(directory) != directory ||
        QDir(directory).isRoot() || !TicketPaths::allowedName(directory)) return false;
    return externalCreate || mode == AgentApprovalMode::FullAccess ||
        std::any_of(roots.cbegin(),roots.cend(),[&](const QString& root) {
            return ProjectFileAccess::within(root,directory);
        });
}

bool Policy::allowsTool(Role role, const QString& name, bool mayPublish) const {
    if (verificationOnly) {
        if (name == "collaboration_inbox" || name == "collaboration_request")
            return role == Role::Executor || role == Role::Reviewer || role == Role::Coordinator;
        if (role == Role::Executor)
            return ticketInspection(name) || TicketCapabilities::handler(name) == TicketCapabilities::Handler::Build;
        return role == Role::Ordinary && IToolRunModule::IsProjectRead(name);
    }
    if (!guarded) return true;
    if (role == Role::Executor || role == Role::Reviewer) {
        if (CollaborationTools::IsTool(name)) return true;
        if (role == Role::Reviewer) return false;
        if (name == "ticket_create_file" || name == "ticket_stage_text")
            return !readOnly && !ticketPrefix.isEmpty();
        return ticketInspection(name);
    }
    if (role == Role::Coordinator)
        return name == "collaboration_inbox" || (name == "collaboration_request" && !userRequest.isEmpty()) ||
               (name == "create_file" && mayPublish);
    if (name == "export_command" && partsRequired) return false;
    if (name == "create_file" || name == "export_command") return mayPublish;
    return IToolRunModule::IsProjectRead(name);
}

Target Policy::check(const ProjectToolCall& call, const QJsonValue& publicNote, bool isolated, bool allowed) const {
    const auto deny = [](const QString& code, const QString& message) {
        return Target{{},false,failure(code,message)};
    };
    const auto requestedPath = call.arguments.value("path").toString();
    const bool commandExport = call.name == "export_command";
    const bool outputPath = commandExport || ProjectOutputPath::isReserved(requestedPath);
    if (!allowed ||
        (guarded && !isolated && call.name == "collaboration_request" &&
         call.arguments.value("action") != "create")) {
        return deny("OUT_OF_SCOPE",QStringLiteral("此操作不在本轮导出授权内。"));
    }
    if (guarded && call.name == "create_file" && !outputPath) {
        return deny("INVALID_PATH",QStringLiteral("本轮仅可在 @output/ 下新建指定文件。"));
    }
    const bool segmented = call.name == "create_file" && (call.arguments.contains("part") || call.arguments.contains("final"));
    if (segmented && (!parts || !outputPath)) {
        return deny("OUT_OF_SCOPE",QStringLiteral("本轮未授权分段创建输出文件。"));
    }
    if (ProjectOutputPath::isReserved(call.arguments.value("root").toString()) ||
        ProjectOutputPath::isReserved(call.arguments.value("cwd").toString())) {
        return deny("OUT_OF_SCOPE",QStringLiteral("@output/ 不能用作工作目录或职责根。"));
    }
    if (outputPath) {
        // A versioned attachment is an immutable receipt, not access to the live output tree.
        if (call.name == "collaboration_inbox" && call.arguments.value("number").toInteger() > 0 &&
            call.arguments.value("delivery_version").toInt() > 0 && !DeliveryContract::outputFile(requestedPath).isEmpty())
            return {};
        if (isolated && ProjectOutputPath::isReserved(ticketPrefix) && acceptsTicketFile(call,{})) return {};
        if ((!commandExport && call.name != "create_file") || readOnly || verificationOnly || isolated || call.ticketNumber ||
            call.ticketRevision || !call.ticketDirectory.isEmpty()) {
            return deny("OUT_OF_SCOPE",QStringLiteral("仅普通可写会话可以新建输出文件。"));
        }
        const auto target = commandExport ? ProjectOutputPath::Prefix.toString() + requestedPath : requestedPath;
        const auto relative = ProjectOutputPath::relative(target);
        if (relative.isEmpty() || ProjectOutputPath::isReserved(relative) ||
            ((commandExport || segmented || guarded) && relative.contains('/')) ||
            (!fileName.isEmpty() && fileName != relative)) {
            return deny("INVALID_PATH",QStringLiteral("请使用本轮授权的文件名，不要指定其他目录。"));
        }
        const bool hasInputs = commandExport && call.arguments.contains("inputs");
        if (segmented && (!call.arguments.contains("part") || !call.arguments.contains("final"))) {
            return deny("INVALID_ARGUMENT",QStringLiteral("分段提交必须同时填写 part 和 final。"));
        }
        if (call.arguments.contains("root") || call.arguments.size() != (segmented ? 4 : hasInputs ? 3 : 2)) {
            return deny("INVALID_ARGUMENT",QStringLiteral("输出操作不能指定 root 或附加参数。"));
        }
        if (commandExport) {
            if (hasInputs && !validExportInputs(call.arguments.value("inputs"))) {
                return deny("INVALID_ARGUMENT",QStringLiteral("inputs 最多接受 %1 个不重复的项目相对文件路径。无需文件时传 []，完整项目请单独传 [\".\"]。")
                            .arg(DocumentLimits::ExportInputs));
            }
            const auto command = call.arguments.value("command").toString();
            if (!publicNote.isUndefined() || !DocumentLimits::validCommand(command)) {
                return deny("INVALID_ARGUMENT",QStringLiteral("命令导出仅接受文件名 path、有效的 command 和可选的 inputs。"));
            }
        } else if (!call.arguments.value("content").isString() ||
                   (!publicNote.isUndefined() && (!publicNote.isString() || publicNote.toString().size() > DocumentLimits::NoteUnits))) {
            return deny("INVALID_ARGUMENT",QStringLiteral("创建输出文件仅接受 path、content 和可选的 public_note。"));
        }
        return {target,segmented,{}};
    }
    return {};
}

bool Policy::acceptsExternalFile(const QString& path) const {
    return !readOnly && !verificationOnly && ProjectOutputPath::isReserved(ticketPrefix) &&
           !DeliveryContract::outputFile(path).isEmpty() &&
           path != ticketPrefix && ProjectFileAccess::within(ticketPrefix,path) &&
           (fileName.isEmpty() || path == ticketPrefix + '/' + fileName);
}

bool Policy::acceptsTicketFile(const ProjectToolCall& call, const QStringList& scope) const {
    const auto path = call.arguments.value("path").toString();
    const auto kind = call.arguments.value("kind");
    const bool stage = call.name == "ticket_stage_text" && (kind == "more" || kind == "file");
    if (readOnly || verificationOnly || call.arguments.contains("root") ||
        (call.name != "ticket_create_file" && !stage))
        return false;
    if (ProjectOutputPath::isReserved(ticketPrefix))
        return !call.arguments.contains("cwd") && acceptsExternalFile(path);
    return path != "." && path.isValidUtf16() && TicketPaths::safeRelative(path) && TicketPaths::allowedName(path) &&
           TicketPaths::inScope(scope,path) && QFileInfo(path).path() == ticketPrefix &&
           (fileName.isEmpty() || QFileInfo(path).fileName() == fileName);
}

QString Policy::draftKey(const QString& actor, const QString& thread, const QStringList& roots, AgentApprovalMode mode) const {
    // The exact auto-selected path is already bound by the saved draft checksum.
    return OutputDraftStore::digest({projectId,actor,thread,sourceTurn,userRequest,directory,
        suggestedName.isEmpty() ? fileName : QString{},QJsonArray::fromStringList(roots),int(mode)});
}

void Policy::bindParts(QJsonObject& facts, bool sessionWork, bool isolated, const QStringList& sources,
                       const QJsonObject& progress) {
    const auto sandbox = facts.value("sandbox").toString();
    // Sections require an existing write grant and never change the workflow.
    parts = !isolated && !readOnly && !verificationOnly && facts.value("output_writable").toBool() &&
            !userRequest.isEmpty() && !sessionWork &&
            (guarded || sandbox == "workspace-write" || sandbox == "danger-full-access");
    partsRequired = parts && partsRequired;
    if (parts) facts["output_parts"] = true;
    if (partsRequired) {
        facts["output_parts_required"] = true;
        if (hostBound && !fileName.isEmpty()) facts["output_host_bound"] = true;
        if (revision) facts["output_document_revision"] = true;
        if (pathOnly) facts["output_path_only"] = true;
        if (usesPriorDocument && !sources.isEmpty())
            facts["output_document_sources"] = QJsonArray::fromStringList(sources);
    }
    if (parts && !progress.isEmpty())
        facts["output_draft"] = progress;
    if (!isolated && !taskId.isEmpty()) facts["task_id"] = taskId;
    if (!fileName.isEmpty()) facts["output_filename"] = fileName;
}

QString Policy::instructions() const {
    if (partsRequired) return OutputIntent::publicationInstructions(fileName,revision);
    if (guarded) return QStringLiteral(
        "Use only published read and output tools. For export_command list only necessary files in inputs "
        "relative to the first assigned root, or pass [] when no files are needed. For binary output, send the "
        "finished file bytes to stdout and diagnostics to stderr. A saved script is not an executed export. "
        "Confirm publication from the tool receipt. If publication is unavailable, "
        "report the limitation. Do not use a terminal, patch, delegate or change project files.");
    return {};
}
} // namespace DocumentOutput

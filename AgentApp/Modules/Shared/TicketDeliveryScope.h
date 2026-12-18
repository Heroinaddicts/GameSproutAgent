#pragma once

#include "ICollaborationModule.h"
#include "ISessionRoster.h"
#include "DeliveryContract.h"
#include "OutputIntent.h"
#include "SessionDirectories.h"
#include "TicketOutputScope.h"
#include <algorithm>

namespace TicketDeliveryScope {
struct Target {
    bool required = false, outputOnly = false, guarded = false;
    QString directory, prefix, fileName;

    bool matches(const QString& path) const {
        if (prefix.isEmpty()) return false;
        const bool external = ProjectOutputPath::isReserved(prefix);
        if (external) {
            if (DeliveryContract::outputFile(path).isEmpty()) return false;
        } else if (ProjectOutputPath::isReserved(path)) return false;
        if ((!guarded || external) && fileName.isEmpty())
            return prefix == "." || (path != prefix && ProjectFileAccess::within(prefix,path));
        const QFileInfo file(path);
        return file.path() == prefix && (fileName.isEmpty() || file.fileName() == fileName);
    }
};

inline bool unavailable(QString& error, const QString& reason) {
    error = reason;
    return false;
}

// Explain an already rejected directory without exposing the path or probing it again.
inline bool unavailableDirectory(QString& error, const QString& root, const QString& directory,
                                 const QStringList& scope) {
    const auto relative = QDir(root).relativeFilePath(directory);
    if (!TicketPaths::inScope(scope,relative))
        return unavailable(error,QStringLiteral("输出目录超出接单会话的职责范围。请改派给负责该目录的会话。"));
    return unavailable(error,QStringLiteral("无法安全访问输出目录。请检查目录权限、路径限制和链接。"));
}

inline bool checkPath(const QString& path, const QStringList& scope, QString& error) {
    if (!TicketPaths::safeRelative(path) || !TicketPaths::allowedName(path) || path == "." || ProjectOutputPath::isReserved(path))
        return unavailable(error,QStringLiteral("交付文件路径无效或受限。请使用项目内允许的相对文件路径。"));
    if (!TicketPaths::inScope(scope,path))
        return unavailable(error,QStringLiteral("交付文件超出接单会话的职责范围。请核对文件位置和工单分工。"));
    return true;
}

// Bind the leaf to the exact delegation chain. A returned parent must not
// authorize an old child's work against its new revision.
inline const CollaborationRequest* source(const QMap<qint64,CollaborationRequest>& ledger,
                                          const CollaborationRequest& ticket, const ISessionRoster* roster) {
    auto current = ledger.constFind(ticket.number);
    if (current == ledger.cend() || current->revision != ticket.revision ||
        current->projectId != ticket.projectId || current->responderId != ticket.responderId ||
        (current->status != "accepted" && current->status != "returned")) return nullptr;
    while (current->parentNumber) {
        const auto parent = ledger.constFind(current->parentNumber);
        if (parent == ledger.cend() || parent->number >= current->number || parent->projectId != ticket.projectId ||
            parent->responderId != current->requesterId || parent->revision != current->parentRevision ||
            (parent->status != "accepted" && parent->status != "returned") ||
            current->origin != CollaborationOrigin{}) return nullptr;
        current = parent;
    }
    const auto& origin = current->origin;
    if (origin != CollaborationOrigin{}) {
        if (origin.threadId.isEmpty() || origin.turnId.isEmpty() || origin.userRequest.trimmed().isEmpty()) return nullptr;
        if (roster) {
            const auto owner = roster->FindSession(ticket.projectId,current->requesterId);
            if (!owner || !owner->parentSessionId.isEmpty() || owner->threadId != origin.threadId) return nullptr;
        }
    }
    return &current.value();
}

// Only the authenticated user turn can select a different output root.
// Ticket locations can constrain that grant, never expand or redirect it.
inline bool check(const QMap<qint64,CollaborationRequest>& ledger, const CollaborationRequest& ticket,
                  const AgentProject& project, const QStringList& scope, QString& error,
                  const ISessionRoster* roster, const QStringList* attachments = nullptr, Target* target = nullptr) {
    if (target) *target = {};
    const auto origin = source(ledger,ticket,roster);
    if (!origin) return unavailable(error,QStringLiteral("无法核实工单来源或当前修订。请刷新工单并核对派单关系。"));
    if (project.id != ticket.projectId)
        return unavailable(error,QStringLiteral("当前项目与工单不符。请切换到工单所属项目。"));
    const auto& order = ledger.constFind(ticket.number).value();
    const auto plan = OutputIntent::planDocument(origin->origin.userRequest,project.path,project.outputDirectory,{});
    const auto& output = plan.destination;
    const auto text = order.title + '\n' + order.acceptance;
    const auto shadow = OutputIntent::detail::masked(text);
    auto assigned = OutputIntent::detail::parse(text,shadow,false);
    const bool readOnly = order.workflow.value("mode") == "explore" || order.workflow.value("verificationOnly").toBool();
    // An investigation or verification can support a publication without
    // itself owning that publication. A labelled destination is binding.
    const bool named = assigned.usesDefaultDirectory ||
        std::any_of(assigned.locations.cbegin(),assigned.locations.cend(),[&](const auto& location) {
            return assigned.guarded || location.first == OutputIntent::detail::Kind::OutputDirectory ||
                   (output.guarded && location.first == OutputIntent::detail::Kind::File);
        });
    const bool publication = named || (output.guarded && !readOnly && (!order.parentNumber || assigned.guarded) &&
                                       !OutputIntent::detail::chatOnly(shadow));
    const auto files = order.workflow.value("deliveryContract").toObject().value("files").toArray();
    const bool contracted = std::any_of(files.cbegin(),files.cend(),[](const auto& path) {
        return ProjectOutputPath::isReserved(path.toString());
    });
    const bool required = publication || contracted;
    const bool publishing = attachments && DeliveryContract::hasOutput(*attachments);
    if (attachments && std::any_of(attachments->cbegin(),attachments->cend(),[](const auto& path) {
            return !ProjectFileAccess::validRelative(path);
        })) return unavailable(error,QStringLiteral("交付附件必须使用安全的相对路径。"));
    // An optional publication must not make ordinary source work depend on
    // an output drive being connected, or turn a report into a file delivery.
    if (!required && !publishing) return true;
    if (readOnly)
        return unavailable(error,QStringLiteral("此工单仅允许分析或验证。请将文件交付交给有写入权限的会话。"));
    if (plan.readOnly)
        return unavailable(error,QStringLiteral("原任务仅允许读取或验证。请核对工单中的文件交付要求。"));
    if (!output.error.isEmpty())
        return unavailable(error,QStringLiteral("原任务的输出位置无效。") + output.error);
    if (output.directory.isEmpty())
        return unavailable(error,QStringLiteral("尚未确定输出目录。请核对原任务和项目的输出目录设置。"));
    const bool external = !ProjectFileAccess::within(project.path,output.directory);
    if ((publishing || contracted) && !external)
        return unavailable(error,QStringLiteral("本单未授权项目外输出。项目内交付请使用职责目录下的相对路径。"));
    if (external) {
        if (project.outputDirectory.isEmpty() || ProjectFileAccess::within(project.path,project.outputDirectory) ||
            !ProjectFileAccess::within(project.outputDirectory,output.directory))
            return unavailable(error,QStringLiteral("工单输出位置不在当前项目配置的输出目录内，请核对原任务和项目设置。"));
        // source() verified the complete parent chain against this ledger.
        for (auto parent = order.parentNumber; parent; ) {
            const auto& ancestor = ledger.constFind(parent).value();
            if (ancestor.workflow.value("mode") == "explore" || ancestor.workflow.value("verificationOnly").toBool())
                return unavailable(error,QStringLiteral("上级工单仅允许读取或验证，不能派生项目外写入。"));
            parent = ancestor.parentNumber;
        }
        if (roster) {
            const auto owner = roster->FindSession(ticket.projectId,order.responderId);
            if (!owner || owner->parentSessionId.isEmpty() || owner->relativeDirectories != scope)
                return unavailable(error,QStringLiteral("无法核实接单会话的当前职责，请刷新工单。"));
        }
    }
    // For a requested publication, a standalone filename field
    // constrains the output even when the verb appeared only in the user turn.
    assigned.guarded = true;
    const auto local = OutputIntent::destination(assigned,project.path,output.directory);
    if (!local.error.isEmpty())
        return unavailable(error,QStringLiteral("工单的输出位置无效。") + local.error);
    if (!ProjectFileAccess::within(output.directory,local.directory) ||
        (output.guarded && (!external || !output.fileName.isEmpty()) && local.directory != output.directory))
        return unavailable(error,QStringLiteral("工单输出目录与原任务授权不符。请按原任务指定的目录派单。"));
    if (!output.fileName.isEmpty() && !local.fileName.isEmpty() && output.fileName != local.fileName)
        return unavailable(error,QStringLiteral("工单文件名与原任务不符。请按原任务指定的文件名派单。"));
    const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
    if (!SessionDirectories::checkRoot(project.path,drive,project.rootDriveIdentity,error))
        return unavailable(error,QStringLiteral("无法核实项目根目录。请检查目录访问权限、链接和驱动器映射。"));
    QString prefix;
    if (external) {
        const auto identity = project.driveIdentityFor(project.outputDirectory);
        prefix = DocumentOutput::detail::externalPrefix(project.path,local.directory,scope,drive,project.outputDirectory,&identity);
        if (prefix.isEmpty())
            return unavailable(error,QStringLiteral("无法核实项目外输出目录，请检查目录权限、路径、链接和驱动器映射。"));
    } else {
        prefix = DocumentOutput::ticketOutputDirectory(project.path,local.directory,scope,drive);
        if (prefix.isEmpty()) return unavailableDirectory(error,project.path,local.directory,scope);
        if (local.directory != output.directory &&
            DocumentOutput::ticketOutputDirectory(project.path,output.directory,scope,drive).isEmpty())
            return unavailableDirectory(error,project.path,output.directory,scope);
    }
    if (!drive.current())
        return unavailable(error,QStringLiteral("核对输出目录时驱动器映射已变化。请恢复原映射后重试。"));
    // Building or inspecting a project does not grant source edits. Neither
    // does an edit verb inside a prohibition in the acceptance criteria.
    const auto mode = TaskIntent::classify(order.title);
    const bool editing = mode == "change" || mode == "debug" || mode == "spec";
    const Target selected{required,output.guarded || (publication && !editing),output.guarded,output.directory,prefix,
                          output.fileName.isEmpty() ? local.fileName : output.fileName};
    for (const auto& file : files)
        if (ProjectOutputPath::isReserved(file.toString()) && !selected.matches(file.toString()))
            return unavailable(error,QStringLiteral("约定的交付文件超出本单获准的输出范围。"));
    if (target) *target = selected;
    if (!attachments) return true;
    bool found = false;
    for (const auto& path : *attachments) {
        const bool reserved = ProjectOutputPath::isReserved(path);
        if (!reserved && !checkPath(path,scope,error)) return false;
        if (selected.matches(path)) found = true;
        else if (reserved || selected.outputOnly)
            return unavailable(error,QStringLiteral("附件与工单指定的输出位置不符。请只附上符合目录和文件名要求的文件。"));
    }
    if (found) return true;
    error = QStringLiteral("此工单要求文件交付，请附上指定输出目录中的实际产物。");
    return false;
}

// The adapter has already authenticated the origin's session/thread. Check
// the live revision and its grant again immediately before each file write.
inline bool checkWrite(const QMap<qint64,CollaborationRequest>& ledger, const CollaborationRequest& ticket,
                       const AgentProject& project, const QStringList& scope, const QString& boundOutput,
                       const QString& path, QString& error) {
    Target target;
    if (!ProjectFileAccess::validRelative(path))
        return unavailable(error,QStringLiteral("写入目标必须使用安全的相对路径。"));
    const bool external = ProjectOutputPath::isReserved(path);
    const QStringList publication{path};
    if (!check(ledger,ticket,project,scope,error,nullptr,external ? &publication : nullptr,&target)) return false;
    if (!target.required && !external) return true;
    if (target.directory != boundOutput)
        return unavailable(error,QStringLiteral("本轮绑定的输出目录与工单授权不符。请核对输出设置并重新发起执行。"));
    if (external) return true; // Already matched the exact logical path above.
    if (!checkPath(path,scope,error)) return false;
    if (target.outputOnly && !target.matches(path))
        return unavailable(error,QStringLiteral("写入目标与工单要求不符。请核对指定的输出目录和文件名。"));
    return true;
}
} // namespace TicketDeliveryScope

#include "CollaborationModule.h"
#include "AgentStateFile.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "ISessionRoster.h"
#include "IToolRunModule.h"
#include "../Shared/DeliveryContract.h"
#include "../Shared/IntegrationAcceptance.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/TicketDeliveryScope.h"
#include "../Shared/TicketSource.h"
#include "../Shared/WorkspaceBinding.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QUuid>
#include <QSet>
#include <functional>
#include <optional>

namespace {
bool fail(QString& error, const QString& message) {
    error = message;
    return false;
}

QString hash(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString fileHash(QFile& input) {
    QCryptographicHash digest(QCryptographicHash::Sha256);
    if (!digest.addData(&input) || input.error() != QFileDevice::NoError) return {};
    return QString::fromLatin1(digest.result().toHex());
}

using TicketSource::transfer;
#ifndef Q_OS_WIN
using TicketSource::guestReadable;
#endif

using TicketPaths::allowedName;
using TicketPaths::safeRelative;
using TicketPaths::inScope;

bool publishedFiles(const IToolRunModule* tools, const CollaborationRequest& request, const QString& ticket,
                    const AgentProject& project, const QStringList& paths,
                    IWorkspaceSnapshotWriter::PublishedOutput& output, QString& workspaceId, QString& error) {
    output.directory = project.outputDirectory;
    output.driveIdentity = project.driveIdentityFor(output.directory);
    QJsonObject binding;
    if (!tools || output.directory.isEmpty() || output.driveIdentity.isNull() ||
        !TicketBuildEvidence::identity(ticket,project.path,request.responderId,request.number,binding,error) ||
        binding["projectRoot"] != project.path || binding["projectId"] != project.id ||
        !SessionDirectories::samePath(binding["rootDriveIdentity"].toString(),project.rootDriveIdentity))
        return fail(error,QStringLiteral("缺少有效的工单工作区或已绑定的外部输出目录。"));
    workspaceId = binding["workspaceId"].toString();
    if (workspaceId.isEmpty()) return fail(error,QStringLiteral("无法核对本次发布的工作区身份。"));
    // A staged draft has no publication authority. Its final creation has the
    // same receipt as a file created from inline text.
    for (const auto& record : tools->Records(request.responderId)) {
        const auto& call = record.call;
        if (record.status != "completed" || call.name != "ticket_create_file" || call.verificationOnly ||
            call.sessionId != request.responderId || call.threadId.isEmpty() || call.turnId.isEmpty() || call.callId.isEmpty() ||
            call.ticketNumber != request.number || call.ticketRevision != request.revision ||
            call.ticketDirectory != ticket || record.workspaceId != workspaceId || call.cwd != project.path ||
            !SessionDirectories::samePath(call.rootDriveIdentity,project.rootDriveIdentity) ||
            call.outputDirectory != output.directory || call.outputDriveIdentity.isNull() ||
            !SessionDirectories::samePath(call.outputDriveIdentity,output.driveIdentity)) continue;
        const auto name = call.arguments.value("path").toString();
        const auto relative = DeliveryContract::outputFile(name);
        if (relative.isEmpty() || !paths.contains(name)) continue;
        const auto summary = QJsonDocument::fromJson(record.summary.toUtf8()).object();
        const auto version = summary.value("version").toString();
        if (summary["ok"] != true || summary["path"] != name || !TicketBuildEvidence::digest(version) ||
            !SessionDirectories::samePath(summary["output_path"].toString(),QDir(output.directory).filePath(relative))) continue;
        if (output.versions.contains(name) && output.versions.value(name) != version)
            return fail(error,QStringLiteral("该附件存在冲突的发布版本，请核对后重新交付。"));
        output.versions.insert(name,version);
    }
    for (const auto& path : paths)
        if (ProjectOutputPath::isReserved(path) && !output.versions.contains(path))
            return fail(error,QStringLiteral("此附件缺少接单方在本工单当前修订的成功发布回执：") + path);
    return true;
}

bool ensureStore(const QString& data, const QString& store, QString& error) {
    ProjectFileAccess::Directory opened(data);
    if (opened.resolved != data || ProjectFileAccess::isLink(QFileInfo(data)))
        return fail(error,QStringLiteral("工单数据根目录经过链接或已变化。"));
    QString parent = data;
    for (const QString& part : QDir(data).relativeFilePath(store).split('/')) {
        const auto path = QDir(parent).filePath(part);
        if (ProjectFileAccess::isLink(QFileInfo(path)) || !QDir(parent).mkpath(part)
            || ProjectFileAccess::Directory(path).resolved != path)
            return fail(error,QStringLiteral("工单存储不能经过链接：") + path);
        parent = path;
    }
    return true;
}

// Publish populated directories by rename. A failed or interrupted copy cannot become a runnable workspace.
bool makeDirectory(const QString& target, const std::function<bool(const QString&)>& populate, QString& error) {
    const QFileInfo existing(target);
    if (existing.exists()) return (existing.isDir() && !ProjectFileAccess::isLink(existing))
        || fail(error, QStringLiteral("工单存储目录无效：") + target);
    QDir parent(existing.absolutePath());
    if (!parent.mkpath(".")) return fail(error, QStringLiteral("创建工单存储目录失败：") + parent.path());
    QTemporaryDir stage(parent.filePath(".preparing-XXXXXX"));
    if (!stage.isValid()) return fail(error, stage.errorString());
    if (!populate(stage.path())) return false;
    if (!parent.rename(QFileInfo(stage.path()).fileName(), existing.fileName()))
        return fail(error, QStringLiteral("发布工单工作区失败：") + target);
    stage.setAutoRemove(false);
    return true;
}

QString groupId(const CollaborationRequest& request, const QMap<qint64,CollaborationRequest>& records) {
    auto current = records.constFind(request.number);
    while (current != records.cend() && current->parentNumber > 0)
        current = records.constFind(current->parentNumber);
    if (current == records.cend()) return {};
    if (current->origin.turnId.isEmpty()) return QString::number(current->number);
    return hash(QJsonDocument(QJsonArray{current->requesterId, current->origin.threadId, current->origin.turnId})
                    .toJson(QJsonDocument::Compact));
}

bool sharesDelivery(const CollaborationRequest& owner, const CollaborationRequest& candidate) {
    if (candidate.parentNumber == owner.number) return candidate.parentRevision == owner.revision;
    if (candidate.parentNumber != owner.parentNumber || candidate.parentRevision != owner.parentRevision
        || candidate.requesterId != owner.requesterId) return false;
    if (owner.parentNumber) return true;
    return !owner.origin.turnId.isEmpty() && owner.origin == candidate.origin;
}

bool copyDeliveryFiles(const QString& baseline, const QString& root, const QString& ledgerPath,
                       const QMap<QString,ChangeSetFile>& desired, QString& error) {
    QJsonObject ledger;
    if (!AgentApp::StateFile::Load(ledgerPath, ledger, error)) return false;
    auto previous = ledger.value("files").toObject();
    auto pending = ledger.value("pending").toObject();
    QJsonObject next;
    for (auto it = desired.cbegin(); it != desired.cend(); ++it) next[it.key()] = it->sha256;
    if (previous == next && pending.isEmpty()) return true;
    QStringList paths = previous.keys();
    for (const auto& path : desired.keys()) if (!previous.contains(path)) paths.append(path);
    if (!pending.isEmpty()) {
        const auto path = pending.value("path").toString();
        paths.removeAll(path);
        paths.prepend(path);
    }
    for (const auto& path : paths) {
        if (!safeRelative(path) || !allowedName(path) || path == ".") return fail(error, QStringLiteral("交付路径无效：") + path);
        if (pending.isEmpty() && previous.value(path) == next.value(path)) continue;
        const auto components = path.split('/');
        auto parent = root;
        for (qsizetype n = 0; n + 1 < components.size(); ++n) {
            QFileInfo info(QDir(parent).filePath(components[n]));
            if (ProjectFileAccess::isLink(info) || (info.exists() && !info.isDir()))
                return fail(error, QStringLiteral("交付目标经过链接或文件：") + path);
            if (!info.exists()) {
                if (!QDir(parent).mkpath(components[n])) return fail(error, QStringLiteral("创建交付目录失败：") + path);
#ifndef Q_OS_WIN
                if (!guestReadable(info.absoluteFilePath(),true,error)) return false;
#endif
            }
            parent = info.absoluteFilePath();
        }
        const auto target = QDir(parent).filePath(components.last());
        QFileInfo current(target);
        if (ProjectFileAccess::isLink(current) || (current.exists() && !current.isFile()))
            return fail(error, QStringLiteral("交付目标不是普通文件：") + path);
        QFile seed(QDir(baseline).filePath(path));
        const bool wasPresent = seed.exists();
        if (wasPresent && (!seed.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(baseline, seed)))
            return fail(error, QStringLiteral("读取交付前的基线失败：") + path);
        const auto originalHash = wasPresent ? fileHash(seed) : QString();
        if (wasPresent && originalHash.isEmpty()) return fail(error, seed.errorString());
        const auto incoming = desired.constFind(path);
        const auto nextHash = incoming != desired.cend() ? incoming->sha256 : originalHash;
        QString currentHash;
        if (current.exists()) {
            QFile file(target);
            if (!file.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(root, file))
                return fail(error, QStringLiteral("读取工单文件失败：") + path);
            currentHash = fileHash(file);
            if (currentHash.isEmpty()) return fail(error,file.errorString());
        }
        if (!pending.isEmpty()) {
            // An interruption can land on either side of the atomic file replacement.
            // Reconcile that exact intent before considering newer or withdrawn deliveries.
            if (currentHash == pending.value("after").toString()) {
                if (pending.value("import").toBool()) previous[path] = currentHash;
                else previous.remove(path);
            } else if (currentHash != pending.value("before").toString())
                return fail(error,QStringLiteral("接续导入时发现本单文件又有修改，已保留：") + path);
            if (!AgentApp::StateFile::Save(ledgerPath,{{"files",previous}},error)) return false;
            pending = {};
            if (previous.value(path) == next.value(path)) continue;
        }
        if (currentHash != nextHash) {
            const auto expected = previous.contains(path) ? previous.value(path).toString() : originalHash;
            if (currentHash != expected) return fail(error, QStringLiteral("本单与关联交付修改了相同路径，已保留本单内容：") + path);
            const QJsonObject intent{{"path",path},{"before",currentHash},{"after",nextHash},{"import",incoming != desired.cend()}};
            if (!AgentApp::StateFile::Save(ledgerPath,{{"files",previous},{"pending",intent}},error)) return false;
        }
        if (currentHash != nextHash && !nextHash.isEmpty()) {
            QSaveFile dest(target);
            if (!dest.open(QIODevice::WriteOnly)) return fail(error, dest.errorString());
            if (incoming != desired.cend()) {
                if (dest.write(incoming->content) != incoming->content.size()) return fail(error, dest.errorString());
            } else {
                if (!seed.seek(0)) return fail(error, seed.errorString());
                if (!transfer(seed,dest,error)) return false;
            }
            if (!dest.commit()) return fail(error, dest.errorString());
#ifndef Q_OS_WIN
            if (!guestReadable(target,false,error)) return false;
#endif
        } else if (currentHash != nextHash && !QFile::remove(target)) return fail(error, QStringLiteral("撤销上一版本导入的文件失败：") + path);
        if (incoming != desired.cend()) previous[path] = nextHash;
        else previous.remove(path);
        if (!AgentApp::StateFile::Save(ledgerPath,{{"files",previous}},error)) return false;
    }
    return true;
}
}

QString CollaborationModule::TicketDirectory(const QString& project, qint64 number) const {
    return WorkspaceBinding::ticket(projects_->DataDirectory(),project,number);
}

bool CollaborationModule::PrepareIntegration(const CollaborationRequest& request, const QJsonObject& deliveryHashes,
                                             Verification& verify, QString& error) const {
    verify = {};
    QList<CollaborationRequest> tickets;
    if (request.status == "delivered") tickets = IntegrationAcceptance::group(records_,request);
    if (tickets.isEmpty()) {
        // Even before any implementation delivery, an independent test must
        // match the live source manifest. A plain report has no such obligation.
        if (!WorkflowRules::verificationOnly(request.workflow) && !WorkflowRules::requiresBuild(request.workflow)) return true;
        tickets.append(request);
    }
    AgentProject project;
    CommandScratch::Target target;
    if (!SessionDirectories::boundProject(*projects_, request.projectId, project, error) ||
        !TicketBuildEvidence::bindTarget(*projects_,project,target,error)) return false;
    QMap<qint64,QString> directories;
    for (const auto& ticket : tickets)
        directories.insert(ticket.number,TicketDirectory(ticket.projectId,ticket.number));
    verify = [tickets,root=project.path,identity=project.rootDriveIdentity,directories,signing=request.number,target,deliveryHashes]
             (QJsonObject& proof, QString& reason) {
        if (!IntegrationAcceptance::verify(tickets,root,directories,reason,tickets.size() > 1 ? &proof : nullptr,
                                           identity,target,deliveryHashes)) return false;
        if (tickets.size() == 1) return true;
        QJsonArray members;
        for (const auto& ticket : tickets) {
            members.append(QJsonObject{{"number",ticket.number},{"revision",ticket.revision + (ticket.number == signing)},
                                       {"deliveryVersion",ticket.deliveryVersion}});
        }
        proof["members"] = members;
        return true;
    };
    return true;
}

bool CollaborationModule::UsesProjectDirectory(const QString& project, qint64 number) const {
    if (number <= 0) return false;
    const auto ticket = TicketDirectory(project, number);
    if (QFileInfo::exists(ticket)) {
        QJsonObject binding;
        QString error;
        return WorkspaceBinding::load(ticket,binding,error) && binding["projectId"] == project
            && binding["number"].toInteger() == number && binding.contains("projectRoot");
    }
    const auto request = records_.constFind(number);
    return request != records_.cend() && request->projectId == project;
}

bool CollaborationModule::PrepareWorkspace(const QString& projectId, const QString& sessionId, qint64 number,
                                          QString& root, QStringList& writableDirectories, QString& error) {
    root.clear();
    writableDirectories.clear();
    error.clear();
    const auto request = records_.constFind(number);
    const auto local = sessionWork_.value(sessionId);
    const bool direct = number > 0 && local["number"].toInteger() == number && local["project"] == projectId
        && local["actor"] == sessionId && !local["completed"].toBool() && request == records_.cend();
    if (!direct && (request == records_.cend() || request->projectId != projectId || request->responderId != sessionId
        || (request->status != "accepted" && request->status != "returned")))
        return fail(error, QStringLiteral("当前会话没有可执行的这张工单。"));
    const auto session = roster_->FindSession(projectId,sessionId);
    if (!session) return fail(error, QStringLiteral("工单执行会话不属于当前项目。"));
    if (direct && (session->threadId != local["thread"].toString() ||
                   currentWork_.value(local["id"].toString()) != number))
        return fail(error,QStringLiteral("会话任务与当前线程或工作编号不符。"));
    if (!direct && session->parentSessionId.isEmpty())
        return fail(error,QStringLiteral("项目主会话不能承接执行工单。"));
    const auto& directories = session->relativeDirectories;
    AgentProject project;
    if (!SessionDirectories::boundProject(*projects_, projectId, project, error)) return false;
    if (!direct && !TicketDeliveryScope::check(records_,*request,project,directories,error,roster_)) return false;
    const auto& projectRoot = project.path;
    const auto data = projects_->DataDirectory();
    const auto store = WorkspaceBinding::store(data,projectId);
    // Conserve the boundary on case-insensitive filesystems even when a profile uses a different spelling.
    if (projectRoot.isEmpty() || directories.isEmpty()
        || ProjectFileAccess::within(projectRoot.toCaseFolded(), store.toCaseFolded())
        || ProjectFileAccess::within(store.toCaseFolded(), projectRoot.toCaseFolded()))
        return fail(error, QStringLiteral("工单数据必须保存在真实项目目录之外。"));
    for (const QString& dir : directories)
        if (!safeRelative(dir) || !allowedName(dir))
            return fail(error, QStringLiteral("职责目录不是项目内的普通目录：") + dir);
    if (SessionDirectories::resolve(project, directories, error).isEmpty()) return false;

    const auto ticket = TicketDirectory(projectId,number);
    if (!ensureStore(data,QFileInfo(ticket).absolutePath(),error)) return false;
    const auto live = WorkspaceBinding::live(projectId,sessionId,number,projectRoot,directories,project.rootDriveIdentity);
    // Only a missing directory is populated. Classify and verify the same persisted binding.
    if (!makeDirectory(ticket, [&](const QString& stage) {
        auto identity = live;
        identity["workspaceId"] = QUuid::createUuid().toString(QUuid::WithoutBraces);
        if (!QDir(stage).mkdir("originals")) return fail(error,QStringLiteral("无法建立工单原始文件存储。"));
        return AgentApp::StateFile::Save(QDir(stage).filePath("identity.json"),identity,error);
    },error)) return false;
    QJsonObject saved;
    if (!WorkspaceBinding::load(ticket,saved,error)) return false;
    saved.remove("version");
    saved.remove("workspaceId");
    if (direct || saved.contains("projectRoot")) {
        if (saved != live)
            return fail(error,QStringLiteral("真实项目或工单职责已变化，请核对工作区绑定。"));
        root = projectRoot;
        writableDirectories = directories;
        return true;
    }

    // Only older versions allocated a private workspace. Restore its existing files as-is.
    const auto group = groupId(*request, records_);
    const auto baseline = ProjectFileAccess::resolve(store, "baselines/" + group);
    if (!ensureStore(data,QDir(store).filePath("baselines"),error)) return false;
    if (group.isEmpty() || !QFileInfo(baseline).isDir())
        return fail(error, QStringLiteral("原工单基线不存在，无法恢复该工单的工作区。"));
    if (!QFileInfo(ticket).isDir() || ProjectFileAccess::isLink(QFileInfo(ticket)))
        return fail(error, QStringLiteral("原工单工作区不存在或已经变化。"));
    const auto work = QDir(ticket).filePath("workspace");
    const QJsonObject identity{{"projectId",projectId},{"actorId",sessionId},{"number",number},{"group",group},
                               {"writableDirectories",QJsonArray::fromStringList(directories)}};
    if (saved != identity || QFileInfo(work).canonicalFilePath() != work || ProjectFileAccess::isLink(QFileInfo(work)))
        return fail(error, QStringLiteral("已分配工作区的身份或职责已变化。"));

    QMap<QString,ChangeSetFile> imports;
    for (const auto& related : std::as_const(records_)) {
        if (related.projectId != projectId || related.number == number || (related.status != "delivered" && related.status != "signed")
            || !sharesDelivery(*request, related)) continue;
        for (auto e = related.history.crbegin(); e != related.history.crend(); ++e) if (e->action == "deliver") {
            if (!e->snapshotId.isEmpty()) {
                const auto files = changes_->Files(projectId,e->snapshotId,error);
                if (!error.isEmpty()) return false;
                for (const auto& file : files) {
                    if (ProjectOutputPath::isReserved(file.path)) continue;
                    if (imports.contains(file.path) && imports.value(file.path).sha256 != file.sha256)
                        return fail(error,QStringLiteral("两个关联工单交付了不同版本的同一文件：") + file.path);
                    imports[file.path] = file;
                }
            }
            break;
        }
    }
    if (!copyDeliveryFiles(baseline, work, QDir(ticket).filePath("imports.json"), imports, error)) return false;
    root = work;
    writableDirectories = directories;
    return true;
}

bool CollaborationModule::CurrentOutput(const QString& projectId, qint64 number, const Archive& archive, QString& error) const {
    if (archive.outputRoot.isEmpty()) return true;
    AgentProject project;
    QJsonObject binding;
    if (!SessionDirectories::boundProject(*projects_,projectId,project,error) ||
        project.path != archive.projectRoot || project.outputDirectory != archive.outputRoot ||
        !SessionDirectories::samePath(project.rootDriveIdentity,archive.projectDrive) ||
        project.driveIdentityFor(archive.outputRoot).isNull() ||
        !SessionDirectories::samePath(project.driveIdentityFor(archive.outputRoot),archive.outputDrive) ||
        !ProjectFileAccess::DriveBinding::forPath(archive.outputRoot).matches(archive.outputDrive) ||
        !WorkspaceBinding::load(TicketDirectory(projectId,number),binding,error) ||
        binding["workspaceId"] != archive.workspaceId || binding["projectId"] != projectId ||
        binding["projectRoot"] != archive.projectRoot || binding["number"].toInteger() != number ||
        !SessionDirectories::samePath(binding["rootDriveIdentity"].toString(),archive.projectDrive) ||
        binding["actorId"] != records_.value(number).responderId)
        return fail(error,QStringLiteral("归档期间项目、工单工作区或输出目录绑定已变化，未提交交付。"));
    return true;
}

bool CollaborationModule::CaptureDelivery(const CollaborationRequest& request, const QStringList& paths, bool fromWorkOrder,
                                          Capture& capture, QString& error) {
    QString root;
    QStringList dirs;
    if (fromWorkOrder && !PrepareWorkspace(request.projectId, request.responderId, request.number, root, dirs, error)) return false;
    if (paths.isEmpty()) return true;
    AgentProject project;
    if (!SessionDirectories::boundProject(*projects_, request.projectId, project, error)) return false;
    const auto& projectRoot = project.path;
    const auto& sourceRoot = fromWorkOrder ? root : projectRoot;
    if (projectRoot.isEmpty() || sourceRoot.isEmpty()) return fail(error, QStringLiteral("项目不存在。"));

    // Reject excluded files before Capture can persist their names or contents.
    QStringList attachments, sources;
    for (auto path : paths) {
        // Manual delivery accepts native separators and explicit current-directory components.
        // Validate before normalizing so a parent hop cannot disappear.
        if (!fromWorkOrder && ProjectFileAccess::validRelative(path))
            path = QDir::cleanPath(path.replace('\\', '/'));
        if (!safeRelative(path) || !allowedName(path) || path == ".")
            return fail(error, QStringLiteral("交付附件路径无效或属于受保护文件。"));
        if (ProjectOutputPath::isReserved(path)) {
            if (!fromWorkOrder || sourceRoot != projectRoot || DeliveryContract::outputFile(path).isEmpty())
                return fail(error,QStringLiteral("无法核对外部输出的工单工作区或附件路径。"));
        } else if (fromWorkOrder && !inScope(dirs, path))
            return fail(error, QStringLiteral("此附件不属于接单会话的职责目录：") + path);
        else sources.append(path);
        attachments.append(path);
    }
    // Private workspaces are already filtered by the host. Their parent repository may ignore the entire store.
    const auto writer = dynamic_cast<IWorkspaceSnapshotWriter*>(changes_);
    if (!writer) return fail(error, QStringLiteral("快照模块无法归档本工单的文件。"));
    CommandScratch::Target target;
    if (sourceRoot == projectRoot && !TicketBuildEvidence::bindTarget(*projects_,project,target,error)) return false;
    const auto ticket = TicketDirectory(request.projectId, request.number);
    IWorkspaceSnapshotWriter::PublishedOutput output;
    QString workspaceId;
    if (DeliveryContract::hasOutput(attachments) &&
        !publishedFiles(tools_,request,ticket,project,attachments,output,workspaceId,error)) return false;
    capture = [writer,ticket,sourceRoot,projectRoot,identity=project.rootDriveIdentity,attachments,sources,
               request,target,output,workspaceId] {
        Archive result;
        if (!output.versions.isEmpty()) {
            result.projectRoot = projectRoot;
            result.projectDrive = identity;
            result.outputRoot = output.directory;
            result.outputDrive = output.driveIdentity;
            result.workspaceId = workspaceId;
        }
        std::optional<ProjectFileAccess::DriveBinding> binding;
        if (sourceRoot == projectRoot) {
            binding.emplace(ProjectFileAccess::DriveBinding::forPath(sourceRoot));
            if (!SessionDirectories::checkRoot(sourceRoot,*binding,identity,result.error) ||
                (!sources.isEmpty() && !TicketSource::checkIncluded(sourceRoot,sources,result.error,&*binding,target))) return result;
        }
        const auto* drive = binding ? &*binding : nullptr;
        const auto validate = [&](const QList<ChangeSetFile>& files, QString& reason) {
            if (files.isEmpty()) return fail(reason, QStringLiteral("交付快照中没有可核对的附件。"));
            const auto proof = request.workflow.value("build").toObject();
            auto execution = request;
            QList<ChangeSetFile> sourceFiles;
            if (!output.versions.isEmpty()) {
                reason = DeliveryContract::checkSnapshot(request.workflow,attachments,files);
                if (!reason.isEmpty()) return false;
                for (const auto& file : files)
                    if (!ProjectOutputPath::isReserved(file.path)) sourceFiles.append(file);
                if (sourceFiles.isEmpty()) {
                    if (!proof.isEmpty() || IntegrationAcceptance::developer(request) || WorkflowRules::verificationOnly(request.workflow))
                        return fail(reason,QStringLiteral("外部输出不能替代本工单要求验证的项目源码。"));
                    return true;
                }
                // A files-only contract was checked against the entire archive
                // above. Its output names cannot be obligations on the source
                // subset. Preserve every build/test obligation and receipt.
                if (!WorkflowRules::requiresBuild(execution.workflow))
                    execution.workflow.remove("deliveryContract");
            }
            return TicketBuildEvidence::validate(ticket, sourceRoot, execution, output.versions.isEmpty() ? files : sourceFiles, reason,
                proof.value("callId").toString(),proof.value("candidate_version").toString(),drive,target);
        };
        if (!writer->CaptureWorkspace(request.projectId,sourceRoot,attachments,validate,result.id,result.error,
                                      drive,output.versions.isEmpty() ? nullptr : &output))
            result.id.clear();
        return result;
    };
    return true;
}

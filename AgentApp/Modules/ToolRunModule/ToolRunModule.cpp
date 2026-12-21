#include "ToolRunModule.h"
#include "AgentStateFile.h"
#include "IAgentRunModule.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ISessionRoster.h"
#include "IsolatedCommand.h"
#include "ProjectEditTools.h"
#include "ReaInspect.h"
#include "TicketBuildTool.h"
#include "TicketFileTools.h"
#include "ToolArguments.h"
#include "ToolProcess.h"
#include "../Shared/CommandScratch.h"
#include "../Shared/ProjectOutputPath.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketBuildEvidence.h"
#include "../Shared/TicketDeliveryScope.h"
#include "../Shared/TicketPaths.h"
#include "../Shared/WorkflowRules.h"
#include "../Shared/WorkspaceBinding.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QScopedValueRollback>
#include <QtConcurrentRun>
#include <algorithm>
#include <utility>

namespace {
QString digest(const QString& value) {
    return QString::fromLatin1(QCryptographicHash::hash(value.toUtf8(), QCryptographicHash::Sha256).toHex());
}

QString filename(const ProjectToolCall& c) {
    return digest(c.threadId + QChar(0) + c.turnId + QChar(0) + c.callId) + ".json";
}

bool sameCall(const ProjectToolCall& a, const ProjectToolCall& b) {
    return a.sessionId == b.sessionId && a.threadId == b.threadId && a.turnId == b.turnId && a.callId == b.callId;
}

QString leaseBinding(const ProjectToolRecord& r,const QJsonObject& lease) {
    const auto& c=r.call;
    return WorkflowRules::detail::fingerprint({TicketBuildEvidence::executionId(c),c.name,c.arguments,
        c.cwd,c.ticketDirectory,c.ticketNumber,c.ticketRevision,c.verificationOnly,r.workspaceId,
        r.processAction,r.processCandidate,lease});
}

// A reservation is never execution proof. Only retire an authenticated
// interruption after both the host and VM have stopped using their copies.
bool interruptedProcessRetired(const QString& data,const ProjectToolRecord& record,
                               const std::function<bool(const QString&)>& checkpoint = {}) {
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    const auto& call=record.call;
    if (call.ticketNumber<1 || call.ticketRevision<1 || !IIsolatedCommand::IsProcessTool(call.name) ||
        record.processAction.isEmpty() || record.processCandidate.isEmpty()) return false;
    auto lease=record.processEvidence["processLease"].toObject();
    const auto proof=lease.take("binding").toString();
    if (proof!=leaseBinding(record,lease) || !lease["drive"].isString()) return false;
    QString error;
    QJsonObject binding;
    if (!TicketBuildEvidence::identity(call.ticketDirectory,call.cwd,call.sessionId,call.ticketNumber,binding,error)
        || binding["workspaceId"]!=record.workspaceId ||
        WorkspaceBinding::ticket(data,binding["projectId"].toString(),call.ticketNumber)!=call.ticketDirectory) return false;
    const auto id=lease["name"].toString();
    const CommandScratch::Target target{lease["directory"].toString(),lease["drive"].toString(),data};
#ifdef Q_OS_WIN
    if (!IsolatedCommand::launcherRetired(lease)) return false;
    if (!record.processEvidence.contains("processRetirement")) {
        if (!checkpoint) return false;
        const auto witness=CommandScratch::retirementWitness(target,id);
        if (!IsolatedCommand::guestRetired(lease,witness) || !checkpoint(witness)) return false;
    } else if (!IsolatedCommand::guestRetired(lease,record.processEvidence["processRetirement"].toString())) return false;
#else
    Q_UNUSED(checkpoint)
    if (!ManagedProcess::retired(lease["session"].toInteger(),lease["boot"].toString().toLatin1())
        || !CommandScratch::confirmReleased(CommandScratch::exchangeTarget(),id)) return false;
#endif
    return CommandScratch::confirmReleased(target,id);
#else
    Q_UNUSED(data)
    Q_UNUSED(record)
    Q_UNUSED(checkpoint)
    return false;
#endif
}

QString settleInterruption(ProjectToolRecord& record) {
    record.status="cancelled";
    record.processEvidence["processSettled"]=true;
    return ProjectEditTools::error("PROCESS_INTERRUPTED",
        QStringLiteral("上次执行中断，已确认进程与租约释放，未取得有效结果。请用新回合重新验证。"),{}).text;
}

// Recovery can only discharge the pending execution that produced this
// completed original. Never trust a stored directory as write authority.
void retrySettlement(const QString& data,const ProjectToolRecord& record,const QString& output) {
    const auto& call = record.call;
    const auto proof = QJsonDocument::fromJson(output.toUtf8()).object();
    if (!TicketBuildEvidence::digest(record.processCandidate) || proof["candidate_version"]!=record.processCandidate
        || proof["source_read_only"]!=true || !WorkflowRules::detail::sameTarget(proof,call.arguments)
        || !WorkflowRules::detail::fresh(proof,call.callId,true)) return;
    const auto base = QDir(data).filePath("workspaces") + "/";
    const auto projectHash = call.ticketDirectory.mid(base.size(),64);
    if (!TicketBuildEvidence::digest(projectHash) ||
        call.ticketDirectory != base + projectHash + "/tickets/" + QString::number(call.ticketNumber)) return;
    QString error;
    QJsonObject binding, pending;
    if (!WorkspaceBinding::load(call.ticketDirectory,binding,error) || binding["workspaceId"]!=record.workspaceId
        || WorkspaceBinding::ticket(data,binding["projectId"].toString(),call.ticketNumber)!=call.ticketDirectory
        || !TicketBuildEvidence::pendingTargets(call.ticketDirectory,call.ticketRevision,record.workspaceId,pending,error)
        || pending.isEmpty()) return;
    // setPending checks the target and execution again under its write lock.
    if (pending.value(TicketBuildEvidence::testTarget(call))==TicketBuildEvidence::executionId(call)
        && !TicketBuildEvidence::setPending(call,record.workspaceId,false,error))
        qWarning().noquote() << "Verification settlement pending" << error;
}

bool fileEdit(const QString& name) {
    return IIsolatedCommand::IsFileEdit(name) || ProjectReadTools::IsEditTool(name) || name == "export_command";
}

bool requestsOutput(const ProjectToolCall& c) {
    return c.name == "export_command" || !c.outputDirectory.isEmpty() || !c.outputDriveIdentity.isNull()
        || ProjectOutputPath::isReserved(c.arguments.value("path").toString())
        || ProjectOutputPath::isReserved(c.arguments.value("root").toString())
        || ProjectOutputPath::isReserved(c.arguments.value("cwd").toString());
}

void denyVerification(const IToolRunModule::Completion& done) {
    if (done) done(false,ProjectEditTools::error("OUT_OF_SCOPE",
        QStringLiteral("验证任务只允许读取和在隔离副本上运行已有 Go 或 CMake 测试。"),{}).text);
}

bool outputCreation(const ProjectToolCall& c) {
    if (c.outputDirectory.isEmpty() || c.ticketNumber || c.ticketRevision || !c.ticketDirectory.isEmpty()
        || c.arguments.contains("root")) return false;
    const auto path = c.arguments.value("path").toString();
    if (c.name == "create_file") return path.startsWith(ProjectOutputPath::Prefix);
    return c.name == "export_command" && ProjectEditTools::singleOutputName(ProjectOutputPath::relative(path));
}

bool ticketPublication(const ProjectToolCall& call) {
    return call.name == "ticket_create_file" && TicketFileTools::outputRequest(call);
}

bool outputPublication(const ProjectToolCall& call) {
    return outputCreation(call) || ticketPublication(call);
}

QString receiptSummary(const ProjectToolRecord& record, const QString& output) {
    // Progress and publication receipts contain metadata only. Keep the JSON
    // intact even when the path alone exceeds the normal display preview.
    if (record.status == "completed" && (outputPublication(record.call) ||
        ::TicketCapabilities::handler(record.call.name) == ::TicketCapabilities::Handler::Stage)) return output;
    return output.left(1000);
}

void denyOutput(const ProjectToolCall& call, const IToolRunModule::Completion& done) {
    if (done) done(false,ProjectEditTools::error("OUT_OF_SCOPE",
        QStringLiteral("仅可在本轮授权的 @output/ 目录新建文件，不可指定其他根目录或修改已有文件。"),
        call.arguments.value("path").toString()).text);
}

// This proof is produced only by a successful worker. An intent or a matching
// version from another write to the same path is not proof of this call.
QString publicationId(const ProjectToolRecord& r, const QString& output, const QString& destination) {
    const auto& c = r.call;
    QJsonArray binding{c.sessionId,c.threadId,c.turnId,c.callId,c.cwd,c.name,c.arguments,
                       c.ticketNumber,c.ticketRevision,c.ticketDirectory,r.workspaceId,r.startedMs,output};
    if (!c.outputDirectory.isEmpty()) binding.append(c.outputDirectory);
    if (!c.outputDriveIdentity.isNull()) binding.append(QJsonObject{{"outputDriveIdentity",c.outputDriveIdentity}});
    if (!c.rootDriveIdentity.isEmpty() || !destination.isEmpty())
        binding.append(QJsonArray{c.rootDriveIdentity,destination});
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(binding).toJson(QJsonDocument::Compact),
                                                      QCryptographicHash::Sha256).toHex());
}

bool validPublicationReceipt(const ProjectToolRecord& r, const QJsonObject& row) {
    return outputPublication(r.call) && row["args"] == r.call.arguments &&
           row["output"] == r.summary && row["summary"] == r.summary &&
           row["publicationId"] == publicationId(r,r.summary,r.call.outputDriveIdentity);
}

bool confirmedPublication(const ProjectToolRecord& r, const QJsonObject& proof) {
    const auto& c = r.call;
    const auto output = proof["output"].toString();
    const auto destination = proof.value("drive").toString();
    if (output.isEmpty() || proof["id"]!=publicationId(r,output,destination)) return false;
    const auto response = QJsonDocument::fromJson(output.toUtf8()).object();
    const auto rel = c.arguments["path"].toString();
    const auto version = response["version"].toString();
    if (!response["ok"].toBool() || response["path"]!=rel || version.size()!=64
        || !TicketPaths::safeRelative(rel) || !TicketPaths::allowedName(rel) || rel=="."
        || c.cwd.isEmpty() || ProjectFileAccess::isLink(QFileInfo(c.cwd))) return false;
    ProjectEditTools::Pins projectPins, outputPins;
    const bool external = ticketPublication(c);
    if (IIsolatedCommand::IsFileEdit(c.name)) {
        TicketFileTools::Binding binding;
        if (r.workspaceId.isEmpty() || c.ticketNumber<=0 || c.ticketRevision<=0
            || !binding.load(c,QString::number(c.ticketNumber))
            || binding.identity["workspaceId"]!=r.workspaceId) return false;
        QStringList writable;
        for (const auto& dir : binding.identity["writableDirectories"].toArray()) writable.append(dir.toString());
        if ((external ? binding.identity["projectRoot"] != c.cwd : !TicketPaths::inScope(writable,rel))
            || !ProjectEditTools::pinWorkspace(c.cwd,projectPins,true,
                binding.identity.value("rootDriveIdentity").toString(QStringLiteral("")))) return false;
    } else if (c.ticketNumber || c.ticketRevision || !c.ticketDirectory.isEmpty()
               || !ProjectEditTools::pinWorkspace(c.cwd,projectPins,true,c.rootDriveIdentity)) return false;
    auto root = c.cwd;
    auto fileName = rel;
    if (requestsOutput(c)) {
        if (!external && !outputCreation(c)) return false;
        fileName = ProjectOutputPath::relative(rel);
        if (fileName.isEmpty()) return false;
        if (!ProjectEditTools::bindOutput(c.outputDirectory,c.outputDriveIdentity,projectPins,outputPins)) return false;
        root = ProjectEditTools::pinConfiguredDirectory(c.outputDirectory,outputPins);
        if (root.isEmpty()) return false;
    }
    const auto& pins = requestsOutput(c) ? outputPins : projectPins;
    if ((external || !IIsolatedCommand::IsFileEdit(c.name)) && (!pins.drive || !pins.drive->matches(destination))) return false;
    const auto path = ProjectFileAccess::resolve(root,fileName);
    if (!c.outputDirectory.isEmpty() && response["output_path"]!=path) return false;
    constexpr int maxBytes = 8 * 1024 * 1024;
    return ProjectEditTools::matchesPublication(root,path,version,maxBytes,pins);
}

void captureWorkspace(ProjectToolRecord& record) {
    const auto& call = record.call;
    if (call.ticketNumber <= 0) return;
    TicketFileTools::Binding binding;
    if (!binding.load(call,QString::number(call.ticketNumber))) return;
    record.workspaceId = binding.identity.value("workspaceId").toString();
}
}

bool ToolRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    ToolProcess::hostSettings(QCoreApplication::instance());
    pool_.setMaxThreadCount(2);
    reader_.setMaxThreadCount(2);
    return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, collaboration_, CollaborationModule)
        && AgentGetModule(api, tasks_, AgentTaskModule) && AgentGetModule(api, runs_, AgentRunModule)
        && AgentGetModule(api, sessions_, SessionModule);
}

bool ToolRunModule::Launch(AgentApp::AgentModuleApi*) {
    root_ = QDir(projects_->DataDirectory()).filePath("project-tool-runs");
    if (!QDir().mkpath(root_)) return false;
    // A crashed process can leave a large copy. Never enumerate it on the UI thread.
    pool_.start([data=projects_->DataDirectory()] {
        CommandScratch::recoverRegistered(data);
#ifdef Q_OS_MACOS
        CommandScratch::recover(CommandScratch::exchangeTarget());
#endif
    });
    return true;
}

void ToolRunModule::RecoverNativeScratch(const QString& directory,const QString& driveIdentity) {
    if (directory.isEmpty() || !projects_) return;
    {
        QMutexLocker guard(&recoveryMutex_);
        pendingRecovery_.insert({directory,driveIdentity});
        if (recovering_) return;
        recovering_ = true;
    }
    pool_.start([this,data=projects_->DataDirectory()] {
        for (;;) {
            decltype(pendingRecovery_) batch;
            {
                QMutexLocker guard(&recoveryMutex_);
                if (pendingRecovery_.isEmpty()) {
                    recovering_ = false;
                    return;
                }
                batch.swap(pendingRecovery_);
            }
            // Requests arriving during enumeration stay queued for the next pass.
            for (const auto& target : std::as_const(batch))
                CommandScratch::recover({target.first,target.second,data});
        }
    });
}

namespace {
struct ToolCatalog {
    QJsonArray definitions;
    QJsonObject learnableReadControls;

    void add(QJsonObject def) {
        auto schema = def.value("inputSchema").toObject();
        auto fields = schema.value("properties").toObject();
        QJsonObject roles;
        for (const auto& key : fields.keys()) {
            auto field = fields.value(key).toObject();
            const auto role = field.take(ToolArguments::PageSize::Metadata);
            if (role.isUndefined()) continue;
            if (role == "quantity" && field["type"] == "integer" && !schema.value("required").toArray().contains(key))
                roles.insert(key,role);
            fields.insert(key,field);
        }
        if (!roles.isEmpty()) learnableReadControls.insert(def.value("name").toString(),roles);
        schema["properties"] = fields;
        def["inputSchema"] = schema;
        definitions.append(def);
    }
};

const ToolCatalog& catalog() {
    static const auto tools = [] {
        ToolCatalog result;
        for (const auto& def : ProjectReadTools::Definitions(true)) result.add(def.toObject());
        result.add(IsolatedCommand::ProjectCommandDefinition());
        result.add(IsolatedCommand::ExportDefinition());
        // Never register an undeclared alias or route a schema to a different executor.
        using TicketCapabilities::Handler;
        auto pending = IIsolatedCommand::TicketCapabilities();
        const auto addTicket = [&](const QJsonObject& def, Handler expected) {
            const auto name = def.value("name").toString();
            if (!pending.contains(name)) return;
            if (expected == Handler::File ? !IIsolatedCommand::IsFileTool(name)
                                          : TicketCapabilities::handler(name) != expected) return;
            pending.remove(name);
            result.add(def);
        };
        // Both routes share this one inspection schema. Only ticket calls bind a workspace.
        addTicket(ReaInspect::Definition(),Handler::Inspect);
        addTicket(IsolatedCommand::Definition(),Handler::Process);
        addTicket(TicketBuildTool::Definition(),Handler::Build);
        for (const auto& def : TicketFileTools::Definitions()) addTicket(def.toObject(),Handler::File);
        Q_ASSERT(pending.isEmpty());
        return result;
    }();
    return tools;
}
}

QJsonArray ToolRunModule::Definitions() const {
    return catalog().definitions;
}

QJsonObject ToolRunModule::LearnableReadControls() const {
    return catalog().learnableReadControls;
}

QString ToolRunModule::Directory(const QString& sessionId) const {
    return QDir(root_).filePath(digest(sessionId));
}

bool ToolRunModule::PrepareReceipts(const QString& projectId, const QString& sessionId, qint64 number,
                                    int revision, QString& error) {
    error.clear();
    if (projectId.isEmpty() || sessionId.isEmpty() || root_.isEmpty() || number < 1 || revision < 1) {
        error = QStringLiteral("缺少本轮工单的回执索引身份。");
        return false;
    }
    auto& records=History(sessionId); // Join the cold load, including interrupted executions.
    const auto data=QFileInfo(root_).absolutePath();
    const auto directory=WorkspaceBinding::ticket(data,projectId,number);
    // A surviving helper may finish after the first cold load. Recheck on
    // the next admission without requiring an additional application restart.
    for (auto& r : records) {
        if (r.status!="unknown" || r.processAction.isEmpty() || r.call.ticketDirectory!=directory ||
            r.call.ticketNumber!=number || r.call.ticketRevision!=revision) continue;
        const auto file=filename(r.call);
        const auto unchanged=[&] {
            QFile original(QDir(Directory(sessionId)).filePath(file));
            return !ProjectFileAccess::isLink(QFileInfo(original)) && original.open(QIODevice::ReadOnly) &&
                ProjectFileAccess::openedWithin(Directory(sessionId),original) &&
                receipts_.matchesIntent(r,file,original.readAll()) && original.error()==QFile::NoError;
        };
        if (!unchanged()) {
            error=QStringLiteral("无法核对中断执行的原始回执。");
            return false;
        }
        const auto checkpoint=[&](const QString& witness) {
            // The guest's only proof lives inside the lease being released.
            // Keep it in the still-unsettled original across another crash.
            auto pending=r;
            pending.processEvidence["processRetirement"]=witness;
            if (!unchanged() || !Save(pending,pending.summary,error)) return false;
            r=std::move(pending);
            return unchanged();
        };
        if (!interruptedProcessRetired(data,r,checkpoint)) {
            if (error.isEmpty()) error=QStringLiteral("上次工单执行尚未确认停止或租约未清理，请稍后重试。");
            return false;
        }
        if (!unchanged()) {
            error=QStringLiteral("回收期间中断执行的原始回执已变化。");
            return false;
        }
        auto settled=r;
        const auto output=settleInterruption(settled);
        settled.summary=receiptSummary(settled,output);
        if (!Save(settled,output,error)) return false;
        r=std::move(settled);
    }
    return receipts_.prepare(data,projectId,sessionId,number,revision,error);
}

bool ToolRunModule::Save(const ProjectToolRecord& r, const QString& output, QString& error,
                         const QJsonObject& details, const ProjectReadTools::ReadPageEvidence& page,
                         QByteArray* recovered, bool* committed) const {
    const auto& c = r.call;
    const QDir dir(Directory(c.sessionId));
    if (!dir.mkpath(".") || ProjectFileAccess::isLink(QFileInfo(dir.path()))) {
        error = QStringLiteral("无法创建本次工具记录目录");
        return false;
    }
    QJsonObject row{{"session", c.sessionId}, {"thread", c.threadId}, {"turn", c.turnId}, {"id", c.callId},
         {"cwd", c.cwd}, {"name", c.name}, {"args", c.arguments}, {"status", r.status},
         {"startedMs", r.startedMs}, {"summary", r.summary}, {"output", output}};
    // Evidence comes from the execution that saw the file bytes and the
    // boundary. A failed or cancelled call cannot attest to a page.
    if (r.status == "completed" && page.returned > 0 && page.returned <= page.requested &&
        !page.version.isEmpty() && c.arguments.contains(page.field) &&
        catalog().learnableReadControls.value(c.name).toObject().value(page.field) == "quantity") {
        row["effectiveReadControls"] = QJsonObject{{page.field,page.requested}};
        row["readPageEvidence"] = QJsonObject{{"version",page.version},{"requested",page.requested},
            {"returned",page.returned},{"outcome",page.returned < page.requested ? "output_limit" : "page_limit"}};
    }
    if (!r.processAction.isEmpty()) {
        row["processAction"] = r.processAction;
        row["processCandidate"] = r.processCandidate;
        if (r.processEvidence.contains("processLease")) row["processLease"]=r.processEvidence["processLease"];
        if (r.processEvidence.contains("processRetirement")) row["processRetirement"]=r.processEvidence["processRetirement"];
        if (r.processEvidence["processSettled"]==true) row["processSettled"]=true;
    }
    if (r.processEvidence.value("started")==false) row["started"] = false;
    if (r.status=="running" && details.contains("publication"))
        row["publication"] = details["publication"];
    if (r.status == "completed" && outputPublication(c))
        row["publicationId"] = publicationId(r,output,c.outputDriveIdentity);
    if (!c.outputDirectory.isEmpty()) row["outputDirectory"] = c.outputDirectory;
    if (!c.rootDriveIdentity.isNull()) row["rootDriveIdentity"] = c.rootDriveIdentity;
    if (!c.outputDriveIdentity.isNull()) row["outputDriveIdentity"] = c.outputDriveIdentity;
    row["verificationOnly"] = c.verificationOnly;
    if (!r.childTest.isEmpty()) {
        row["childTest"] = r.childTest;
        if (details.contains("input_files")) row["input_files"] = details["input_files"];
    }
    if (c.ticketNumber > 0) {
        row["ticketNumber"] = c.ticketNumber;
        row["ticketRevision"] = c.ticketRevision;
        row["workspaceId"] = r.workspaceId;
        if (!c.ticketDirectory.isEmpty()) row["ticketDirectory"] = c.ticketDirectory;
        if (::TicketCapabilities::handler(c.name) == ::TicketCapabilities::Handler::Process && details.value("workspaceChanged").isBool())
            row["workspaceChanged"] = details.value("workspaceChanged");
    }
    // Hash exactly the bytes committed by SaveBytes, including whitespace and
    // version. A second open here would race a later receipt replacement.
    row["version"] = 1;
    const auto bytes = QJsonDocument(row).toJson(QJsonDocument::Indented);
    const auto name = filename(c);
    QString reason;
    if (!AgentApp::StateFile::SaveBytes(dir.filePath(name), bytes, reason)) {
        error = QStringLiteral("无法保存工具回执：") + reason;
        return false;
    }
    if (committed) *committed = true;
    if (recovered) {
        *recovered = bytes;
        return true;
    }
    if (receipts_.update(QFileInfo(root_).absolutePath(),r,name,bytes,error)) return true;
    // Refuse admission when the running intent cannot be published. A durable
    // terminal original remains authoritative even if the manifest is locked.
    // The old digest no longer matches, so readers cannot accept stale proof.
    if (r.status == "running" && !details.contains("publication")) return false;
    qWarning().noquote() << "Tool receipt saved, index repair pending:" << error;
    return true;
}

QList<ProjectToolRecord>& ToolRunModule::History(const QString& sessionId) const {
    auto it = history_.find(sessionId);
    if (it != history_.end()) return it.value();
    // Command replay must observe interrupted publications before admitting a
    // new write. Never treat an incomplete display cache as an empty ledger.
    auto* pending = loading_.value(sessionId);
    return history_.insert(sessionId, pending ? pending->result() : ReadHistory(sessionId)).value();
}

QList<ProjectToolRecord> ToolRunModule::DisplayRecords(const QString& sessionId) {
    if (sessionId.isEmpty()) return {};
    if (history_.contains(sessionId)) return history_.value(sessionId);
    if (!loading_.contains(sessionId)) {
        auto* load = new Load(&loadContext_);
        loading_.insert(sessionId,load);
        QObject::connect(load,&Load::finished,&loadContext_,[this,load,sessionId] {
            loading_.remove(sessionId);
            if (!history_.contains(sessionId)) history_.insert(sessionId,load->result());
            load->deleteLater();
            Notify(sessionId);
        });
        load->setFuture(QtConcurrent::run(&reader_,[this,sessionId]{return ReadHistory(sessionId);}));
    }
    return {};
}

void ToolRunModule::WhenReady(const QString& sessionId, std::function<void()> ready) {
    if (history_.contains(sessionId) || sessionId.isEmpty()) { ready(); return; }
    DisplayRecords(sessionId);
    // DisplayRecords installs the history and notifies listeners first.
    QObject::connect(loading_.value(sessionId), &Load::finished, &loadContext_, std::move(ready));
}

QList<ProjectToolRecord> ToolRunModule::ReadHistory(const QString& sessionId) const {
    QList<ProjectToolRecord> list;
    TicketReceiptIndex::Groups groups;
    const QDir dir(Directory(sessionId));
    const QFileInfo source(dir.path());
    bool complete = !ProjectFileAccess::isLink(source) && (!source.exists() || (source.isDir() && dir.isReadable()));
    static const QRegularExpression receipt(QStringLiteral("^[0-9a-f]{64}\\.json\\z"));
    const auto names = complete ? dir.entryList({"*.json"}, QDir::Files | QDir::Hidden, QDir::NoSort) : QStringList{};
    for (const auto& file : names) {
        if (!receipt.match(file).hasMatch()) continue;
        QFile input(dir.filePath(file));
        QString error;
        if (ProjectFileAccess::isLink(QFileInfo(input)) || !input.open(QIODevice::ReadOnly)
            || !ProjectFileAccess::openedWithin(dir.path(),input)) {
            qWarning() << "Unreadable tool receipt" << file;
            continue;
        }
        auto bytes = input.readAll();
        const auto json = QJsonDocument::fromJson(bytes).object();
        if (input.error() != QFile::NoError || json["version"].toInt() != 1) {
            qWarning() << "Invalid tool receipt" << file;
            continue;
        }
        input.close();
        ProjectToolCall call{json["session"].toString(), json["thread"].toString(), json["turn"].toString(),
            json["id"].toString(), json["cwd"].toString(), json["name"].toString(), json["args"].toObject(),
            json["ticketNumber"].toInteger(), json["ticketRevision"].toInt()};
        call.ticketDirectory = json["ticketDirectory"].toString();
        call.outputDirectory = json["outputDirectory"].toString();
        const auto identity = [&](const QString& field) {
            if (!json.contains(field)) return QString{};
            const auto value = json.value(field).toString();
            return value.isEmpty() ? QStringLiteral("") : value;
        };
        call.rootDriveIdentity = identity("rootDriveIdentity");
        call.outputDriveIdentity = identity("outputDriveIdentity");
        call.verificationOnly = json["verificationOnly"].toBool();
        const auto status = json.value("status").toString();
        // An obsolete receipt remains on disk as a call-ID tombstone.
        // Never recover its pending write, republish it or attest a build.
        if (json.contains("importsVersion") || (call.ticketNumber>0 && (call.ticketDirectory.isEmpty()
            || call.cwd==QDir(call.ticketDirectory).filePath("workspace")))) {
            qWarning() << "Unsupported ticket receipt" << file;
            continue;
        }
        if (call.sessionId != sessionId || call.threadId.isEmpty() || call.turnId.isEmpty() || call.callId.isEmpty()
            || call.cwd.isEmpty() || call.name.isEmpty() || !json["args"].isObject() || filename(call) != file
            || !json["output"].isString() || !json["summary"].isString() || json["startedMs"].toInteger() <= 0
            || (status!="running" && status!="failed" && status!="completed" && status!="unknown" && status!="cancelled")
            || json.contains("processAction") != json.contains("processCandidate")
            || (json.contains("processAction") && (!TicketBuildEvidence::digest(json["processAction"].toString())
                || !TicketBuildEvidence::digest(json["processCandidate"].toString()))))
            continue;
        ProjectToolRecord record{call, json["status"].toString(), json["summary"].toString(),
                                 json["startedMs"].toInteger(), json["workspaceId"].toString()};
        record.childTest = json["childTest"].toObject();
        record.processAction = json["processAction"].toString();
        record.processCandidate = json["processCandidate"].toString();
        if (!record.processAction.isEmpty()) {
            QMutexLocker guard(&actionsMutex_);
            // A cache hit may be superseded by an actual fresh execution.
            // A later restart enumerates receipts in arbitrary order.
            const auto proof = call.name=="ticket_build" && status=="completed"
                ? QJsonDocument::fromJson(json["output"].toString().toUtf8()).object() : QJsonObject{};
            if (proof["reused"]==true && proof["ok"]==true && proof["evidence_kind"]=="prior_success"
                && proof["candidate_version"]==record.processCandidate && !actions_.contains(record.processAction))
                cacheHits_.insert(record.processAction);
            else actions_.insert(record.processAction);
            if (json["workspaceChanged"].isBool() && call.name == "run_isolated_command")
                record.processEvidence = {{"workspaceChanged",json["workspaceChanged"]}};
            if (json["processLease"].isObject()) record.processEvidence["processLease"]=json["processLease"];
            if (json.contains("processRetirement")) record.processEvidence["processRetirement"]=json["processRetirement"];
            if (json["processSettled"]==true) record.processEvidence["processSettled"]=true;
            if (json.contains("processLease") || json.contains("processRetirement") || json.contains("processSettled")) {
                auto lease=json["processLease"].toObject();
                const auto bound=lease.take("binding").toString();
                if (bound!=leaseBinding(record,lease)
#ifdef Q_OS_WIN
                    || ((json.contains("processRetirement") || json["processSettled"]==true)
                        && !IsolatedCommand::guestRetired(lease,json["processRetirement"].toString()))
#endif
                ) {
                    complete=false;
                    record.status="unknown";
                    record.summary=QStringLiteral("进程租约与工单回执不符，已保留原件。");
                    list.append(record);
                    continue;
                }
            }
        }
        if (record.processAction.isEmpty() && IIsolatedCommand::IsProcessTool(call.name) && json.value("started")==false)
            record.processEvidence = {{"started",false}};
        if (record.status == "completed" && requestsOutput(call) && fileEdit(call.name)
            && !validPublicationReceipt(record,json)) {
            record.status = "unknown";
            record.summary = QStringLiteral("无法核实原输出回执。");
        }
        if (record.status == "running") {
            QString output;
            if (fileEdit(call.name)) {
                const auto proof = json.value("publication").toObject();
                if (confirmedPublication(record,proof)) {
                    record.status = "completed";
                    output = proof["output"].toString();
                } else {
                    // Failed/cancelled ticket writes are offered as drafts. Never offer
                    // an interrupted edit for reapplication when its effect is unknown.
                    record.status = "unknown";
                    const QJsonObject body{{"ok",false},{"code","WRITE_OUTCOME_UNKNOWN"},
                        {"path",call.arguments.value("path")},{"message","Interrupted write. Read the current file before editing again."}};
                    output = QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
                }
            } else if (!record.processAction.isEmpty()) {
                record.status = "unknown";
                output = QStringLiteral("命令已获准执行，上次运行中断，结果待核对。");
                if (interruptedProcessRetired(QFileInfo(root_).absolutePath(),record))
                    output=settleInterruption(record);
            } else {
                record.status = "cancelled";
                if (IIsolatedCommand::IsProcessTool(call.name)) record.processEvidence={{"started",false}};
                output = QStringLiteral("上次运行在工具完成前结束");
            }
            record.summary = receiptSummary(record,output);
            if (!Save(record, output, error, {}, {}, &bytes)) {
                qWarning().noquote() << error;
                if (fileEdit(call.name) || !record.processAction.isEmpty()) {
                    record.status = "unknown";
                    record.summary = error;
                    record.processEvidence.remove("processSettled");
                }
                // Save did not replace the original. Keep its actual bytes
                // pinned so a later admission can retry after a sharing lock.
                if (!record.processAction.isEmpty()) TicketReceiptIndex::collect(groups,record,file,bytes);
                list.append(record);
                continue;
            }
        }
        if (call.verificationOnly && call.ticketNumber>0 && call.name=="ticket_build" && record.status=="completed")
            retrySettlement(QFileInfo(root_).absolutePath(),record,json["output"].toString());
        TicketReceiptIndex::collect(groups,record,file,bytes);
        list.append(record);
    }
    receipts_.rebuild(QFileInfo(root_).absolutePath(),sessionId,std::move(groups),complete);
    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) {
        return a.startedMs < b.startedMs || (a.startedMs == b.startedMs && a.call.callId < b.call.callId);
    });
    return list;
}

QList<ProjectToolRecord> ToolRunModule::Records(const QString& sessionId) const {
    return sessionId.isEmpty() ? QList<ProjectToolRecord>{} : History(sessionId);
}

QString ToolRunModule::PreviewRoot(const QString& projectId) const {
    if (!projects_ || projectId.isEmpty() || projects_->ActiveProjectId()!=projectId) return {};
    for (const auto& project : projects_->Projects())
        if (project.id==projectId) return project.path;
    return {};
}

namespace {
bool bindScratch(IProjectModule& projects,AgentProject project,ProjectToolCall& call,QString& error) {
    call.scratchDataDirectory = projects.DataDirectory();
    if (call.scratchDirectory.isEmpty()) {
        call.scratchDirectory = project.outputDirectory;
        call.scratchDriveIdentity = project.driveIdentityFor(call.scratchDirectory);
    }
    if (!call.scratchDirectory.isEmpty()) {
        auto identity = project.driveIdentityFor(call.scratchDirectory);
        const auto configured = project.configuredDirectoryFor(call.scratchDirectory);
        if (identity.isNull() && !configured.isEmpty()) {
            const auto id = project.id;
            if (!projects.BindProjectDirectory(id,configured,project,error)) return false;
            identity = project.driveIdentityFor(call.scratchDirectory);
            if (identity.isNull()) return false;
        }
        if (identity.isNull()) return true; // Explicit per-turn output, verified by CommandScratch.
        if (call.scratchDriveIdentity.isNull() || SessionDirectories::samePath(identity,call.scratchDriveIdentity)) {
            call.scratchDriveIdentity = identity;
            return true;
        }
    }
    error = QStringLiteral("无法确认本次任务的输出目录或驱动器映射。");
    return false;
}
}

void ToolRunModule::InspectLocal(const QString& projectId,const QJsonObject& args,
                                 std::shared_ptr<std::atomic_bool> cancelled,Completion done) {
    if (!done) return;
    AgentProject project;
    QString error;
    const auto root = PreviewRoot(projectId);
    if (root.isEmpty() || !SessionDirectories::boundProject(*projects_,projectId,project,error) || project.path != root) {
        done(false,ReaInspect::failure("INVALID_WORKSPACE",QStringLiteral("请在当前已打开的项目内选择文件。")).text);
        return;
    }
    if (cancelled && cancelled->load()) { done(false,ReaInspect::stopped().text); return; }
    if (previews_.size()>=2) {
        done(false,ReaInspect::failure("REA_BUSY",QStringLiteral("已有分析正在进行，请稍后重试。")).text);
        return;
    }
    ProjectToolCall call;
    if (!bindScratch(*projects_,project,call,error)) {
        done(false,ReaInspect::failure("INVALID_WORKSPACE",error).text);
        return;
    }
    const CommandScratch::Target target{call.scratchDirectory,call.scratchDriveIdentity,call.scratchDataDirectory};
    // A switch away and back between two Update ticks must also retire a preview.
    if (!previewWatch_) previewWatch_ = projects_->Subscribe([this] {
        for (const auto& preview : previews_)
            if (PreviewRoot(preview->projectId)!=preview->root) preview->invalidated.store(true);
    });
    // Manual previews have no session or ticket, and must never enter Schedule/Save.
    auto preview = std::make_shared<Preview>();
    preview->projectId = projectId;
    preview->root = root;
    preview->cancelled = cancelled ? std::move(cancelled) : std::make_shared<std::atomic_bool>(false);
    preview->done = std::move(done);
    preview->result = QtConcurrent::run(&pool_,[preview,args,target,identity=project.rootDriveIdentity] {
        return ReaInspect::Execute(preview->root,args,[&] {
            return preview->cancelled->load() || preview->invalidated.load();
        },identity,target);
    });
    previews_.append(preview);
}

// Freeze registered drive identities before scheduling. An explicit output
// destination outside the registered volumes is pinned for this operation.
bool ToolRunModule::BindProjectDrive(ProjectToolCall& call, QString& error) const {
    const bool needsScratch = IIsolatedCommand::IsInspection(call.name) || IIsolatedCommand::IsProcessTool(call.name)
        || call.name == "export_command" || call.name == "run_project_command";
    const auto* roster = dynamic_cast<const ISessionRoster*>(sessions_);
    if (!roster || call.cwd.isEmpty() || QDir::cleanPath(call.cwd) != call.cwd || call.cwd.startsWith("//")) {
        error = QStringLiteral("无法确认项目工作目录。");
        return false;
    }
    for (const auto& entry : projects_->Projects()) {
        const auto owner = roster->FindSession(entry.id,call.sessionId);
        if (!owner) continue;
        if (!ProjectFileAccess::within(entry.path,call.cwd) &&
            (call.ticketNumber || !owner->parentSessionId.isEmpty() || !entry.additionalDirectories.contains(call.cwd))) break;
        if (call.ticketNumber && call.cwd != entry.path) break;
        AgentProject project;
        if (!SessionDirectories::boundProject(*projects_,entry.id,project,error)) return false;
        const auto expected = project.driveIdentityFor(call.cwd);
        if (project.path != entry.path || expected.isNull() || (!call.rootDriveIdentity.isNull()
            && !SessionDirectories::samePath(call.rootDriveIdentity,expected))) break;
        call.rootDriveIdentity = expected;
        if (!call.outputDirectory.isEmpty()) {
            auto output = project.driveIdentityFor(call.outputDirectory);
            const auto configured = project.configuredDirectoryFor(call.outputDirectory);
            if (output.isNull() && !configured.isEmpty()) {
                if (!projects_->BindProjectDirectory(entry.id,configured,project,error)) return false;
                output = project.driveIdentityFor(call.outputDirectory);
                if (output.isNull()) break;
            }
            if (!output.isNull()) {
                if (!call.outputDriveIdentity.isNull() && !SessionDirectories::samePath(call.outputDriveIdentity,output)) break;
                call.outputDriveIdentity = output;
            }
        }
        return !needsScratch || bindScratch(*projects_,project,call,error);
    }
    error = QStringLiteral("无法确认工具所属的项目目录或驱动器映射。");
    return false;
}

void ToolRunModule::Execute(const ProjectToolCall& request, Completion completion) {
    auto call = request;
    // Check before root is consumed and before an old receipt can be replayed.
    if (call.ticketNumber || call.ticketRevision || !call.ticketDirectory.isEmpty() || IIsolatedCommand::IsTicketOnly(call.name)) {
        if (completion) completion(false,QStringLiteral("工单工具必须通过已绑定的工单工作区执行。"));
        return;
    }
    if (call.verificationOnly && (requestsOutput(call) || !IsProjectRead(call.name)))
        return denyVerification(completion);
    if (requestsOutput(call) && !outputCreation(call)) return denyOutput(call,completion);
    QString error;
    if (projects_ && !BindProjectDrive(call,error)) {
        if (completion) completion(false,error);
        return;
    }
    if (call.name=="run_project_command")
        return Schedule(call,std::move(completion),{},{},{},[call](const auto& flag,const auto& reserve) {
            return IsolatedCommand::Execute(call, {"."}, {}, flag,nullptr,false,reserve);
        });
    Schedule(call, std::move(completion), [call](const std::atomic_bool& flag) {
        if (call.name=="export_command") return IsolatedCommand::Export(call,flag);
        if (IIsolatedCommand::IsInspection(call.name)) return ReaInspect::Execute(call,flag);
        auto args = call.arguments;
        args.remove("root");
        return ProjectReadTools::Execute(call.cwd, call.name, args, flag, false, call.outputDirectory,
                                         call.cancelled.get(),call.rootDriveIdentity,nullptr,call.outputDriveIdentity);
    });
}

void ToolRunModule::ExecuteChildTest(const ProjectToolCall& request, const ChildTest& binding, Completion done) {
    auto call = request;
    if (!done) return;
    const auto* roster = dynamic_cast<const ISessionRoster*>(sessions_);
    if (!roster || !tasks_ || !runs_ || !projects_ || !call.verificationOnly ||
        ::TicketCapabilities::handler(call.name) != ::TicketCapabilities::Handler::Build ||
        !TicketBuildTool::IsTest(call.arguments) || call.ticketNumber || call.ticketRevision ||
        !call.ticketDirectory.isEmpty() || requestsOutput(call) || binding.scope.isEmpty() ||
        binding.projectId.isEmpty() || binding.taskId.isEmpty() || binding.runId.isEmpty())
        return denyVerification(done);
    const auto owner = roster->FindSession(binding.projectId,call.sessionId);
    const auto tasks = tasks_->Records(call.sessionId);
    const auto runs = runs_->Records(call.sessionId);
    const auto task = std::find_if(tasks.crbegin(),tasks.crend(),[&](const auto& t){ return t.id == binding.taskId; });
    const auto run = std::find_if(runs.crbegin(),runs.crend(),[&](const auto& r){ return r.id == binding.runId; });
    if (!owner || owner->relativeDirectories != binding.scope || owner->threadId.isEmpty() ||
        task == tasks.crend() || task->sessionId != call.sessionId || task->spec.kind != "test" ||
        !task->spec.verificationOnly || task->parentThreadId != owner->threadId || task->parentTurnId.isEmpty() ||
        run == runs.crend() || run->sessionId != call.sessionId || run->taskId != task->id ||
        run->parentThreadId != owner->threadId || run->threadId == owner->threadId || run->status != "running" ||
        run->threadId != call.threadId || run->turnId != call.turnId ||
        sessions_->CollaborationTurn(call.sessionId,task->parentTurnId).number != 0) {
        done(false,QStringLiteral("临时测试任务、父子执行身份或职责范围已变化。"));
        return;
    }
    AgentProject project;
    QString error;
    if (!SessionDirectories::boundProject(*projects_,binding.projectId,project,error) || project.path != call.cwd ||
        (!call.rootDriveIdentity.isNull() && !SessionDirectories::samePath(call.rootDriveIdentity,project.rootDriveIdentity)) ||
        SessionDirectories::resolve(project,binding.scope,error).value(0) != task->cwd) {
        done(false,QStringLiteral("无法核对临时测试所绑定的项目与职责目录。"));
        return;
    }
    if (!bindScratch(*projects_,project,call,error)) {
        done(false,error);
        return;
    }
    call.rootDriveIdentity = project.rootDriveIdentity;
    const auto execution = WorkflowRules::detail::fingerprint({call.sessionId,call.threadId,call.turnId,call.callId});
    const QJsonObject identity{{"project",binding.projectId},{"taskId",task->id},{"runId",run->id},
        {"parentThread",task->parentThreadId},{"parentTurn",task->parentTurnId},{"scope",QJsonArray::fromStringList(binding.scope)},
        {"_host_execution",execution}};
    Schedule(call,std::move(done),{},identity,{},[call,scope=binding.scope,grant=IsolatedCommand::ChildTestGrant(execution)]
             (const auto& flag,const auto& reserve) {
        return IsolatedCommand::Execute(call,scope,{},flag,&grant,false,reserve);
    });
}

void ToolRunModule::ScheduleTicketOutput(ProjectToolCall call, const QStringList& writable, const AgentProject& project,
                                         const AgentCollaborationWork& turn, const QMap<qint64,CollaborationRequest>& ledger,
                                         const ISessionRoster& roster, Completion completion) {
    const auto order = ledger.constFind(call.ticketNumber);
    const auto owner = roster.FindSession(project.id,call.sessionId);
    const auto drive = project.driveIdentityFor(project.outputDirectory);
    if (!TicketFileTools::outputRequest(call) || order == ledger.cend() || order->number != call.ticketNumber
        || order->projectId != project.id || order->responderId != call.sessionId || order->revision != call.ticketRevision
        || order->workflow.value("verificationOnly") != false || !WorkflowRules::checkTool(order->workflow,call.name).isEmpty()
        || !owner || owner->threadId != call.threadId || owner->relativeDirectories != writable
        || turn.kind != "execute" || turn.phase != "running" || turn.userStopped || turn.turnId != call.turnId
        || turn.number != call.ticketNumber || turn.revision != call.ticketRevision
        || call.ticketDirectory != WorkspaceBinding::ticket(QFileInfo(root_).absolutePath(),project.id,call.ticketNumber)
        || call.cwd != project.path || call.outputDirectory != project.outputDirectory
        || project.rootDriveIdentity.isNull() || drive.isNull()
        || (!call.rootDriveIdentity.isNull() && !SessionDirectories::samePath(call.rootDriveIdentity,project.rootDriveIdentity))
        || !SessionDirectories::samePath(call.outputDriveIdentity,drive))
        return denyOutput(call,completion);
    call.rootDriveIdentity = project.rootDriveIdentity;
    call.outputDriveIdentity = drive;
    const auto path = call.arguments.value("path").toString();
    const QStringList paths{path};
    TicketDeliveryScope::Target target;
    QString error;
    if (!TicketDeliveryScope::check(ledger,*order,project,writable,error,&roster,&paths,&target)) {
        completion(false,ProjectEditTools::error("OUT_OF_SCOPE",error,path).text);
        return;
    }
    const auto ticket = QString::number(call.ticketNumber);
    TicketFileTools::Binding binding;
    if (!ProjectOutputPath::isReserved(target.prefix) || !target.matches(path)
        || !binding.load(call,ticket,&writable) || binding.identity["projectId"] != project.id
        || binding.identity["projectRoot"] != project.path)
        return denyOutput(call,completion);
    const TicketFileTools::OutputGrant grant(binding.identity["workspaceId"].toString());
    const auto receipts = Directory(call.sessionId);
    Schedule(call,std::move(completion),[call,writable,ticket,receipts,grant](const std::atomic_bool& flag) {
        return TicketFileTools::Execute(call,writable,ticket,flag,{},receipts,&grant);
    },{},grant.workspaceId);
}

void ToolRunModule::ExecuteIsolated(const ProjectToolCall& request, const QStringList& writable, const QString& ticket, Completion completion) {
    if (!completion) return;
    // A synchronous rejection before Schedule has no durable process row.
    // Let the protocol authenticate it only inside the matching callback.
    QScopedValueRollback<const ProjectToolCall*> admission(checking_, &request);
    if (!IIsolatedCommand::IsTool(request.name)) {
        completion(false,QStringLiteral("未注册的工单工具。"));
        return;
    }
    if (request.ticketNumber < 1 || request.ticketRevision < 1 || ticket != QString::number(request.ticketNumber)
        || request.ticketDirectory.isEmpty()) {
        completion(false,QStringLiteral("隔离工具缺少当前任务的工单号、修订或工作区。"));
        return;
    }
    auto call = request;
    QJsonObject workflow;
    if (collaboration_) {
        // Const access to the shared dispatch map is a keyed lookup, not a scan of the inbox.
        const auto* ledger = dynamic_cast<const IDispatchLedger*>(collaboration_);
        const auto* direct = dynamic_cast<const ISessionWorkflow*>(collaboration_);
        if (!ledger || !direct) {
            completion(false,QStringLiteral("无法核对当前任务的执行授权。"));
            return;
        }
        const auto dispatch = ledger->DispatchSnapshot();
        const auto work = dispatch.value(call.ticketNumber);
        if (work.number) {
            if (work.responderId != call.sessionId || work.revision != call.ticketRevision ||
                (work.status != "accepted" && work.status != "returned") ||
                call.ticketDirectory != WorkspaceBinding::ticket(projects_->DataDirectory(),work.projectId,work.number)) {
                completion(false,QStringLiteral("工单执行身份、修订或工作区已变化。"));
                return;
            }
            workflow = work.workflow;
            if (requestsOutput(call)) {
                const auto* roster = dynamic_cast<const ISessionRoster*>(sessions_);
                AgentProject project;
                QString error;
                if (!roster || !TicketFileTools::outputRequest(call) ||
                    !SessionDirectories::boundProject(*projects_,work.projectId,project,error))
                    return denyOutput(call,completion);
                const auto identity = sessions_->CollaborationTurn(call.sessionId,call.turnId);
                if (identity.number != work.number || identity.revision != work.revision || identity.kind != "execute"
                    || identity.turnId != call.turnId) return denyOutput(call,completion);
                for (const auto& turn : sessions_->CollaborationWork(call.sessionId))
                    if (turn.number == work.number && turn.turnId == call.turnId)
                        return ScheduleTicketOutput(call,writable,project,turn,dispatch,*roster,std::move(completion));
                return denyOutput(call,completion);
            }
        } else {
            workflow = direct->SessionProgress(call.sessionId);
            if (call.ticketRevision != 1 || workflow.isEmpty() || workflow["completed"].toBool()) {
                completion(false,QStringLiteral("无法确认当前会话任务的执行范围。"));
                return;
            }
        }
        if (!workflow.value("verificationOnly").isBool()) {
            completion(false,QStringLiteral("缺少本次工作流的授权范围。"));
            return;
        }
        call.verificationOnly = call.verificationOnly || WorkflowRules::verificationOnly(workflow);
    }
    if (call.verificationOnly) {
        workflow["verificationOnly"] = true;
        if (!WorkflowRules::checkTool(workflow,call.name).isEmpty() ||
            (::TicketCapabilities::handler(call.name) == ::TicketCapabilities::Handler::Build && !TicketBuildTool::IsTest(call.arguments)) ||
            (call.name == "ticket_checkpoint" && call.arguments["next"] == "change"))
            return denyVerification(completion);
    }
    if (requestsOutput(call)) return denyOutput(call,completion);
    QString driveError;
    if (projects_ && !BindProjectDrive(call,driveError)) {
        completion(false,driveError);
        return;
    }
    checking_ = nullptr;
    QStringList readReceipts;
    if (call.name == "ticket_apply_patch" && (call.arguments.contains("start_line") || call.arguments.contains("draft_id"))) {
        const QDir directory(Directory(call.sessionId));
        const auto& history = History(call.sessionId);
        for (auto it = history.crbegin(); it != history.crend(); ++it) {
            const auto& prior = it->call;
            if (it->status == "completed" && prior.name == "ticket_read_file" && prior.threadId == call.threadId
                && prior.cwd == call.cwd && prior.rootDriveIdentity == call.rootDriveIdentity
                && prior.ticketNumber == call.ticketNumber && prior.ticketRevision == call.ticketRevision
                && prior.arguments.value("path") == call.arguments.value("path"))
                readReceipts.append(directory.filePath(filename(prior)));
        }
    }
    const auto receiptDirectory = Directory(call.sessionId);
    const bool contracted = WorkflowRules::requiresBuild(workflow);
    if (IIsolatedCommand::IsProcessTool(call.name))
        return Schedule(call,std::move(completion),{},{},{},[call,writable,ticket,contracted](const auto& flag,const auto& reserve) {
            return IsolatedCommand::Execute(call,writable,ticket,flag,nullptr,contracted,reserve);
        });
    Schedule(call, std::move(completion), [call,writable,ticket,readReceipts,receiptDirectory](const std::atomic_bool& flag) {
        return TicketFileTools::Execute(call, writable, ticket, flag, readReceipts, receiptDirectory);
    });
}

QJsonObject ToolRunModule::ProcessEvidence(const ProjectToolCall& call) const {
    if (!IIsolatedCommand::IsProcessTool(call.name) || call.sessionId.isEmpty()) return {};
    if (checking_ && sameCall(*checking_,call) && checking_->name==call.name && checking_->arguments==call.arguments
        && checking_->ticketNumber==call.ticketNumber && checking_->ticketRevision==call.ticketRevision
        && checking_->ticketDirectory==call.ticketDirectory && checking_->cwd==call.cwd)
        return {{"started",false}};
    const auto& rows = History(call.sessionId);
    const auto pos = positions_.value(call.sessionId).value(filename(call),-1);
    if (pos<0 || pos>=rows.size()) return {};
    const auto& record = rows.at(pos);
    const auto& c = record.call;
    if (!sameCall(c,call) || c.name != call.name || c.arguments != call.arguments ||
        c.ticketNumber != call.ticketNumber || c.ticketRevision != call.ticketRevision ||
        c.ticketDirectory != call.ticketDirectory || c.cwd != call.cwd ||
        (record.status != "completed" && record.status != "failed" && record.status != "cancelled")) return {};
    return record.processEvidence;
}

void ToolRunModule::Schedule(const ProjectToolCall& call, Completion completion,
                            std::function<ProjectReadTools::Result(const std::atomic_bool&)> operation,
                            const QJsonObject& childTest, const QString& expectedWorkspace, Process process) {
    if (!completion) return;
    if (IIsolatedCommand::IsInspection(call.name) && ReaInspect::rpcStopped(call)) {
        completion(false,ReaInspect::stopped().text);
        return;
    }
    if (call.sessionId.isEmpty() || call.threadId.isEmpty() || call.turnId.isEmpty() ||
        call.callId.isEmpty() || call.cwd.isEmpty()) {
        completion(false, QStringLiteral("项目工具请求缺少会话或工作区"));
        return;
    }
    auto& records = History(call.sessionId);
    auto& positions = positions_[call.sessionId];
    if (positions.size() != records.size()) {
        positions.clear();
        for (qsizetype i=0;i<records.size();++i) positions.insert(filename(records.at(i).call),i);
    }
    const auto name = filename(call);
    const auto index = positions.value(name,-1);
    const QFileInfo original(QDir(Directory(call.sessionId)).filePath(name));
    if (index>=0) {
        const auto& r = records.at(index);
        if (!sameCall(r.call,call)) {
            completion(false,QStringLiteral("工具调用身份冲突，未执行。"));
            return;
        }
        if (r.call.name != call.name || r.call.arguments != call.arguments || r.call.cwd != call.cwd ||
            r.call.outputDirectory != call.outputDirectory || r.call.ticketDirectory != call.ticketDirectory ||
            r.call.rootDriveIdentity != call.rootDriveIdentity ||
            r.call.outputDriveIdentity != call.outputDriveIdentity ||
            r.call.outputDriveIdentity.isNull() != call.outputDriveIdentity.isNull() ||
            r.call.verificationOnly != call.verificationOnly || r.childTest != childTest ||
            (!expectedWorkspace.isEmpty() && r.workspaceId != expectedWorkspace) ||
            r.call.ticketNumber != call.ticketNumber || r.call.ticketRevision != call.ticketRevision) {
            completion(false, QStringLiteral("重复调用的参数与原记录不符"));
            return;
        }
        if (call.ticketNumber > 0 && (r.status == "running" || r.status == "completed")) {
            TicketFileTools::Binding binding;
            if (!binding.load(call,QString::number(call.ticketNumber)) || binding.identity["workspaceId"] != r.workspaceId) {
                completion(false, QStringLiteral("工单工作区已变化，不能复用原工具回执。"));
                return;
            }
        }
        for (const auto& job : jobs_) {
            if (sameCall(job->record.call, call)) {
                job->callbacks.append(std::move(completion));
                return;
            }
        }
        QJsonObject prior;
        QString error;
        if (ProjectFileAccess::isLink(original) || !AgentApp::StateFile::Load(original.filePath(), prior, error)
            || prior.contains("importsVersion") || prior["session"]!=call.sessionId || prior["thread"]!=call.threadId || prior["turn"]!=call.turnId
            || prior["id"]!=call.callId || prior["name"]!=call.name || prior["args"]!=call.arguments
            || prior["cwd"]!=call.cwd || prior["status"]!=r.status || prior.value("outputDirectory").toString()!=call.outputDirectory
            || prior.value("rootDriveIdentity").toString()!=call.rootDriveIdentity
            || prior.value("outputDriveIdentity").toString()!=call.outputDriveIdentity
            || prior.contains("outputDriveIdentity") != !call.outputDriveIdentity.isNull()
            || prior.value("ticketNumber").toInteger()!=call.ticketNumber || prior.value("ticketRevision").toInt()!=call.ticketRevision
            || prior.value("ticketDirectory").toString()!=call.ticketDirectory || prior.value("workspaceId").toString()!=r.workspaceId
            || prior.value("processAction").toString()!=r.processAction || prior.value("processCandidate").toString()!=r.processCandidate
            || prior.value("startedMs").toInteger()!=r.startedMs || prior.value("summary")!=r.summary || !prior.value("output").isString()) {
            if (r.status=="completed") {
                const auto failed = ProjectEditTools::error("RECEIPT_UNVERIFIED",
                    QStringLiteral("无法核对原工具回执，结果待核对，未重复执行。"),{}).text;
                auto& item = records[index];
                item.status = "unknown";
                item.summary = failed;
                Notify(call.sessionId);
                completion(false,failed);
            } else completion(false,r.summary.isEmpty() ? QStringLiteral("无法恢复已执行的工具结果") : r.summary);
            return;
        }
        if (r.status == "completed" && outputCreation(call) && !validPublicationReceipt(r,prior)) {
            completion(false,QStringLiteral("原输出记录已变化，不能复用。"));
            return;
        }
        if (!expectedWorkspace.isEmpty() && r.status == "completed") {
            if (prior["workspaceId"] != expectedWorkspace || prior["args"] != call.arguments ||
                prior["output"] != r.summary || prior["summary"] != r.summary) {
                completion(false,QStringLiteral("原工单输出记录已变化，不能复用。"));
                return;
            }
            if (ticketPublication(call)) {
                // Recheck the exact published bytes on a worker. Never execute the
                // creation again or turn a changed file into a failed-write draft.
                auto job = std::make_shared<Job>();
                job->record = r;
                job->record.call = call;
                job->replay = true;
                job->callbacks.append(std::move(completion));
                job->cancelled = std::make_shared<std::atomic_bool>(false);
                const QJsonObject proof{{"id",prior["publicationId"]},{"output",r.summary},{"drive",call.outputDriveIdentity}};
                job->result = QtConcurrent::run(&pool_,[record=job->record,proof,stop=job->cancelled] {
                    const auto cancelled = [&] {
                        return stop->load() || (record.call.cancelled && record.call.cancelled->load());
                    };
                    if (!cancelled()) {
                        if (!confirmedPublication(record,proof))
                            return ProjectEditTools::error("OUTPUT_CHANGED",QStringLiteral("无法核实原交付文件，未重复写入。"),
                                                           record.call.arguments["path"].toString());
                        if (!cancelled()) return ProjectReadTools::Result{true,record.summary};
                    }
                    return ProjectReadTools::Result{false,QStringLiteral("已取消工单输出核验。")};
                });
                jobs_.append(job);
                return;
            }
        }
        if (call.verificationOnly && ::TicketCapabilities::handler(call.name) == ::TicketCapabilities::Handler::Build
            && r.status == "completed") {
            const auto proof = QJsonDocument::fromJson(prior["output"].toString().toUtf8()).object();
            if (prior["verificationOnly"] != true || proof["source_read_only"] != true ||
                (!childTest.isEmpty() && (prior["childTest"] != childTest || prior["input_files"].toObject().isEmpty())) ||
                !WorkflowRules::detail::sameTarget(proof,call.arguments) || !WorkflowRules::detail::fresh(proof,call.callId,true)) {
                completion(false,QStringLiteral("原回执无法证明此目标已在只读副本中完成测试。"));
                return;
            }
        }
        if (call.verificationOnly && call.ticketNumber>0 && call.name=="ticket_build" && r.status=="completed")
            retrySettlement(QFileInfo(root_).absolutePath(),r,prior["output"].toString());
        completion(r.status == "completed", prior["output"].toString());
        return;
    }

    // A hashed filename already occupies this native identity even if the
    // file is truncated, unreadable, a link, or belongs to another call.
    if (original.exists() || ProjectFileAccess::isLink(original) ||
        ProjectFileAccess::isLink(QFileInfo(original.absolutePath()))) {
        const auto result = ProjectEditTools::error("RECEIPT_UNVERIFIED",
            QStringLiteral("原工具回执损坏或身份不符，结果待核对，未重复执行。"),{});
        positions.insert(name,records.size());
        records.append({call,"unknown",result.text,QDateTime::currentMSecsSinceEpoch()});
        Notify(call.sessionId);
        completion(false,result.text);
        return;
    }

    if (process && call.ticketNumber>0) {
        for (const auto& prior : std::as_const(records)) {
            if (prior.status=="unknown" && !prior.processAction.isEmpty() &&
                prior.call.ticketDirectory==call.ticketDirectory && prior.call.ticketRevision==call.ticketRevision) {
                QScopedValueRollback<const ProjectToolCall*> admission(checking_,&call);
                completion(false,ProjectEditTools::error("PROCESS_UNCONFIRMED",
                    QStringLiteral("上次执行尚未核实退场，本次未启动。"),{}).text);
                return;
            }
        }
    }
    auto job = std::make_shared<Job>();
    job->record = {call, "running", {}, QDateTime::currentMSecsSinceEpoch()};
    job->record.childTest = childTest;
    captureWorkspace(job->record);
    if (!expectedWorkspace.isEmpty() && job->record.workspaceId != expectedWorkspace)
        return denyOutput(call,completion);
    QString error;
    positions.insert(name,records.size());
    bool committed = false;
    if (!Save(job->record, {}, error, {}, {}, nullptr, &committed)) {
        // If the intent made it to disk but the index did not, retire that
        // exact intent before replying. No worker has seen this request.
        job->record.status = "failed";
        error = ProjectEditTools::error("NOT_STARTED",
            QStringLiteral("未登记本次调用，工具未启动。") + error,{}).text;
        job->record.summary = receiptSummary(job->record,error);
        if (process) job->record.processEvidence = {{"started",false}};
        QString failure;
        if (committed && !Save(job->record,error,failure))
            qWarning().noquote() << "Could not retire unadmitted intent" << failure;
        records.append(job->record);
        Notify(call.sessionId);
        completion(false, error);
        return;
    }
    job->callbacks.append(std::move(completion));
    // Native serverRequest/resolved may cancel just one parallel read. Its
    // worker must see the signal without cancelling the entire parent turn.
    // File workers consume one flag regardless of scheduling group. Inspections
    // observe both flags independently.
    const auto kind = ::TicketCapabilities::handler(call.name);
    const bool read = kind == ::TicketCapabilities::Handler::File
        || (IsProjectRead(call.name) && !::TicketCapabilities::isInspection(kind));
    job->cancelled = (read || (call.name == "create_file" && !call.outputDirectory.isEmpty())) && call.cancelled
        ? call.cancelled : std::make_shared<std::atomic_bool>(false);
    records.append(job->record);
    jobs_.append(job);
    job->result = QtConcurrent::run(&pool_, [this,operation=std::move(operation),process=std::move(process),
                                           job,flag=job->cancelled,record=job->record] {
        if (process) {
            const auto reserve = [&](QJsonObject target,IsolatedCommand::Reservation stage,QString& error) {
                const bool fresh = target.take("fresh").toBool();
                auto lease=target.take("lease").toObject();
                const auto witness=target.take("retirement").toString();
                const auto& c = record.call;
                const auto key = WorkflowRules::detail::fingerprint({c.sessionId,c.threadId,c.turnId,c.ticketNumber,
                    c.ticketRevision,record.workspaceId,c.cwd,c.rootDriveIdentity,c.name,c.verificationOnly,target});
                const auto withdraw = [&] {
                    // The owner has not sent G. Remove the durable reservation
                    // before returning to the host's asynchronous Finish pass.
                    auto unstarted = record;
                    unstarted.processEvidence = {{"started",false}};
                    QString failure;
                    if (!Save(unstarted,{},failure)) qWarning().noquote() << failure;
                    QMutexLocker lock(&actionsMutex_);
                    actions_.remove(key);
                    job->reservation.clear();
                    job->candidate.clear();
                    job->lease={};
                };
                if (stage == IsolatedCommand::Reservation::Withdraw) {
                    if (job->reservation != key) return false;
                    withdraw();
                    return true;
                }
                if (stage == IsolatedCommand::Reservation::Retire) {
#ifdef Q_OS_WIN
                    if (job->reservation!=key || !IsolatedCommand::guestRetired(job->lease,witness)) return false;
                    auto pending=record;
                    pending.processAction=key;
                    pending.processCandidate=job->candidate;
                    pending.processEvidence={{"processLease",job->lease},{"processRetirement",witness}};
                    if (!Save(pending,{},error)) return false;
                    job->retirement=witness;
                    return true;
#else
                    Q_UNUSED(witness)
                    return false;
#endif
                }
                {
                    QMutexLocker lock(&actionsMutex_);
                    if (actions_.contains(key) || (!fresh && cacheHits_.contains(key))) {
                        error = ProjectEditTools::error("DUPLICATE_ACTION",
                            QStringLiteral("同一回合已提交此命令或构建，请核对原回执；源码变更后才可复验。"),{}).text;
                        return false;
                    }
                    if (stage == IsolatedCommand::Reservation::Check) return true;
                    actions_.insert(key);
                }
                auto pending = record;
                pending.processAction = key;
                pending.processCandidate = target["candidate"].toString();
                if (!lease.isEmpty()) {
                    lease["binding"]=leaseBinding(pending,lease);
                    pending.processEvidence["processLease"]=lease;
                }
                if (!Save(pending,{},error)) {
                    withdraw();
                    return false;
                }
                job->reservation = key;
                job->candidate = pending.processCandidate;
                job->lease=lease;
                return true;
            };
            return process(*flag,reserve);
        }
        const auto result = operation(*flag);
        if (result.success && fileEdit(record.call.name)) {
            // Leave the host's running state in place until Finish. The atomic
            // receipt now also survives loss of the process before Update/Release.
            const auto& destination = result.publicationDriveIdentity;
            QJsonObject proof{{"id",publicationId(record,result.text,destination)},{"output",result.text}};
            if (!destination.isEmpty()) proof["drive"] = destination;
            QString failure;
            if (!Save(record,{},failure,{{"publication",proof}})) qWarning().noquote() << failure;
        }
        return result;
    });
    Notify(call.sessionId);
}

void ToolRunModule::Cancel(const QString& sessionId, const QString& turnId) {
    for (const auto& job : jobs_) {
        const auto& c = job->record.call;
        if (c.sessionId == sessionId && (turnId.isEmpty() || c.turnId == turnId)) job->cancelled->store(true);
    }
}

void ToolRunModule::Finish(const std::shared_ptr<Job>& job, bool shuttingDown) {
    auto& r = job->record;
    const auto& call = r.call;
    const auto result = job->result.result();
    if (job->replay) {
        jobs_.removeOne(job);
        // The worker has settled cancellation and rechecked the publication.
        // A later stop cannot change that result or trigger another write.
        if (!shuttingDown)
            for (const auto& done : job->callbacks) done(result.success,result.text);
        return;
    }
    r.processAction = job->reservation;
    r.processCandidate = job->candidate;
    const bool edit = fileEdit(call.name);
    QString output;
    QJsonObject details;
    bool success = false;
    // File tools check cancellation immediately before publishing. A later stop
    // (including Release before the next Update) cannot turn a saved edit into a draft.
    const auto kind = ::TicketCapabilities::handler(call.name);
    const bool inspection = ::TicketCapabilities::isInspection(kind);
    const bool rpcCancelled = (inspection || edit || (kind == ::TicketCapabilities::Handler::Stage && !call.outputDirectory.isEmpty())
        || call.name=="run_project_command" ||
        ::TicketCapabilities::isProcess(kind)) && call.cancelled && call.cancelled->load();
    if (result.details["code"]=="PROCESS_STOP_FAILED" || (edit && result.publicationUnverified)) {
        r.status = "unknown";
        if (!job->lease.isEmpty()) r.processEvidence["processLease"]=job->lease;
        output = result.text;
    } else if ((job->cancelled->load() || rpcCancelled) && !(edit && result.success)) {
        r.status = "cancelled";
        if (call.name=="export_command") {
            output = ProjectEditTools::error("CANCELLED",QStringLiteral("已停止本次命令导出。"),
                                             call.arguments.value("path").toString()).text;
        } else output = inspection ? ReaInspect::stopped().text : QStringLiteral("已停止本次项目工具调用");
    } else {
        success = result.success;
        output = result.text;
        details = result.details;
        r.status = success ? "completed" : "failed";
    }
    const auto bodyField = call.name == "ticket_create_file" ? "content" : "new_text";
    if (!success && !result.publicationUnverified && !r.workspaceId.isEmpty() && IIsolatedCommand::IsFileEdit(call.name)
        && call.arguments[bodyField].isString()) {
        auto failure = QJsonDocument::fromJson(output.toUtf8()).object();
        if (failure.isEmpty()) failure["message"] = output;
        failure["ok"] = false;
        failure["draft_id"] = QFileInfo(filename(call)).completeBaseName();
        failure["recovery"] = "The host retained your exact text. Use this draft_id instead of retyping it, with the current path and expected_version.";
        output = QString::fromUtf8(QJsonDocument(failure).toJson(QJsonDocument::Compact));
    }
    r.summary = receiptSummary(r,output);
    QString error;
    if (!success && ::TicketCapabilities::isProcess(kind) && r.processAction.isEmpty() && r.status!="unknown")
        r.processEvidence = {{"started",false}};
    if (call.name == "run_isolated_command" && details.value("workspaceChanged").isBool())
        r.processEvidence = {{"workspaceChanged",details["workspaceChanged"]}};
    if (!Save(r, output, error, details, result.page)) {
        qWarning().noquote() << error;
        success = false;
        r.status = job->lease.isEmpty() ? "failed" : "unknown";
        if (!job->lease.isEmpty()) r.processEvidence={{"processLease",job->lease}};
        r.summary = output = error;
        if (!job->retirement.isEmpty()) r.processEvidence["processRetirement"]=job->retirement;
    } else if (success && kind == ::TicketCapabilities::Handler::Build) {
        // The terminal receipt may already be on a sealed page. Settlement
        // only updates the independent barrier, never the durable result.
        if (call.verificationOnly && call.ticketNumber > 0 &&
            !TicketBuildEvidence::setPending(call,r.workspaceId,false,error))
            qWarning().noquote() << "Verification settlement pending" << error;
        if (details.value("reused")==true && !r.processAction.isEmpty()) {
            QMutexLocker lock(&actionsMutex_);
            actions_.remove(r.processAction);
            cacheHits_.insert(r.processAction);
        }
    }
    auto& records = history_[r.call.sessionId];
    const auto pos = positions_.value(r.call.sessionId).value(filename(call),-1);
    if (pos>=0 && pos<records.size() && sameCall(records.at(pos).call,r.call)) records[pos] = r;
    jobs_.removeOne(job);
    if (!shuttingDown) {
        Notify(r.call.sessionId);
        for (const auto& reply : job->callbacks) reply(success, output);
    }
}

void ToolRunModule::Update(AgentApp::AgentModuleApi*) {
    const auto previews = previews_;
    for (const auto& preview : previews) {
        if (!preview->result.isFinished() || !previews_.removeOne(preview)) continue;
        const bool current = !preview->invalidated.load() && PreviewRoot(preview->projectId)==preview->root;
        const auto worker = preview->result.result();
        const auto result = worker.details["code"] == "PROCESS_STOP_FAILED" ? worker
                          : !current ? ReaInspect::failure("INVALID_WORKSPACE",QStringLiteral("当前项目已变化，已停止分析。"))
                          : preview->cancelled->load() ? ReaInspect::stopped() : worker;
        preview->done(result.success,result.text);
    }
    const auto snapshot = jobs_;
    for (const auto& job : snapshot) {
        if (job->result.isFinished()) Finish(job, false);
    }
}

quint64 ToolRunModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ToolRunModule::Notify(const QString& id) {
    const auto tokens = listeners_.keys();
    for (const auto token : tokens) {
        const auto fn = listeners_.value(token);
        if (fn) fn(id);
    }
}

void ToolRunModule::Release(AgentApp::AgentModuleApi*) {
    listeners_.clear();
    if (projects_ && previewWatch_) projects_->Unsubscribe(previewWatch_);
    previewWatch_ = 0;
    for (const auto& preview : previews_) preview->invalidated.store(true);
    const auto pending = jobs_;
    for (const auto& job : pending) job->cancelled->store(true);
    pool_.waitForDone();
    previews_.clear();
    reader_.waitForDone();
    qDeleteAll(loading_);
    loading_.clear();
    for (const auto& job : pending) Finish(job, true);
    history_.clear();
    positions_.clear();
    actions_.clear();
    cacheHits_.clear();
    receipts_.clear();
    collaboration_ = nullptr;
    tasks_ = nullptr;
    runs_ = nullptr;
    sessions_ = nullptr;
    projects_ = nullptr;
}

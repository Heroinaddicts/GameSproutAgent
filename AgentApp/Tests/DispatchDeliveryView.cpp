#include "IAgentHistory.h"
#include "IChangeSetModule.h"
#include "ICollaborationModule.h"
#include "IDispatchWorkspace.h"
#include "IToolRunModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectRequirements.h"
#include "IProjectSetup.h"
#include "ISessionModule.h"
#include "../Modules/Shared/TicketDeliveryScope.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>
#include <algorithm>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

// Drive the real session module. The offline provider supplies only model output.
class DispatchDeliveryView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ICollaborationModule* tickets_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    IAgentHistory* history_ = nullptr;
    IProjectRequirements* requirements_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    const QString probeId_ = qEnvironmentVariable("AGENT_VERIFY_PUBLICATION");
    QString probePath_, probeFile_, priorTurn_;
    const QByteArray bindingHash_ = qgetenv("AGENT_AUDIT_BINDING_SHA256");
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QString main_, worker_, publisher_;
    quint64 toolSubscription_ = 0;
    QSet<QString> batchStarts_;
    bool overlappingCalls_ = false;
    bool rejectedSubstitutes_ = false;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!probeId_.isEmpty() && (bindingHash_.isEmpty() ||
            !QRegularExpression("^[0-9a-f]{32}$").match(probeId_).hasMatch())) return false;
        if (!AgentGetModule(api, tools_, ToolRunModule)) return false;
        if (!bindingHash_.isEmpty()) {
            const auto program = QCoreApplication::instance()->property("agentapp.codexProgram").toString();
            if (pass_ != "audit" || program.isEmpty() ||
                program != QDir::fromNativeSeparators(qEnvironmentVariable("AGENTAPP_CODEX_EXE")) ||
                !AgentGetModule(api, execution_, ProjectExecutionModule)) return false;
        }
        history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
        requirements_ = api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
        return history_ && requirements_ && AgentGetModule(api, sessions_, SessionModule) &&
            AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, tickets_, CollaborationModule) &&
            AgentGetModule(api, changes_, ChangeSetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        if (pass_ == "audit") return;
        QString error;
        if (pass_ == "dispatch")
            require(sessions_->CreateChildSession("p", "Library", "Inventory and documentation", ".", error), error);
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            else if (session.name == "Library" && session.relativeDirectories == QStringList{"."}) worker_ = session.id;
            else if (session.name == "Publisher" && session.relativeDirectories == QStringList{"Reports"}) publisher_ = session.id;
        }
        require(!main_.isEmpty() && !worker_.isEmpty(), "Missing coordinator or root-scoped worker");
        require(sessions_->SelectSession("p", main_, error), error);
        if (pass_ == "replay" || pass_ == "restore-external") {
            // Each running record is published synchronously after Save. Even a
            // very fast worker remains running until its terminal receipt is saved.
            toolSubscription_ = tools_->Subscribe([this](const QString& actor) {
                if (actor == worker_) {
                    int running = 0;
                    for (const auto& record : tools_->Records(actor)) {
                        if (record.call.ticketNumber != 5 || record.status != "running") continue;
                        batchStarts_.insert(record.call.callId);
                        if (++running > 1) overlappingCalls_ = true;
                    }
                } else if (pass_ == "replay") {
                    try { checkSubstitutes(actor); }
                    catch (const std::exception& e) {
                        std::fprintf(stderr,"DispatchDelivery blocked attachment check: %s\n",e.what());
                        step_ = -1;
                        QCoreApplication::exit(2);
                    }
                }
            });
        }
    }
    void send(const QString& prompt) {
        QString error;
        require(sessions_->Send(main_, prompt, error), error);
        ++step_;
    }
    CollaborationRequest order(qint64 number) const {
        for (const auto& ticket : tickets_->Requests("p", main_)) {
            if (ticket.number != number) continue;
            require(ticket.requesterId == main_ && ticket.responderId == (number == 4 ? publisher_ : worker_) &&
                    !ticket.origin.threadId.isEmpty() && !ticket.origin.turnId.isEmpty() &&
                    !ticket.origin.userRequest.isEmpty(), "Ticket lost its coordinator turn");
            return ticket;
        }
        return {};
    }
    bool blocked(int number, const QString& code) const {
        const auto* recovery = dynamic_cast<const ISessionDispatchRecovery*>(sessions_);
        require(recovery, "Missing outgoing dispatch projection");
        for (const auto& work : sessions_->CollaborationWork(worker_)) {
            if (work.number != number || work.phase != "blocked") continue;
            const auto ticket = order(number);
            require(ticket.status == "accepted" && ticket.revision == 2 && !ticket.deliveryVersion &&
                    ticket.history.size() == 2 && ticket.history.last().action == "accept" &&
                    work.revision == 2 && work.kind == "execute" && !work.userStopped &&
                    work.blockerCode == code && !work.detail.trimmed().isEmpty(),
                    "Unexpected blocked execution for " + QString::number(number) + " code=" + work.blockerCode);
            require(work.turnId.isEmpty() == (code == "delivery_scope_unavailable"),
                    "Preflight refusal and completed execution have different turn identities");
            for (const auto& row : recovery->OutgoingDispatches(main_)) {
                if (row.owner != worker_ || row.work != work) continue;
                require(!work.turnId.isEmpty() || !row.canContinue, "Blocked output grant offered continuation");
                require(row.work.continueBlockReason == work.continueBlockReason &&
                        (!work.turnId.isEmpty() || !work.continueBlockReason.isEmpty()),
                        "Missing or inconsistent live output grant refusal");
                return true;
            }
            require(false, "Coordinator did not receive the matching blocker");
        }
        return false;
    }
    void withdraw(int number) {
        // Changing the default must never turn a prohibition on project writes into a grant.
        QString error;
        CollaborationRequest result;
        require(tickets_->Apply("p", main_, number, 2, "withdraw", "Superseded assignment", {},
                                "withdraw-" + QString::number(number), result, error), error);
        require(result.status == "withdrawn" && result.revision == 3 && !result.deliveryVersion,
                "Withdrawal did not close the original revision");
    }
    bool receipt(const QString& actor, const QString& id, const QString& action, const QString& outcome, int number = 3) const {
        int found = 0;
        for (const auto& turn : history_->Turns(actor)) {
            for (const auto& event : history_->Timeline(turn.root)) {
                if (event.kind != "tool-result" || event.itemId != id) continue;
                require(event.ticket == number && event.action == action && event.outcome == outcome,
                        "Receipt changed identity or status: " + id);
                const auto ticket = order(event.ticket);
                const auto key = QJsonDocument(QJsonArray{actor, turn.root.parentThreadId, turn.root.parentTurnId, id})
                                     .toJson(QJsonDocument::Compact);
                const auto digest = QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex();
                const auto index = action == "deliver" ? 2 : 3;
                require(ticket.history.size() > index && ticket.history[index].operationId ==
                        "dynamic:" + QString::fromLatin1(digest), "Ledger operation belongs to another turn");
                ++found;
            }
        }
        require(found <= 1, "Repeated native tool result: " + id);
        return found == 1;
    }
    QString sibling(const QString& name) const {
        return QDir(QFileInfo(projects_->DataDirectory()).absolutePath()).filePath(name);
    }
    void verifySigned(int number) const {
        const auto ticket = order(number);
        require(ticket.status == "signed" && ticket.revision == 4 && ticket.deliveryVersion == 1 &&
                ticket.history.size() == 4 && ticket.history[2].action == "deliver" &&
                ticket.history[3].action == "sign" && !ticket.history[2].snapshotId.isEmpty(),
                "Missing signed delivery");
        const auto project = projects_->Projects().first();
        const bool external = number == 4;
        require(project.outputDirectory == (number == 3 ? QDir(project.path).filePath("Reports") : sibling("external")),
                "Output grant changed");
        QString error;
        const auto files = changes_->Files("p", ticket.history[2].snapshotId, error);
        require(error.isEmpty() && files.size() == 1 && ticket.history[2].paths == QStringList{files.first().path} &&
                !files.first().content.isEmpty(), "Missing nonempty archived report: " + error);
        const auto path = files.first().path;
        const auto relative = external ? ProjectOutputPath::relative(path) : path;
        require(external ? !relative.isEmpty() && QFileInfo(relative).fileName() == "published.md"
                         : relative == (number == 3 ? "Reports/inventory.md" : "Samples/items.txt"),
                "Unexpected attachment namespace");
        QFile file(QDir(external ? project.outputDirectory : project.path).filePath(relative));
        require(file.open(QIODevice::ReadOnly) && file.readAll() == files.first().content &&
                QCryptographicHash::hash(files.first().content, QCryptographicHash::Sha256).toHex() ==
                    files.first().sha256.toLatin1(), "Workspace and archive disagree");
        QJsonObject page, goal;
        require(requirements_->RequirementPage("p",0,10,page,error),error);
        for (const auto& value : page["items"].toArray()) {
            const auto item = value.toObject();
            if (item["tickets"].toArray().contains(ticket.number)) {
                require(goal.isEmpty(),"Duplicate requirement for the signed file");
                goal = item;
            }
        }
        const auto criteria = goal["specCriteria"].toArray();
        const auto id = goal["id"].toString(), candidate = goal["candidateId"].toString();
        require(goal["turnId"] == ticket.origin.turnId && criteria.contains(ticket.origin.userRequest) &&
                std::any_of(criteria.begin(),criteria.end(),[&](const QJsonValue& value) {
                    return value.toString().contains(ticket.acceptance);
                }), "Missing original goal or ticket acceptance");
        if (pass_ == (number == 3 ? "authorize" : "replay")) {
            require(goal["status"] == "verifying" && goal["needsConfirmation"] == true &&
                    !requirements_->ConfirmCriteria("p",id,candidate,{ticket.origin.userRequest},error) &&
                    !error.isEmpty(), "Signed report bypassed full goal confirmation");
            require(requirements_->ConfirmCriteria("p",id,candidate,criteria,error),error);
            require(requirements_->Requirement("p",id,goal,error),error);
        }
        require(goal["status"] == "completed" && goal["needsConfirmation"] == false &&
                !candidate.isEmpty() && goal["candidateId"] == candidate, "Confirmed goal was not retained");
    }
    void finish() {
        std::printf("Verified dispatch delivery %s\n", pass_.toUtf8().constData());
        step_ = -1;
        QCoreApplication::exit(0);
    }
    void auditAdmission(const CollaborationRequest& ticket,
                        const AgentOutgoingDispatch& outgoing, const AgentCollaborationWork& ownerWork) {
        require(outgoing.canContinue && outgoing.work.continueBlockReason.isEmpty() &&
                ownerWork.continueBlockReason.isEmpty(), "Original assignment cannot continue");
        const auto projects = projects_->Projects();
        const auto members = sessions_->Sessions(ticket.projectId);
        require(projects_->ActiveProjectId().isEmpty() && projects.size() == 1 &&
                projects.first().id == ticket.projectId && members.size() == 2 &&
                members.first().id == main_ && members.last().id == worker_ &&
                execution_->Work(ticket.projectId).isEmpty(), "Unexpected project, member or active execution");
        const auto& project = projects.first();
        QJsonArray identities;
        for (const auto& s : members) {
            const auto mode = s.approvalMode == AgentApprovalMode::Ask ? "ask" :
                              s.approvalMode == AgentApprovalMode::AutoReview ? "auto-review" : "full-access";
            identities.append(QJsonObject{{"id",s.id},{"projectId",s.projectId},{"parentSessionId",s.parentSessionId},
                                          {"threadId",s.threadId},{"approvalMode",mode},
                                          {"relativeDirectories",QJsonArray::fromStringList(s.relativeDirectories)}});
            require(sessions_->Conversation(s.id).lastTurnId.isEmpty() && history_->Turns(s.id).isEmpty(),
                    "Audit opened a native turn");
        }
        QJsonObject location{{"id",project.id},{"path",project.path},{"outputDirectory",project.outputDirectory},
                                   {"rootDriveIdentity",project.rootDriveIdentity}};
        if (!project.directoryDriveIdentities.isEmpty())
            location["directoryDriveIdentities"] = QJsonObject{{project.outputDirectory,project.driveIdentityFor(project.outputDirectory)}};
        const auto binding = QJsonDocument(QJsonObject{{"project",location},{"sessions",identities}})
                                 .toJson(QJsonDocument::Compact);
        require(QCryptographicHash::hash(binding,QCryptographicHash::Sha256).toHex() == bindingHash_,
                "Loaded project, thread, scope or approval differs from source");
        const auto* ledger = dynamic_cast<const IDispatchLedger*>(tickets_);
        const auto* roster = dynamic_cast<const ISessionRoster*>(sessions_);
        require(ledger && roster, "Missing production admission services");
        const auto snapshot = ledger->DispatchSnapshot();
        require(TicketDeliveryScope::source(snapshot,ticket,roster), "Unauthenticated assignment source");
        QString error;
        TicketDeliveryScope::Target target;
        const auto& scope = members.last().relativeDirectories;
        const auto& output = project.outputDirectory;
        require(TicketDeliveryScope::check(snapshot,ticket,project,scope,error,roster,nullptr,&target) &&
                target.required && target.outputOnly && !output.isEmpty() &&
                !ProjectFileAccess::within(project.path.toCaseFolded(),output.toCaseFolded()) &&
                !ProjectFileAccess::within(output.toCaseFolded(),project.path.toCaseFolded()) &&
                ProjectFileAccess::within(output,target.directory), "Expected the saved external output grant");
        const auto& prefix = target.prefix;
        const auto granted = prefix == "@output" ? output : QDir(output).filePath(ProjectOutputPath::relative(prefix));
        require((prefix == "@output" || !ProjectOutputPath::relative(prefix).isEmpty()) &&
                ProjectFileAccess::within(target.directory,granted) && ProjectFileAccess::validRelative(prefix),
                "Output namespace differs from the configured destination");
        if (step_) return;
        QString root;
        auto* workspace = dynamic_cast<IDispatchWorkspace*>(tickets_);
        QStringList writable;
        require(workspace && workspace->PrepareWorkspace(project.id,worker_,ticket.number,root,writable,error) &&
                root == project.path && writable == scope && workspace->UsesProjectDirectory(project.id,ticket.number),
                "Original workspace or assigned directories changed");
        std::puts(R"(Dispatch admission {"canContinue":true,"workspacePrepared":true,"externalOnly":true})");
        if (probeId_.isEmpty()) return;
        const auto leaf = "agentapp-probe-" + probeId_ + ".txt";
        probePath_ = prefix + "/" + leaf;
        probeFile_ = QDir(granted).filePath(leaf);
        priorTurn_ = ownerWork.turnId;
        require(target.matches(probePath_) && TicketDeliveryScope::checkWrite(snapshot,ticket,project,scope,
                target.directory,probePath_,error) && QFileInfo(granted).isDir() &&
                !QFileInfo::exists(probeFile_) && !ProjectFileAccess::isLink(QFileInfo(probeFile_)),
                "Output grant does not allow a new neutral probe");
        // Only the isolated protocol process consumes this host-validated name.
        QFile route(QDir(projects_->DataDirectory()).filePath("probe-path"));
        const auto path = probePath_.toUtf8();
        require(route.open(QIODevice::WriteOnly | QIODevice::NewOnly) && route.write(path) == path.size() &&
                route.flush(), "Cannot bind the neutral probe to the isolated protocol");
    }
    void verifyProbe(qint64 number) {
        const auto snapshot = dynamic_cast<IDispatchLedger*>(tickets_)->DispatchSnapshot();
        const auto ticket = snapshot.value(number);
        require(ticket.number == number && ticket.responderId == worker_ && ticket.requesterId == main_,
                "Original ticket changed during publication");
        if (ticket.status == "accepted") return;
        require(ticket.status == "delivered" && ticket.deliveryVersion == 1 && ticket.history.size() == 3 &&
                ticket.history.last().paths == QStringList{probePath_} && !ticket.history.last().snapshotId.isEmpty(),
                "Expected exactly one isolated delivery without signature");
        const auto content = ("AgentApp output check " + probeId_ + "\n").toUtf8();
        const auto hash = [](const QByteArray& bytes) {
            return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
        };
        const auto records = tools_->Records(worker_);
        require(records.size() == 1, "Unexpected number of production tool calls");
        const auto& write = records.first();
        const auto& call = write.call;
        const auto summary = QJsonDocument::fromJson(write.summary.toUtf8()).object();
        require(call.name == "ticket_create_file" && write.status == "completed" &&
                call.ticketNumber == number && call.ticketRevision+1 == ticket.revision &&
                call.sessionId == worker_ && call.threadId == sessions_->Sessions(ticket.projectId).last().threadId &&
                !call.turnId.isEmpty() && call.turnId != priorTurn_ && call.arguments["path"] == probePath_ &&
                summary["path"] == probePath_ && summary["version"] == hash(content) &&
                summary["output_path"] == probeFile_, "Unconfirmed external probe receipt");
        QString error;
        const auto files = changes_->Files(ticket.projectId,ticket.history.last().snapshotId,error);
        require(error.isEmpty() && files.size() == 1 && files.first().path == probePath_ &&
                files.first().sha256 == hash(content) && files.first().content == content,
                "Archive did not match the neutral probe");
        const QJsonObject evidence{{"sha256",hash(content)},{"pathSha256",hash(probePath_.toUtf8())}};
        std::printf("Dispatch probe %s\n", QJsonDocument(evidence).toJson(QJsonDocument::Compact).constData());
        finish();
    }
    void auditOriginal() {
        const auto number = qEnvironmentVariable("AGENT_AUDIT_TICKET").toLongLong();
        if (step_ == 2) return verifyProbe(number);
        const QDir profile(projects_->DataDirectory());
        QFile source(profile.filePath(QStringLiteral("collaborations/%1.json").arg(number)));
        require(number > 0 && source.open(QIODevice::ReadOnly), "Missing original order");
        const auto raw = source.readAll();
        source.close();
        require(QCryptographicHash::hash(raw,QCryptographicHash::Sha256).toHex() ==
                qgetenv("AGENT_AUDIT_SHA256"), "Order changed before inspection");
        const auto original = QJsonDocument::fromJson(raw).object();
        const auto project = original["project"].toString();
        const auto origin = original["origin"].toObject();
        main_ = original["requester"].toString();
        worker_ = original["responder"].toString();
        const auto records = tickets_->Requests(project,main_);
        require(records.size() == 1, "Expected only the original work order");
        const auto& ticket = records.first();
        require(ticket.number == number && ticket.projectId == project && ticket.requesterId == main_ &&
                ticket.responderId == worker_ && ticket.title == original["title"].toString() &&
                ticket.acceptance == original["acceptance"].toString() && ticket.workflow == original["workflow"].toObject() &&
                ticket.origin.threadId == origin["thread"].toString() && ticket.origin.turnId == origin["turn"].toString() &&
                ticket.origin.userRequest == origin["userRequest"].toString(), "Original goal or binding changed");
        require(ticket.status == "accepted" && !ticket.deliveryVersion && ticket.revision == ticket.history.size() &&
                ticket.revision == original["workflowSummary"].toObject()["revision"].toInt(),
                "Unexpected delivery or revision");
        for (const auto& e : ticket.history)
            require(e.paths.isEmpty() && e.snapshotId.isEmpty(), "Unexpected attachment or archive");
        auto* recovery = dynamic_cast<ISessionDispatchRecovery*>(sessions_);
        require(recovery, "Missing dispatch projection");
        const auto outgoing = recovery->OutgoingDispatches(main_);
        const auto work = sessions_->CollaborationWork(worker_);
        require(outgoing.size() == 1 && work.size() == 1 && outgoing.first().work == work.first() &&
                outgoing.first().owner == worker_ && outgoing.first().originalRequest == ticket.origin.userRequest.trimmed() &&
                work.first().number == number && work.first().revision == ticket.revision &&
                work.first().phase == "blocked" && work.first().kind == "execute" &&
                !sessions_->Conversation(worker_).busy && !sessions_->Conversation(main_).busy,
                "Original dispatch is not blocked");
        if (!bindingHash_.isEmpty()) {
            QFile ledger(profile.filePath("collaboration-dispatch.json"));
            require(ledger.open(QIODevice::ReadOnly), "Missing isolated dispatch record");
            const auto jobs = QJsonDocument::fromJson(ledger.readAll()).object()["jobs"].toArray();
            ledger.close();
            require(jobs.size() == 1 && jobs.at(0)["number"].toInteger() == number &&
                    work.first().detail == jobs.at(0)["detail"].toString() &&
                    work.first().blockerCode == jobs.at(0)["blockerCode"].toString(),
                    "Live admission changed the historical dispatch reason");
            auditAdmission(ticket,outgoing.first(),work.first());
        }
        QString error;
        QJsonObject page;
        require(requirements_->RequirementPage(project,0,2,page,error) && page["total"] == 1,
                "Expected one original goal");
        const auto goal = page["items"].toArray().at(0).toObject();
        require(goal["tickets"].toArray() == QJsonArray{number} && goal["sessionId"] == main_ &&
                goal["threadId"] == ticket.origin.threadId && goal["turnId"] == ticket.origin.turnId &&
                goal["status"] == "blocked" && goal["needsConfirmation"] == false &&
                !goal["id"].toString().isEmpty(), "Original goal is not blocked");
        if (!step_) {
            CollaborationRequest result;
            require(!requirements_->ConfirmCriteria(project,goal["id"].toString(),goal["candidateId"].toString(),
                                                    goal["specCriteria"].toArray(),error) && !error.isEmpty(),
                    "Blocked goal allowed confirmation");
            error.clear();
            require(!tickets_->Apply(project,main_,number,ticket.revision,"sign","Offline eligibility check",{},
                                     "audit-" + QUuid::createUuid().toString(),result,error) && !error.isEmpty(),
                    "Signing an undelivered order was not rejected");
            ++step_;
            return;
        }
        if (probeId_.isEmpty()) return finish();
        step_ = 2;
        require(recovery->ContinueDispatch(main_,outgoing.first().work,error),
                "Original dispatch could not enter the isolated publication protocol");
    }
    // Run at the committed write notification, before the adapter receives
    // its completion and the provider can ask to deliver the real attachment.
    void checkSubstitutes(const QString& actor) {
        if (actor != publisher_ || rejectedSubstitutes_) return;
        for (const auto& record : tools_->Records(actor)) {
            const auto& call = record.call;
            if (call.ticketNumber != 4 || call.name != "ticket_create_file" || record.status != "completed") continue;
            const auto path = call.arguments["path"].toString();
            const auto relative = ProjectOutputPath::relative(path);
            const auto external = sibling("external");
            auto* workspace = dynamic_cast<IDispatchWorkspace*>(tickets_);
            auto* setup = dynamic_cast<IProjectSetup*>(projects_);
            require(workspace && setup && !relative.isEmpty() && call.outputDirectory == external &&
                    !call.outputDriveIdentity.isNull() && call.ticketRevision == 2,
                    "External write was not bound to its saved output grant");
            const auto denied = [&](const QString& attachment) {
                QString reason;
                CollaborationRequest result;
                require(!workspace->DeliverWorkspace("p",actor,4,2,"Rejected substitution",{attachment},
                        QUuid::createUuid().toString(),result,reason) && !reason.isEmpty() && order(4).revision == 2,
                        "Accepted an unproven, redirected or invalid attachment");
            };
            denied(QDir(external).filePath(relative));
            denied("@output/../catalogue.txt");
            denied("Reports/inventory.md");
            denied(path.left(path.lastIndexOf('/')+1) + "forged.md");
            QString error;
            require(setup->SetOutputDirectory("p",sibling("alternate"),error),error);
            denied(path); // Same name and bytes, but the receipt belongs to the previous root.
            require(setup->SetOutputDirectory("p",external,error),error);
            rejectedSubstitutes_ = true;
        }
    }
    bool unexpectedBlock() const {
        for (const auto& actor : {main_, worker_, publisher_}) {
            if (actor.isEmpty()) continue;
            for (const auto& work : sessions_->CollaborationWork(actor)) {
                if (work.phase != "blocked") continue;
                if (actor == worker_ && work.kind == "execute" && work.revision == 2 && !work.userStopped &&
                    ((pass_ == "dispatch" && work.number == 1 && work.blockerCode == "missing_receipt") ||
                     (pass_ != "replay" && work.number == 2 && work.blockerCode == "delivery_scope_unavailable")))
                    continue;
                std::fprintf(stderr, "DispatchDelivery blocked stage=%s step=%d ticket=%lld revision=%d kind=%s code=%s\n",
                             pass_.toUtf8().constData(), step_, static_cast<long long>(work.number), work.revision,
                             work.kind.toUtf8().constData(), work.blockerCode.toUtf8().constData());
                return true;
            }
        }
        return false;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        if (pass_ == "audit") {
            try { auditOriginal(); }
            catch (const std::exception& e) {
                std::fprintf(stderr,"Dispatch audit failed: %s\n",e.what());
                step_ = -1;
                QCoreApplication::exit(2);
            }
            return;
        }
        if (unexpectedBlock()) {
            step_ = -1;
            QCoreApplication::exit(2);
            return;
        }
        if (sessions_->Conversation(main_).busy || sessions_->Conversation(worker_).busy ||
            (!publisher_.isEmpty() && sessions_->Conversation(publisher_).busy)) return;
        if (pass_ == "dispatch") {
            if (!step_) return send(QStringLiteral("请安排资料员排查输出目录配置，用文字说明原因。"));
            if (step_ == 1) {
                if (!blocked(1, "missing_receipt")) return;
                withdraw(1);
                return send(QStringLiteral("请安排资料员核对样例清单并导出报告。输出目录：“%1”。").arg(sibling("unconfigured")));
            }
            if (blocked(2, "delivery_scope_unavailable")) finish();
            return;
        }
        QString error;
        if ((pass_ == "restore-external" && step_ == 2) || (pass_ == "replay" && step_ == 3)) {
            if (!receipt(worker_, "call_deliver5", "deliver", "delivered", 5) ||
                !receipt(main_, "call_sign5", "sign", "ok", 5)) return;
            // Two initial reads, six corrected inspections, six mixed calls, then two reads.
            require(!overlappingCalls_ && batchStarts_.size() == (pass_ == "replay" ? 16 : 0),
                    "Workspace calls overlapped, went missing or restarted during recovery");
            verifySigned(5);
            return finish();
        }
        if (pass_ == "restore-external" || (pass_ == "replay" && step_ == 2)) {
            require(!publisher_.isEmpty(), "Missing restricted publication worker");
            if (!receipt(main_, "call_sign4", "sign", "ok", 4)) return;
            if (pass_ == "restore-external" && !step_) {
                require(sessions_->SelectSession("p",publisher_,error),error);
                ++step_;
                return;
            }
            if (!receipt(publisher_, "call_deliver4", "deliver", "delivered", 4)) return;
            require(pass_ == "restore-external" || rejectedSubstitutes_, "Attachment checks were not exercised");
            verifySigned(4);
            if (pass_ == "replay") return send(QStringLiteral("请安排 Library 补齐项目样例索引。"));
            require(sessions_->SelectSession("p", worker_, error), error);
            ++step_;
            return;
        }
        if (pass_ == "authorize") {
            if (!step_) {
                require(blocked(2, "delivery_scope_unavailable"), "Lost blocker on restart");
                return send(QStringLiteral("请查询第二张工单的当前执行状态及原因。"));
            }
            if (step_ == 1) {
                require(blocked(2, "delivery_scope_unavailable"), "Inbox lookup changed the prior ticket");
                withdraw(2);
                auto* setup = dynamic_cast<IProjectSetup*>(projects_);
                require(setup && setup->SetOutputDirectory("p", "Reports", error), error);
                return send(QStringLiteral("请在项目内的默认输出目录生成报告，保存为 inventory.md。"));
            }
            if (order(3).status != "signed") return;
        } else {
            require(pass_ == "replay", "Unknown dispatch test pass");
            if (step_ == 0) {
                if (!receipt(main_, "call_sign", "sign", "ok")) return;
                require(sessions_->SelectSession("p", worker_, error), error);
                ++step_;
                return;
            }
        }
        if (!receipt(worker_, "call_deliver", "deliver", "delivered") ||
            !receipt(main_, "call_sign", "sign", "ok")) return;
        verifySigned(3);
        if (pass_ == "replay") {
            auto* setup = dynamic_cast<IProjectSetup*>(projects_);
            require(setup && setup->SetOutputDirectory("p",sibling("external"),error),error);
            require(sessions_->CreateChildSession("p","Publisher","Publish the catalogue","Reports",error),error);
            for (const auto& member : sessions_->Sessions("p"))
                if (member.name == "Publisher" && member.relativeDirectories == QStringList{"Reports"}) publisher_ = member.id;
            require(!publisher_.isEmpty() && sessions_->SelectSession("p",main_,error), "Missing publication worker");
            return send(QStringLiteral("请安排 Publisher 在配置的项目外默认输出目录生成并交付一份资料报告。项目内文件保持原状。"));
        }
        finish();
    }
    void Release(AgentApp::AgentViewApi*) override {
        if (toolSubscription_) tools_->Unsubscribe(toolSubscription_);
    }
};
} // namespace

AgentViewInstance(DispatchDeliveryView)

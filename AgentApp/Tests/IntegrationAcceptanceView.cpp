#include "ICollaborationModule.h"
#include "IDispatchWorkspace.h"
#include "ISessionModule.h"
#include "RequirementChecks.h"
#include "../Modules/Shared/TicketBuildEvidence.h"
#include <QVariant>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>
#include <memory>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

QString operation(const CollaborationRequest& ticket, const QString& action) {
    return QString("%1-%2-%3").arg(action).arg(ticket.number).arg(ticket.revision);
}

QString sha(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

class IntegrationAcceptanceView final : public AgentApp::IAgentView {
    ICollaborationModule* collab_ = nullptr;
    IDispatchWorkspace* workspace_ = nullptr;
    IWorkflowJournal* journal_ = nullptr;
    ISignedDeliveryRepair* repair_ = nullptr;
    IProjectRequirements* requirements_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    const QString lead_ = "0147f4ef-98a1-547f-9bcb-a0d497a31c73";
    const QString source_ = "Implementation/version.go", test_ = "Checks/version_test.go";
    const QByteArray versionTwo_ = "package implementation\nconst Version = 2\n";
    QString root_, error_;
    bool done_ = false;
    QSet<qint64> continuedReviews_;

    CollaborationRequest current(const QString& turn, const QString& actor) const {
        for (const auto& ticket : collab_->Requests("p",lead_))
            if (ticket.origin.turnId == turn && ticket.responderId == actor) return ticket;
        throw std::runtime_error(("Missing ticket for " + turn + "/" + actor).toStdString());
    }

    CollaborationRequest open(const QString& turn, const QString& actor, const QString& title, const QString& mode,
                              int frozenRevision = 0) {
        const CollaborationOrigin origin{"lead-thread",turn,"Coordinate the version contract."};
        CollaborationRequest ticket;
        check(collab_->Create("p",lead_,actor,title,"Report the result",{},turn+"-create-"+actor,
                              ticket,error_,0,0,origin,frozenRevision),error_);
        check(ticket.workflow["mode"] == mode,"Unexpected workflow for " + title);
        check(collab_->Apply("p",actor,ticket.number,1,"accept",{}, {},operation(ticket,"accept"),ticket,error_),error_);
        return ticket;
    }

    void write(const QString& path, const QByteArray& bytes) {
        QFile file(root_+"/"+path);
        check(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size()
              && file.flush(),"Could not write " + path);
    }

    void advance(const CollaborationRequest& ticket, const QString& action, const QJsonObject& data) {
        CollaborationRequest result;
        check(collab_->AdvanceWorkflow("p",ticket.responderId,ticket.number,ticket.revision,
                                        action,data,result,error_),error_);
    }

    // Offline supervisor boundary. Hash the fixture files independently of the
    // application's scan, then persist the host proof and journal its receipt.
    QString build(const CollaborationRequest& ticket, const QString& mode, bool ok = true,
                  const QString& cwd = ".", const QString& id = {}, const QString& turn = {}) {
        ProjectToolCall call;
        call.name = "ticket_build";
        call.sessionId = ticket.responderId;
        call.verificationOnly = ticket.workflow["verificationOnly"].toBool();
        call.ticketNumber = ticket.number;
        call.ticketRevision = ticket.revision;
        call.ticketDirectory = workspace_->TicketDirectory("p",ticket.number);
        call.callId = id.isEmpty() ? operation(ticket,ok ? "pass" : "fail") : id;
        QStringList dirs;
        check(workspace_->PrepareWorkspace("p",call.sessionId,ticket.number,call.cwd,dirs,error_),error_);
        const QString scope = call.sessionId == "impl" ? "Implementation" : "Checks";
        check(call.cwd == root_ && dirs == QStringList{scope} && workspace_->UsesProjectDirectory("p",ticket.number),
              "Ticket lost its project or assigned scope");
        QJsonObject files;
        QJsonArray manifest;
        for (const auto& path : QStringList{test_,source_,"go.mod"}) {
            QFile file(root_+"/"+path);
            check(file.open(QIODevice::ReadOnly),"Cannot read " + path);
            const auto digest = sha(file.readAll());
            files.insert(path,digest);
            manifest.append(QJsonArray{path,digest});
        }
        const auto version = sha(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        QJsonObject receipt{{"kind","build"},{"system","go"},{"mode",mode},{"cwd",cwd},{"ok",ok},
            {"source_read_only",call.verificationOnly},
            {"exit_code",ok ? 0 : 1},{"candidate_version",version},{"original_call_id",call.callId},
            {"reused",false},{"evidence_kind","executed"}};
        if (ok) check(TicketBuildEvidence::record(call,receipt,files,error_),error_);
        if (!turn.isEmpty()) {
            const QJsonArray identity{call.sessionId,"verification-thread",turn,call.callId};
            receipt["_host_execution"] = sha(QJsonDocument(identity).toJson(QJsonDocument::Compact));
        }
        check(journal_->ObserveWorkflow("p",call.sessionId,ticket.number,ticket.revision,call.name,
                                         call.callId,ok,receipt,error_),error_);
        return call.callId;
    }

    CollaborationRequest deliver(const CollaborationRequest& ticket, const QStringList& paths) {
        CollaborationRequest result;
        check(workspace_->DeliverWorkspace("p",ticket.responderId,ticket.number,ticket.revision,
              "Checked version contract",paths,operation(ticket,"deliver"),result,error_),error_);
        check(result.status == "delivered" && result.revision == ticket.revision + 1 &&
              result.history.last().snapshotId.isEmpty() == paths.isEmpty(),"Unexpected delivery or snapshot");
        return result;
    }

    bool sign(const CollaborationRequest& ticket, bool cancel = false) {
        struct Reply {
            QEventLoop loop;
            bool current = true, done = false, ok = false;
            QString reason;
        };
        const auto reply = std::make_shared<Reply>();
        workspace_->SignAsync(ticket.projectId,ticket.requesterId,ticket.number,ticket.revision,"Checked version contract",operation(ticket,"sign"),
            [reply]{ return reply->current; },
            [reply](bool ok, const CollaborationRequest&, const QString& reason) {
                reply->done = true;
                reply->ok = ok;
                reply->reason = reason;
                reply->loop.quit();
            });
        if (cancel) {
            check(!reply->done,"Final scan blocked the caller or signed before cancellation");
            reply->current = false;
        }
        if (!reply->done) {
            QTimer::singleShot(10000,&reply->loop,&QEventLoop::quit);
            reply->loop.exec();
        }
        check(reply->done,"No sign-off callback");
        error_ = reply->reason;
        return reply->ok;
    }

    void verifyAndSign(const CollaborationRequest& tests) {
        const bool revalidate = tests.workflow["verificationOnly"].toBool() && tests.deliveryVersion == 1;
        if (revalidate) build(tests,"test",true,"Checks","repeat","checks-turn");
        const auto call = revalidate ? build(tests,"test",true,".","repeat","root-turn") : build(tests,"test");
        if (tests.workflow["mode"] == "spec")
            advance(tests,"verify",{{"id","positive"},{"callId",call},{"evidence","TestVersion passed"}});
        const auto delivery = deliver(tests,tests.workflow["mode"] == "standard" ? QStringList{} : QStringList{test_});
        check(sign(delivery),error_);
    }

    void earlyVerification(const CollaborationRequest& tests) {
        check(tests.workflow["verificationOnly"].toBool(),"Expected an independent verifier");
        const auto reject = [&](const QString& reason) {
            CollaborationRequest result;
            QString error;
            check(!workspace_->DeliverWorkspace("p","tests",tests.number,tests.revision,"Checked version contract",
                  {},operation(tests,"deliver"),result,error) && !error.isEmpty(),reason);
            const auto saved = current(tests.origin.turnId,"tests");
            check(saved.status == "accepted" && saved.revision == tests.revision &&
                  saved.history.size() == tests.history.size() && saved.deliveryVersion == 0,
                  "Rejected early verification consumed a delivery");
        };
        reject("An independent verification without any test receipt was accepted");
        // No implementation has delivered yet. A failure establishes a target even at this point.
        build(tests,"test",false,".","x","turn-1");
        build(tests,"test",true,"Checks","checks-pass");
        reject("Passing Checks hid the first failed root test before implementation delivery");
        build(tests,"test",true,".","y","turn-1");
        const auto passed = current(tests.origin.turnId,"tests").workflow;
        build(tests,"test",false,".","x","turn-1");
        check(current(tests.origin.turnId,"tests").workflow == passed,
              "Exact replay of a historical failure invalidated a newer passing test");
        build(tests,"test",false,".","x","turn-2");
        reject("New failure with the same native call ID was mistaken for a replay");
    }

    void requirement(const QString& turn, bool signedGroup) const {
        const auto impl = current(turn,"impl"), tests = current(turn,"tests");
        int matches = 0;
        const auto items = RequirementChecks::page(*requirements_,"p")["items"].toArray();
        for (const auto& value : items) {
            const auto row = value.toObject();
            if (row["turnId"] != turn) continue;
            ++matches;
            const auto tickets = row["tickets"].toArray();
            const auto criteria = row["specCriteria"].toArray();
            const auto pass = qEnvironmentVariable("AGENT_TEST_ACCEPTANCE_PASS");
            const bool awaiting = signedGroup && (turn == "reports" ? pass == "deliver" : pass == "retest");
            check(row["sessionId"] == lead_ && row["threadId"] == "lead-thread" &&
                  tickets.size() == 2 && tickets.contains(impl.number) && tickets.contains(tests.number) &&
                  row["canResume"] == false && row["needsConfirmation"] == awaiting,
                  "Incorrect requirement membership for " + turn);
            check((row["status"] == "completed") == (signedGroup && !awaiting) &&
                  (!awaiting || row["status"] == "verifying"),
                  "Unexpected integration state for " + turn + ": " + row["reason"].toString());
            if (signedGroup) {
                check(criteria.size() == 3 && criteria.contains(impl.origin.userRequest) &&
                      RequirementChecks::includes(criteria,impl.acceptance),
                      "Signed group lost its user goal or acceptance terms");
                if (awaiting && turn == "reports") {
                    QString error;
                    check(requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                         criteria,error),error);
                    check(rowFor(turn)["status"] == "completed","Explicit report confirmation was lost");
                }
            } else {
                QString error;
                check(!requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                      row["specCriteria"].toArray(),error)
                      && !error.isEmpty(),"Manual confirmation bypassed independent verification");
            }
        }
        check(matches == 1,"Missing or split requirement for " + turn);
    }

    void checkProof(const CollaborationRequest& impl, const CollaborationRequest& tests) const {
        const auto proof = impl.workflow["integrationProof"].toObject();
        const auto version = impl.workflow["build"].toObject()["candidate_version"].toString();
        const auto checks = proof["checks"].toArray(), members = proof["members"].toArray();
        check(!version.isEmpty() && proof["candidate_version"] == version && members.size() == 2 &&
              !checks.isEmpty(),"Missing final candidate proof for " + impl.origin.turnId);
        for (const auto* ticket : {&impl,&tests}) {
            bool found = false;
            for (const auto& entry : members) {
                const auto member = entry.toObject();
                if (member["number"].toInteger() != ticket->number) continue;
                found = member["revision"] == ticket->revision && member["deliveryVersion"] == ticket->deliveryVersion;
            }
            check(found,"Integration proof bound to an obsolete group member");
        }
        bool tested = false;
        QJsonObject executions;
        for (const auto& entry : checks) {
            const auto receipt = entry.toObject();
            check(receipt["candidate_version"] == version,"Mixed integration candidates");
            if (receipt["ticket"].toInteger() == tests.number && receipt["mode"] == "test" &&
                receipt["revision"] == tests.revision-2) {
                tested = true;
                if (receipt["callId"] == "repeat")
                    executions.insert(receipt["cwd"].toString(),receipt["_host_execution"]);
            }
        }
        check(tested,"Integration proof lost the current verification receipt");
        if (tests.origin.turnId == "standard")
            check(!executions["."].toString().isEmpty() && !executions["Checks"].toString().isEmpty() &&
                  executions["."].toString() != executions["Checks"].toString(),
                  "Distinct turns sharing a native call ID lost a verification target");
    }

    void missingVerifier() {
        const auto impl = current("standard","impl");
        const auto required = impl.workflow["verificationTickets"].toArray();
        check(required.size() == 1 && impl.status == "delivered","Missing registered verification dependency");
        for (const auto& ticket : collab_->Requests("p",lead_))
            check(!required.contains(ticket.number),"Expected the registered verification record to be absent");
        CollaborationRequest result;
        QString reason;
        check(!collab_->Apply("p",lead_,impl.number,impl.revision,"sign","Checked version contract",{},
                              operation(impl,"sign"),result,reason) && !reason.isEmpty(),
              "Synchronous sign-off ignored missing verification");
        check(!sign(impl) && !error_.isEmpty(),"Asynchronous sign-off ignored missing verification");
        const auto saved = current("standard","impl");
        check(saved.status == "delivered" && saved.revision == impl.revision &&
              saved.history.size() == impl.history.size(),"Missing verifier consumed a signature");
    }

    void rejectStale(const CollaborationRequest& impl) {
        check(!sign(impl) && error_.contains("ticket_build") && error_.contains("mode=test"),
              "The final review must request a fresh test of the current inputs");
        const auto saved = current(impl.origin.turnId,"impl");
        check(saved.status == "delivered" && saved.revision == 3 && saved.history.size() == 3 &&
              saved.history.last().snapshotId == impl.history.last().snapshotId && !saved.history.last().received,
              "Failed sign-off changed the delivery");
    }

    void interruptedRetest(bool seed) {
        const auto tests=seed ? open("pending","tests","Run existing tests without editing files","standard")
                              : current("pending","tests");
        check(tests.workflow["verificationOnly"]==true,"Missing verification-only scope");
        if (seed) {
            build(tests,"test",true,".","test-pass","pass-turn");
            const auto delivery=deliver(tests,{});
            check(delivery.status=="delivered","Missing previous passing delivery");
        }
        const auto directory=workspace_->TicketDirectory("p",tests.number);
        QJsonObject identity;
        check(WorkspaceBinding::load(directory,identity,error_),error_);
        const auto workspace=identity["workspaceId"].toString();
        ProjectToolCall retry{"tests","verification-thread","retry-turn","test-pass",root_,"ticket_build",
                              {{"system","go"},{"mode","test"},{"cwd","."}},tests.number,2,directory};
        retry.verificationOnly=true;
        if (seed) {
            // A retest started, but no new completion or workflow update survived the crash.
            check(TicketBuildEvidence::settled(directory,2,error_) &&
                  TicketBuildEvidence::setPending(retry,workspace,true,error_),error_);
            return;
        }
        check(tests.status=="delivered" && tests.revision==3 &&
              !TicketBuildEvidence::settled(directory,2,error_) && !error_.isEmpty(),
              "A cold restart lost the pending retest");
        auto stale=retry;
        stale.turnId="pass-turn";
        check(!TicketBuildEvidence::setPending(stale,workspace,false,error_),
              "An old completion cleared the current retest");
        check(!sign(tests) && !error_.isEmpty() && current("pending","tests").status=="delivered",
              "Old success survived an interrupted retest at sign-off");
    }

    void firstDelivery(const QString& turn) {
        const auto impl = open(turn,"impl","Implement the version contract","change");
        const auto title = turn == "debug" ? "Fix the version test" :
                           turn == "spec" ? "Implement the specification for version tests" : "Run existing tests";
        const auto tests = open(turn,"tests",title,turn);
        write(source_,"package implementation\nconst Version = 1\n");
        const QByteArray test = "package checks\nimport (\"testing\"; \"fixture/Implementation\")\n"
                                "func TestVersion(t *testing.T) { if implementation.Version < 1 { t.Fatal() } }\n";
        if (turn == "debug") {
            write(test_,QByteArray(test).replace("< 1","< 2"));
            build(tests,"test",false);
            advance(tests,"compare",{{"reference","Positive version"},{"difference","Rejects one"}});
            advance(tests,"hypothesize",{{"cause","Off by one"},{"experiment","Lower threshold"}});
        } else if (turn == "spec") {
            const QJsonObject item{{"id","positive"},{"requirement","Version is positive"},
                                   {"task","Cover lower bound"},{"check","test"}};
            advance(tests,"propose",{{"proposal","Version contract"},{"design","Check lower bound"},
                                     {"items",QJsonArray{item}}});
            advance(tests,"apply",{});
        }
        write(test_,test);
        if (turn != "standard")
            check(journal_->ObserveWorkflow("p","tests",tests.number,tests.revision,"ticket_apply_patch",
                                            "edit-"+turn,true,{},error_),error_);
        if (turn == "spec") advance(tests,"task",{{"id","positive"},{"result","Added TestVersion"}});
        if (turn == "standard") earlyVerification(tests);
        verifyAndSign(tests);

        if (turn == "standard") {
            const QDir profile(QCoreApplication::instance()->property("agentapp.dataDirectory").toString());
            const auto name = QString::number(tests.number)+".json";
            check(profile.mkpath("../first-signature") &&
                  QFile::copy(profile.filePath("collaborations/"+name),profile.filePath("../first-signature/"+name)),
                  "Cannot capture pre-revalidation ticket");
        }

        write(source_,versionTwo_);
        build(impl,"default");
        const auto delivery = deliver(impl,{source_});
        CollaborationRequest result;
        check(!collab_->Apply("p",lead_,delivery.number,delivery.revision,"sign","Checked version contract",{},
                              operation(delivery,"sign"),result,error_) && error_.contains("mode=test"),
              "Synchronous sign-off bypassed integration acceptance");
        rejectStale(delivery);
        requirement(turn,false);
    }

    void recoveredVerification() const {
        const auto ticket = current("standard","tests"), impl = current("standard","impl");
        const auto retry = ticket.workflow["revalidation"].toObject();
        check(ticket.status == "returned" && ticket.revision == 5 && ticket.deliveryVersion == 1 &&
              ticket.history.size() == 5 && ticket.history.at(3).action == "sign" &&
              ticket.history.last().action == "reopen" && retry["attempt"] == 1 && retry["state"] == "pending" &&
              retry["sourceNumber"].toInteger() == impl.number && retry["sourceRevision"] == impl.revision &&
              retry["candidate_version"] == impl.workflow["build"].toObject()["candidate_version"],
              "Interrupted independent verification was lost or duplicated");
        int count = 0;
        for (const auto& work : sessions_->CollaborationWork("tests")) {
            if (work.number != ticket.number) continue;
            ++count;
            check(work.kind == "execute" && work.phase == "blocked" && work.turnId.isEmpty() &&
                  work.revision == ticket.revision && !work.detail.isEmpty(),"Restored verification started automatically");
        }
        check(count == 1,"Missing or duplicate held verification");
        requirement("standard",false);
        for (const auto& turn : QStringList{"debug","spec"})
            check(current(turn,"tests").revision == 4,"Recovery touched an unrelated signed delivery");
    }

    void retest(const QString& turn) {
        const auto impl = current(turn,"impl"), signedTests = current(turn,"tests");
        check(signedTests.deliveryVersion == 1 && signedTests.history.size() >= 4 &&
              signedTests.history.at(3).action == "sign" && signedTests.history.at(3).revision == 4,
              "Restart lost the independent first delivery");
        requirement(turn,false);
        rejectStale(impl);
        CollaborationRequest tests;
        if (turn == "standard") {
            tests = current(turn,"tests");
            const auto retry = tests.workflow["revalidation"].toObject();
            const auto history = tests.workflow["verificationHistory"].toArray();
            check(signedTests.status == "returned" && signedTests.revision == 5 &&
                  tests.number == signedTests.number && tests.history.size() == 5 &&
                  tests.history.last().action == "reopen" && retry["attempt"] == 1 && retry["state"] == "pending" &&
                  retry["sourceNumber"].toInteger() == impl.number && retry["sourceRevision"] == impl.revision &&
                  retry["candidate_version"] == impl.workflow["build"].toObject()["candidate_version"] &&
                  history.size() == 1 && history.first().toObject()["revision"] == 4 &&
                  !history.first().toObject()["checks"].toArray().isEmpty(),
                  "Independent verification was not reopened exactly once with its earlier proof intact");
        } else {
            check(signedTests.status == "signed" && signedTests.revision == 4,"Unexpected automatic repair");
            check(repair_->Reopen("p",lead_,signedTests.number,4,1,"Implementation changed after tests",
                                  operation(signedTests,"reopen"),tests,error_),error_);
        }
        check(tests.revision == 5 && !journal_->ObserveWorkflow("p","tests",tests.number,2,"ticket_build",
              "stale-reply",true,{},error_),"Reopened ticket accepted a receipt from the previous run");
        verifyAndSign(tests);
        // Both receipts now agree. A subsequent edit in the project must still block sign-off.
        write(source_,"package implementation\nconst Version = 3\n");
        check(!sign(impl) && error_.contains("ticket_build") && current(turn,"impl").revision == 3,
              "Matching receipts bypassed the live project check");
        requirement(turn,false);
        write(source_,versionTwo_);
        check(!sign(impl,true) && !error_.isEmpty() && current(turn,"impl").revision == 3,
              "Cancelled review consumed a revision");
        check(sign(impl) && sign(impl),error_); // Retry, then replay the very same operation.
        restored(turn);
    }

    void restored(const QString& turn) const {
        const auto impl = current(turn,"impl"), tests = current(turn,"tests");
        check(impl.status == "signed" && impl.revision == 4 && impl.deliveryVersion == 1 &&
              tests.status == "signed" && tests.revision == 7 && tests.deliveryVersion == 2 &&
              tests.history.at(3).action == "sign" && tests.history.at(4).action == "reopen" &&
              tests.history.at(5).action == "deliver","Lost independent deliveries or duplicated a sign-off");
        checkProof(impl,tests);
        requirement(turn,true);
    }

    QJsonObject rowFor(const QString& turn) const {
        const auto items = RequirementChecks::page(*requirements_,"p")["items"].toArray();
        for (const auto& value : items) if (value.toObject()["turnId"] == turn) return value.toObject();
        throw std::runtime_error("Missing requirement for workspace verification");
    }

    void workspaceCycle(const QString& turn, const CollaborationRequest& owner, bool confirm) {
        const auto row = rowFor(turn);
        check(row["needsConfirmation"] == confirm && row["status"] == (confirm ? "verifying" : "completed"),
              "Wrong historical acceptance state for " + turn);
        const auto verify = [&](const QString& expected, bool accept = false) {
            RequirementChecks::workspace(*requirements_,"p",row,expected,accept);
        };
        verify("current");
        if (confirm) {
            check(!requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                  row["specCriteria"].toArray(),error_)
                  && !error_.isEmpty(),"Synchronous confirmation bypassed source verification");
            auto stale = row;
            stale["candidateId"] = row["candidateId"].toString()+"-old";
            RequirementChecks::workspace(*requirements_,"p",stale,"unknown",true);
        }
        // Change a dependency outside the attached implementation, without another journal event.
        QFile dependency(root_+"/go.mod");
        check(dependency.open(QIODevice::ReadOnly),"Missing dependency");
        const auto original = dependency.readAll();
        dependency.close();
        write("go.mod",original+"\n// changed\n");
        verify("changed",confirm);
        write("go.mod",original);
        const auto manifest = TicketBuildEvidence::path(workspace_->TicketDirectory("p",owner.number),owner.revision-2);
        check(QFile::rename(manifest,manifest+".held"),"Could not withhold the adopted evidence");
        verify("unknown",confirm);
        check(QFile::rename(manifest+".held",manifest),"Could not restore the adopted evidence");
        const auto after = rowFor(turn);
        check(after["candidateId"] == row["candidateId"] && after["status"] == row["status"] &&
              after["needsConfirmation"] == row["needsConfirmation"],"Checking the workspace rewrote history");
        verify("current",confirm);
        check(rowFor(turn)["status"] == "completed","Current candidate was not accepted");
    }

    void contractedDelivery(bool create) {
        const QString turn="file-contract";
        const QJsonObject contract{{"files",QJsonArray{source_}},{"verification","none"}};
        const CollaborationOrigin origin{"lead-thread",turn,"Provide the current public version."};
        if (create) {
            CollaborationRequest ticket;
            const auto issue = [&](const QJsonObject& value) {
                return collab_->Create("p",lead_,"impl","Share the version number","Attach the version file",{},
                                       "file-contract-create",ticket,error_,0,0,origin,1,value);
            };
            check(issue(contract),error_);
            check(ticket.workflow["mode"] == "standard" && ticket.workflow["deliveryContract"] == contract,
                  "Standard ticket lost its frozen files");
            check(!issue({{"files",QJsonArray{"Implementation/report.md"}},{"verification","none"}}) &&
                  !error_.isEmpty(),"Duplicate creation replaced the frozen contract");
            ticket = current(turn,"impl");
            check(collab_->Apply("p","impl",ticket.number,1,"accept",{}, {},operation(ticket,"accept"),ticket,error_),error_);
            const QString wrong="Implementation/report.md";
            write(wrong,"Report only");
            for (const auto& paths : {QStringList{},QStringList{wrong}}) {
                CollaborationRequest rejected;
                error_.clear();
                check(!workspace_->DeliverWorkspace("p","impl",ticket.number,2,"Completed",paths,
                       paths.isEmpty() ? "missing-file" : "wrong-file",rejected,error_) && !error_.isEmpty(),
                      "Text or an unrelated report replaced the required attachment");
                const auto pending=current(turn,"impl");
                check(pending.status=="accepted" && pending.revision==2 && !pending.deliveryVersion &&
                      pending.workflow["deliveryContract"]==contract,"Failed delivery consumed the ticket");
            }
            check(QFile::remove(root_+"/"+wrong),"Could not remove the decoy report");
            check(sign(deliver(ticket,{source_})),error_);
            const auto row=rowFor(turn);
            const auto criteria=row["specCriteria"].toArray();
            check(row["status"]=="verifying" && row["needsConfirmation"]==true &&
                  criteria.contains(origin.userRequest) && RequirementChecks::includes(criteria,ticket.acceptance),
                  "Signing a file bypassed the original goal");
            check(requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                 criteria,error_),error_);
        }
        const auto signedTicket=current(turn,"impl");
        const auto goal=rowFor(turn);
        check(signedTicket.workflow["deliveryContract"]==contract && signedTicket.revision==4 &&
              signedTicket.status=="signed" && signedTicket.deliveryVersion==1 &&
              signedTicket.history.at(2).paths==QStringList{source_} && !signedTicket.history.at(2).snapshotId.isEmpty() &&
              goal["status"]=="completed" && goal["needsConfirmation"]==false,
              "Lost the accepted attachment, contract or confirmed goal");
    }

    void singleDelivery() {
        QJsonObject saved;
        const QJsonObject values{{"text","Review the public version"},{"criteria",QJsonArray{"Check readability"}},
                                 {"plan",QJsonArray{"Build and review"}}};
        check(requirements_->SaveProjectSpec("p",0,values,saved,error_),error_);
        const CollaborationOrigin unbound{"lead-thread","unbound","Review the public version"};
        CollaborationRequest ignored;
        check(!collab_->Create("p",lead_,"impl","Implement version","Build",{},"unbound",ignored,error_,0,0,unbound)
              && !error_.isEmpty(),"A new native origin silently adopted the latest revision");
        const auto single = open("single","impl","Implement the public version","change",1);
        build(single,"default",true,".","shared","build-first");
        const auto first = current("single","impl").workflow;
        check(first["stage"]=="ready","Initial ticket build was lost");
        build(single,"default",true,".","shared","build-first");
        check(current("single","impl").workflow==first,"Same-turn duplicate counted as a fresh build");
        build(single,"default",false,".","shared","build-second");
        const auto failed = current("single","impl").workflow;
        check(failed["stage"]=="build" && !failed.contains("build"),"Cross-turn ticket failure was ignored");
        build(single,"default",true,".","shared","build-third");
        const auto ready = current("single","impl").workflow;
        check(ready["stage"]=="ready","Cross-turn ticket recovery was ignored");
        build(single,"default",false,".","shared","build-second");
        check(current("single","impl").workflow==ready,"Replayed failure removed the latest ticket proof");
        check(sign(deliver(single,{source_})),error_);
        workspaceCycle("single",current("single","impl"),true);
    }

    CollaborationRequest child(const CollaborationRequest& parent,const QString& peer,const QString& title) {
        CollaborationRequest result;
        check(collab_->Create("p",parent.responderId,peer,title,"Report outcome",{},
                               operation(parent,"child"),result,error_,parent.number,parent.revision),error_);
        check(result.parentNumber==parent.number &&
              collab_->Apply("p",peer,result.number,1,"accept",{},{},operation(result,"accept"),result,error_),error_);
        return result;
    }

    void prepareReviews() {
        for (const auto& turn : QStringList{"review-one","review-two"}) {
            const auto impl=open(turn,"impl","Implement the version contract","change");
            const auto tests=open(turn,"tests","Run existing tests","standard");
            write(source_,"package implementation\nconst Version = 1\n");
            write(test_,"package checks\nimport \"testing\"\nfunc TestVersion(t *testing.T) {}\n");
            verifyAndSign(tests);
            write(source_,versionTwo_);
            build(impl,"default");
            deliver(impl,{source_});
            const auto retry=current(turn,"tests");
            check(retry.revision==5 && retry.status=="returned" &&
                  retry.workflow["revalidation"].toObject()["attempt"]==1,
                  "Changed implementation did not reopen verification once");
            build(retry,"test",true,".","repeat",turn);
            const auto pending=deliver(retry,{});
            check(pending.revision==6 && pending.deliveryVersion==2 && pending.status=="delivered",
                  "Retest did not reach the sign-off boundary");
        }
    }

    bool reviewRestart(const QString& pass) {
        QFile failure(root_+"/../fixture-error");
        if (failure.open(QIODevice::ReadOnly)) check(false,QString::fromUtf8(failure.readAll()));
        auto* recovery=dynamic_cast<ISessionDispatchRecovery*>(sessions_);
        check(recovery,"Missing review recovery");
        const auto& work=recovery->RecoverableDispatch(lead_);
        const auto orders=collab_->Requests("p",lead_);
        check(orders.size()==4,"Lost a review group");
        if (work.number) {
            check(pass=="reviews-restart" && work.kind=="review" && work.phase=="blocked" &&
                  work.revision==6 && (work.number==2 || work.number==4) &&
                  !continuedReviews_.contains(work.number),"Offered an unrelated or duplicate review");
            check(recovery->ContinueDispatch(lead_,work,error_),error_);
            continuedReviews_.insert(work.number);
            QString replayError;
            check(!recovery->ContinueDispatch(lead_,work,replayError) && !replayError.isEmpty(),
                  "A repeated acknowledgement resubmitted the review");
            return false;
        }
        if (sessions_->Conversation(lead_).busy) return false;
        for (const auto& order:orders) {
            if (order.status!="signed") return false;
            const bool retest=order.responderId=="tests";
            check(order.revision==(retest?7:4) && order.deliveryVersion==(retest?2:1),
                  "Lost or repeated a retest signature");
        }
        check(continuedReviews_.size()==(pass=="reviews-restart"?2:0),"Incorrect number of review submissions");
        return true;
    }

    void damagedBranch(const QString& pass) {
        const auto scope=qEnvironmentVariable("AGENT_DAMAGE_SCOPE");
        const QString peerLead="e77c2dee-3776-5cb9-ad26-be9a7b52823d";
        if (pass=="damage-seed") {
            const auto peer=open("affected","impl","Share the version number","standard");
            const auto other=open("independent","impl","Share the project name","standard");
            CollaborationRequest damaged;
            const auto origin=scope=="origin" ? peer.origin : CollaborationOrigin{};
            check(collab_->Create("p",lead_,"tests","Share the contract name","Report the result",{},
                                  "seed-damaged",damaged,error_,0,0,origin,0),error_);
            check(damaged.number==3,"Unexpected damaged ticket number");
            if (scope=="project" || scope.startsWith("conflict")) {
                QString root;
                QStringList dirs;
                check(collab_->Apply("p","tests",damaged.number,1,"accept",{},{},
                                     operation(damaged,"accept"),damaged,error_),error_);
                check(workspace_->PrepareWorkspace("p","tests",damaged.number,root,dirs,error_),error_);
            } else {
                check(!QFileInfo::exists(workspace_->TicketDirectory("p",damaged.number)),
                      "Expected no workspace for the unaccepted order");
            }
            deliver(peer,{});
            deliver(other,{});
            CollaborationRequest remote;
            check(collab_->Create("q",peerLead,"worker","Share the package name","Report the result",{},
                                  "remote",remote,error_),error_);
            check(collab_->Apply("q","worker",remote.number,1,"accept",{},{},
                                 operation(remote,"accept"),remote,error_),error_);
            check(workspace_->DeliverWorkspace("q","worker",remote.number,remote.revision,
                  "Package fixture",{},operation(remote,"deliver"),remote,error_),error_);
            return;
        }
        const auto verify=[&](const CollaborationRequest& order,bool allowed) {
            check(order.status=="delivered","Damaged source changed a healthy delivery");
            const bool result=sign(order);
            check(result==allowed && (allowed || error_.contains(QStringLiteral("工单隔离记录"))),
                  "Unexpected sign result for "+QString::number(order.number)+" "+scope+" "+error_);
            int matches=0;
            for (const auto& row : collab_->Requests(order.projectId,order.requesterId)) {
                if (row.number!=order.number) continue;
                ++matches;
                check(row.status==(allowed?"signed":"delivered") && row.revision==order.revision+int(allowed),
                      "Rejected signature advanced the delivery");
            }
            check(matches==1,"Expected one retained delivery");
        };
        verify(current("affected","impl"),false);
        verify(current("independent","impl"),scope=="origin");
        const auto remote=collab_->Requests("q",peerLead);
        check(remote.size()==1,"Lost unrelated project");
        verify(remote.first(),scope=="origin" || scope=="project");
    }

    void retiredBranch(const QString& turn) {
        auto root=open(turn,"retired","Share the original plan","standard");
        auto peer=child(root,"tests","Share the public contract");
        auto leaf=child(peer,"impl",QStringLiteral("只运行已有的测试，详见 README.md"));
        check(leaf.workflow["verificationOnly"]==true,"A reference document changed test authorization");
        build(leaf,"test");
        check(sign(deliver(leaf,{})),error_);
        check(sign(deliver(peer,{})),error_);
        CollaborationRequest result;
        check(collab_->Apply("p",lead_,root.number,root.revision,"withdraw","Superseded",{},
                             operation(root,"withdraw"),result,error_) && result.status=="withdrawn",error_);
    }

    void checkRetired(const QString& turn) {
        const auto root=current(turn,"retired");
        check(root.status=="withdrawn","Restart revived a withdrawn root");
        qint64 parent=root.number;
        for (const auto& owner:QStringList{"retired","tests"}) {
            int matches=0;
            for (const auto& row:collab_->Requests("p",owner)) {
                if (row.parentNumber!=parent) continue;
                ++matches;
                check(row.status=="signed" && row.deliveryVersion==1 && row.revision==4 &&
                      row.history.last().action=="sign","Retired signature replayed or reopened");
                parent=row.number;
                break;
            }
            check(matches==1,"Missing historical descendant");
        }
        const auto row=rowFor(turn);
        check(RequirementChecks::includes(row["evidence"].toArray(),QStringLiteral("撤回")) &&
              !row["tickets"].toArray().contains(root.number),"Withdrawn history entered acceptance");
    }

    void missingRoot(const QString& pass) {
        if (pass=="root-seed") {
            write(source_,"package implementation\nconst Version = 1\n");
            write(test_,"package checks\n");
            const auto left=open("pair","impl","Run existing tests","standard");
            const auto right=open("pair","tests","Run existing tests","standard");
            check(left.number==1 && right.number==2 && left.workflow["verificationOnly"]==true &&
                  right.workflow["verificationOnly"]==true,"Expected two independent verification roots");
            verifyAndSign(left);
            const auto other=open("other","impl","Share the package name","standard");
            check(other.number==3 && sign(deliver(other,{})),error_);
            const auto parent=open("parent","impl","Share the public contract","standard");
            const auto dependent=child(parent,"tests","Share the package name");
            check(parent.number==4 && dependent.number==5,"Missing nested fixture");
            check(rowFor("pair")["needsConfirmation"]==false,"Pending root allowed premature confirmation");
            return;
        }
        auto* recovery=dynamic_cast<ICollaborationRecovery*>(collab_);
        const auto isolated=pass=="root-missing" || pass=="root-again";
        const auto missing=isolated && qEnvironmentVariable("AGENT_MISSING_ROOT")!="preparing";
        check(recovery && recovery->HasUnreadableTickets("p",lead_,"lead-thread","parent",4)==isolated &&
              recovery->IsQuarantined(5)==isolated,"Orphan lost its original group scope");
        check(recovery && recovery->HasUnreadableTickets("p",lead_,"lead-thread","pair",1)==missing &&
              !recovery->HasUnreadableTickets("p",lead_,"lead-thread","other",3),
              "Missing membership must freeze only the committed source");
        const auto other=rowFor("other");
        if (pass=="root-missing") {
            check(other["needsConfirmation"]==true &&
                  requirements_->ConfirmCriteria("p",other["id"].toString(),other["candidateId"].toString(),
                                                 other["specCriteria"].toArray(),error_),error_);
        }
        check(rowFor("other")["status"]=="completed","Lost unrelated acceptance");
        const auto row=rowFor("pair");
        check(current("pair","impl").status=="signed","Lost original signature");
        if (missing) {
            check(row["status"]=="blocked" && row["needsConfirmation"]==false &&
                  !requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                  row["specCriteria"].toArray(),error_) && !error_.isEmpty(),
                  "A missing independent root allowed acceptance");
        } else if (isolated) {
            check(row["needsConfirmation"]==false && current("pair","tests").status=="accepted",
                  "A landed root with unfinished creation lost its membership");
        } else if (pass=="root-restored") {
            check(row["needsConfirmation"]==false && current("pair","tests").status=="accepted",
                  "Recovery forged the missing signature");
            verifyAndSign(current("pair","tests"));
            const auto complete=rowFor("pair");
            check(complete["needsConfirmation"]==true && complete["tickets"].toArray()==QJsonArray{1,2},
                  "Both signatures should allow confirmation after repair");
            RequirementChecks::workspace(*requirements_,"p",complete,"current",true);
        } else {
            check(row["status"]=="completed" && current("pair","tests").status=="signed",
                  "Second signature did not survive restart");
        }
    }

    void branchScenario(const QString& pass) {
        const auto seed=pass=="branches";
        const auto recover=pass=="branches-restart";
        if (seed) {
            write(source_,"package implementation\nconst Version = 1\n");
            write(test_,"package checks\n");
            retiredBranch("only-withdrawn");
            retiredBranch("survivors");
            const auto implementation=open("survivors","impl","Implement version contract","change");
            const auto tests=open("survivors","tests","Run existing tests","standard");
            build(implementation,"default");
            const auto delivery=deliver(implementation,{source_});
            verifyAndSign(tests);
            check(sign(delivery),error_);
            const auto left=open("pure","impl",QStringLiteral("只运行已有的测试"),"standard");
            const auto right=open("pure","tests",QStringLiteral("仅做回归测试，详见 README.md"),"standard");
            check(left.workflow["verificationOnly"]==true && right.workflow["verificationOnly"]==true,
                  "Pure verification unexpectedly acquired write access");
            verifyAndSign(left);
            write(source_,versionTwo_);
            verifyAndSign(right);
        }
        for (const auto& turn:QStringList{"only-withdrawn","survivors"}) checkRetired(turn);
        const auto withdrawn=rowFor("only-withdrawn");
        check(withdrawn["status"]=="blocked" && withdrawn["tickets"].toArray().isEmpty() &&
              withdrawn["needsConfirmation"]==false && withdrawn["canResume"]==false,
              "Signed descendants completed the only withdrawn root");
        const auto active=rowFor("survivors");
        const auto impl=current("survivors","impl"),tests=current("survivors","tests");
        check(active["tickets"].toArray()==QJsonArray{impl.number,tests.number} &&
              impl.status=="signed" && tests.status=="signed" &&
              impl.workflow["verificationTickets"].toArray()==QJsonArray{tests.number},
              "An inactive verifier affected the surviving group");
        checkProof(impl,tests);
        if (seed || recover) {
            const auto row=rowFor("pure");
            const auto left=current("pure","impl"), right=current("pure","tests");
            const auto reason=row["reason"].toString();
            check(row["status"]=="verifying" && row["needsConfirmation"]==false &&
                  reason.contains(QStringLiteral("候选版本不一致")) &&
                  reason.contains("#"+QString::number(left.number)) && reason.contains("#"+QString::number(right.number)),
                  "Different versions reached confirmation without a retest instruction: "+reason);
            check(!requirements_->ConfirmCriteria("p",row["id"].toString(),row["candidateId"].toString(),
                                                  row["specCriteria"].toArray(),error_) && !error_.isEmpty(),
                  "Different versions were confirmed");
            if (seed) return;
            CollaborationRequest reopened;
            check(repair_->Reopen("p",lead_,left.number,left.revision,left.deliveryVersion,"Repeat on version two",
                                  operation(left,"reopen"),reopened,error_),error_);
            build(reopened,"test",true,".","retested");
            check(sign(deliver(reopened,{})),error_);
        }
        const auto row=rowFor("pure");
        check(current("pure","impl").deliveryVersion==2 && current("pure","tests").deliveryVersion==1 &&
              row["needsConfirmation"]==recover && row["status"]==(recover?"verifying":"completed"),
              "Matching candidates did not restore a single confirmation path");
        RequirementChecks::workspace(*requirements_,"p",row,"current",recover);
        check(rowFor("pure")["status"]=="completed","Retest confirmation did not survive restart");
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        workspace_ = api->GetAgentModule<IDispatchWorkspace>("CollaborationModule");
        journal_ = api->GetAgentModule<IWorkflowJournal>("CollaborationModule");
        repair_ = api->GetAgentModule<ISignedDeliveryRepair>("CollaborationModule");
        requirements_ = api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
        return requirements_ && workspace_ && journal_ && repair_ && AgentGetModule(api,sessions_,SessionModule)
               && AgentGetModule(api,collab_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        root_ = QFileInfo(QDir(QCoreApplication::instance()->property("agentapp.dataDirectory").toString()).filePath("../project")).canonicalFilePath();
        const auto pass = qEnvironmentVariable("AGENT_TEST_ACCEPTANCE_PASS");
        if (pass.startsWith("reviews-")) {
            if (pass=="reviews-seed") prepareReviews();
            else if (!reviewRestart(pass)) { done_=false; return; }
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        if (pass.startsWith("damage-")) {
            damagedBranch(pass);
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        if (pass.startsWith("root-")) {
            missingRoot(pass);
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        if (pass.startsWith("branches")) {
            branchScenario(pass);
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        if (pass=="pending-seed" || pass=="pending-restart") {
            interruptedRetest(pass=="pending-seed");
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        if (pass == "deliver") {
            const auto a = open("reports","impl","Share the version number","standard");
            const auto b = open("reports","tests","Share the contract name","standard");
            check(sign(deliver(a,{})) && sign(deliver(b,{})),error_);
        }
        requirement("reports",true);
        if (pass == "recover" || pass == "recovered" || pass == "missing-verifier") {
            if (pass == "missing-verifier") missingVerifier();
            else {
                recoveredVerification();
                if (pass == "recover") {
                    const auto before = sessions_->Conversation("tests");
                    // Let posted dispatch work run after the restore barrier, without submitting a turn.
                    RequirementChecks::workspace(*requirements_,"p",rowFor("reports"),"not_applicable");
                    QCoreApplication::processEvents(QEventLoop::AllEvents);
                    recoveredVerification();
                    const auto after = sessions_->Conversation("tests");
                    check(!after.busy && after.lastTurnId == before.lastTurnId &&
                          after.messages.size() == before.messages.size(),
                          "Processing restored work started a verifier turn");
                }
            }
            std::puts("Verified integration acceptance");
            QCoreApplication::quit();
            return;
        }
        for (const auto& turn : QStringList{"standard","spec","debug"}) {
            if (pass == "deliver") firstDelivery(turn);
            else if (pass == "retest") retest(turn);
            else if (pass == "restore") restored(turn);
            else check(false,"Unknown integration pass");
        }
        // Run event-loop-driven scans only after the interrupted verification
        // has been recovered and all outstanding work has been signed.
        if (pass == "retest" || pass == "restore") {
            if (pass == "retest") singleDelivery();
            else workspaceCycle("single",current("single","impl"),false);
            RequirementChecks::workspace(*requirements_,"p",rowFor("reports"),"not_applicable");
            workspaceCycle("standard",current("standard","tests"),pass == "retest");
            for (const auto& turn : QStringList{"spec","debug"}) {
                RequirementChecks::workspace(*requirements_,"p",rowFor(turn),"current",pass == "retest");
                check(rowFor(turn)["status"] == "completed","Missing confirmed integration result");
            }
            contractedDelivery(pass == "retest");
        }
        std::puts("Verified integration acceptance");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(IntegrationAcceptanceView)

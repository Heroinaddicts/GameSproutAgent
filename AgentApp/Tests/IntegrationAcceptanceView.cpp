#include "ICollaborationModule.h"
#include "IDispatchWorkspace.h"
#include "../Modules/Shared/TicketBuildEvidence.h"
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
    const QString lead_ = "0147f4ef-98a1-547f-9bcb-a0d497a31c73";
    const QString source_ = "Implementation/version.go", test_ = "Checks/version_test.go";
    const QByteArray versionTwo_ = "package implementation\nconst Version = 2\n";
    QString root_, error_;
    bool done_ = false;

    CollaborationRequest current(const QString& turn, const QString& actor) const {
        for (const auto& ticket : collab_->Requests("p",lead_))
            if (ticket.origin.turnId == turn && ticket.responderId == actor) return ticket;
        throw std::runtime_error(("Missing ticket for " + turn + "/" + actor).toStdString());
    }

    CollaborationRequest open(const QString& turn, const QString& actor, const QString& title, const QString& mode) {
        const CollaborationOrigin origin{"lead-thread",turn,"Coordinate the version contract."};
        CollaborationRequest ticket;
        check(collab_->Create("p",lead_,actor,title,"Report the result",{},turn+"-create-"+actor,
                              ticket,error_,0,0,origin),error_);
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
    QString build(const CollaborationRequest& ticket, const QString& mode, bool ok = true) {
        ProjectToolCall call;
        call.name = "ticket_build";
        call.sessionId = ticket.responderId;
        call.ticketNumber = ticket.number;
        call.ticketRevision = ticket.revision;
        call.ticketDirectory = workspace_->TicketDirectory("p",ticket.number);
        call.callId = operation(ticket,ok ? "pass" : "fail");
        QStringList dirs;
        check(workspace_->PrepareWorkspace("p",call.sessionId,ticket.number,call.cwd,dirs,error_),error_);
        const QString scope = call.sessionId == "impl" ? "Implementation" : "Checks";
        check(call.cwd == root_ && dirs == QStringList{scope} && workspace_->UsesProjectDirectory("p",ticket.number),
              "Ticket lost its project or assigned scope");
        QJsonObject files;
        QJsonArray manifest;
        for (const auto& path : QStringList{"Checks",test_,"Implementation",source_,"go.mod"}) {
            QFile file(root_+"/"+path);
            if (QFileInfo(file).isDir()) {
                manifest.append(QJsonArray{path,QJsonValue::Null});
                continue;
            }
            check(file.open(QIODevice::ReadOnly),"Cannot read " + path);
            const auto digest = sha(file.readAll());
            files.insert(path,digest);
            manifest.append(QJsonArray{path,digest});
        }
        const auto version = sha(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        const QJsonObject receipt{{"kind","build"},{"system","go"},{"mode",mode},{"cwd","."},{"ok",ok},
            {"exit_code",ok ? 0 : 1},{"candidate_version",version},{"original_call_id",call.callId},
            {"reused",false},{"evidence_kind","executed"}};
        if (ok) check(TicketBuildEvidence::record(call,receipt,files,error_),error_);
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
        workspace_->SignAsync("p",lead_,ticket.number,ticket.revision,"Checked version contract",operation(ticket,"sign"),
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
        const auto call = build(tests,"test");
        if (tests.workflow["mode"] == "spec")
            advance(tests,"verify",{{"id","positive"},{"callId",call},{"evidence","TestVersion passed"}});
        const auto delivery = deliver(tests,tests.workflow["mode"] == "standard" ? QStringList{} : QStringList{test_});
        check(sign(delivery),error_);
    }

    void rejectStale(const CollaborationRequest& impl) {
        check(!sign(impl) && error_.contains("ticket_build") && error_.contains("mode=test"),
              "The final review must request a fresh test of the current inputs");
        const auto saved = current(impl.origin.turnId,"impl");
        check(saved.status == "delivered" && saved.revision == 3 && saved.history.size() == 3 &&
              saved.history.last().snapshotId == impl.history.last().snapshotId && !saved.history.last().received,
              "Failed sign-off changed the delivery");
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
        verifyAndSign(tests);

        write(source_,versionTwo_);
        build(impl,"default");
        const auto delivery = deliver(impl,{source_});
        CollaborationRequest result;
        check(!collab_->Apply("p",lead_,delivery.number,delivery.revision,"sign","Checked version contract",{},
                              operation(delivery,"sign"),result,error_) && error_.contains("mode=test"),
              "Synchronous sign-off bypassed integration acceptance");
        rejectStale(delivery);
    }

    void retest(const QString& turn) {
        const auto impl = current(turn,"impl"), signedTests = current(turn,"tests");
        check(signedTests.status == "signed" && signedTests.revision == 4 && signedTests.deliveryVersion == 1,
              "Restart lost the independent first delivery");
        rejectStale(impl);
        CollaborationRequest tests;
        check(repair_->Reopen("p",lead_,signedTests.number,4,1,"Implementation changed after tests",
                              operation(signedTests,"reopen"),tests,error_),error_);
        check(tests.revision == 5 && !journal_->ObserveWorkflow("p","tests",tests.number,2,"ticket_build",
              "stale-reply",true,{},error_),"Reopened ticket accepted a receipt from the previous run");
        verifyAndSign(tests);
        // Both receipts now agree. A subsequent edit in the project must still block sign-off.
        write(source_,"package implementation\nconst Version = 3\n");
        check(!sign(impl) && error_.contains("ticket_build") && current(turn,"impl").revision == 3,
              "Matching receipts bypassed the live project check");
        write(source_,versionTwo_);
        check(!sign(impl,true) && !error_.isEmpty() && current(turn,"impl").revision == 3,
              "Cancelled review consumed a revision");
        check(sign(impl) && sign(impl),error_); // Retry, then replay the very same operation.
    }

    void restored(const QString& turn) const {
        const auto impl = current(turn,"impl"), tests = current(turn,"tests");
        check(impl.status == "signed" && impl.revision == 4 && impl.deliveryVersion == 1 &&
              tests.status == "signed" && tests.revision == 7 && tests.deliveryVersion == 2 &&
              tests.history.at(3).action == "sign" && tests.history.at(4).action == "reopen" &&
              tests.history.at(5).action == "deliver","Lost independent deliveries or duplicated a sign-off");
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        workspace_ = api->GetAgentModule<IDispatchWorkspace>("CollaborationModule");
        journal_ = api->GetAgentModule<IWorkflowJournal>("CollaborationModule");
        repair_ = api->GetAgentModule<ISignedDeliveryRepair>("CollaborationModule");
        return workspace_ && journal_ && repair_ && AgentGetModule(api,collab_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        root_ = QFileInfo(QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR")).filePath("../project")).canonicalFilePath();
        const auto pass = qEnvironmentVariable("AGENT_TEST_ACCEPTANCE_PASS");
        if (pass == "deliver") {
            const auto a = open("reports","impl","Share the version number","standard");
            const auto b = open("reports","tests","Share the contract name","standard");
            check(sign(deliver(a,{})) && sign(deliver(b,{})),error_);
        }
        for (const auto& turn : QStringList{"standard","spec","debug"}) {
            if (pass == "deliver") firstDelivery(turn);
            else if (pass == "retest") retest(turn);
            else if (pass == "restore") restored(turn);
            else check(false,"Unknown integration pass");
        }
        std::puts("Verified integration acceptance");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(IntegrationAcceptanceView)

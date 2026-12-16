#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include "IDispatchWorkspace.h"
#include "AgentStateFile.h"
#include <QVariant>
#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QEventLoop>
#include <QTimer>
#include <QJsonArray>
#include <QUuid>
#include <stdexcept>

namespace {
void check(bool passed, const QString& message) {
    if (!passed) throw std::runtime_error(message.toStdString());
}

class CollaborationStateView final : public AgentApp::IAgentView {
    ICollaborationModule* collab_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    IDispatchWorkspace* workspace_ = nullptr;
    ICoordinatorDeliveryRepair* repair_ = nullptr;
    CollaborationRequest result_;
    QString error_;
    bool done_ = false;
    const QString lead_ = "0147f4ef-98a1-547f-9bcb-a0d497a31c73";
    const CollaborationOrigin origin_{"lead-thread","first-turn","Share the public query snapshot and its independent results."};
    const CollaborationOrigin feedback_{"lead-thread","human-feedback","Resubmit the signed snapshot and keep the independent results."};

    bool dispatch(const QString& actor, const QString& peer, const CollaborationOrigin& origin, const QString& op) {
        // These fixtures exercise archival and recovery with manually prepared snapshots.
        return collab_->Create("p",actor,peer,"Public query "+op,"Acceptance "+op,{},op,result_,error_,0,0,origin,0);
    }

    bool apply(QString actor, int revision, QString action, QString key, QString note = {}, QStringList files = {}) {
        return collab_->Apply("p",actor,1,revision,action,note,files,key,result_,error_);
    }
    bool create(QString responder = "runtime", QString op = "create-1", QString task = {}) {
        return collab_->Create("p","editor",responder,"Asset query","Signature and test",task,op,result_,error_);
    }
    CollaborationRequest current(QString actor = "editor") const {
        const auto list = collab_->Requests("p",actor);
        check(list.size() == 1,"Wrong request count");
        return list.first();
    }
    void writeSignature(const QByteArray& content) {
        const auto path = QDir(QCoreApplication::instance()->property("agentapp.dataDirectory").toString()).filePath("../project/interface.h");
        QFile source(path);
        check(source.open(QIODevice::WriteOnly | QIODevice::Truncate) && source.write(content) == content.size(),
              "Cannot write signature fixture");
    }
    void first() {
        writeSignature("int version_one();\n");
        int updates = 0;
        const auto token = collab_->Subscribe([&](const QString& project,qint64 number){
            check(project == "p" && number == 1 && current().number == 1,"Premature collaboration notification");
            ++updates;
        });
        check(!create("editor") && !create("outside") && !create("runtime","create-1","missing-task"),
              "Invalid collaboration participants/task accepted");
        check(create(),error_);
        check(result_.number == 1 && result_.revision == 1 && result_.status == "open","Unexpected new request");
        check(create() && updates == 1 && !create("foundation"),"Replayed create duplicated or changed the request");
        check(collab_->Requests("q","editor").isEmpty() && collab_->Requests("p","foundation").isEmpty(),
              "Records leaked");
        check(!collab_->Acknowledge("p","editor",1,1,error_) &&
              !collab_->Acknowledge("p","outside",1,1,error_),"A sender or foreign session acknowledged the notice");
        check(collab_->Acknowledge("p","runtime",1,1,error_) && collab_->Acknowledge("p","runtime",1,1,error_) &&
              current("runtime").history.first().received && updates == 2,"Receipt was duplicated or signed the request");
        check(!apply("editor",1,"accept","take") && !apply("foundation",1,"accept","take") &&
              !apply("runtime",0,"accept","take"),"Wrong actor or revision admitted");

        // Block only our fixture's metadata destination. A failed transition must not notify or consume its operation id.
        const auto file = QDir(QCoreApplication::instance()->property("agentapp.dataDirectory").toString()).filePath("collaborations/1.json");
        check(QFile::rename(file,file+".tmp") && QDir().mkdir(file),"Cannot inject write failure");
        check(!apply("runtime",1,"accept","take") && current().status == "open" && updates == 2,
              "Failed write changed the request");
        check(QDir().rmdir(file) && QFile::rename(file+".tmp",file),"Cannot restore metadata path");
        check(apply("runtime",1,"accept","take") && updates == 3,error_);
        check(apply("runtime",1,"accept","take") && !apply("runtime",1,"accept","take","changed") && updates == 3,
              "Mismatched accept replay");
        check(!apply("runtime",2,"deliver","r1",{},{"interface.h"}),"Empty delivery admitted");
        check(!apply("runtime",2,"deliver","r1","v1",{"../missing"}),"Unsafe path admitted");
        check(apply("runtime",2,"deliver","r1","v1",{"interface.h"}) && updates == 4,error_);
        check(result_.deliveryVersion == 1 && result_.status == "delivered" &&
              !result_.history.last().received && !result_.history.last().snapshotId.isEmpty(),"R1 delivery missing");
        collab_->Unsubscribe(token);
    }
    void restore() {
        auto r = current("runtime");
        check(r.revision == 3 && r.status == "delivered" && r.history.first().received &&
              !r.history.last().received,"Lost unacknowledged R1 or restored with wrong status");
        const auto v1 = r.history.last().snapshotId;
        auto files = changes_->Files("p",v1,error_);
        check(files.size() == 1 && files.first().content == "int version_one();\n","Lost R1 content");
        check(!apply("runtime",3,"sign","sign") && !apply("editor",2,"sign","sign") &&
              !apply("editor",3,"return","back"),"Accepted wrong reviewer/revision/blank return");
        check(apply("editor",3,"return","back","Rename method"),error_);
        check(current().history.at(2).received,"Responding lost R1's receipt");
        writeSignature("int version_two();\n");
        check(apply("runtime",4,"deliver","r2","v2",{"interface.h"}),error_);
        const auto v2 = result_.history.last().snapshotId;
        check(v2 != v1 && result_.deliveryVersion == 2,"R2 replaced R1");
        check(apply("runtime",2,"deliver","r1","v1",{"interface.h"}) && result_.revision == 5 &&
              !apply("editor",3,"sign","sign-r1"),"Replayed R1 produced a new snapshot or signed R2");
        files = changes_->Files("p",v1,error_);
        check(files.size() == 1 && files.first().content == "int version_one();\n","Working tree changed historical content");
        files = changes_->Files("p",v2,error_);
        check(files.size() == 1 && files.first().content == "int version_two();\n","R2 mismatch");
        check(apply("editor",5,"sign","sign-r2") && apply("editor",5,"sign","sign-r2") &&
              result_.revision == 6 && result_.status == "signed",error_);
        check(!apply("editor",6,"withdraw","withdraw"),"Terminal request reopened");
        check(create("runtime","create-2") && result_.number == 2,error_);
        check(collab_->Apply("p","editor",2,1,"withdraw","obsolete",{},"cancel",result_,error_) &&
              result_.status == "withdrawn" && collab_->Requests("p","runtime").size() == 2,error_);
    }
    void signedDelivery() {
        const auto inbox = collab_->Requests("p","runtime");
        check(inbox.size() == 2 && inbox[0].number == 1 && inbox[1].number == 2,"Duplicate or missing inbox entry");
        check(inbox[0].status == "signed" && inbox[0].revision == 6 && inbox[0].deliveryVersion == 2 &&
              !inbox[0].history.last().received && inbox[1].status == "withdrawn","Incorrect terminal state after restart");
        check(apply("editor",5,"sign","sign-r2") && result_.revision == 6 && result_.history.size() == 6,
              "Replayed signature changed history");
        check(collab_->Acknowledge("p","runtime",1,6,error_) && collab_->Acknowledge("p","runtime",1,6,error_),error_);
        const auto acknowledged = collab_->Requests("p","runtime");
        check(acknowledged[0].history.last().received && !acknowledged[1].history.last().received,
              "Acknowledging #1 consumed a different request");
        check(dispatch(lead_,"runtime",origin_,"route-1") && result_.number == 3,error_);
    }
    void restoredOrigin() {
        const QString evidence = "Independent check observed version_two returning an empty result.";
        auto reopen = [&](const QString& actor, int rev, int version, const QString& note, const QString& key) {
            return repair_->Reopen("p",actor,1,rev,version,note,key,result_,error_);
        };
        check(!reopen("runtime",6,2,evidence,"repair") && !reopen("foundation",6,2,evidence,"repair")
              && !reopen("editor",5,2,evidence,"repair") && !reopen("editor",6,1,evidence,"repair")
              && !reopen("editor",6,2,"   ","repair") && !apply("editor",6,"reopen","repair",evidence),
              "Signed repair accepted the wrong actor, revision, version, missing evidence or unversioned Apply");
        check(reopen("editor",6,2,evidence,"repair") && result_.number == 1 && result_.responderId == "runtime"
              && result_.status == "returned" && result_.revision == 7 && result_.deliveryVersion == 2
              && result_.history[5].action == "sign" && result_.history.last().note == evidence,error_);
        check(reopen("editor",6,2,evidence,"repair") && result_.revision == 7 &&
              !reopen("editor",6,2,evidence,"second-repair") && !reopen("editor",7,2,evidence,"second-repair")
              && !reopen("editor",6,1,evidence,"repair") && !reopen("editor",6,2,"changed","repair"),
              "Duplicate or mismatched repair was recorded");
        writeSignature("int version_three();\n");
        check(apply("runtime",7,"deliver","r3","corrected",{"interface.h"}) && result_.revision == 8
              && result_.deliveryVersion == 3 && result_.status == "delivered",error_);
        check(!apply("editor",5,"sign","wrong-review") && apply("editor",8,"sign","sign-r3","R3 verified")
              && result_.status == "signed" && result_.revision == 9,error_);
        const auto before = collab_->Requests("p",lead_);
        check(before.size() == 1 && before.first().number == 3,"Missing saved coordination receipt");
        check(dispatch(lead_,"runtime",origin_,"model-reworded-goal") && result_.number == 3 &&
              result_.origin == origin_ && result_.acceptance == "Acceptance route-1" &&
              result_.revision == before.first().revision && collab_->Requests("p",lead_).size() == 1,
              "Same user turn assigned duplicate work after restart");
        check(dispatch(lead_,"foundation",origin_,"route-tests") && result_.number == 4,error_);
        auto other = origin_;
        other.userRequest = "Wrong user input";
        check(!dispatch(lead_,"runtime",other,"stale-input"),"Mismatched user input changed an origin");
        other.turnId = "next-turn";
        check(dispatch(lead_,"runtime",other,"new-goal") && result_.number == 5,error_);
        check(!dispatch("editor","runtime",other,"foreign-actor"),"Component bound a coordinator's user turn");
        check(collab_->Apply("p",lead_,5,1,"withdraw","",{},"cancel-route",result_,error_) &&
              dispatch(lead_,"runtime",other,"retry-cancelled") && result_.number == 5 && result_.status == "withdrawn",
              "Retry reopened a cancelled assignment");
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        workspace_ = api->GetAgentModule<IDispatchWorkspace>("CollaborationModule");
        repair_ = api->GetAgentModule<ICoordinatorDeliveryRepair>("CollaborationModule");
        return repair_ && workspace_ && AgentGetModule(api,collab_,CollaborationModule) && AgentGetModule(api,changes_,ChangeSetModule);
    }
    void workspaces() {
        check(QCoreApplication::applicationName() == QStringLiteral("AgentApp"), "Unstable application data namespace");
        const auto repaired = collab_->Requests("p","editor").first();
        check(repaired.number == 1 && repaired.revision == 9 && repaired.deliveryVersion == 3 &&
              repaired.history[5].action == "sign" && repaired.history[6].action == "reopen" &&
              repaired.history[6].deliveryVersion == 2 && repaired.history[7].action == "deliver" &&
              repaired.history[8].action == "sign","Lost signed repair history on restart");
        const auto r2 = changes_->Files("p",repaired.history[4].snapshotId,error_);
        const auto r3 = changes_->Files("p",repaired.history[7].snapshotId,error_);
        check(r2.size() == 1 && r2[0].content == "int version_two();\n" &&
              r3.size() == 1 && r3[0].content == "int version_three();\n","Repair overwrote the earlier snapshot");
        auto origin = origin_;
        origin.turnId = "workspace-test";
        const auto open = [&](const QString& peer) {
            check(dispatch(lead_,peer,origin,origin.turnId+"-assign-"+peer),error_);
            const auto number = result_.number;
            check(collab_->Apply("p",peer,number,1,"accept","",{},"accept-"+QString::number(number),result_,error_),error_);
            return number;
        };
        const auto impl = open("impl-sandbox"), tests = open("test-sandbox");
        const auto realRoot = QFileInfo(QDir(QCoreApplication::instance()->property("agentapp.dataDirectory").toString()).filePath("../project")).canonicalFilePath();
        const QString file = "Implementation/contract.go";
        // A previous release left these two tickets in private workspaces. Seed the persisted format.
        const auto group = QString::fromLatin1(QCryptographicHash::hash(
            QJsonDocument(QJsonArray{lead_,origin.threadId,origin.turnId}).toJson(QJsonDocument::Compact),
            QCryptographicHash::Sha256).toHex());
        const auto store = QDir(workspace_->TicketDirectory("p",impl)).absoluteFilePath("../../baselines/" + group);
        auto seedCopy = [&](const QString& destination) {
            check(QDir().mkpath(destination + "/Implementation") && QDir().mkpath(destination + "/Checks"),destination);
            check(QFile::copy(realRoot + "/" + file,destination + "/" + file),destination);
        };
        auto seedLegacyTicket = [&](qint64 number, const QString& actor, const QString& scope) {
            const auto ticket = workspace_->TicketDirectory("p",number);
            seedCopy(ticket + "/workspace");
            check(AgentApp::StateFile::Save(ticket + "/identity.json",{{"projectId","p"},{"actorId",actor},
                {"number",number},{"group",group},{"writableDirectories",QJsonArray{scope}},
                {"workspaceId",QUuid::createUuid().toString(QUuid::WithoutBraces)}},error_),error_);
        };
        seedLegacyTicket(impl,"impl-sandbox","Implementation");
        seedLegacyTicket(tests,"test-sandbox","Checks");
        seedCopy(QDir::cleanPath(store));
        QString implRoot, testRoot, forbidden;
        QStringList dirs;
        check(!workspace_->PrepareWorkspace("p","test-sandbox",impl,forbidden,dirs,error_),"Foreign ticket opened");
        check(workspace_->PrepareWorkspace("p","impl-sandbox",impl,implRoot,dirs,error_) && dirs == QStringList{"Implementation"},error_);
        check(workspace_->PrepareWorkspace("p","test-sandbox",tests,testRoot,dirs,error_) && dirs == QStringList{"Checks"},error_);
        check(implRoot != testRoot && !QFileInfo::exists(implRoot+"/.git") && !QFileInfo::exists(implRoot+"/tool.cache")
              && !QFileInfo::exists(implRoot+"/.env.local") && !QFileInfo::exists(implRoot+"/Implementation/external.go"),
              "Workspaces or private inputs leaked");
        const auto read = [&](const QString& root) {
            QFile f(QDir(root).filePath(file)); check(f.open(QIODevice::ReadOnly),f.errorString()); return f.readAll();
        };
        const auto write = [&](const QString& root, const QByteArray& value) {
            QFile f(QDir(root).filePath(file));
            check(f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(value) == value.size(),f.errorString());
        };
        check(read(implRoot) == "baseline","Untracked source missing");
        write(implRoot,"candidate R1");
        check(read(testRoot) == "baseline" && read(realRoot) == "baseline","Mutable draft leaked at write time");
        check(!workspace_->DeliverWorkspace("p","impl-sandbox",impl,2,"wrong root",{"Checks/file.go"},"bad-scope",result_,error_),"Out-of-scope delivery");
        // A stop before the archive callback cannot publish the delivery, or
        // consume its idempotency key. A subsequent retry commits exactly once.
        for (const bool cancel : {true,false}) {
            QEventLoop loop;
            bool active = true, replied = false, success = false;
            workspace_->DeliverAsync("p","impl-sandbox",impl,2,"candidate",{file},"candidate-1",
                [&]{ return active; },[&](bool ok, const CollaborationRequest& record, const QString& reason) {
                    replied = true;
                    success = ok;
                    result_ = record;
                    error_ = reason;
                    loop.quit();
                });
            check(!replied, "Attachment failed before asynchronous capture: " + error_);
            active = !cancel;
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            loop.exec();
            check(replied && success == active,"Stale or missing archive result: " + error_);
        }
        auto files = changes_->Files("p",result_.history.last().snapshotId,error_);
        check(files.size() == 1 && files.first().content == "candidate R1","Snapshot read from real project");
        check(workspace_->PrepareWorkspace("p","test-sandbox",tests,testRoot,dirs,error_) && read(testRoot) == "candidate R1",error_);
        // Simulate a restart after replacing the private file, before committing its import metadata.
        const auto digest = [](const QByteArray& v) { return QString::fromLatin1(QCryptographicHash::hash(v,QCryptographicHash::Sha256).toHex()); };
        const QJsonObject pending{{"path",file},{"before",digest("baseline")},{"after",digest("candidate R1")},{"import",true}};
        check(AgentApp::StateFile::Save(QFileInfo(testRoot).dir().filePath("imports.json"),
                                        {{"files",QJsonObject{}},{"pending",pending}},error_),error_);
        check(collab_->Apply("p",lead_,impl,3,"return","retry",{},"return-1",result_,error_),error_);
        check(workspace_->PrepareWorkspace("p","test-sandbox",tests,testRoot,dirs,error_) && read(testRoot) == "baseline",
              "Returned delivery still visible to verifier");
        write(implRoot,"candidate R2");
        check(workspace_->DeliverWorkspace("p","impl-sandbox",impl,4,"new candidate",{file},"candidate-2",result_,error_),error_);
        check(collab_->Apply("p",lead_,impl,5,"sign","verified",{},"sign-2",result_,error_),error_);
        check(workspace_->PrepareWorkspace("p","test-sandbox",tests,testRoot,dirs,error_)
              && read(testRoot) == "candidate R2" && read(realRoot) == "baseline","Approved candidate escaped its workspace");
        const auto unopened = open("foundation");
        check(workspace_->DeliverWorkspace("p","foundation",unopened,2,"verified",{file},"no-shell",result_,error_),error_);
        const auto unopenedFiles = changes_->Files("p",result_.history.last().snapshotId,error_);
        check(unopenedFiles.size() == 1 && unopenedFiles.first().content == "baseline",
              "A new ticket must deliver the actual project contents, even before its first tool call");
        check(collab_->Apply("p",lead_,unopened,3,"withdraw","fixture finished",{},"withdraw-copy",result_,error_),error_);
        origin.turnId = "independent-user-request";
        const auto independent = open("test-sandbox");
        QString independentRoot;
        check(workspace_->PrepareWorkspace("p","test-sandbox",independent,independentRoot,dirs,error_)
              && independentRoot == realRoot && dirs == QStringList{"Checks"} && read(independentRoot) == "baseline"
              && !QFileInfo::exists(workspace_->TicketDirectory("p",independent) + "/workspace"),
              "New tickets must use the configured project directory and assigned scope");
        const auto manifest = workspace_->TicketDirectory("p",independent) + "/identity.json";
        QJsonObject identity;
        check(AgentApp::StateFile::Load(manifest,identity,error_) && identity["actorId"] == "test-sandbox",error_);
        auto reassigned = identity;
        reassigned["actorId"] = "impl-sandbox";
        check(AgentApp::StateFile::Save(manifest,reassigned,error_),error_);
        check(!workspace_->PrepareWorkspace("p","test-sandbox",independent,forbidden,dirs,error_) && !error_.isEmpty(),
              "A live ticket silently adopted another responder's workspace");
        check(AgentApp::StateFile::Save(manifest,identity,error_) &&
              workspace_->PrepareWorkspace("p","test-sandbox",independent,independentRoot,dirs,error_) &&
              independentRoot == realRoot && dirs == QStringList{"Checks"},"Restored workspace lost its original scope");
        QFile draft(QDir(independentRoot).filePath("Checks/direct.txt"));
        check(draft.open(QIODevice::NewOnly | QIODevice::WriteOnly) && draft.write("direct draft") == 12,draft.errorString());
        draft.close();
        check(repair_->ReopenFromTurn("p",lead_,impl,6,2,"Observed defect in candidate R2","workspace-repair",
                                      feedback_,result_,error_),error_);
        QString reopenedRoot;
        check(workspace_->PrepareWorkspace("p","impl-sandbox",impl,reopenedRoot,dirs,error_)
              && reopenedRoot == implRoot && read(reopenedRoot) == "candidate R2" && read(realRoot) == "baseline",
              "Signed repair abandoned its original workspace");
        // The verifier can stay idle through the entire repair and still have the
        // signed R2 imported when the replacement appears. Preserve its own edits.
        QFile testCase(QDir(testRoot).filePath("Checks/independent.spec"));
        check(testCase.open(QIODevice::WriteOnly) && testCase.write("independent test") == 16,testCase.errorString());
        testCase.close();
        write(implRoot,"candidate R3");
        check(workspace_->DeliverWorkspace("p","impl-sandbox",impl,7,"corrected",{file},"workspace-r3",result_,error_),error_);
        const auto newReceipt = result_.history.last();
        const auto corrected = changes_->Files("p",newReceipt.snapshotId,error_);
        check(newReceipt.deliveryVersion == 3 && corrected.size() == 1 && corrected[0].content == "candidate R3",error_);
        write(testRoot,"locally edited R2");
        QString refreshedRoot;
        check(!workspace_->PrepareWorkspace("p","test-sandbox",tests,refreshedRoot,dirs,error_) &&
              read(testRoot) == "locally edited R2","New delivery overwrote a modified import");
        write(testRoot,"candidate R2");
        check(workspace_->PrepareWorkspace("p","test-sandbox",tests,refreshedRoot,dirs,error_) &&
              refreshedRoot == testRoot && read(testRoot) == "candidate R3" && read(realRoot) == "baseline" &&
              testCase.open(QIODevice::ReadOnly) && testCase.readAll() == "independent test",
              "Idle verifier failed to advance its candidate or lost its own tests");
    }
    void restoredRepairTurn() {
        auto original = collab_->Requests("p",lead_);
        const auto direct = std::find_if(original.cbegin(),original.cend(),[](const auto& request) {
            return request.origin.turnId == "independent-user-request" && request.responderId == "test-sandbox";
        });
        QString root;
        QStringList dirs;
        check(direct != original.cend() && workspace_->PrepareWorkspace("p","test-sandbox",direct->number,root,dirs,error_),error_);
        const auto realRoot = QFileInfo(QDir(QCoreApplication::instance()->property("agentapp.dataDirectory").toString()).filePath("../project")).canonicalFilePath();
        QFile draft(QDir(root).filePath("Checks/direct.txt"));
        check(root == realRoot && dirs == QStringList{"Checks"} && draft.open(QIODevice::ReadOnly)
              && draft.readAll() == "direct draft","Restart lost the live project binding or draft");
        auto tests = std::find_if(original.cbegin(),original.cend(),[](const auto& request) {
            return request.origin.turnId == "workspace-test" && request.responderId == "test-sandbox";
        });
        check(tests != original.cend(),"Lost original test assignment");
        check(dispatch(lead_,"test-sandbox",feedback_,"new-call-after-restart") && result_.number == tests->number
              && result_.revision == tests->revision && collab_->Requests("p",lead_).size() == original.size(),
              "Repair follow-up duplicated or modified the independently assigned sibling");
        auto changed = feedback_;
        changed.userRequest += "different goal";
        check(!dispatch(lead_,"test-sandbox",changed,"tampered-feedback"),"Inconsistent feedback origin accepted");
        check(dispatch(lead_,"runtime",feedback_,"unbound-peer") && result_.origin == feedback_,
              "Repair prevented dispatch to an unbound owner");
        check(dispatch(lead_,"foundation",feedback_,"withdrawn-peer") && result_.origin == feedback_,
              "An already withdrawn assignment was treated as pending");
        changed.turnId = "independent-feedback";
        check(dispatch(lead_,"test-sandbox",changed,"independent-owner") && result_.origin == changed,
              "A new user turn inherited an earlier repair");
    }
    void workflow() {
        const CollaborationOrigin origin{"lead-thread","workflow-spec","Handle an empty query."};
        const auto open = [&](const QString& title) {
            return collab_->Create("p",lead_,"impl-sandbox",title,"Reject empty queries",{},
                                   "spec-create",result_,error_,0,0,origin,0);
        };
        check(open("Implement the specification for the query contract"),error_);
        const auto number = result_.number;
        check(result_.workflow["mode"] == "spec" && result_.workflow["stage"] == "propose"
              && !open("Share the current query contract"),"A replay changed the ticket workflow");
        const QJsonObject item{{"id","empty-input"},{"requirement","Reject empty queries"},
                               {"task","Guard the entry point"},{"check","test"}};
        const QJsonObject plan{{"proposal","Query contract"},{"design","Validate before lookup"},
                               {"items",QJsonArray{item}}};
        const auto propose = [&](const QString& actor, int revision) {
            return collab_->AdvanceWorkflow("p",actor,number,revision,"propose",plan,result_,error_);
        };
        check(!propose("impl-sandbox",1),"Unaccepted ticket admitted a plan");
        check(collab_->Apply("p","impl-sandbox",number,1,"accept","",{},"spec-accept",result_,error_),error_);
        check(!propose(lead_,2) && !propose("test-sandbox",2) && !propose("impl-sandbox",1)
              && !propose("impl-sandbox",3),"Wrong actor or revision admitted a plan");
        check(propose("impl-sandbox",2) && result_.workflow["stage"] == "apply",error_);
        check(!collab_->Create("p","impl-sandbox","test-sandbox","Implement a change","Edit the source file",{},
                               "spec-child",result_,error_,number,2),"Planning ticket delegated an implementation");
        check(collab_->AdvanceWorkflow("p","impl-sandbox",number,2,"apply",{},result_,error_)
              && result_.workflow["stage"] == "implement",error_);
        check(collab_->AdvanceWorkflow("p","impl-sandbox",number,2,"task",
                  {{"id","empty-input"},{"result","Added a guard"}},result_,error_),error_);
        check(result_.revision == 2 && result_.history.size() == 2 && result_.workflow["stage"] == "verify"
              && !result_.workflow.contains("build"),"Planning consumed a dispatch revision or certified an untested change");
    }
    void restoredWorkflow() {
        const auto read = [&] {
            const auto inbox = collab_->Requests("p","impl-sandbox");
            const auto found = std::find_if(inbox.cbegin(),inbox.cend(),[](const auto& r) {
                return r.origin.turnId == "workflow-spec";
            });
            check(found != inbox.cend(),"Lost spec ticket on restart");
            return *found;
        };
        const auto saved = read();
        const auto& state = saved.workflow;
        const auto items = state["items"].toArray();
        check(saved.requesterId == lead_ && saved.status == "accepted" && saved.revision == 2
              && saved.history.size() == 2 && saved.deliveryVersion == 0 && state["mode"] == "spec"
              && state["stage"] == "verify" && state["version"] == 1 && state["proposal"] == "Query contract"
              && state["design"] == "Validate before lookup" && !state.contains("build") && items.size() == 1,
              "Workflow or dispatch state did not survive restart");
        const auto item = items.first().toObject();
        check(item["id"] == "empty-input" && item["requirement"] == "Reject empty queries"
              && item["task"] == "Guard the entry point" && item["check"] == "test"
              && item["result"] == "Added a guard" && !item.contains("verification"),
              "Restored task lost its identity, result or test requirement");
        const auto number = saved.number;
        auto* journal = dynamic_cast<IWorkflowJournal*>(collab_);
        check(journal && !journal->ObserveWorkflow("p",lead_,number,2,"ticket_build","foreign",true,{},error_)
              && !journal->ObserveWorkflow("p","impl-sandbox",number,1,"ticket_build","old",true,{},error_),
              "Receipt admitted from the requester or a stale revision");
        const QJsonObject claim{{"id","empty-input"},{"callId","invented"},{"evidence","All tests passed"}};
        check(!collab_->AdvanceWorkflow("p","impl-sandbox",number,2,"verify",claim,result_,error_),
              "Self-reported evidence verified a task without a host receipt");
        const QStringList files{"Implementation/contract.go"};
        check(!collab_->Apply("p","impl-sandbox",number,2,"deliver","Ready",files,"spec-direct",result_,error_)
              && error_.contains("ticket_build"),"Direct delivery bypassed the build requirement");
        check(!workspace_->DeliverWorkspace("p","impl-sandbox",number,2,"Ready",files,"spec-deliver",result_,error_)
              && error_.contains("ticket_build"),"Workspace delivery bypassed the build requirement");
        check(!collab_->AdvanceWorkflow("p",lead_,number,2,"sync",{},result_,error_)
              && !collab_->AdvanceWorkflow("p",lead_,number,2,"archive",{},result_,error_),
              "An unsigned spec was published");
        const auto after = read();
        check(after.workflow == state && after.revision == 2 && after.history.size() == 2
              && after.deliveryVersion == 0 && after.publishedSpecs.isEmpty(),
              "Rejected operations changed the restored ticket");
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        const auto pass = qEnvironmentVariable("AGENT_TEST_COLLABORATION_PASS");
        if (pass == "first") first();
        else if (pass == "restore") restore();
        else if (pass == "signed") signedDelivery();
        else if (pass == "origin") restoredOrigin();
        else if (pass == "restored-repair-turn") restoredRepairTurn();
        else if (pass == "workflow") workflow();
        else if (pass == "workflow-restore") restoredWorkflow();
        else workspaces();
        std::puts("Verified collaboration state");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(CollaborationStateView)

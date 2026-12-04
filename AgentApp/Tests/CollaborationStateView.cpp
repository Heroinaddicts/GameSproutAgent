#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <stdexcept>

namespace {
void check(bool passed, const QString& message) {
    if (!passed) throw std::runtime_error(message.toStdString());
}

class CollaborationStateView final : public AgentApp::IAgentView {
    ICollaborationModule* collab_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    CollaborationRequest result_;
    QString error_;
    bool done_ = false;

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
        const auto path = QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR")).filePath("../project/interface.h");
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
        const auto file = QDir(qEnvironmentVariable("AGENTAPP_DATA_DIR")).filePath("collaborations/1.json");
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
    }
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,collab_,CollaborationModule) && AgentGetModule(api,changes_,ChangeSetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        const auto pass = qEnvironmentVariable("AGENT_TEST_COLLABORATION_PASS");
        if (pass == "first") first();
        else if (pass == "restore") restore();
        else signedDelivery();
        std::puts("Verified collaboration state");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(CollaborationStateView)

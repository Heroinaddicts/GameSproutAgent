#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "IContextBudgetModule.h"
#include "AgentStateFile.h"
#include <QVariant>
#include <QApplication>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QTimer>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition, const char* why) { if (!condition) throw std::runtime_error(why); }

class ExecutionRecoveryView final : public AgentApp::IAgentView {
    IProjectExecutionModule* gate_ = nullptr;
    IProjectModule* projects_ = nullptr;
    IContextBudgetModule* budget_ = nullptr;
    bool done_ = false;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,gate_,ProjectExecutionModule) && AgentGetModule(api,projects_,ProjectModule)
            && AgentGetModule(api,budget_,ContextBudgetModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void CheckPolicy(const QString& mode, bool snapshot = false) {
        const QDir profile(projects_->DataDirectory());
        const auto path = profile.filePath("budget/sessions.json");
        QJsonObject registry;
        QString error;
        require(AgentApp::StateFile::Load(path,registry,error,2) && registry["version"] == 2 &&
                registry["executionPolicy"].toObject() == QJsonObject{{"version",1},{"mode",mode}},
                "Budget registry did not publish the current execution mode");
        if (!snapshot) return;
        QJsonObject projectState;
        require(AgentApp::StateFile::Load(profile.filePath("projects.json"),projectState,error) &&
                projectState["executionMode"] == mode, "Host did not persist the selected mode");
        const auto agents = registry["agents"].toObject();
        require(agents["a"].toObject()["thread"] == "parent" && agents["a"].toObject()["reviewerModel"] == "local"
                && agents.contains("guardian/a") && agents["b"].toObject()["thread"] == "sibling"
                && agents["isolated"].toObject()["thread"] == "cross", "Mode change lost a live binding");
        require(QFile::copy(path,profile.filePath(mode+".json")), "Cannot preserve published relay policy");
    }
    bool Bind(const QString& id, const QString& project, const QString& thread, QString& error,
              const QString& reviewer = {}) {
        const auto cwd = QDir::cleanPath(QDir(projects_->DataDirectory()).absoluteFilePath("../"+project));
        const QJsonObject context{{"session_id",id},{"project_id",project},{"host_os","fixture"},
            {"shell","fixture"},{"cwd",cwd},{"workspace_roots",QJsonArray{cwd}}};
        return budget_->Bind(id,AgentContextRole::ComponentLead,thread,error,reviewer,project,context);
    }
    QString StartRelay() {
        // Start the loopback listener only. No model requests are sent.
        QString endpoint, failure;
        QEventLoop loop;
        budget_->EnsureEndpoint([&](const QString& url,const QString& error) {
            endpoint = url;
            failure = error;
            loop.quit();
        });
        QTimer::singleShot(8000,&loop,&QEventLoop::quit);
        if (endpoint.isEmpty() && failure.isEmpty()) loop.exec();
        require(endpoint.startsWith("http://127.0.0.1:") && failure.isEmpty(), "Cannot start isolated policy relay");
        return endpoint;
    }
    void CheckFailedPublication() {
        const bool hasPython = !QCoreApplication::instance()->property("agentapp.pythonProgram").toString().isEmpty();
        const auto previous = hasPython ? StartRelay() : QString{};
        QEventLoop loop;
        QString disconnected, error;
        budget_->SetDisconnectHandler([&](const QString& reason) { disconnected = reason; loop.quit(); });
        const auto path = QDir(projects_->DataDirectory()).filePath("budget/sessions.json");
        const auto backup = path + ".saved";
        require(QFile::rename(path,backup) && QDir().mkdir(path),"Cannot obstruct the test policy");
        require(projects_->SetExecutionMode(ProjectCollaborationMode::Serial,error),"Cannot persist serial project mode");
        if (hasPython && disconnected.isEmpty()) {
            QTimer::singleShot(5000,&loop,&QEventLoop::quit);
            loop.exec();
        }
        budget_->SetDisconnectHandler({});
        require(!hasPython || disconnected.contains(QStringLiteral("执行策略")), "Previous parallel relay survived a failed policy update");
        error.clear();
        require(!Bind("b","p","sibling",error) && !error.isEmpty(), "Unchanged binding bypassed failed publication");
        bool rejected = false;
        budget_->EnsureEndpoint([&](const QString& endpoint,const QString& reason) {
            rejected = endpoint.isEmpty() && reason.contains(QStringLiteral("执行策略"));
        });
        require(rejected, "Endpoint handed out with stale execution policy");
        require(QDir().rmdir(path) && QFile::rename(backup,path),"Cannot restore the test policy");
        error.clear();
        require(Bind("b","p","sibling",error),"Unchanged binding did not retry publishing serial policy");
        CheckPolicy("serial");
        if (hasPython) require(StartRelay() != previous,"Reused stale relay after retry");
        require(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel,error),"Cannot resume parallel mode");
        CheckPolicy("parallel");
    }
    void CheckBulkAdmission() {
        // Exercise the asynchronous gate, invalidating the plan between
        // snapshot and commit. In serial mode only the next FIFO actor may run.
        QStringList starts;
        QEventLoop loop;
        for (int i=0; i<64; ++i) {
            const auto actor = QString::number(i);
            require(gate_->Acquire("p",actor,actor,"thread-"+actor,[&,actor] {
                starts.append(actor);
                loop.quit();
            },{}),"Cannot queue bulk work");
        }
        QCoreApplication::processEvents();
        require(gate_->CancelQueued("0"),"First actor was not cancelled");
        QTimer::singleShot(5000,&loop,&QEventLoop::quit);
        loop.exec();
        require(starts == QStringList{"1"}, "Stale bulk plan admitted the wrong actor");
        for (int i=2; i<64; ++i) require(gate_->CancelQueued(QString::number(i)), "Lost queued actor");
        gate_->Release("1",{});
        require(gate_->Work({}).isEmpty(), "Bulk gate did not drain");
    }
    void CheckAdmissionAndSaveFaults() {
        using Recovery = ProjectExecutionWork::Recovery;
        int admitted = 0, cancelled = 0, probes = 0;
        require(gate_->Prepare("p","cold","cold","tc",[&]{ ++cancelled; }),"Cannot prepare first actor");
        require(gate_->Acquire("p","next","next","tn",[&]{ ++admitted; },{}),"Cannot queue successor");
        QCoreApplication::processEvents();
        require(!admitted && !gate_->ReleasePrepared("next"),"Prepared slot was bypassed");
        require(gate_->ReleasePrepared("cold") && !gate_->ReleasePrepared("cold") && !cancelled,
                "Preflight failure cancelled or released the wrong submission");
        QCoreApplication::processEvents();
        require(admitted==1 && gate_->Submitting("next","tn",11),"Preflight failure did not advance FIFO once");
        gate_->AwaitingConfirmation("next","tn",11);
        gate_->SetRecoveryHandler([&](const ProjectExecutionWork&){ ++probes; return true; });
        require(!gate_->ReleasePrepared("next") && gate_->Work("p").first().recovery==Recovery::AwaitingConfirmation &&
                gate_->Recheck().contains(QStringLiteral("在线提交确认")) && !probes,
                "Live unconfirmed submission was rechecked or released");
        int successor=0;
        require(gate_->Acquire("q","second","second","t2",[&]{ ++successor; },{}),"Cannot queue second actor");
        require(!gate_->RejectSubmission("next","tn",10) && !gate_->RejectSubmission("next","foreign",11),
                "Wrong acknowledgement released live submission");
        QCoreApplication::processEvents();
        require(!successor && gate_->RejectSubmission("next","tn",11),"Explicit late refusal was not accepted");
        QCoreApplication::processEvents();
        require(successor==1 && gate_->Work("p").isEmpty(),"Late refusal did not release the FIFO successor");
        gate_->Release("second",{});
        require(gate_->Acquire("p","next","next","tn",[]{},{}),"Same thread blocked after refusal");
        QCoreApplication::processEvents();
        require(gate_->Submitting("next","tn",12) && !gate_->RejectSubmission("next","tn",11),
                "Stale refusal removed a later submission");
        gate_->Started("p","next","next","tn","first");
        require(!gate_->RejectSubmission("next","tn",12),"Confirmed turn removed by late refusal");
        const auto path = QDir(projects_->DataDirectory()).filePath("project-execution.json");
        const auto backup = path+".saved";
        require(QFile::rename(path,backup) && QDir().mkdir(path),"Cannot obstruct release journal");
        gate_->Release("next","first");
        require(gate_->Work("p").first().recovery==Recovery::Save &&
                gate_->Recheck().contains(QStringLiteral("保存执行状态失败")) && !probes,
                "Failed release should retry persistence without another service request");
        gate_->Started("p","next","next","tn","second");
        require(QDir().rmdir(path) && QFile::rename(backup,path),"Cannot restore release journal");
        require(gate_->Recheck().contains(QStringLiteral("已保存执行状态")) && !probes,
                "Confirmed turn update not saved on retry");
        gate_->Release("next","first");
        const auto active = gate_->Work("p");
        QJsonObject saved;
        QString error;
        require(active.size()==1 && active.first().turnId=="second" && active.first().phase=="running" &&
                AgentApp::StateFile::Load(path,saved,error) && saved["submitted"].toArray().size()==1 &&
                saved["submitted"].toArray().first().toObject()["turn"]=="second",
                "Delayed release removed a newer turn or saved a stale identity");
        gate_->Release("next","second");
        gate_->SetRecoveryHandler({});
        require(gate_->Work({}).isEmpty() && admitted==1 && !cancelled && !probes,"Unexpected admission or probe");
    }
    void CheckUnboundRecovery() {
        // A session may need its native receipt checked without ever having
        // crossed Submitting. Remember must not manufacture an execution slot.
        gate_->Remember("p","owner","owner","hint-only",{});
        require(gate_->Work("p").isEmpty(),"Empty turn hint became a submitted execution");
        const auto path = QDir(projects_->DataDirectory()).filePath("project-execution.json");
        QJsonObject current;
        QString error;
        require(AgentApp::StateFile::Load(path,current,error)
                && current["submitted"].isArray() && current["submitted"].toArray().isEmpty(),
                "Empty turn hint persisted a phantom execution");
        require(gate_->Acquire("p","owner","child","thread-c",[]{},{}),"Cannot reserve child");
        QCoreApplication::processEvents();
        require(gate_->Submitting("child","thread-c",23),"Cannot persist unbound submission");
        gate_->Reconcile("p","owner","child","thread-c",{},{});
        gate_->Reconcile("p","owner","child","thread-c",{},{QString{}});
        require(gate_->Work("p").size() == 1,"Late snapshot released a new submission");
        gate_->Disconnected();

        int starts = 0;
        QEventLoop retry;
        require(gate_->Acquire("q","next","next","thread-q",[&]{ ++starts; retry.quit(); },{}),
                "Cannot queue another project");
        gate_->Reconcile("q","owner","child","thread-c",{},{});
        gate_->Reconcile("p","other","child","thread-c",{},{});
        gate_->Reconcile("p","owner","other","thread-c",{},{});
        gate_->Reconcile("p","owner","child","other",{},{});
        gate_->Release("child",{});
        QCoreApplication::processEvents();
        require(starts == 0 && gate_->Work("p").size() == 1,"Unrelated receipt released recovery");

        // A directory at the journal path makes QSaveFile fail even under a privileged test account.
        const auto backup = path + ".saved";
        require(QFile::rename(path,backup) && QDir().mkdir(path),"Cannot obstruct the test journal");
        gate_->Reconcile("p","owner","child","thread-c",{},{});
        QCoreApplication::processEvents();
        const auto held = gate_->Work("p");
        require(starts == 0 && held.size() == 1 && held.first().phase == "recovering" &&
                held.first().recovery==ProjectExecutionWork::Recovery::Save,
                "Failed journal commit allowed cross-project admission");
        require(QDir().rmdir(path) && QFile::rename(backup,path),"Cannot restore the test journal");
        QTimer::singleShot(8000,&retry,&QEventLoop::quit);
        retry.exec();
        require(starts == 1 && gate_->Work("p").isEmpty(),"Journal retry needed another backend receipt");
        gate_->Reconcile("p","owner","child","thread-c",{},{});
        QCoreApplication::processEvents();
        require(starts == 1,"Duplicate recovery receipt admitted the waiting project twice");
        QJsonObject saved;
        require(AgentApp::StateFile::Load(path,saved,error) && saved["submitted"].isArray() &&
                saved["submitted"].toArray().isEmpty(),"Released actor remained in the journal");
        gate_->Release("next",{});
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        QString error;
        const bool before = qEnvironmentVariable("AGENT_EXECUTION_RECOVERY") == "before";
        auto pump = [] { QCoreApplication::processEvents(); };
        CheckPolicy("serial");
        if (before) {
            const auto member = [](const QString& id) {
                return QJsonObject{{"id",id},{"name",id},{"role","component"},{"relative_directories",QJsonArray{"."}}};
            };
            require(budget_->SetProjectSessions({{"p",QJsonArray{member("a"),member("b")}},
                                                  {"q",QJsonArray{member("isolated")}}},error),
                    "Cannot publish session directory");
            require(Bind("a","p","parent",error,"local") && Bind("b","p","sibling",error) &&
                    Bind("isolated","q","cross",error),"Cannot publish agent bindings");
            require(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel,error),"Cannot set parallel");
            CheckPolicy("parallel",true);
            CheckFailedPublication();
            require(gate_->Acquire("p","parent","parent","thread-p",[&]{
                require(gate_->Submitting("parent","thread-p",22),"Cannot write first submission");
                gate_->Started("p","parent","parent","thread-p","turn-p");
            },{}),"Cannot enqueue first");
            require(gate_->Acquire("p","owner","child","thread-c",[&]{
                require(gate_->Submitting("child","thread-c",23),"Cannot persist child");
                gate_->Started("p","owner","child","thread-c","turn-c");
            },{}),"Cannot enqueue second");
            pump();
            require(projects_->SetExecutionMode(ProjectCollaborationMode::Serial,error),"Cannot set serial");
            CheckPolicy("serial",true);
            bool admitted = false;
            require(gate_->Acquire("p","waiting","waiting","thread-w",[&]{ admitted = true; },{}),"Cannot enqueue third");
            pump();
            require(!admitted && gate_->Work("p").size() == 3,"Switch to serial should drain admitted work");
            require(gate_->CancelQueued("waiting"),"Queued work should cancel");
        } else {
            const auto work = gate_->Work("p");
            require(work.size() == 2,"Submitted parent and child were not both recovered");
            for (const auto& w : work) require(w.phase == "recovering","Unverified turn is not reserved");
            bool admitted = false;
            require(gate_->Acquire("p","waiting","waiting","thread-w",[&]{ admitted = true; },{}),"Queue rejected");
            gate_->Reconcile("p","parent","parent","thread-p",{},{});
            gate_->Reconcile("p","parent","parent","thread-p","other-turn",{});
            gate_->Reconcile("p","parent","parent","thread-p",{},{"other-turn"});
            gate_->Reconcile("p","parent","parent","wrong-thread",{},{"turn-p"});
            pump();
            require(!admitted && gate_->Work("p").size() == 3,"Unrelated snapshot released another actor");
            gate_->Reconcile("p","parent","parent","thread-p",{},{"turn-p"});
            pump();
            require(!admitted && gate_->Work("p").size() == 2,"A second unverified turn is still present");
            gate_->Reconcile("p","owner","child","thread-c","turn-c",{});
            pump();
            require(!admitted,"Restoring a live child released its slot");
            gate_->Release("child","old-turn");
            pump();
            require(!admitted,"Stale terminal released a live child");
            gate_->Release("child","turn-c");
            pump();
            require(admitted,"Verified terminal failed to unblock waiting session");
            gate_->Release("waiting",{});
            QStringList order;
            require(gate_->Prepare("p","cold","cold",{},{}),"Cannot register an opening thread");
            require(gate_->Acquire("p","warm","warm","tw",[&]{ order.append("warm"); },{}),"Cannot queue warm thread");
            pump();
            require(order.isEmpty(),"An already-open session jumped an earlier cold-thread send");
            require(gate_->Acquire("p","cold","cold","tc",[&]{ order.append("cold"); },{}),"Opening lost FIFO position");
            pump();
            require(order == QStringList{"cold"},"Wrong first turn after cold thread was ready");
            gate_->Release("cold",{});
            pump();
            require(order == QStringList{"cold","warm"},"Wrong second turn");
            gate_->Release("warm",{});
            CheckAdmissionAndSaveFaults();
            CheckUnboundRecovery();
            CheckBulkAdmission();
        }
        std::puts("Verified execution recovery");
        QApplication::quit();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ExecutionRecoveryView)

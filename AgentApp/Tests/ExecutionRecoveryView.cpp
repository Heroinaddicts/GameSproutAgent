#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "AgentStateFile.h"
#include <QApplication>
#include <QDir>
#include <QEventLoop>
#include <QJsonArray>
#include <QTimer>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool condition, const char* why) { if (!condition) throw std::runtime_error(why); }

class ExecutionRecoveryView final : public AgentApp::IAgentView {
    IProjectExecutionModule* gate_ = nullptr;
    IProjectModule* projects_ = nullptr;
    bool done_ = false;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,gate_,ProjectExecutionModule) && AgentGetModule(api,projects_,ProjectModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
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
    void CheckUnboundRecovery() {
        require(gate_->Acquire("p","owner","child","thread-c",[]{},{}),"Cannot reserve child");
        QCoreApplication::processEvents();
        require(gate_->Submitting("child","thread-c"),"Cannot persist unbound submission");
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
        const auto path = QDir(projects_->DataDirectory()).filePath("project-execution.json");
        const auto backup = path + ".saved";
        require(QFile::rename(path,backup) && QDir().mkdir(path),"Cannot obstruct the test journal");
        gate_->Reconcile("p","owner","child","thread-c",{},{});
        QCoreApplication::processEvents();
        const auto held = gate_->Work("p");
        require(starts == 0 && held.size() == 1 && held.first().phase == "recovering",
                "Failed journal commit allowed cross-project admission");
        require(QDir().rmdir(path) && QFile::rename(backup,path),"Cannot restore the test journal");
        QTimer::singleShot(8000,&retry,&QEventLoop::quit);
        retry.exec();
        require(starts == 1 && gate_->Work("p").isEmpty(),"Journal retry needed another backend receipt");
        gate_->Reconcile("p","owner","child","thread-c",{},{});
        QCoreApplication::processEvents();
        require(starts == 1,"Duplicate recovery receipt admitted the waiting project twice");
        QJsonObject saved;
        QString error;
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
        if (before) {
            require(projects_->SetExecutionMode(ProjectCollaborationMode::Parallel,error),"Cannot set parallel");
            require(gate_->Acquire("p","parent","parent","thread-p",[&]{
                require(gate_->Submitting("parent","thread-p"),"Cannot write first submission");
                gate_->Started("p","parent","parent","thread-p","turn-p");
            },{}),"Cannot enqueue first");
            require(gate_->Acquire("p","owner","child","thread-c",[&]{
                require(gate_->Submitting("child","thread-c"),"Cannot persist child");
                gate_->Started("p","owner","child","thread-c","turn-c");
            },{}),"Cannot enqueue second");
            pump();
            require(projects_->SetExecutionMode(ProjectCollaborationMode::Serial,error),"Cannot set serial");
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

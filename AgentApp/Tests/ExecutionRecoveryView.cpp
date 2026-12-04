#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include <QApplication>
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
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        QString error;
        const bool before = qEnvironmentVariable("AGENT_EXECUTION_RECOVERY") == "before";
        auto pump = [] { QCoreApplication::processEvents(); };
        if (before) {
            require(projects_->SetCollaborationMode("p",ProjectCollaborationMode::Parallel,error),"Cannot set parallel");
            require(gate_->Acquire("p","parent","parent","thread-p",[&]{
                require(gate_->Submitting("parent","thread-p"),"Cannot write first submission");
                gate_->Started("p","parent","parent","thread-p","turn-p");
            },{}),"Cannot enqueue first");
            require(gate_->Acquire("p","owner","child","thread-c",[&]{
                require(gate_->Submitting("child","thread-c"),"Cannot persist child");
                gate_->Started("p","owner","child","thread-c","turn-c");
            },{}),"Cannot enqueue second");
            pump();
            require(projects_->SetCollaborationMode("p",ProjectCollaborationMode::Serial,error),"Cannot set serial");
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
        }
        std::puts("Verified execution recovery");
        QApplication::quit();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(ExecutionRecoveryView)

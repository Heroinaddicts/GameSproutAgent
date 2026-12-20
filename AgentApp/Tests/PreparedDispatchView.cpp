#include "IProjectExecutionModule.h"
#include "ISessionModule.h"
#include <QDir>
#include <QFile>
#include <stdexcept>

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// Interpose between the native cold open and the next dispatch scan. A
// directory in the journal slot makes the real atomic replacement fail on
// every platform, including test hosts that can bypass permission bits.
class PreparedDispatchView final : public AgentApp::IAgentView {
    IProjectExecutionModule* gate_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    const QDir root_{qEnvironmentVariable("AGENT_QUEUE_FIXTURE_SERVER")};
    const QString phase_ = qEnvironmentVariable("AGENT_QUEUE_FIXTURE_PASS");
    const QString journal_ = root_.filePath("profile/collaboration-dispatch.json");
    const bool fault_ = phase_.endsWith("-blocked");
    quint64 subscription_ = 0;
    bool changed_ = false, restored_ = false, checked_ = false;
    int starts_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,gate_,ProjectExecutionModule) && AgentGetModule(api,sessions_,SessionModule);
    }
    void mark(const QString& event) {
        QFile marker(root_.filePath(phase_+"-"+event));
        require(marker.open(QIODevice::WriteOnly|QIODevice::NewOnly),"Duplicate admission marker");
    }
    bool opened(const QString& actor) const {
        if (sessions_->Conversation(actor).busy) return false;
        for (const auto& worker : sessions_->Sessions("p"))
            if (worker.id==actor) return !worker.threadId.isEmpty();
        return false;
    }
    bool Launch(AgentApp::AgentViewApi*) override {
        if (fault_) {
            require(gate_->Acquire("q","pending","pending","live",[this] {
                require(gate_->Submitting("pending","live",81),"Cannot bind independent pending request");
                gate_->AwaitingConfirmation("pending","live",81);
                mark("pending");
            },{}),"Cannot admit control request");
        }
        subscription_=sessions_->Subscribe([this](const QString& actor) {
            if (changed_ || actor!="worker1" || !opened(actor)) return;
            changed_=true;
            const auto queue=gate_->Work("p");
            require(!queue.isEmpty() && queue.first().actor=="worker1" && queue.first().phase=="queued",
                    "First worker lost its reservation before cold open");
            const auto path=root_.filePath("project/component");
            require(QDir().rename(path,path+".held"),"Cannot detach original responsibility directory");
            QFile file(path);
            require(file.open(QIODevice::NewOnly|QIODevice::WriteOnly),"Cannot replace directory with file");
            if (fault_) {
                require(QFile::copy(journal_,root_.filePath("before.json")) &&
                        QFile::rename(journal_,journal_+".held") && QDir().mkdir(journal_),
                        "Cannot obstruct dispatch journal");
            }
            mark("injected");
        });
        return true;
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (!changed_ || checked_) return;
        if (!fault_) {
            if (!root_.exists(phase_+"-turn-start-worker2")) return;
            const auto work=gate_->Work("p");
            require(work.size()==1 && work.first().actor=="worker2" && work.first().phase=="running" &&
                    !work.first().turnId.isEmpty() && !gate_->ReleasePrepared("worker2"),
                    "A failed preflight displaced an active second worker");
            checked_=true;
            mark("done");
            return;
        }
        if (!restored_) {
            const auto jobs=sessions_->CollaborationWork("worker1");
            if (jobs.isEmpty() || jobs.first().blockerCode!="dispatch_storage_failed") return;
            require(QDir().rmdir(journal_) && QFile::rename(journal_+".held",journal_),
                    "Cannot restore journal after observed save failure");
            restored_=true;
            mark("storage-failed");
        }
        if (!opened("worker2")) return;
        checked_=true;
        const auto prepared=gate_->Work("p");
        if (!prepared.isEmpty()) {
            mark("retained-"+prepared.first().actor+"-"+prepared.first().phase+
                 (prepared.first().threadId.isEmpty() ? "-unbound" : "-bound"));
            throw std::runtime_error("Unsent dispatch reservation retained after journal failure");
        }
        const auto live=gate_->Work("q");
        require(live.size()==1 && live.first().actor=="pending" && live.first().threadId=="live" &&
                live.first().recovery==ProjectExecutionWork::Recovery::AwaitingConfirmation &&
                !gate_->ReleasePrepared("pending") && !gate_->RejectSubmission("pending","live",80),
                "Journal failure released an unanswered request");
        require(gate_->Acquire("p","next","next","independent",[this] {
            require(++starts_==1 && gate_->Work("q").isEmpty(),"Independent request admitted too early or twice");
            gate_->Release("next",{});
            mark("done");
        },{}),"Cannot queue independent request");
        require(!starts_ && gate_->RejectSubmission("pending","live",81),"Lost the pending request identity");
    }
    void Release(AgentApp::AgentViewApi*) override {
        if (subscription_) sessions_->Unsubscribe(subscription_);
    }
};
}
AgentViewInstance(PreparedDispatchView)

#include "IProjectExecutionModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QDir>
#include <QFile>
#include <stdexcept>

namespace {
class RecoveryInterleaveView final : public AgentApp::IAgentView {
    IProjectExecutionModule* gate_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QDir root_{qEnvironmentVariable("AGENT_QUEUE_FIXTURE_SERVER")};
    bool opened_ = false, checked_ = false, restored_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,gate_,ProjectExecutionModule) && AgentGetModule(api,sessions_,SessionModule) &&
               AgentGetModule(api,projects_,ProjectModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void mark(const QString& name) {
        QFile marker(root_.filePath("interleave-" + name));
        if (!marker.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw std::runtime_error("Cannot record recovery barrier");
    }
    void requireHeld() const {
        const auto work = gate_->Work("q");
        if (work.size() != 1 || work.first().actor != "worker2" || work.first().turnId != "q-turn" ||
            work.first().phase != "recovering")
            throw std::runtime_error("Unconfirmed native result lost its execution slot");
    }
    void reopenListedInput() {
        const auto project = projects_->ActiveProjectId();
        const auto members = sessions_->Sessions(project);
        if (members.size()!=2) throw std::runtime_error("Unexpected listed-input roster");
        const auto worker = members.first().parentSessionId.isEmpty() ? members.last() : members.first();
        if (worker.parentSessionId.isEmpty() || worker.threadId.isEmpty())
            throw std::runtime_error("Missing original queued worker");
        if (!opened_ && root_.exists("listed-warm-settled-"+worker.id)) {
            const auto chat = sessions_->Conversation(worker.id);
            if (chat.busy) return;
            if (chat.error.isEmpty() || chat.drafts.size()!=1)
                throw std::runtime_error("Failed resume did not preserve draft and diagnostic");
            opened_ = true;
            QString error;
            if (!sessions_->SelectSession(project,worker.id,error))
                throw std::runtime_error("Cannot reopen worker with a preserved native queue");
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (restored_) return;
        if (qEnvironmentVariable("AGENT_QUEUE_FIXTURE_PASS")=="listed-warm") return reopenListedInput();
        if (!opened_ && root_.exists("hold-detached")) {
            opened_ = true;
            requireHeld();
            QString error;
            if (!sessions_->SelectSession("q", "worker2", error) || !sessions_->Conversation("worker2").busy)
                throw std::runtime_error("Foreground open failed during a detached probe");
            requireHeld();
            mark("opened");
        }
        if (opened_ && !checked_ && root_.exists("hold-resume")) {
            checked_ = true;
            requireHeld();
            gate_->Recheck();
            requireHeld();
            mark("rechecked");
        }
        if (checked_) {
            const auto chat = sessions_->Conversation("worker2");
            if (chat.busy) return;
            if (!chat.error.isEmpty() || chat.lastTurnId != "q-turn" || chat.messages.size() != 1 ||
                chat.messages.first().turnId != "q-turn" || chat.messages.first().text != "restored evidence" ||
                !gate_->Work("q").isEmpty())
                throw std::runtime_error("Foreground recovery did not publish exactly one terminal result");
            restored_ = true;
            mark("restored");
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(RecoveryInterleaveView)

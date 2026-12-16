#include "ICodexAdapterModule.h"
#include "IProjectExecutionModule.h"
#include "ISessionModule.h"
#include <QDir>
#include <QFile>
#include <stdexcept>

namespace {
class RecoveryPagingView final : public AgentApp::IAgentView {
    ICodexAdapterModule* adapter_ = nullptr;
    IProjectExecutionModule* gate_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QDir root_{qEnvironmentVariable("AGENT_QUEUE_FIXTURE_SERVER")};
    QString label_ = qEnvironmentVariable("AGENT_QUEUE_FIXTURE_PASS");
    bool checked_ = false, requested_ = false, done_ = false;
    int callbacks_ = 0;
    QString error_;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, adapter_, CodexAdapterModule) &&
               AgentGetModule(api, gate_, ProjectExecutionModule) &&
               AgentGetModule(api, sessions_, SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void mark(const QString& name) {
        QFile file(root_.filePath(label_ + "-" + name));
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            throw std::runtime_error("Duplicate paging barrier");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        const auto work = gate_->Work({});
        const auto id = sessions_->ActiveSessionId("p");
        if (work.size() != 1 || work.first().actor != id || work.first().phase != "recovering" ||
            work.first().turnId != "unresolved")
            throw std::runtime_error("Missing native turn lost its reservation");
        const auto thread = work.first().threadId;
        auto* pages = dynamic_cast<ICodexHistoryPages*>(adapter_);
        if (!pages) throw std::runtime_error("Missing native history service");
        const auto chat = sessions_->Conversation(id);
        if (!checked_) {
            if (chat.busy || !pages->HasEarlierTurns(id,thread)) return;
            if (chat.messages.size() != 1 || chat.messages.first().turnId != "current" ||
                chat.messages.first().text != "recent text")
                throw std::runtime_error("Initial snapshot included the wrong history");
            checked_ = true;
            mark("recheck");
            gate_->Recheck();
            return;
        }
        if (!requested_ && root_.exists(label_ + "-held")) {
            requested_ = true;
            pages->LoadEarlierTurns(id,thread,[this](const QString& error) {
                error_ = error;
                if (++callbacks_ != 1) mark("duplicate");
                mark("callback");
            });
            mark("requested");
            return;
        }
        if (!callbacks_) return;
        const bool lost = label_ == "disconnect";
        if (callbacks_ != 1 || !root_.exists(label_ + "-drained") || error_.isEmpty() == lost ||
            chat.busy || chat.lastTurnId != "current" || chat.messages.size() != (lost ? 1 : 2) ||
            chat.messages.last().turnId != "current" || chat.messages.last().text != "recent text" ||
            pages->HasEarlierTurns(id,thread) ||
            (!lost && (chat.messages.first().turnId != "older" || chat.messages.first().text != "older text")))
            throw std::runtime_error("Paging callback, cancellation or conversation history mismatch");
        done_ = true;
        mark("settled");
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(RecoveryPagingView)

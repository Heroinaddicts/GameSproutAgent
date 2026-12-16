#include "ICodexAdapterModule.h"
#include "INativeSkills.h"

namespace {
// Supply the same completed turn on resume without an inference server or a terminal.
class CommandOutcomeAdapter final : public ICodexAdapterModule {
    Listener listener_;

    bool Initialize(AgentApp::AgentModuleApi*) override { return true; }
    bool Launch(AgentApp::AgentModuleApi*) override { return true; }
    void Release(AgentApp::AgentModuleApi*) override { listener_ = {}; }
    void SetListener(Listener listener) override { listener_ = std::move(listener); }
    void Open(const QString& session, const QStringList&, const QString& savedThread, AgentApprovalMode) override {
        CodexChatEvent snapshot{CodexChatEvent::Snapshot, session, savedThread.isEmpty() ? "thread-" + session : savedThread};
        if (savedThread == "failed-thread") {
            snapshot.lastTurnId = "failed-turn";
            snapshot.lastTurnStatus = "failed";
            snapshot.lastTurnError = "RESTORED_SERVER_FAILURE";
        } else if (!savedThread.isEmpty()) {
            snapshot.lastTurnId = "checked-turn";
            snapshot.lastTurnStatus = "completed";
            snapshot.history = {{"user-id","user","Analyze"}, {"answer-id","assistant","Analysis is complete."}};
        }
        listener_(snapshot);
    }
    void Send(const QString& session, const QString& text, AgentApprovalMode, const QStringList&, CodexInputKind, int,
              const INativeSkills::Selection&) override {
        const QString thread = "thread-" + session, turn = "checked-turn";
        listener_({CodexChatEvent::TurnStarted, session, thread, turn});
        listener_({CodexChatEvent::UserMessage, session, thread, turn, "user-id", text});
        listener_({CodexChatEvent::AssistantMessage, session, thread, turn, "answer-id", "Analysis is complete."});
        listener_({CodexChatEvent::TurnFinished, session, thread, turn, {}, "completed"});
    }
    void Interrupt(const QString&) override {}
    void InterruptTask(const QString&, const QString&) override {}
};
}
AgentModuleInstance(CommandOutcomeAdapter)

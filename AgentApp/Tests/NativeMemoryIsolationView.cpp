#include "ISessionModule.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <cstdio>

namespace {
// Use the deployed project, session, adapter and relay modules without a window.
// Keep the same thread when changing providers and after restarting the process.
class NativeMemoryIsolationView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    QElapsedTimer timer_;
    struct Turn { QString project, profile, prompt; };
    QList<Turn> turns_;
    QString actor_;
    bool finished_ = false;
    int windowTurn_ = 0;

    void traceWindow(const char* phase) const {
        if (!windowTurn_) return;
        std::fprintf(stderr, "BudgetWindow turn=%d phase=%s turn_ms=%lld\n",
                     windowTurn_, phase, static_cast<long long>(timer_.elapsed()));
        std::fflush(stderr);
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, sessions_, SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        if (qEnvironmentVariableIsSet("AGENT_BATCH_PROMPT")) {
            turns_ = {{"a", "provider-a", qEnvironmentVariable("AGENT_BATCH_PROMPT")}};
        } else if (qEnvironmentVariableIsSet("AGENT_WINDOW_TEST")) {
            windowTurn_ = 1;
            if (qEnvironmentVariableIsSet("AGENT_MEMORY_RESTART")) {
                turns_ = {{"b", "provider-b", "check-b-resume"}, {"c", "provider-c", "check-c-resume"},
                          {"c", "provider-c", "check-c-last"}};
            } else {
                turns_ = {{"a", "provider-a", "check-a-first"}, {"a", "provider-a", "check-a-next"},
                          {"b", "provider-b", "check-b-first"}, {"c", "provider-c", "check-c-first"}};
            }
        } else if (qEnvironmentVariableIsSet("AGENT_MEMORY_LEARN")) {
            if (qEnvironmentVariableIsSet("AGENT_MEMORY_RESTART")) {
                turns_ = {{"b", "provider-b", "check-b-resume"}, {"a", "provider-b", "check-a-resume"},
                          {"a", "provider-a", "check-a-restored"}};
            } else {
                // Keep one thread for both observations. Probe B with A's model
                // before changing the model on A's original thread.
                turns_ = {{"a", "provider-a", "check-a-first"}, {"a", "provider-a", "check-a-learn"},
                          {"a", "provider-a", "check-a-repeat"}, {"a", "provider-a", "check-a-reuse"},
                          {"b", "provider-a", "check-b-other"}, {"b", "provider-b", "check-b-first"},
                          {"a", "provider-b", "check-a-switch"}};
            }
        } else if (qEnvironmentVariableIsSet("AGENT_MEMORY_RESTART")) {
            turns_ = {{"b", "provider-b", "check-b-resume"}, {"a", "provider-b", "check-a-resume"}};
        } else {
            turns_ = {{"a", "provider-a", "check-a-first"}, {"b", "provider-b", "check-b-first"},
                      {"a", "provider-b", "check-a-switch"}};
        }
        timer_.start();
        traceWindow("wait_session");
    }
    void stop(const QString& message, int code) {
        traceWindow(code ? "failed" : "finished");
        std::fprintf(stderr, "%s\n", message.toUtf8().constData());
        finished_ = true;
        QCoreApplication::exit(code);
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        const auto& turn = turns_.first();
        if (timer_.elapsed() > 20000) return stop("Timed out on " + turn.prompt, 2);
        if (actor_.isEmpty()) {
            const auto actors = sessions_->Sessions(turn.project);
            if (actors.size() != 1) return stop("Expected one main session per project", 2);
            const auto id = actors.first().id;
            const auto chat = sessions_->Conversation(id);
            if (!chat.error.isEmpty()) return stop(chat.error, 2);
            if (chat.busy) return;
            QString error;
            traceWindow("select_profile");
            if (!sessions_->SetModelProfile(id, turn.profile, error)) return stop(error, 2);
            traceWindow("send");
            if (!sessions_->Send(id, turn.prompt, error)) return stop(error, 2);
            actor_ = id;
            traceWindow("wait_ack");
            return;
        }
        const auto chat = sessions_->Conversation(actor_);
        if (qEnvironmentVariableIsSet("AGENT_BATCH_EXPECT_FAILURE") && !chat.busy) {
            if (!chat.error.isEmpty()) return stop("Verified terminal refusal", 0);
            if (!chat.lastTurnId.isEmpty()) return stop("Repeated invalid batch did not fail", 2);
        }
        if (!chat.error.isEmpty()) return stop(chat.error, 2);
        if (chat.busy || chat.lastTurnId.isEmpty()) return;
        for (const auto& item : chat.messages) {
            if (item.turnId == chat.lastTurnId && item.role == "assistant" && item.text == "ack-" + turn.prompt) {
                traceWindow("ack");
                actor_.clear();
                turns_.removeFirst();
                timer_.restart();
                if (turns_.isEmpty()) stop("Memory isolation turns finished", 0);
                else if (windowTurn_) {
                    ++windowTurn_;
                    traceWindow("wait_session");
                }
                return;
            }
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(NativeMemoryIsolationView)

#include "ISessionModule.h"
#include "IApprovalModule.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QSet>
#include <cstdio>

namespace {
// Use the deployed project, session, adapter and relay modules without a window.
// Keep the same thread when changing providers and after restarting the process.
class NativeMemoryIsolationView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QString interruptMarker_, interruptedTurn_;
    bool watchCommands_ = false;
    QSet<QString> started_, completed_;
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
        interruptMarker_ = qEnvironmentVariable("AGENT_BATCH_INTERRUPT_AT");
        watchCommands_ = qEnvironmentVariableIsSet("AGENT_BATCH_WATCH_COMMANDS");
        return AgentGetModule(api, sessions_, SessionModule) &&
               ((!watchCommands_ && interruptMarker_.isEmpty()) || AgentGetModule(api, approvals_, ApprovalModule));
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
        // Only a new native item or its first terminal receipt counts as
        // progress. Status refreshes and polling the same command do not.
        if (watchCommands_ && !actor_.isEmpty()) {
            const auto chat = sessions_->Conversation(actor_);
            for (const auto& row : approvals_->Records(actor_)) {
                if (row.kind != "command" || row.sessionId != actor_ || row.turnId.isEmpty()
                    || row.turnId != chat.lastTurnId || row.callId.isEmpty()) continue;
                auto& seen = row.nativeFinal ? completed_ : started_;
                if (seen.contains(row.callId) || (!row.nativeFinal && completed_.contains(row.callId))) continue;
                seen.insert(row.callId);
                std::fprintf(stderr, "Native commands started=%d completed=%d elapsed_ms=%lld\n",
                             int(started_.size()), int(completed_.size()), static_cast<long long>(timer_.elapsed()));
                timer_.restart();
            }
        }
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
        if (!interruptMarker_.isEmpty()) {
            if (!chat.error.isEmpty()) return stop(chat.error, 2);
            QString error;
            if (interruptedTurn_.isEmpty()) {
                if (!chat.canInterrupt || !QFileInfo::exists(interruptMarker_)) return;
                // Wait for both the real descendant and the host's own native item.
                for (const auto& row : approvals_->Records(actor_)) {
                    if (row.turnId != chat.lastTurnId || row.status != "running" || row.kind != "command") continue;
                    interruptedTurn_ = row.turnId;
                    if (!sessions_->Interrupt(actor_, error)) return stop(error, 2);
                    return;
                }
                return;
            }
            if (chat.busy) return;
            if (!chat.interrupted || chat.lastTurnId != interruptedTurn_)
                return stop("Windows command was not interrupted in the expected turn", 2);
            if (!sessions_->SetApprovalMode(actor_, AgentApprovalMode::Ask, error)) return stop(error, 2);
            interruptMarker_.clear();
            turns_.first().prompt = qEnvironmentVariable("AGENT_BATCH_AFTER_INTERRUPT");
            timer_.restart();
            if (!sessions_->Send(actor_, turns_.first().prompt, error)) return stop(error, 2);
            return;
        }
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

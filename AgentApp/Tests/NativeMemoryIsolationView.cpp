#include "ISessionModule.h"
#include "IApprovalModule.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QApplication>
#include <QAbstractButton>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QTextBrowser>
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
    const QString failurePass_ = qEnvironmentVariable("AGENT_TURN_FAILURE_PASS");
    int observed_ = 0;
    bool sent_ = false;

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
        if (!failurePass_.isEmpty()) {
            observed_ = (failurePass_=="follow" || failurePass_=="button") ? 1 : failurePass_=="next" ? 2 : 0;
        } else if (qEnvironmentVariableIsSet("AGENT_BATCH_PROMPT")) {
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
    void checkFailure() {
        // Real native turns, with only the provider replaced by a loopback server.
        const auto prompts = qEnvironmentVariable("AGENT_TURN_PROMPTS").split('|');
        if (prompts.size()!=3 || timer_.elapsed()>20000)
            return stop("Failure replay stalled at turn "+QString::number(observed_),2);
        const auto id = sessions_->ActiveSessionId("a");
        if (id.isEmpty()) return;
        const auto chat = sessions_->Conversation(id);
        if (chat.busy) return;
        const int count=observed_+int(sent_);
        const bool recover=failurePass_=="recover";
        if (chat.messages.size()<2*count) return;
        if (chat.messages.size()!=2*count) return stop("Unexpected duplicate or invented message",2);
        QSet<QString> turns;
        for (int i=0; i<count; ++i) {
            const auto& question=chat.messages.at(2*i);
            const auto& response=chat.messages.at(2*i+1);
            if (question.role!="user" || question.text!=prompts[i] || question.turnId.isEmpty() ||
                response.turnId!=question.turnId || turns.contains(question.turnId))
                return stop("Failure replay changed the user or turn binding",2);
            turns.insert(question.turnId);
            if (i==0 && !recover) {
                if (response.role!="turn_failure" || response.text.trimmed().isEmpty() || response.text.size()>512 ||
                    response.text.contains("private-canary") || response.text.contains("127.0.0.1"))
                    return stop("Failure lost, unsafe or attributed to the assistant",2);
            } else if (response.role!="assistant" || response.text!="ack-"+prompts[i])
                return stop("Follow-up did not succeed",2);
        }
        if (count) {
            const bool failed=count==1 && !recover;
            if (chat.lastTurnId!=chat.messages.last().turnId || failed != !chat.error.isEmpty())
                return stop("Latest turn state does not match its history",2);
            QTextBrowser* transcript=nullptr;
            for (auto* top : QApplication::topLevelWidgets())
                if (auto* w=qobject_cast<QMainWindow*>(top)) transcript=w->findChild<QTextBrowser*>("messageHistory");
            if (!transcript || !transcript->isVisible()) return;
            const auto text=transcript->toPlainText();
            const auto title=QStringLiteral("本轮执行失败");
            if (!text.contains(chat.messages[1].text) || (count>1 && !text.contains(chat.messages.last().text))) return;
            if (text.count(title)!=(recover ? 0 : 1) || !text.contains(prompts[0]) ||
                (!recover && text.indexOf(title)<text.indexOf(prompts[0])) ||
                (count>1 && text.indexOf(title)>text.indexOf(prompts[1])) || text.contains("private-canary") ||
                text.contains("previous_turn_outcome"))
                return stop("Failure missing, misplaced or leaked transport data",2);
            if (failurePass_=="button") {
                auto* button=transcript->window()->findChild<QAbstractButton*>("continueTurnButton");
                auto* input=transcript->window()->findChild<QPlainTextEdit*>("messageInput");
                if (!button || !input || button->isVisible()!=failed)
                    return stop("Continue action does not reflect the latest failed turn",2);
                if (failed) {
                    if (!button->isEnabled() || button->text()!=QStringLiteral("继续任务") || !input->toPlainText().isEmpty())
                        return stop("Continue action unavailable after restoring failure",2);
                    const auto draft=QStringLiteral("fixture-draft");
                    input->setPlainText(draft);
                    if (button->isVisible() || button->isEnabled()) return stop("Continue offered over a draft",2);
                    button->click();
                    if (input->toPlainText()!=draft || sessions_->Conversation(id).busy)
                        return stop("Continue overwrote or sent the draft",2);
                    input->clear();
                    if (!button->isVisible() || !button->isEnabled()) return stop("Continue stayed disabled",2);
                    button->click();
                    sent_=true;
                    timer_.restart();
                    return;
                }
            }
        }
        if (sent_ && (failurePass_!="warm" || count==2)) return stop("Verified native failure history",0);
        observed_=count;
        QString error;
        if (!sessions_->Send(id,prompts[count],error)) return stop("Failed to submit isolated prompt",2);
        sent_=true;
        timer_.restart();
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        if (!failurePass_.isEmpty()) return checkFailure();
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
            const auto failedTurn = qEnvironmentVariable("AGENT_BATCH_PREVIOUS_FAILURE");
            if (failedTurn.isEmpty() && !chat.error.isEmpty()) return stop(chat.error, 2);
            if (chat.busy) return;
            if (!failedTurn.isEmpty()) {
                int users=0, failures=0;
                for (const auto& message : chat.messages) {
                    if (message.turnId!=failedTurn) continue;
                    if (message.role=="user") ++users;
                    if (message.role=="turn_failure" && !message.text.trimmed().isEmpty()) ++failures;
                }
                if (chat.lastTurnId!=failedTurn || users!=1 || failures!=1 || chat.interrupted ||
                    !chat.unsentText.isEmpty() || chat.error.isEmpty() ||
                    chat.error!=qEnvironmentVariable("AGENT_BATCH_PREVIOUS_ERROR"))
                    return stop(QStringLiteral("Previous terminal mismatch: last=%1 users=%2 failures=%3 error=%4")
                                .arg(chat.lastTurnId==failedTurn).arg(users).arg(failures)
                                .arg(chat.error==qEnvironmentVariable("AGENT_BATCH_PREVIOUS_ERROR")),2);
            }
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

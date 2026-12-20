#include "ISessionModule.h"
#include "IAgentHistory.h"
#include "IModelSettings.h"
#include <QApplication>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <cstdio>

namespace {
struct Submission {
    QString actor, input, answer;
};

class SessionModelRoutingView final : public AgentApp::IAgentView {
    IModelSettings* models_ = nullptr;
    IAgentHistory* history_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QList<Submission> turns_;
    QElapsedTimer timer_;
    QString child_;
    int index_ = 0;
    bool resumed_ = false, submitted_ = false, finished_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
        history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
        return history_ && models_ && AgentGetModule(api, sessions_, SessionModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void stop(const QString& message, int code) {
        std::fprintf(stderr, "%s\n", message.toUtf8().constData());
        std::fflush(stderr);
        finished_ = true;
        QApplication::exit(code);
    }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        timer_.start();
        resumed_ = qEnvironmentVariable("AGENT_SESSION_ROUTE_PHASE") == "resume";
        if (!resumed_) {
            auto settings = models_->ModelSettings();
            QString error;
            for (auto& profile : settings.profiles)
                profile.apiKey = qEnvironmentVariable(profile.id == "service-a" ? "AGENT_FIXTURE_SESSION_KEY_A" : "AGENT_FIXTURE_SESSION_KEY_B");
            if (!models_->SaveModelSettings(settings, error)) stop(error, 2);
        }
    }
    void failureRoute(const QString& scenario) {
        if (timer_.elapsed()>27000) return stop("Failure routing stalled at step "+QString::number(index_),2);
        QString error;
        if (child_.isEmpty()) {
            if (!resumed_ && !sessions_->CreateChildSessionWithDirectories("p","Component","Check the fixture",{"."},error,"service-a"))
                return stop(error,2);
            for (const auto& actor : sessions_->Sessions("p"))
                if (actor.name=="Component") child_=actor.id;
            if (child_.isEmpty()) return stop("Missing test component",2);
            if (resumed_) index_=1;
        }
        const auto chat=sessions_->Conversation(child_);
        if (chat.busy) return;
        if (!submitted_) {
            if (index_==1 && scenario!="same" && !sessions_->SetModelProfile(child_,"service-b",error))
                return stop(error,2);
            if (!sessions_->Send(child_,index_ ? QStringLiteral("请说明上一轮失败的原因") : QStringLiteral("first request"),error))
                return stop(error,2);
            submitted_=true;
            return;
        }
        if (!index_) {
            if (chat.error.isEmpty()) return;
            if (!chat.error.contains("fixture-native-failed")) return stop(chat.error,2);
            if (scenario=="restart") return stop("Verified session routing transcript",0);
            ++index_;
            submitted_=false;
            return;
        }
        if (scenario=="active") {
            if (!chat.error.contains(QStringLiteral("未发送本轮输入"))) return;
            const auto ledger = QDir(qEnvironmentVariable("AGENT_PROTOCOL_DIR")).filePath("peer-queue.json");
            QFile queue(ledger);
            if (!queue.open(QIODevice::ReadOnly) || queue.readAll().trimmed()!="{}") return;
            return stop("Verified session routing transcript",0);
        }
        if (!chat.error.isEmpty()) return stop(chat.error,2);
        if (chat.messages.isEmpty() || chat.messages.last().role!="assistant") return;
        if (chat.messages.last().text!=(scenario=="same" ? "answer from A" : "answer from B"))
            return stop("Reply reached the wrong service",2);
        stop("Verified session routing transcript",0);
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        const auto scenario=qEnvironmentVariable("AGENT_ROUTE_FAILURE");
        if (!scenario.isEmpty()) return failureRoute(scenario);
        QString error;
        if (turns_.isEmpty()) {
            if (!resumed_ && !sessions_->CreateChildSessionWithDirectories("p", "Component", "Check the fixture", {"."}, error, "service-b"))
                return stop(error, 2);
            QString main;
            for (const auto& actor : sessions_->Sessions("p")) {
                if (actor.parentSessionId.isEmpty()) main = actor.id;
                else if (actor.name == "Component") child_ = actor.id;
            }
            if (main.isEmpty() || child_.isEmpty()) return stop("Main or component session missing", 2);
            if (!resumed_) {
                if (!sessions_->SetModelProfile(main, "service-a", error)) return stop(error, 2);
                turns_ = {{main, "main-first", "answer from A"}, {child_, "child-first", "answer from B"},
                          {main, "main-again", "answer from A"}};
            } else {
                turns_ = {{child_, "child-resumed", "answer from B"}, {child_, "child-default", "answer from A"}};
            }
        }
        const auto& turn = turns_[index_];
        if (!submitted_) {
            const auto before = sessions_->Conversation(turn.actor);
            if (!before.error.isEmpty()) return stop(before.error, 2);
            if (before.busy) {
                if (timer_.elapsed() > 27000) stop("Timed out waiting for session recovery", 2);
                return;
            }
            if (resumed_ && index_ == 1 && !sessions_->SetModelProfile(child_, {}, error)) return stop(error, 2);
            if (!sessions_->Send(turn.actor, turn.input, error)) return stop(error, 2);
            submitted_ = true;
            timer_.restart();
            return;
        }
        const auto chat = sessions_->Conversation(turn.actor);
        if (!chat.error.isEmpty()) return stop(turn.input + " / " + chat.error, 2);
        if (timer_.elapsed() > 27000) return stop("Timed out waiting for chat reply to " + turn.input, 2);
        if (chat.busy || chat.lastTurnId.isEmpty()) return;
        bool sawUser = false, sawAnswer = false;
        for (const auto& message : chat.messages) {
            if (message.turnId != chat.lastTurnId) continue;
            sawUser |= message.role == "user" && message.text == turn.input;
            sawAnswer |= message.role == "assistant" && message.text == turn.answer;
        }
        if (!sawUser || !sawAnswer) return;
        if (resumed_ && index_==0) {
            QJsonArray attempts;
            for (const auto& actor : sessions_->Sessions("p"))
                for (const auto& trace : history_->Turns(actor.id))
                    for (const auto& e : history_->Timeline(trace.root)) {
                        if (e.action!="deliver" || (e.kind!="tool-start" && e.kind!="tool-result")) continue;
                        if (actor.id!=child_ || trace.root.parentThreadId!=actor.threadId ||
                            trace.root.parentTurnId!=qEnvironmentVariable("AGENT_ROUTE_TURN"))
                            return stop("Delivery crossed sessions or turns",2);
                        attempts.append(QJsonArray{e.itemId,e.kind,e.ticket,e.outcome,
                                                   e.toolTarget.value("number").toInteger(-1)});
                    }
            if (attempts!=QJsonArray{QJsonArray{"bad-field","tool-start",1,"",1},
                                     QJsonArray{"bad-field","tool-result",1,"error",-1},
                                     QJsonArray{"stale","tool-start",0,"",-1},
                                     QJsonArray{"stale","tool-result",0,"error",-1}})
                return stop("Incorrect delivery target or result",2);
        }
        submitted_ = false;
        if (++index_ == turns_.size()) stop("Verified session routing transcript", 0);
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(SessionModelRoutingView)

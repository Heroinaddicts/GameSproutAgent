#include "ISessionModule.h"
#include "IModelSettings.h"
#include <QApplication>
#include <QElapsedTimer>
#include <cstdio>

namespace {
struct Submission {
    QString actor, input, answer;
};

class SessionModelRoutingView final : public AgentApp::IAgentView {
    IModelSettings* models_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QList<Submission> turns_;
    QElapsedTimer timer_;
    QString child_;
    int index_ = 0;
    bool resumed_ = false, submitted_ = false, finished_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
        return models_ && AgentGetModule(api, sessions_, SessionModule);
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
    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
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
        submitted_ = false;
        if (++index_ == turns_.size()) stop("Verified session routing transcript", 0);
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(SessionModelRoutingView)

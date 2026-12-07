#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class UpgradeDispatchView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    DispatchFixtureAdapter* adapter_ = nullptr;
    QMainWindow* window_ = nullptr;
    QString main_, foundation_, tests_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    QElapsedTimer clock_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule) &&
               AgentGetModule(api, collaboration_, CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) break;
        QString error;
        if (pass_ == "original") {
            check(sessions_->CreateChildSession("p", "Foundation", "Implement Log", "GFoundation", error), error);
            check(sessions_->CreateChildSession("p", "Tests", "Test Log", ".", error), error);
        }
        for (const auto& s : sessions_->Sessions("p")) {
            if (s.parentSessionId.isEmpty()) main_ = s.id;
            if (s.name == "Foundation") foundation_ = s.id;
            if (s.name == "Tests") tests_ = s.id;
            check(s.approvalMode == AgentApprovalMode::Ask, "Unexpected saved policy");
        }
        check(window_ && !main_.isEmpty() && !foundation_.isEmpty() && !tests_.isEmpty(), "Missing fixture sessions");
        clock_.start();
    }
    void create(int number, const QString& owner) {
        CollaborationRequest result;
        QString error;
        check(collaboration_->Create("p", main_, owner, QStringLiteral("Work %1").arg(number), "Report outcome", {},
                                     QString::number(number), result, error), error);
        check(result.number == number, "Wrong request number");
    }
    void done() {
        step_ = -1;
        std::printf("Verified automatic collaboration %s\n", pass_.toUtf8().constData());
        window_->close();
    }
    bool blocked(const QString& actor, int number) const {
        const auto work = sessions_->CollaborationWork(actor);
        return work.size() == 1 && work.first().number == number && work.first().phase == "blocked";
    }
    void checkContinuation(const QJsonArray& turns, int index, int source, int number, AgentApprovalMode policy) const {
        const auto turn = turns.at(index).toObject();
        const auto event = turn["event"].toObject();
        check(!event["event_id"].toString().isEmpty() && event["event_id"] != turns.at(source).toObject()["event"].toObject()["event_id"]
              && event["number"].toInt() == number && event["revision"].toInt() == 2 && event["kind"] == "execute"
              && event["resumed_from"] == turns.at(source).toObject()["id"] && !turn.contains("prompt")
              && turn["approval"].toInt(-1) == int(policy),
              QStringLiteral("Wrong source turn or approval policy for #%1 continuation %2").arg(number).arg(index));
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(clock_.elapsed() < 15000, QStringLiteral("Upgrade timed out in %1 step %2").arg(pass_).arg(step_));
        const auto impl = adapter_->Turns(foundation_);
        const auto tests = adapter_->Turns(tests_);
        if (pass_ == "original") {
            if (step_ == 0) {
                create(1, foundation_);
                create(2, tests_);
                ++step_;
            } else if (!impl.isEmpty() && !tests.isEmpty()) {
                check(impl.size() == 1 && tests.size() == 1, "Duplicate initial starts");
                adapter_->ConfirmInterrupted(tests_);
                QString error;
                check(sessions_->Send(tests_, "Independent manual task", error), error);
                done();
            }
            return;
        }
        if (pass_ == "after-stop" || pass_ == "with-flags-after-stop") {
            check(impl.size() == 3 && tests.size() == 3, "Reopening replayed a turn explicitly stopped by the user");
            if (blocked(foundation_, 1) && blocked(tests_, 2) && clock_.elapsed() >= 350) done();
            return;
        }
        if (pass_ == "repeat") {
            check(impl.size() <= 3 && tests.size() == 3, "An active or already resumed source was duplicated");
            if (step_ == 0 && impl.size() == 3 && sessions_->Conversation(tests_).canInterrupt) {
                // This fresh process may resume the newer external termination, on the very same revision.
                checkContinuation(impl, 2, 1, 1, AgentApprovalMode::Ask);
                QString error;
                for (const auto& actor : {foundation_, tests_}) {
                    check(sessions_->Interrupt(actor, error), error);
                    adapter_->ConfirmInterrupted(actor); // Terminal notification follows the user's stop request.
                }
                clock_.restart();
                ++step_;
            } else if (step_ == 1 && blocked(foundation_, 1) && blocked(tests_, 2) && clock_.elapsed() >= 350) done();
            return;
        }
        if (step_ == 0 && sessions_->Conversation(foundation_).canInterrupt && sessions_->Conversation(tests_).canInterrupt) {
            check(impl.size() == 1 && tests.size() == 2 &&
                  tests.last().toObject()["approval"].toInt(-1) == int(AgentApprovalMode::Ask),
                  "The upgrade preempted an active turn or elevated the manual task");
            if (clock_.elapsed() < 350) return;
            const auto queued = sessions_->CollaborationWork(tests_);
            check(queued.size() == 1 && queued.first().number == 2 && queued.first().phase == "queued",
                  "Recovery lost the interrupted automatic turn behind the manual foreground turn");
            adapter_->ConfirmInterrupted(foundation_);
            adapter_->Complete(tests_, "Independent manual task finished");
            ++step_;
        } else if (step_ == 1 && impl.size() >= 2 && tests.size() >= 3) {
            check(impl.size() == 2 && tests.size() == 3, "More than one continuation");
            checkContinuation(impl, 1, 0, 1, AgentApprovalMode::Ask);
            checkContinuation(tests, 2, 0, 2, AgentApprovalMode::AutoReview);
            for (const auto& actor : {foundation_, tests_}) {
                const auto running = sessions_->CollaborationWork(actor);
                const auto number = actor == foundation_ ? 1 : 2;
                check(running.size() == 1 && running.first().phase == "running" &&
                      running.first().detail.contains(QStringLiteral("Work %1").arg(number)),
                      "Resumed work detail lost the request title");
            }
            adapter_->ConfirmInterrupted(foundation_); // An external interruption, without a user stop.
            clock_.restart();
            ++step_;
        } else if (step_ == 2) {
            check(impl.size() == 2 && tests.size() == 3, "The same process silently repeated a spent authorization");
            if (blocked(foundation_, 1) && clock_.elapsed() >= 350) done();
        }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(UpgradeDispatchView)

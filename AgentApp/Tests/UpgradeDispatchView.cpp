#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QMainWindow>
#include <QLabel>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QTextBrowser>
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
    const QString goal_ = QStringLiteral("分析出当前项目中不合理的代码");

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        return adapter_ && AgentGetModule(api, sessions_, SessionModule) &&
               AgentGetModule(api, collaboration_, CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) break;
        QString error;
        if (pass_ == "original" || pass_ == "ui-fail") {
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
        if (pass_ == "ui-fail" || pass_ == "ui-resume") check(sessions_->SelectSession("p", foundation_, error), error);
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
        if (pass_ == "ui-reopen" || (pass_ == "ui-undelivered" && step_ == 2)) {
            auto* resume = window_->findChild<QPushButton*>("resumePeerButton");
            if (impl.size() == 2 && clock_.elapsed() >= 350 && step_ != 3) {
                check(blocked(foundation_, 1) && resume && resume->isVisible() && resume->isEnabled(),
                      "Completed worker without delivery cannot be resumed by requester");
                if (pass_ == "ui-undelivered") { done(); return; }
                resume->click();
                step_ = 3;
            } else if (step_ == 3 && impl.size() == 3) {
                checkContinuation(impl, 2, 1, 1, AgentApprovalMode::Ask);
                check(adapter_->Turns(main_).size() == 1 && collaboration_->Requests("p", main_).size() == 1,
                      "Reopening undelivered work duplicated the request");
                done();
            }
            return;
        }
        if (pass_ == "ui-main" || pass_ == "ui-repeat" || pass_ == "ui-undelivered") {
            auto* resume = window_->findChild<QPushButton*>("resumePeerButton");
            auto* title = window_->findChild<QLabel*>("dispatchTitle");
            auto* reason = window_->findChild<QLabel*>("dispatchReason");
            auto* input = window_->findChild<QPlainTextEdit*>("messageInput");
            auto* send = window_->findChild<QPushButton*>("sendButton");
            auto* history = window_->findChild<QTextBrowser*>("messageHistory");
            check(sessions_->ActiveSessionId("p") == main_ && adapter_->Turns(main_).size() == 1 &&
                  tests.isEmpty() && impl.size() <= 2 && collaboration_->Requests("p", main_).size() == 1,
                  "Retry changed session, queried coordinator, or created extra work");
            if (step_ == 0 && clock_.elapsed() >= 350) {
                check(impl.size() == 1 && adapter_->ResumeCount(foundation_) == 0, "Opening main replayed the worker");
                check(resume && resume->isVisible() && resume->isEnabled() && title && reason &&
                      title->text().contains("#1") && title->text().contains("Foundation") &&
                      title->text().contains(QStringLiteral("受阻")) && reason->text().contains(QStringLiteral("推理记录")),
                      "Blocked work has no cause and direct recovery action in requester");
                check(history->toPlainText().contains(QStringLiteral("历史回复")), "Stale assistant progress looks current");
                input->setPlainText(goal_ + QStringLiteral("，仅分析网络模块"));
                check(send->text() == QStringLiteral("发送"), "A changed request was hijacked");
                if (pass_ == "ui-repeat") {
                    input->setPlainText(goal_);
                    check(send->isEnabled() && send->text().contains(QStringLiteral("继续原单 #1")), "Repeat would query the model");
                    send->click();
                    check(input->toPlainText().isEmpty(), "Consumed request stayed in composer");
                } else {
                    resume->click();
                    check(input->toPlainText().endsWith(QStringLiteral("网络模块")), "Retry erased an unrelated draft");
                }
                resume->click();
                ++step_;
            } else if (step_ == 1 && impl.size() == 2) {
                checkContinuation(impl, 1, 0, 1, AgentApprovalMode::Ask);
                check(!resume->isVisible() && title->text().contains(QStringLiteral("执行中")), "Stale blocked state after restart");
                if (pass_ == "ui-undelivered") {
                    adapter_->Complete(foundation_, QStringLiteral("无法访问工作区，未交付。"));
                    ++step_;
                    clock_.restart();
                    return;
                }
                input->setPlainText(goal_);
                check(!send->isEnabled(), "Active duplicate can start a second turn");
                input->setPlainText(goal_ + "?");
                check(send->isEnabled() && send->text() == QStringLiteral("发送"), "Distinct chat was disabled");
                done();
            }
            return;
        }
        if (pass_.startsWith("ui-")) {
            auto* button = window_->findChild<QPushButton*>("continueTicketButton");
            auto* status = window_->findChild<QLabel*>("sessionStatus");
            check(button && status, "Missing ticket recovery controls");
            check(tests.isEmpty() && impl.size() <= 2, "Retry started an unrelated or duplicate turn");
            if (pass_ == "ui-fail" && step_ == 0) {
                QString error;
                check(sessions_->Send(main_, goal_, error), error);
                const auto turn = adapter_->Turns(main_).last().toObject()["id"].toString();
                CollaborationRequest ticket;
                check(collaboration_->Create("p", main_, foundation_, "Code audit", "Report outcome", {}, "1", ticket,
                                             error, 0, 0, {"thread-" + main_, turn, goal_}, 0), error);
                adapter_->Complete(main_, QStringLiteral("工单 #1 已接单，仍在分析中。"));
                ++step_;
            } else if (pass_ == "ui-fail" && step_ == 1 && impl.size() == 1) {
                adapter_->FailTurn(foundation_, QStringLiteral("The `reasoning_text` in the thinking mode must be passed back to the API. (request_id: fixture-123)"));
                ++step_;
            } else if (blocked(foundation_, 1) && clock_.elapsed() >= 350 && step_ != 3) {
                check(impl.size() == 1 && button->isVisible() && button->isEnabled() && button->text().contains("#1")
                      && status->text().contains(QStringLiteral("上次")) && status->toolTip().contains("fixture-123"),
                      QStringLiteral("Missing failure context or automatic retry: %1").arg(status->text()));
                if (pass_ == "ui-fail") {
                    QString error;
                    check(sessions_->SelectSession("p", main_, error), error);
                    done();
                    return;
                }
                QString error;
                check(sessions_->SelectSession("p", main_, error), error);
                check(!button->isVisible(), "Retry leaked into another session");
                auto* peer = window_->findChild<QPushButton*>("blockedPeerButton");
                check(peer && peer->isVisible() && peer->accessibleName().contains("#1") && peer->accessibleName().contains("Foundation"),
                      "Requester cannot locate the blocked worker");
                peer->click();
                check(sessions_->ActiveSessionId("p") == foundation_ && !peer->isVisible() && button->isVisible()
                      && adapter_->Turns(foundation_).size() == 1, "Navigation retried a ticket or opened the wrong owner");
                button->click();
                button->click();
                ++step_;
            } else if (pass_ == "ui-resume" && step_ == 1 && impl.size() == 2) {
                checkContinuation(impl, 1, 0, 1, AgentApprovalMode::Ask);
                check(!button->isVisible() && !status->text().contains(QStringLiteral("上次")), "Stale error after retry");
                QString error;
                check(sessions_->Interrupt(foundation_, error), error);
                adapter_->ConfirmInterrupted(foundation_);
                step_ = 3;
                clock_.restart();
            } else if (step_ == 3 && blocked(foundation_, 1) && clock_.elapsed() >= 350) {
                check(!button->isVisible(), "User stop was treated as a failed turn");
                done();
            }
            return;
        }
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

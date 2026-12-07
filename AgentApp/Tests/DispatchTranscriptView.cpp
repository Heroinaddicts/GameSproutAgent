#include "DispatchFixtureAdapter.h"
#include "ICollaborationModule.h"
#include "ISessionModule.h"

#include <QApplication>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QTextEdit>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& error) {
    if (!ok) throw std::runtime_error(error.toStdString());
}

class DispatchTranscriptView final : public AgentApp::IAgentView {
    DispatchFixtureAdapter* adapter_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* receipts_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    QMainWindow* window_ = nullptr;
    QTextEdit* transcript_ = nullptr;
    QString main_, implementation_, tests_;
    const QString pass_ = qEnvironmentVariable("AGENT_DISPATCH_PASS");
    const QString goal_ = "Implement and independently verify the Log API.";
    QElapsedTimer timer_;
    int step_ = 0;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        adapter_ = api->GetAgentModule<DispatchFixtureAdapter>("CodexAdapterModule");
        receipts_ = api->GetAgentModule<ISessionDispatchReceipts>("SessionModule");
        return adapter_ && receipts_ && AgentGetModule(api,sessions_,SessionModule) &&
               AgentGetModule(api,collaboration_,CollaborationModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* widget : QApplication::topLevelWidgets())
            if ((window_ = qobject_cast<QMainWindow*>(widget))) break;
        check(window_, "Missing application window");
        transcript_ = window_->findChild<QTextEdit*>("messageHistory");
        check(transcript_, "Missing actual session transcript");
        QString error;
        if (pass_ == "receipts") {
            for (const QString name : {"Implementation","Tests"})
                check(sessions_->CreateChildSession("p",name,name,".",error),error);
        }
        for (const auto& session : sessions_->Sessions("p")) {
            if (session.parentSessionId.isEmpty()) main_ = session.id;
            else if (session.name == "Implementation") implementation_ = session.id;
            else if (session.name == "Tests") tests_ = session.id;
        }
        check(!main_.isEmpty() && !implementation_.isEmpty() && !tests_.isEmpty(), "Missing configured work sessions");
        check(sessions_->SelectSession("p",main_,error),error);
        timer_.start();
    }
    void recordPartial() {
        QString error;
        const auto turn = sessions_->Conversation(main_).lastTurnId;
        const CollaborationOrigin origin{"thread-" + main_,turn,goal_};
        CollaborationRequest result;
        for (const QString operation : {"create-original","create-retry"}) {
            adapter_->RecordDispatchAttempt(main_,implementation_);
            check(collaboration_->Create("p",main_,implementation_,"Implement Log","Check implementation",{},operation,
                                         result,error,0,0,origin),error);
            check(result.number == 1,"Retry created another work order");
        }
        adapter_->RecordDispatchAttempt(main_,tests_);
        check(!collaboration_->Create("p",main_,tests_,"Test Log",{},{},"invalid",result,error,0,0,origin),
              "Invalid test work order was accepted");
        check(collaboration_->Apply("p",main_,1,result.revision,"withdraw","Cancel fixture job",{},"close",result,error),error);
        adapter_->Complete(main_,"Both sessions received their work.");
    }
    void verify() const {
        const auto rows = receipts_->DispatchReceipts(main_);
        check(rows.size() == 2 && rows[0].afterMessage == 1 && rows[1].afterMessage == 3,"User turns were mixed");
        check(rows[0].tickets.isEmpty() && rows[0].unconfirmedRecipients.isEmpty(),"Plain text created a receipt");
        check(rows[1].tickets.size() == 1 && rows[1].unconfirmedRecipients == QStringList{"Tests"},
              "Successful retry and failed assignment were counted incorrectly");
        const auto ticket = rows[1].tickets.front();
        check(ticket.number == 1 && ticket.recipient == "Implementation" && ticket.status == "withdrawn","Lost durable ticket state");
        check(sessions_->Conversation(main_).messages.size() == 4,"Host receipt leaked into model messages");
        const auto text = transcript_->toPlainText();
        check(text.count(QStringLiteral("宿主派单回执")) == 2 && text.contains(QStringLiteral("本回合实际派出 0 单")) &&
              text.contains(QStringLiteral("本回合实际派出 1 单")) && text.contains(QStringLiteral("#1 → Implementation · 已撤回")) &&
              text.contains(QStringLiteral("未取得工单回执：Tests")), "Visible receipt disagrees with the work order store");
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (step_ < 0) return;
        check(timer_.elapsed() < 15000,QStringLiteral("Dispatch transcript timed out at step %1").arg(step_));
        QString error;
        if (pass_ == "receipts" && step_ < 4) {
            if (step_ % 2 == 0) {
                check(sessions_->Send(main_,goal_,error),error);
            } else {
                if (!sessions_->Conversation(main_).canInterrupt) return;
                if (step_ == 1) adapter_->Complete(main_,"I assigned both jobs after reading the inbox.");
                else recordPartial();
            }
            ++step_;
            return;
        }
        if (pass_ == "restore-receipts" && receipts_->DispatchReceipts(main_).isEmpty()) return;
        verify();
        check(sessions_->SelectSession("p",tests_,error),error);
        check(receipts_->DispatchReceipts(tests_).isEmpty() && !transcript_->toPlainText().contains(QStringLiteral("宿主派单回执")),
              "Another session inherited the project's receipts");
        check(sessions_->SelectSession("p",main_,error),error);
        verify();
        std::printf("Verified automatic collaboration %s\n",pass_.toUtf8().constData());
        step_ = -1;
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(DispatchTranscriptView)

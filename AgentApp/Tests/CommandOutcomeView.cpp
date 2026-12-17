#include "IApprovalModule.h"
#include "ISessionModule.h"

#include <QAbstractButton>
#include <QApplication>
#include <QLabel>
#include <QMainWindow>
#include <QTextBrowser>
#include <QTextTable>
#include <cstdio>
#include <stdexcept>

namespace {
void check(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toStdString());
}

class CommandOutcomeView final : public AgentApp::IAgentView {
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QMainWindow* window_ = nullptr;
    bool done_ = false;

    template<class T> T* widget(const char* name) const {
        auto* result = window_->findChild<T*>(name);
        check(result, name);
        return result;
    }

    void seedCommands(const QString& session) {
        const auto thread = "thread-" + session;
        const QString turn = "checked-turn", cwd = "fixture-project";
        approvals_->ObserveNative({session,thread,"previous-turn","previous","previous",cwd}, "failed", "OLD_TURN", 82);
        approvals_->ObserveNative({session,thread,turn,"failed","inspect-files",cwd}, "failed", "RESULT_FROM_INSPECTION", 1);
        approvals_->ObserveNative({session,thread,turn,"succeeded","report",cwd}, "completed", "REPORT_CREATED", 0);
        approvals_->ObserveNative({session,thread,turn,"not-started","declined-command",cwd}, "denied");
        approvals_->ObserveNative({session,"child-thread",turn,"child","child-command",cwd}, "failed", "CHILD_ERROR", 83);
    }

    void verifyOutcome() const {
        const auto status = widget<QLabel>("sessionStatus")->text();
        check(status.contains(QStringLiteral("本轮已结束")) && status.contains(QStringLiteral("2 条命令")) &&
              status.contains(QStringLiteral("1 条非零退出")) && status.contains(QStringLiteral("退出码 1")),
              "Incorrect turn summary: " + status);
        check(widget<QTextBrowser>("messageHistory")->toPlainText().contains("Analysis is complete."),
              "Completed reply missing");
        for (auto key : {"ConsoleUI","commandList","commandOutput"})
            check(!window_->findChild<QWidget*>(key),"Unexpected bottom command panel");
        auto* button = widget<QAbstractButton>("viewCommandButton");
        check(button->isVisibleTo(window_) && button->isEnabled(), "Command details missing");
        button->click();
        auto* timeline=widget<QTextBrowser>("agentTimeline");
        const auto text=timeline->toPlainText();
        check(timeline->isVisibleTo(window_) && !text.contains("OLD_TURN") && !text.contains("CHILD_ERROR"),
              "Command navigation opened another turn or actor");
        const auto card=[&](const QString& command,const QString& output,int code) {
            const auto wasRun=timeline->document()->find(command,0,QTextDocument::FindCaseSensitively);
            const auto result=timeline->document()->find(output);
            auto* table=wasRun.currentTable();
            check(table && table==result.currentTable() && wasRun.position()<result.position() &&
                  text.count(command)==1 && text.count(output)==1 &&
                  timeline->document()->find(QStringLiteral("退出码 %1").arg(code)).currentTable()==table,
                  "Mismatched inline command, output or exit code: "+command);
            return table;
        };
        auto* failed=card("inspect-files","RESULT_FROM_INSPECTION",1);
        auto* succeeded=card("report","REPORT_CREATED",0);
        check(failed!=succeeded && timeline->textCursor().currentTable()==failed,
              "Did not reveal the exact nonzero command");
    }

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api,sessions_,SessionModule) && AgentGetModule(api,approvals_,ApprovalModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {
        for (auto* top : QApplication::topLevelWidgets()) if ((window_ = qobject_cast<QMainWindow*>(top))) {
            window_->setAttribute(Qt::WA_DontShowOnScreen);
            break;
        }
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        check(window_, "Missing main window");
        const auto main = sessions_->ActiveSessionId("p");
        QString error;
        if (qEnvironmentVariable("AGENT_OUTCOME_PASS") == "first") {
            seedCommands(main);
            check(sessions_->Send(main, "Analyze", error), error);
        }
        verifyOutcome();
        check(sessions_->SelectSession("p", "failed-session", error), error);
        check(widget<QLabel>("sessionStatus")->text().contains("RESTORED_SERVER_FAILURE") &&
              widget<QAbstractButton>("viewCommandButton")->isHidden(), "Failed turn lost its own error or reused another command");
        auto* timeline=widget<QTextBrowser>("agentTimeline");
        check(!timeline->isVisibleTo(window_) || !timeline->toPlainText().contains("RESULT_FROM_INSPECTION"),
              "Previous command remained visible after switching sessions");
        check(sessions_->SelectSession("p", main, error), error);
        verifyOutcome();
        std::puts("Verified command outcomes");
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(CommandOutcomeView)

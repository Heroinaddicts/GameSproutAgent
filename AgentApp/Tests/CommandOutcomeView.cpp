#include "IApprovalModule.h"
#include "ISessionModule.h"

#include <QAbstractButton>
#include <QApplication>
#include <QDockWidget>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QPlainTextEdit>
#include <QTextBrowser>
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
        auto* records = widget<QListWidget>("commandList");
        const auto success = records->findItems("report", Qt::MatchContains);
        check(success.size() == 1, "Missing successful command");
        records->setCurrentItem(success.first());
        auto* output = widget<QPlainTextEdit>("commandOutput");
        check(output->toPlainText().contains("REPORT_CREATED"), "Could not select a different command");
        auto* dock = widget<QDockWidget>("ConsoleUI");
        dock->hide();
        auto* button = widget<QAbstractButton>("viewCommandButton");
        check(!button->isHidden(), "Command details missing");
        button->click();
        check(!dock->isHidden() && records->currentItem() && records->currentItem()->text().contains("inspect-files")
              && output->toPlainText().contains("RESULT_FROM_INSPECTION"), "Did not reveal the exact nonzero command");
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
        check(sessions_->SelectSession("p", main, error), error);
        verifyOutcome();
        std::puts("Verified command outcomes");
        window_->close();
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(CommandOutcomeView)

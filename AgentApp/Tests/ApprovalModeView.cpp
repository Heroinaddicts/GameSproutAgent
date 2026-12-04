#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QMainWindow>
#include <QMenu>
#include <QToolButton>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace AgentApp;

void require(bool ok, const QString& message) {
    if (!ok) throw std::runtime_error(message.toUtf8().constData());
}

class ApprovalModeView final : public IAgentView {
    ISessionModule* sessions_ = nullptr;
    IProjectModule* projects_ = nullptr;
    QMainWindow* window_ = nullptr;
    QToolButton* button_ = nullptr;
    bool done_ = false;

    AgentSession session(const QString& name) const {
        for (const auto& value : sessions_->Sessions(projects_->ActiveProjectId()))
            if (value.name == name) return value;
        throw std::runtime_error(("Missing session " + name).toStdString());
    }
    void select(const QString& name) {
        QString error;
        require(sessions_->SelectSession(projects_->ActiveProjectId(), session(name).id, error), error);
    }
    QAction* action(const char* name) const {
        for (auto* choice : button_->menu()->actions())
            if (choice->objectName() == name) return choice;
        throw std::runtime_error((QString("Missing menu action ") + name).toStdString());
    }
    void verify(const QString& name, AgentApprovalMode mode, const char* checked) const {
        const auto value = session(name);
        require(value.id == sessions_->ActiveSessionId(projects_->ActiveProjectId()) && value.approvalMode == mode,
                "Incorrect approval mode or session for " + name);
        require(value.threadId.isEmpty() && !sessions_->Conversation(value.id).busy,
                "Changing a cold session started a Codex thread");
        require(button_->isEnabled(), "Approval selector disabled for an idle session");
        for (const auto* key : {"approvalModeAsk", "approvalModeAutoReview", "approvalModeFullAccess"}) {
            const auto* item = action(key);
            require(item->isCheckable() && item->isChecked() == (item->objectName() == checked),
                    "Menu checkmark differs from the session setting: " + item->objectName());
        }
    }
    void firstPass() {
        const auto rows = sessions_->Sessions(projects_->ActiveProjectId());
        require(!rows.isEmpty() && rows.first().parentSessionId.isEmpty(), "Missing project coordinator");
        verify(rows.first().name, AgentApprovalMode::Ask, "approvalModeAsk");
        select("Legacy");
        verify("Legacy", AgentApprovalMode::Ask, "approvalModeAsk");
        select("Unknown");
        verify("Unknown", AgentApprovalMode::Ask, "approvalModeAsk");
        QString error;
        require(sessions_->CreateSession(projects_->ActiveProjectId(), "Editor", error), error);
        verify("Editor", AgentApprovalMode::Ask, "approvalModeAsk");
        action("approvalModeFullAccess")->trigger();
        verify("Editor", AgentApprovalMode::FullAccess, "approvalModeFullAccess");
        require(sessions_->CreateSession(projects_->ActiveProjectId(), "Runtime", error), error);
        verify("Runtime", AgentApprovalMode::Ask, "approvalModeAsk");
        action("approvalModeAutoReview")->trigger();
        verify("Runtime", AgentApprovalMode::AutoReview, "approvalModeAutoReview");
        select("Editor");
        verify("Editor", AgentApprovalMode::FullAccess, "approvalModeFullAccess");
        select("Runtime");
        verify("Runtime", AgentApprovalMode::AutoReview, "approvalModeAutoReview");
        require(!sessions_->SetApprovalMode("missing", AgentApprovalMode::FullAccess, error) && !error.isEmpty(),
                "A nonexistent session accepted a mode change");

        // Simulate a failed atomic save in this test's private profile. The runtime must keep the old mode.
        const auto path = QDir(projects_->DataDirectory()).filePath("sessions.json");
        const auto backup = path + ".original";
        require(QFile::rename(path, backup) && QDir().mkdir(path), "Could not prepare the save failure");
        error.clear();
        const auto changed = sessions_->SetApprovalMode(session("Runtime").id, AgentApprovalMode::FullAccess, error);
        require(QDir().rmdir(path) && QFile::rename(backup, path), "Could not restore the isolated session index");
        require(!changed && !error.isEmpty(), "A failed save raised the session's permissions");
        verify("Runtime", AgentApprovalMode::AutoReview, "approvalModeAutoReview");
    }
    void restorePass() {
        verify("Runtime", AgentApprovalMode::AutoReview, "approvalModeAutoReview");
        select("Editor");
        verify("Editor", AgentApprovalMode::FullAccess, "approvalModeFullAccess");
        auto* menu = button_->menu();
        menu->setAttribute(Qt::WA_DontShowOnScreen);
        menu->popup(button_->mapToGlobal(QPoint(0, button_->height())));
        const QString root = qEnvironmentVariable("AGENT_TEST_APPROVAL_MODE_DIR");
        require(menu->grab().save(QDir(root).filePath("approval-modes.png")), "Could not save the rendered menu");
        menu->close();
        action("approvalModeAsk")->trigger();
        verify("Editor", AgentApprovalMode::Ask, "approvalModeAsk");
        select("Runtime");
        verify("Runtime", AgentApprovalMode::AutoReview, "approvalModeAutoReview");
    }
    bool Initialize(AgentViewApi* api) override {
        return AgentGetModule(api, projects_, ProjectModule) && AgentGetModule(api, sessions_, SessionModule);
    }
    bool Launch(AgentViewApi*) override { return true; }
    void LaunchFinished(AgentViewApi*) override {
        for (auto* w : QApplication::topLevelWidgets()) {
            if ((window_ = qobject_cast<QMainWindow*>(w))) {
                window_->setAttribute(Qt::WA_DontShowOnScreen);
                break;
            }
        }
    }
    void Update(AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        require(window_, "Main window not found");
        button_ = window_->findChild<QToolButton*>("approvalModeButton");
        require(button_ && button_->menu() && button_->menu()->objectName() == "approvalModeMenu",
                "Approval menu is missing");
        if (qEnvironmentVariable("AGENT_TEST_APPROVAL_MODE_PASS") == "first") firstPass();
        else restorePass();
        std::puts("Verified approval modes");
        window_->close();
    }
    void Release(AgentViewApi*) override {}
};
}
AgentViewInstance(ApprovalModeView)

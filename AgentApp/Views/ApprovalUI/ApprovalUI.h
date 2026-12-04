#pragma once

#include "Header.h"
#include "CommandPresentation.h"
#include "ui_ApprovalUI.h"

class QDockWidget;
class QWidget;
class IAgentRunModule;
class IAgentTaskModule;

class ApprovalUI final : public IApprovalUI {
public:
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void SelectSession();
    void Refresh(bool reveal);
    void ShowDetails();
    void Decide(bool allow);

    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    Ui::ApprovalUIPanel ui_;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    QString sessionId_;
    QString pressedSession_;
    QString pressedRequest_;
    QList<ProjectCommandRecord> pending_;
    quint64 projectSubscription_ = 0;
    quint64 sessionSubscription_ = 0;
    quint64 approvalSubscription_ = 0;
};

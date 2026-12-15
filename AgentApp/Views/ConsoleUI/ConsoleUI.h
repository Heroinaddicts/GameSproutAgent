#pragma once

#include "Header.h"
#include "CommandPresentation.h"
#include "ui_ConsoleUI.h"

class QDockWidget;
class QWidget;
class QTimer;
class IAgentRunModule;
class IAgentTaskModule;

class ConsoleUI final : public IConsoleUI {
public:
    void Show() override;
    void Hide() override;
    void ShowCommand(const QString& sessionId, const QString& requestId) override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void SelectSession();
    void Refresh(bool revealRunning);
    void ShowOutput();

    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    Ui::ConsoleUIPanel ui_;
    IApprovalModule* approvals_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    QString sessionId_;
    QTimer* refreshTimer_ = nullptr;
    bool refreshPending_ = false;
    QString outputId_, outputText_;
    QList<ProjectCommandRecord> records_;
    quint64 projectSubscription_ = 0;
    quint64 sessionSubscription_ = 0;
    quint64 approvalSubscription_ = 0;
};

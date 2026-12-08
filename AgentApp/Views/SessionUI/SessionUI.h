#pragma once

#include "Header.h"
#include "IWorkbenchNavigation.h"
#include "TraceWorkspace.h"
#include "TicketBoard.h"
#include "IAgentTracePage.h"
#include <QStackedWidget>
#include <QTextBrowser>
#include "ISessionModule.h"
#include "IContextBudgetModule.h"
#include "IToolRunModule.h"
#include "ui_SessionUI.h"

#include <QHash>
#include <QStringList>

class IProjectModule;
class IApprovalModule;
class IAgentRunModule;
class IAgentTaskModule;
class IConsoleUI;
class QActionGroup;

class SessionUI final : public ISessionUI, public IAgentTracePage, public IWorkbenchNavigation {
public:
    void Show() override;
    void ShowBoard(bool board) override;
    void SetBoardListener(std::function<void(bool)> listener) override { boardListener_ = std::move(listener); }
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void InspectTrace(const AgentTraceRef&) override;
    void LeaveTrace() override;
    void RefreshTrace();
    IAgentHistory* history_ = nullptr;
    AgentTraceRef inspecting_;
    bool thinkingRefreshPending_=false;
    quint64 traceSubscription_ = 0;
    QStackedWidget* stack_ = nullptr;
    TraceWorkspace* tracePage_ = nullptr;
    TicketBoard* board_ = nullptr;
    IAgentTracePage* detail_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    quint64 collaborationSub_ = 0;
    std::function<void(bool)> boardListener_;
    void RefreshSelection();
    bool RefreshTicketNumbers();
    QSet<qint64> ticketNumbers_;
    void CreateApprovalMenu();
    void ShowApprovalMode(AgentApprovalMode mode);
    void RefreshBudget();
    IContextBudgetModule* budgets_ = nullptr;
    AgentContextRole displayedRole_ = AgentContextRole::ComponentLead;
    quint64 budgetSubscription_ = 0;
    void RefreshConversation(const AgentConversation& state);
    void RefreshActiveTools();
    void RefreshCommandStatus(const QString& turnId);
    void RememberUnsent(const QString& sessionId, const AgentConversation& state);
    void RefreshUnsentList();
    void RecoverUnsent();
    void UpdateComposerActions();
    void Send();
    void Interrupt();

    class ICollaborationUI* orders_ = nullptr;
    Ui::SessionUIPanel ui_;
    QActionGroup* approvalModes_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* dispatchReceipts_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IConsoleUI* console_ = nullptr;
    QLabel* conversationCrumb_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    quint64 runSubscription_ = 0;
    quint64 approvalSubscription_ = 0;
    QString commandActivity_, commandTurn_, commandSummary_, commandRequestId_;
    QWidget* panel_ = nullptr;
    bool mounted_ = false;
    bool canSend_ = false;
    quint64 projectSubscription_ = 0;
    quint64 sessionSubscription_ = 0;
    quint64 toolSubscription_ = 0;
    QHash<QString, QString> activeToolActions_;
    QString displayedSession_;
    QHash<QString, QString> drafts_;
    QHash<QString, QStringList> unsent_;
    QHash<QString, quint64> seenUnsentRevision_;
};

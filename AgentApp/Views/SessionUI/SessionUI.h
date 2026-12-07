#pragma once

#include "Header.h"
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

class SessionUI final : public ISessionUI {
public:
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void RefreshSelection();
    void CreateApprovalMenu();
    void ShowApprovalMode(AgentApprovalMode mode);
    void RefreshBudget();
    IContextBudgetModule* budgets_ = nullptr;
    AgentContextRole displayedRole_ = AgentContextRole::ComponentLead;
    quint64 budgetSubscription_ = 0;
    void RefreshConversation(const AgentConversation& state);
    void RefreshTools();
    void RefreshCommandStatus(const QString& turnId);
    void RememberUnsent(const QString& sessionId, const AgentConversation& state);
    void RefreshUnsentList();
    void RecoverUnsent();
    void RenderMessages(const QList<AgentChatMessage>& messages);
    void UpdateComposerActions();
    void Send();
    void Interrupt();

    Ui::SessionUIPanel ui_;
    QActionGroup* approvalModes_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* dispatchReceipts_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IConsoleUI* console_ = nullptr;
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
    struct TurnTools {
        QString activeAction;
        bool listed = false;
        bool searched = false;
        bool read = false;
    };
    QHash<QString, TurnTools> turnTools_;
    QString displayedSession_;
    QHash<QString, QString> drafts_;
    QHash<QString, QStringList> unsent_;
    QHash<QString, quint64> seenUnsentRevision_;
    QList<AgentChatMessage> rendered_;
};

#pragma once

#include "Header.h"
#include "IAgentTracePage.h"
#include "IContextBudgetModule.h"
#include "ui_AgentInspectorUI.h"

class QDockWidget;
class QWidget;
class IProjectModule;
class ISessionModule;
class IAgentRunModule;
class IAgentTaskModule;
class IContextBudgetModule;
class IToolRunModule;
class IApprovalModule;
class QTimer;

class AgentInspectorUI final : public IAgentInspectorUI, public IAgentTracePage {
public:
    void Inspect(const QString& sessionId, const QString& taskId, bool reveal) override;
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void InspectTrace(const AgentTraceRef& ref) override;
    void LeaveTrace() override;
    void Replay(const AgentTraceRef&,qint64) override;
    qint64 cutoff_ = -1;
    QString previousHtml_;
    int commandWidth_ = 0;
    IAgentHistory* history_ = nullptr;
    AgentTraceRef inspecting_;
    struct TraceSummary {
        AgentTraceRef actor;
        qint64 cutoff = -1, ticket = 0;
        QString status, activity, call, stamp, evidence;
        AgentTraceEvent commandStart, commandResult;
        qsizetype calls = 0, receipts = 0;
        bool pending = false, hasResult = false;
    };
    TraceSummary summary_;
    void RefreshSummary();
    quint64 traceSubscription_ = 0;
    void FollowSession();
    void QueueRefresh();
    void Refresh();
    QTimer* refreshTimer_ = nullptr;
    bool refreshPending_ = false;

    Ui::AgentInspectorUIPanel ui_;
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IContextBudgetModule* budgets_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    QString sessionId_, taskId_;
    AgentContextRole inspectedRole_ = AgentContextRole::ComponentLead;
    quint64 projectSub_ = 0, sessionSub_ = 0, taskSub_ = 0, runSub_ = 0;
    quint64 toolSub_ = 0, approvalSub_ = 0, budgetSub_ = 0;
    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
};

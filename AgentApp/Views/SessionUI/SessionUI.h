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
#include "../../Modules/Shared/BackgroundQueue.h"

#include <QHash>
#include <QPointer>
#include <QStringList>
#include <optional>

class IProjectModule;
class IProjectExecutionModule;
class IModelSettings;
class IApprovalModule;
class IAgentRunModule;
class IAgentTaskModule;
class QActionGroup;
class ReaAnalysisDialog;
class SkillSuggestions;
class InputComposition;
class QDialog;
class QTimer;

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
    void QueueConversation();
    void FlushVisiblePage();
    QTimer* refreshTimer_ = nullptr;
    QPointer<QDialog> recordDialog_;
    bool openingRecord_ = false;
    bool traceDirty_=false, conversationDirty_=false, commandsDirty_=false, toolsDirty_=false;
    quint64 traceSubscription_ = 0;
    QStackedWidget* stack_ = nullptr;
    SkillSuggestions* skillSuggestions_ = nullptr;
    InputComposition* composition_ = nullptr;
    TraceWorkspace* tracePage_ = nullptr;
    TicketBoard* board_ = nullptr;
    IAgentTracePage* detail_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    quint64 collaborationSub_ = 0;
    std::function<void(bool)> boardListener_;
    void RefreshSelection();
    void RefreshWorkflow();
    void ReloadModelProfiles();
    void ShowModelProfile(const QString& id);
    bool CanChangeModel(const AgentConversation& state, const QList<AgentCollaborationWork>& ownedWork) const;
    void RefreshDeliveries();
    void DisplayTranscript(const QString& thread, const AgentConversation& state);
    using HistoryDone = std::function<void(const QString&)>;
    void LoadHistoryPage(const QString& session, const QString& thread, HistoryDone done);
    void ChangeTranscriptPage(QPushButton* button);
    void ShowLatestConversation();
    void LoadEarlierConversation();
    void CancelConversationLoad();
    ICodexHistoryPages* nativePages_ = nullptr;
    QHash<QPair<QString,QString>,QList<HistoryDone>> historyRequests_;
    QString transcriptThread_, firstRequest_, loadingBefore_;
    QStringList requestStarts_;
    qsizetype requestPage_ = 0;
    quint64 historyGeneration_ = 0;
    bool loadingConversation_ = false;
    QLabel* historyNotice_ = nullptr;
    QPushButton *olderRequests_ = nullptr, *newerRequests_ = nullptr, *latestRequests_ = nullptr;
    QHash<qint64, QString> deferredSummaries_;
    void ReadSummary(const QString& project, const ConversationDelivery& delivery, const QString& note);
    void OpenReport(const ConversationDelivery& delivery, const QString& path);
    IChangeSetModule* changes_ = nullptr;
    AgentApp::BackgroundQueue summaries_;
    quint64 selectionEpoch_=0, reportRequest_=0;
    QList<ConversationDelivery> deliveries_;
    QHash<QPair<QString,QString>,QList<qsizetype>> deliveriesByTurn_;
    QList<CollaborationRequest> conversationOrders_;
    void RefreshOutgoing();
    void UpdateDispatchNotice(const QString& draft);
    void ResumeOutgoing();
    QList<AgentOutgoingDispatch> outgoing_;
    AgentOutgoingDispatch shownDispatch_;
    bool outgoingDirty_ = true;
    QSet<qint64> blockedTickets_;
    qint64 chosenTicket_ = 0;
    bool duplicateDraft_ = false;
    QSet<qint64> ticketNumbers_;
    void CreateApprovalMenu();
    void ShowApprovalMode(AgentApprovalMode mode);
    void RefreshBudget();
    IContextBudgetModule* budgets_ = nullptr;
    AgentContextRole displayedRole_ = AgentContextRole::ComponentLead;
    quint64 budgetSubscription_ = 0;
    void RefreshConversation(const AgentConversation& state);
    void RefreshStatusTime();
    QTimer* statusClock_ = nullptr;
    QHash<QString,qint64> waitingSince_;
    qint64 statusSince_ = 0;
    QString busyStatus_, lastReceipt_;
    void RefreshActiveTools();
    void RefreshCommandStatus(const QString& thread, const QString& turnId);
    void RefreshUnsentList(QList<AgentDraft> drafts);
    void RecoverUnsent();
    void DiscardRecoveredDraft();
    void FinishDraftEdit(const QString& session, const QString& id, const QString& text);
    void UpdateComposerActions();
    AgentTraceRef continueTurn_, pressedTurn_;
    bool CanContinueTurn(const AgentConversation& state, const QList<AgentCollaborationWork>& ownedWork) const;
    void ContinueTurn();
    void OpenReaAnalysis();
    QPushButton* reaAnalysisButton_ = nullptr;
    ReaAnalysisDialog* reaDialog_ = nullptr;
    void Send(bool continuation = false);
    void Interrupt();

    class ICollaborationUI* orders_ = nullptr;
    Ui::SessionUIPanel ui_;
    QActionGroup* approvalModes_ = nullptr;
    IProjectModule* projects_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    IModelSettings* models_ = nullptr;
    quint64 modelSubscription_ = 0;
    ISessionModule* sessions_ = nullptr;
    ISessionDispatchReceipts* dispatchReceipts_ = nullptr;
    ISessionDispatchRecovery* dispatchRecovery_ = nullptr;
    AgentCollaborationWork recoverable_;
    std::optional<AgentCollaborationWork> pressedDispatch_;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    QLabel* conversationCrumb_ = nullptr;
    QLabel* sessionWorkflow_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    quint64 runSubscription_ = 0;
    quint64 approvalSubscription_ = 0;
    AgentTraceRef commandRef_;
    QString commandActivity_, commandSummary_, commandCallId_;
    QWidget* panel_ = nullptr;
    bool mounted_ = false;
    bool canSend_ = false;
    quint64 projectSubscription_ = 0;
    quint64 sessionSubscription_ = 0;
    quint64 toolSubscription_ = 0;
    QHash<QPair<QString,QString>, QString> activeToolActions_;
    QHash<QString,QHash<QString,QStringList>> publishedByThread_;
    QString displayedSession_, projectRoot_;
    QHash<QString, QString> drafts_;
    struct DraftEdit {
        QString id;
        bool needsReselection = false;
    };
    QHash<QString, DraftEdit> editingDrafts_;
    QString pressedDraftId_, pressedDiscardId_;
};

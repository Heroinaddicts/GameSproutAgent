#pragma once

#include "Header.h"
#include "ICodexAdapterModule.h"
#include "ICollaborationModule.h"
#include "IProjectModule.h"
#include "IProjectRemoval.h"
#include "IProjectExecutionModule.h"
#include "IProjectRequirements.h"
#include "ISessionRoster.h"
#include "../Shared/BackgroundQueue.h"

#include <QHash>
#include <QJsonArray>
#include <QMap>
#include <QObject>
#include <QSet>

class SessionModule final : public ISessionModule, public ISessionDispatchReceipts, public ISessionDispatchRecovery,
                            public ISessionRoster, public ISessionWorkClaims, public IRequirementResume {
private:
    struct State {
        struct RestoredTurn {
            QString status, error;
            CodexRecovery recovery = CodexRecovery::None;
        };
        AgentConversation chat;
        // A host diagnostic and a native item can have the same qualified ID.
        QHash<QPair<QString,QString>, qsizetype> messagePositions; // role, item ID
        QHash<QString, qsizetype> humanTurnEnds;
        QHash<QString, QStringList> attemptedRecipients;
        QString queuedText;
        INativeSkills::Selection queuedSkills;
        QString queuedRequirementId;
        int queuedSpecRevision = -1;
        qint64 queuedDispatchNumber = 0;
        QString sendingDraft;
        QMap<QString,QString> pendingTasks; // Native submission -> stable task ID.
        QHash<QString,QString> confirmedClaims; // Native proof awaiting local persistence.
        bool savingClaims = false;
        QJsonObject pendingWork; // Native submission -> unconfirmed direct task.
        bool reconcilingDrafts = false;
        bool resumingRequirement = false;
        QString turnId;
        QString lastTurnStatus;
        QHash<QString, RestoredTurn> restoredTurnResults;
        bool opened = false;
        bool opening = false;
    };

    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void LaunchFinished(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentSession> Sessions(const QString& projectId) const override;
    std::optional<SessionRosterEntry> FindSession(const QString& projectId, const QString& sessionId) const override;
    QString ActiveSessionId(const QString& projectId) const override { return selected_.value(projectId); }
    bool CreateSession(const QString& projectId, const QString& name, QString& error) override;
    bool CreateChildSession(const QString& projectId, const QString& name, const QString& responsibility,
                            const QString& relativeDirectory, QString& error) override;
    bool ConfigureChildSession(const QString& sessionId, const QString& name, const QString& responsibility,
                               const QString& relativeDirectory, QString& error) override;
    bool CreateChildSessionWithDirectories(const QString& projectId, const QString& name, const QString& responsibility,
                                           const QStringList& relativeDirectories, QString& error, const QString& modelProfileId = {}) override;
    bool ConfigureChildSessionWithDirectories(const QString& sessionId, const QString& name, const QString& responsibility,
                                              const QStringList& relativeDirectories, QString& error, std::optional<QString> modelProfileId = std::nullopt) override;
    bool SelectSession(const QString& projectId, const QString& sessionId, QString& error) override;
    bool SetApprovalMode(const QString& sessionId, AgentApprovalMode mode, QString& error) override;
    bool SetModelProfile(const QString& sessionId, const QString& profileId, QString& error) override;
    bool AssignModel(AgentSession& session, const QString& id, QString& error) const;
    bool HasPendingModelWork(const AgentSession& session, qint64 resumeReview = 0) const;
    bool CollectIdleSessions(const QString& projectId, QStringList& ids, QString& error) const;
    std::shared_ptr<const IProjectRemovalGuard::Check> removalCheck_;
    void DropRemovedSessions();
    const IProjectRemoval* removal_ = nullptr;
    AgentConversation Conversation(const QString& sessionId) const override;
    QList<AgentCollaborationWork> CollaborationWork(const QString& sessionId) const override;
    AgentCollaborationWork CollaborationTurn(const QString& sessionId, const QString& turnId) const override;
    AgentCollaborationWork RecoverableDispatch(const QString& sessionId) const override;
    QList<AgentOutgoingDispatch> OutgoingDispatches(const QString& requester) const override;
    bool ContinueDispatch(const QString& sessionId, const AgentCollaborationWork& expected, QString& error) override;
    bool Send(const QString& sessionId, const QString& text, QString& error,
              const INativeSkills::Selection& skills, const QList<AgentSkillSpan>& spans,
              const QString& draftId) override;
    bool ResumeRequirement(const QString& projectId, const QString& requirementId, QString& error) override;
    bool SendText(const QString& sessionId, const QString& text, QString& error, qint64 dispatchNumber,
                  const QString& requirementId = {}, INativeSkills::Selection skills = {},
                  const QList<AgentSkillSpan>& spans = {}, const QString& draftId = {});
    void Submit(const AgentSession& session, const QString& text, const QStringList& directories,
                qint64 dispatchNumber, const QString& requirementId, int frozenSpecRevision,
                const INativeSkills::Selection& skills);
    bool TakeDraft(const QString& sessionId, const QString& id, AgentDraft& draft, QString& error) override;
    bool DiscardDraft(const QString&, const QString&, QString&) override;
    bool ValidSkillSpans(const AgentDraft& draft) const;
    bool HasTurnIndex(const AgentSession&) const;
    QJsonObject PendingSessionWork(const QString&,const QString&,const QString&) const override;
    QStringList PendingSubmissionIds(const QString& actor, const QString& thread) const override;
    QString PendingTaskIdentity(const QString& actor, const QString& thread, const QString& submissionId) const override;
    bool RejectPendingSubmission(const QString& actor, const QString& thread,
                                 const QString& submissionId, QString& error) override;
    QString TaskIdentity(const QString& sessionId, const QString& threadId, const QString& sourceTurn) const override;
    bool LoadDrafts(const AgentSession& session, const QJsonObject& row, State& state, QString& error) const;
    bool SaveDrafts(const State& state, QJsonObject& row, QString& error) const;
    bool ConfirmInput(const CodexChatEvent& event, State& state);
    bool PersistConfirmed(const AgentSession& session, State& state);
    bool Interrupt(const QString& sessionId, QString& error) override;
    bool InterruptTurn(const QString& sessionId, QString& error, bool userRequested);
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool Load(QString& error);
    bool Save(QString& error) const;
    QString ProjectPath(const QString& projectId) const;
    static QString MainSessionId(const QString& projectId);
    void EnsureMainSessions();
    bool NameInUse(const QString& projectId, const QString& name, const QString& exceptId = {}) const;
    bool SetAssignment(AgentSession& session, const QString& name, const QString& responsibility,
                       const QStringList& relativeDirectories, QString& error) const;
    QStringList WorkingDirectories(const AgentSession& session, qint64 dispatchNumber, QString& error) const;
    void Open(const AgentSession& session, qint64 dispatchNumber = 0, const QStringList& checkedDirectories = {});
    void RestoreSelection(bool startup = false);
    void Handle(const CodexChatEvent& event);
    static void PreserveUnconfirmed(State& state);
    static void PutMessage(State& state, const QString& itemId, const QString& turn, const QString& role, const QString& text);
    QList<SessionDispatchReceipt> DispatchReceipts(const QString& sessionId, qsizetype first, qsizetype end) const override;
    void IndexReceipts(const CollaborationRequest& ticket);
    struct ReceiptRef { qint64 number; int revision; };
    QHash<QStringList,QList<ReceiptRef>> receiptsByTurn_;
    QHash<qint64,int> indexedRevisions_;
    void Notify(const QString& id);

    struct Dispatch {
        AgentCollaborationWork work;
        QString owner, title;
        QString promptHash, eventId;
        int deliveryVersion = 0;
        qint64 readyMs = 0;
        qint64 resumedThroughDependency = 0;
        QJsonArray waitingFor;
        bool unresolvedDependencies = false;
        bool receiptOnly = false;
        bool awaitingAdmission = false;
        bool admissionCancelled = false; // The execution queue confirmed cancellation before submission.
        QString missingThreadId;     // Confirmed absent on this dispatch, never inferred from detail.
        QString replacementCheck;   // Transient, scoped to this revision and this exact provisional thread.
        bool guardianApplied = false;
        bool guardianRecoveryUsed = false;
        QString outputLimitRecoveryTurn;
        QString resumedFrom;
        QStringList continuedTurns;
        QString userStoppedTurn;
        QString closingTurn;
        // Native evidence only. A completed reply can still leave the ticket undelivered.
        QString terminalTurn, terminalStatus;
        void RecordTerminal(const QString& status) {
            const bool ended = status == "failed" || status == "interrupted" || status == "completed";
            terminalTurn = ended ? work.turnId : QString{};
            terminalStatus = ended ? status : QString{};
        }
    };
    bool MatchesRequest(const Dispatch& job, const CollaborationRequest& request) const;
    bool AwaitingWorkflowReview(const Dispatch& job) const;
    bool CanContinue(const Dispatch& job, QString* refusal = nullptr) const;
    AgentCollaborationWork OwnerContinuation(const QString& owner, const Dispatch* checked = nullptr) const;
    bool CheckDeliveryScope(const Dispatch& job, QString& error) const;
    struct Continuation {
        qint64 number = 0;
        int revision = 0;
        QString owner, thread, turn;
        bool requireTerminal = false;
    };
    void ReadContinuation();
    void ReadContinuation(qint64 number, bool checkedNow = false);
    bool MatchesContinuation(const Dispatch& job) const;
    struct GuardianGrant {
        qint64 number = 0;
        QString project, originalOwner;
        bool operator==(const GuardianGrant&) const = default;
    };
    GuardianGrant EligibleGuardianGrant(qint64 number) const;
    void ReadGuardianGrant();
    bool IsGuardianDispatch(const Dispatch& job) const;
    AgentApprovalMode DispatchMode(const AgentSession& session, qint64 number) const;
    bool LoadDispatches(QString& error);
    bool SaveDispatches();
    static Dispatch NewDispatch(const CollaborationRequest& request);
    void HoldRestoredVerifications();
    void ScheduleDispatch();
    struct DispatchPlan {
        QList<CollaborationRequest> tickets;
        QSet<qint64> withdrawnParents;
        QHash<qint64,QList<CollaborationRequest>> dependencies;
        QHash<qint64,qint64> pendingVerification;
    };
    void PumpDispatch(const DispatchPlan& plan);
    bool RecoveringExecution(const AgentSession& session) const;
    bool AdvanceQueue(const QString& owner, qint64 number);
    void RetryTailRestore(const QString& owner);
    void RetryDispatchConnection(const QString& owner);
    void DispatchEvent(const CodexChatEvent& event, bool clearedProvisionalThread = false);
    void PrepareExecution(const AgentSession& session, qint64 dispatchNumber);
    bool RecordProjectTurnSubmission(const QString& owner,const QString& text,const QString& queuedSubmissionId, const QString& sourceTurn) override;
    void FinishDispatch(Dispatch& job, const QString& status, const QString& error,
                        CodexRecovery recovery = CodexRecovery::None);
    QString DispatchEnvelope(const Dispatch& job) const;
    QString PendingCollaborationReceipt(const QString& sessionId) const override;
    QStringList PendingCollaborationTurns(const QString& sessionId, const QString& threadId) const override;
    static QString ActiveDispatchDetail(const Dispatch& job);
    static void Block(Dispatch& job, const QString& reason, const QString& code = QStringLiteral("dispatch_failed"));
    static void CancelAdmission(Dispatch& job);

    IProjectModule* projects_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    quint64 executionSubscription_ = 0;
    ICodexAdapterModule* adapter_ = nullptr;
    ICodexRequirementResume* resumeAdapter_ = nullptr;
    const IProjectRequirements* requirements_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    const IDispatchLedger* dispatchLedger_ = nullptr;
    quint64 collaborationSubscription_ = 0;
    QString dispatchPath_;
    QJsonArray isolatedJobs_, isolatedTurns_;
    QSet<QString> isolatedActiveOwners_;
    QMap<qint64, Dispatch> dispatches_;
    QHash<QString, AgentCollaborationWork> lastDispatchTurn_;
    QHash<QString, QString> lastDispatchEventId_;
    QSet<QString> unfinishedOwners_, tailRestoreAttempted_;
    QHash<QString, int> tailRetryDelayMs_;
    QHash<QString, QString> tailRetryForTurn_;
    QHash<QString, int> nextReconnectDelay_;
    QSet<QString> reconnectPending_;
    QHash<QString, qint64> submitting_, openingDispatch_;
    QHash<QString, qint64> preparedDispatch_;
    QSet<QString> waitingForExecution_;
    QSet<QString> stopPendingTurns_;
    QObject* dispatchContext_ = nullptr;
    bool dispatchScheduled_ = false;
    bool dispatchDirty_ = false;
    AgentApp::BackgroundQueue dispatchPlanner_;
    AgentApp::BackgroundQueue restoreChecks_;
    QString dispatchStorageError_;
    GuardianGrant guardianGrant_;
    QString recoveringAskTurn_;
    QMap<qint64, Continuation> continuations_;
    quint64 projectSubscription_ = 0;
    QString statePath_;
    QList<QString> order_;
    QHash<QString, AgentSession> sessions_;
    QHash<QString, QString> selected_;
    QHash<QString, State> states_;
    QSet<QString> provisionalThreads_;  // Allocated before the first turn has a durable rollout.
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

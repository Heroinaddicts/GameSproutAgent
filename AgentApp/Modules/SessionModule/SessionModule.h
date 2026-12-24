#pragma once

#include "Header.h"
#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "Transcript.h"
#include "AgentActivity.h"

#include <QHash>
#include <QSet>
#include <QTimer>
#include <QStringList>
#include <memory>

class SessionModule final : public ISessionModule {
    struct QueuedInput {
        QString id, message, text, fingerprint;
        QJsonArray skills, input;
        explicit QueuedInput(const QJsonObject& entry);
        bool matches(const QueuedInput& other) const;
    };
    struct QueueChange {
        QString thread, action, permission;
        quint64 view;
        QString fingerprint, turn, lastFinished;
        QJsonObject params;
        Reply done;
        bool checking = true;
    };
    struct Steering {
        QString thread, turn, permission;
        AgentProject project;
        quint64 view;
        QueuedInput entry;
        ICodexAdapterModule::Reply done;
        bool checking = true, deleted = false, cancelled = false, recorded = false;
        bool submission() const { return turn.isEmpty(); }
        bool direct() const { return !submission() && entry.id.isEmpty(); }
    };
    struct Thread {
        QString name, preview, parent, provider, status, activeTurn, lastFinished, interrupting;
        QJsonArray activeFlags;
        QList<QueuedInput> queued;
        QString queueFingerprint;
        quint64 queueRequest = 0;
        QSet<QString> reviews;
        bool strictReview = false, authRecovery = false;
        void clearReviews() { reviews.clear(); strictReview = authRecovery = false; }
        QJsonObject activityFlags() const;
        bool queueReady = false, queueLoading = false, queueDirty = false;
        AgentActivity activity;
        quint64 lastEvent = 0;
        bool nameUpdated = false;
        bool child = false;
        bool projectRoot = false;
        bool direct = false;
        bool posting = false;
        bool fresh = false;
        bool recoveryChecked = false;
        QJsonObject usage, modelReroute, readState, effectiveSandbox;
        QJsonValue goal{QJsonValue::Undefined};
        quint64 goalStamp = 0;
        quint64 goalPending = 0;
        QString goalError, stopAfterGoal;
        QJsonArray hookRuns;
        bool activeGoal() const { return goal.toObject().value("status") == "active"; }
        QString reviewer;
        quint64 readStamp = 0, readPending = 0;
        bool busy() const { return status == "active" || !activeTurn.isEmpty(); }
        void setStatus(const QJsonObject& native);
        QString title(const QString& id) const;
    };
    struct ReleaseCheck {
        enum Phase { Loaded, Children, ArchivedChildren, Terminals, Queue, Identity, Goal, Unsubscribe };
        QString id, turn;
        AgentProject project;
        QSet<QString> cursors;
        quint64 waitingView = 0;
        Phase phase = Loaded;
    };
    struct QueuePage {
        QList<QueuedInput> rows;
        QSet<QString> ids, cursors;
    };
    // Navigation only. Commands always re-evaluate native state and policy.
    struct Navigation {
        QJsonArray rows;
        QHash<QString, qsizetype> positions;
        QSet<QString> blocked, activityChanges;
        qint64 revision = 0;
        bool dirty = true, ready = false, projectsReady = false;
        QString activeProject;
    };
    // Successful start/resume on this connection only. A fresh thread can
    // have no persisted header yet; a warm resume can dispatch its queue.
    struct LiveThread {
        QString project, provider, model, permission;
        QByteArray stamp;
        bool plan = false;
        QJsonValue effort;
        QByteArray service;
        QString root;
        bool subscribed = true;
        std::shared_ptr<ReleaseCheck> departure;
    };
    enum class OpenStage { Initial, QueueChecked, Interrupted, Recheck };
    struct Page;
    struct TreeCheck {
        QString root, project;
        quint64 listing;
        bool archived = false;
        QSet<QString> tree, descendants, cursors, queueTargets;
        std::function<void(QSet<QString>, QString)> checked;
    };
    struct HistoryRequest {
        QString action, value, project;
        QSet<QString> ids, cursors;
        QJsonArray rows;
        quint64 generation = 0;
        QStringList candidates;
        QString bodyCursor;
        QString continuation;
        int pages = 0;
        bool partial = false;
        Reply done;
    };
    struct Listing {
        quint64 generation;
        QStringList roots, hints;
        QString selection;
        QSet<QString> listed, verifiedEmpty;
        int active = 0;
        bool selected = false;
        bool notifyPending = false;
    };
    struct Branch {
        QString root;
        QSet<QString> cursors;
        QHash<QString, QList<QJsonObject>> children;
    };
    struct Discovery {
        QString parent;
        quint64 token;
    };

    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void LaunchFinished(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QJsonObject Snapshot() const override;
    quint64 Subscribe(std::function<void()> listener) override;
    void Unsubscribe(quint64 subscription) override;
    void Refresh() override;
    void NewThread(const QString& projectId, const QString& profileId, const QString& permission) override;
    void SelectThread(const QString& threadId) override;
    void Send(const QString& text, const QJsonArray& skills, ICodexAdapterModule::Reply done) override;
    void Stop(const QString& threadId, const QString& turnId) override;
    void More() override;
    void ReadOutput(const QString& turnId, const QString& itemId) override;
    void Respond(QJsonValue requestId, QJsonObject result, QString error) override;
    void Reconnect() override;
    void SetPermission(const QString& permission) override;
    void SetProfile(const QString& profileId) override;
    void RenameThread(const QString& threadId, const QString& name) override;
    void DeleteThread(const QString& threadId) override;
    void SteerQueued(const QString& threadId, const QString& turnId, const QString& id,
                     const QString& entryFingerprint, Reply done) override;
    void SteerNow(const QString& text, const QJsonArray& skills, ICodexAdapterModule::Reply done) override;
    void RemoveQueued(const QString& threadId, const QString& id, const QString& entryFingerprint) override;
    void StartQueued(const QString& threadId, const QString& id, const QString& entryFingerprint) override;
    void SetPlanMode(bool enabled) override;
    void ReadQueue(const QString& id, const std::shared_ptr<QueuePage>& page = {}, QString cursor = {});
    void ApplyQueueChange(const std::shared_ptr<QueueChange>& change);
    void FinishQueueChange(const std::shared_ptr<QueueChange>& change, const QString& error);
    void QueueAction(const QString& threadId, const QString& id, const QString& fingerprint, bool start);
    void CheckQueueChange(const QString& action, QJsonObject params, Reply done);
    QString Input(const QString& text, const QJsonArray& skills, QJsonArray& input) const;
    QJsonArray QueueRows(const Thread& thread) const;
    bool CanSteerEntry(const QueuedInput& entry) const;
    void Transfer(const std::shared_ptr<Steering>& op);
    void SubmitSteer(const std::shared_ptr<Steering>& op);
    enum class SteerResult { Finished, NotWithdrawn, Unconfirmed };
    void FinishSteer(const std::shared_ptr<Steering>& op, const QString& error,
                     SteerResult result = SteerResult::Finished);
    void LoadRecovery(const QString& id);
    QJsonObject RecoveryIssue() const;
    void IsolateRecovery(QJsonObject params, Reply done);
    void Quarantine(const std::shared_ptr<QueueChange>& change);
    bool PrepareRecovery(const Steering& op);
    bool StoreRecovery(const QString& thread, const QJsonObject& record);
    QJsonObject RecoveryFor(const QString& thread) const;
    bool SteerConfirming() const;
    QJsonObject SteerRecovery() const;
    bool DismissSteerRecovery(const QString& id) override;
    void CheckSteerReceipt(const QString& thread, const QString& turn, const QJsonObject& item);
    void CheckSteerQueue(const QString& id, const QList<QueuedInput>& entries);
    void NativeAction(const QString& action, QJsonObject params, Reply done) override;
    bool CollaborationRoot() const;
    bool CanResumeThread() const;
    void CollaborationState(QJsonObject& result, const Thread& thread) const;
    void CollaborationAction(const QString& action, QJsonObject params, Reply done);
    void HookAction(QJsonObject params, bool trust, Reply done);
    void HookEvent(Thread& thread, const QString& method, const QJsonObject& params);
    void GoalEvent(Thread& thread, const QJsonObject& params, bool cleared);
    void GoalRequest(const QString& action, QJsonObject params, Reply done);
    void PauseAndInterrupt(const QString& threadId, const QString& turnId, bool knownActive);
    void InterruptTurn(const QString& threadId, const QString& turnId);
    void BeforeResume();
    void CheckedResume();
    void BrowseOnly(const QString& reason);
    void FinishResume(const QString& reason);
    void HistoryNativeAction(const QString& action, QJsonObject params, Reply done);
    void RuntimeNativeAction(const QString& action, QJsonObject params, Reply done);
    void ReadStateChanged(const QString& id, const QJsonObject& state);
    bool CanSetRead(const QString& id) const;
    void SearchBody(const std::shared_ptr<HistoryRequest>& op);
    void HistoryAction(const QString& action, const QString& value, ICodexAdapterModule::Reply done) override;
    void ListHistory(const std::shared_ptr<HistoryRequest>& op, QString cursor = {});
    void ApplyHistory(const std::shared_ptr<HistoryRequest>& op);
    void FinishHistory(const std::shared_ptr<HistoryRequest>& op, QJsonObject result, QString error);
    bool HistoryCurrent(const std::shared_ptr<HistoryRequest>& op);
    bool ProjectRootThread(const QJsonObject& native) const;
    static bool sameRoot(const QString& path, const QString& root);
    void HideTree(const QString& id);
    void CheckTree(const QString& id, std::function<void(QSet<QString>, QString)> checked);
    void CheckDescendants(const std::shared_ptr<TreeCheck>& check, QString cursor = {});
    bool CanManage(const QString& id) const;
    bool CanHistory(const QString& action, const QString& id, const QSet<QString>& blocked) const;
    QSet<QString> ProtectedThreads() const;
    QSet<QString> Subtree(const QString& root) const;
    void Removed(QSet<QString> ids);

    void Notify();
    void Publish();
    void ProjectNavigation() const;
    void StreamChanged(const QString& id, bool activity);
    void Fail(const QString& reason);
    bool VerifyProject(QString& error) const;
    bool CheckRoot();
    bool CreatingThread() const { return opening_ && current_.isEmpty(); }
    bool PermissionChanging() const { return !pendingSettings_.isEmpty(); }
    bool InputBound() const;
    bool PermissionConfirmed() const;
    bool CanInput() const;
    bool CanSend() const;
    bool CanSteerNow() const;
    bool CanSteer() const;
    bool IdleForSettings() const;
    bool CanRemoveQueued() const;
    bool CanStartQueued() const;
    void SaveSelection();
    void PublishEmptyHints();
    bool SavePreferences();
    bool RememberPermission(const QString& id, const QString& permission, const QString& grant = {});
    QString AccessBinding(const QString& id, const QString& provider, const QString& model) const;
    void ConfirmSettings();
    void CheckEffectiveSettings();
    void UnconfirmedSettings();
    QString ProfileFor(const QString& provider) const;
    void ModelChanged();
    void SettingsUpdated(const QString& id, const QJsonObject& settings);
    void ChangeSettings(const QString& permission, bool plan, bool reconcile, const QString& model = {});
    void ConsiderRelease();
    void DepartedEvent(const QString& id, const QString& method, const QJsonObject& params);
    void ScheduleRelease(const std::shared_ptr<ReleaseCheck>& check);
    void ReattachForSettings();
    bool WaitForUnsubscribe();
    void ProbeRelease(const std::shared_ptr<ReleaseCheck>& check, QString cursor = {});
    void ClearView(const QString& threadId = {});
    void ListThreads(QString cursor = {}, QStringList ids = {}, QSet<QString> seen = {});
    void ListBranches(const std::shared_ptr<Listing>& listing);
    void FilterArchived(const std::shared_ptr<Listing>& listing);
    void ReadNamedEmpty(const std::shared_ptr<Listing>& listing, const QString& id);
    void OpenSelection();
    void ListBranch(const std::shared_ptr<Listing>& listing, const std::shared_ptr<Branch>& branch,
                    QString cursor = {});
    void RestoreSelection(Listing& listing);
    void ListSkills(bool force = false);
    void RefreshListing(bool force = false);
    void DiscoverAgent(const QString& parent, const QString& child);
    bool UpdateThread(const QJsonObject& thread, bool listed = false, bool descendant = false);
    void Open(const QString& profileId, bool create, OpenStage stage = OpenStage::Initial);
    void CheckInterruptedQueue();
    void OpenFailure(const QString& reason, bool create);
    void Opened(bool create, const QJsonObject& initialPage = {});
    void LoadPage(const QJsonObject& initialPage = {});
    void AcceptPage(const QJsonObject& result);
    void LoadItems(const std::shared_ptr<Page>& page);
    void PageError(const QString& error);
    void Event(const QString& method, const QJsonObject& params, const QJsonValue& requestId);
    void FileChanges(const QString& thread, const QString& turn, const QString& item,
                     const QJsonValue& changes, bool replace);
    QJsonArray PendingRequests() const;
    void Turn(const QString& id, const QJsonObject& turn);
    void Disconnected(const QString& message);
    void Request(const QString& method, QJsonObject params, ICodexAdapterModule::Reply reply);

    IProjectModule* projects_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    IModelSettings* settings_ = nullptr;
    quint64 projectSubscription_ = 0, connectionSubscription_ = 0, modelSubscription_ = 0;
    quint64 nextToken_ = 0, connection_ = 0, listing_ = 0, view_ = 0, skillsRequest_ = 0;
    quint64 notification_ = 0;
    qsizetype inFlight_ = 0;
    QHash<quint64, std::function<void()>> listeners_;
    mutable Navigation navigation_;
    mutable QHash<QString, QString> profilesByProvider_;
    mutable bool profilesIndexed_ = false;
    QTimer streamTimer_;

    QString path_, preferenceWarning_, error_;
    QString recoveryWarning_, recoveryWarningThread_;
    QJsonObject recoveries_;
    QSet<QString> invalidRecoveries_;
    QJsonObject selected_, fullAccess_, customAccess_, stoppedTurns_;
    QSet<QString> readOnly_, namedEmpty_;
    bool preferencesReadable_ = true;
    AgentProject project_;
    QHash<QString, Thread> threads_;
    QHash<QString, LiveThread> live_;
    QHash<QString, std::shared_ptr<ReleaseCheck>> releases_;
    QHash<QString, QByteArray> recoveryEvidence_;
    QHash<QString, std::shared_ptr<Steering>> steering_;
    QHash<QString, std::shared_ptr<QueueChange>> queueChanges_;
    QSet<QString> acceptedSteers_;
    QHash<QString, QHash<QPair<QString, QString>, QJsonArray>> patches_;
    std::shared_ptr<HistoryRequest> history_;
    std::shared_ptr<HistoryRequest> nextSearch_;
    QHash<QString, QJsonObject> searchHits_;
    QSet<QString> renaming_, deleting_, removed_, archived_;
    QHash<QString, Discovery> discovering_;
    QSet<QString> unverifiedRoots_;
    QString listingError_;
    bool rootUnavailable_ = false;
    QString skillWarning_;
    bool listingPending_ = true;
    bool treeVerified_ = false, refreshDeferred_ = false;
    quint64 listingView_ = 0;
    QStringList order_;
    QString current_, profile_, permission_ = QStringLiteral("workspace-write");
    QString cursor_;
    QSet<QString> visitedPages_;
    bool opening_ = false, resumed_ = false, paging_ = false, loaded_ = false;
    bool waitingModel_ = false, planMode_ = false, checkingQueue_ = false;
    QString model_;
    QByteArray modelStamp_, serviceStamp_;
    QTimer settingsDeadline_;
    quint64 settingRequest_ = 0;
    QJsonValue effort_;
    QJsonObject pendingSettings_;
    QString resumeReason_, resumeQueue_;
    bool hookWritePending_ = false;
    QJsonValue resumeGoal_;
    Reply resumeDone_;
    Transcript transcript_;
    QJsonArray requests_, skills_;
};

#pragma once

#include "Header.h"
#include "ICodexAdapterModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "Transcript.h"
#include "AgentActivity.h"

#include <QHash>
#include <QSet>
#include <QStringList>
#include <memory>

class SessionModule final : public ISessionModule {
    struct QueuedInput {
        QString id, message, text;
        QJsonArray skills, input;
        explicit QueuedInput(const QJsonObject& entry);
    };
    struct Steering {
        QString thread, turn, permission;
        AgentProject project;
        quint64 view;
        QueuedInput entry;
        ICodexAdapterModule::Reply done;
        bool deleted = false, cancelled = false;
    };
    struct Thread {
        QString name, preview, parent, provider, status, activeTurn, lastFinished, interrupting;
        QJsonArray activeFlags;
        QList<QueuedInput> queued;
        quint64 queueRequest = 0;
        bool queueReady = false;
        AgentActivity activity;
        quint64 lastEvent = 0;
        bool nameUpdated = false;
        bool child = false;
        bool direct = false;
        bool posting = false;
        bool fresh = false;
        QJsonObject usage;
        bool busy() const { return status == "active" || !activeTurn.isEmpty(); }
        void setStatus(const QJsonObject& native);
        QString title(const QString& id) const;
    };
    struct QueuePage {
        QList<QueuedInput> rows;
        QSet<QString> ids, cursors;
    };
    // Successful start/resume on this connection only. A fresh thread can
    // have no persisted header yet; a warm resume can dispatch its queue.
    struct LiveThread {
        QString project, provider, model, permission;
        QByteArray stamp;
        bool plan = false;
        QJsonValue effort;
    };
    enum class OpenStage { Initial, QueueChecked, Recheck };
    struct Page {
        QList<QJsonObject> turns;
        QSet<QString> cursors;
        QString next;
        Transcript history;
    };
    struct TreeCheck {
        QString root, project;
        quint64 listing;
        bool archived = false;
        QSet<QString> tree, descendants, cursors;
        std::function<void(QSet<QString>, QString)> checked;
    };
    struct HistoryRequest {
        QString action, value, project;
        QSet<QString> ids, cursors;
        QJsonArray rows;
        ICodexAdapterModule::Reply done;
    };
    struct Listing {
        quint64 generation;
        QStringList roots, hints;
        QString selection;
        QSet<QString> listed, verifiedEmpty;
        int active = 0;
        bool selected = false;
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
    void Send(const QString& text, const QJsonArray& skills) override;
    void Stop() override;
    void More() override;
    void Respond(QJsonValue requestId, QJsonObject result, QString error) override;
    void Reconnect() override;
    void SetPermission(const QString& permission) override;
    void SetProfile(const QString& profileId) override;
    void RenameThread(const QString& threadId, const QString& name) override;
    void DeleteThread(const QString& threadId) override;
    void SteerQueued(const QString& id, ICodexAdapterModule::Reply done) override;
    void Enqueue(const QString& text, const QJsonArray& skills) override;
    void RemoveQueued(const QString& id) override;
    void SetPlanMode(bool enabled) override;
    void ReadQueue(const QString& id, const std::shared_ptr<QueuePage>& page = {}, QString cursor = {});
    void EditQueue(const QJsonArray& input, const QString& submission);
    QString Input(const QString& text, const QJsonArray& skills, QJsonArray& input) const;
    QJsonArray QueueRows(const Thread& thread) const;
    bool CanSteerEntry(const QueuedInput& entry) const;
    void FinishSteer(const std::shared_ptr<Steering>& op, const QString& error);
    void HistoryAction(const QString& action, const QString& value, ICodexAdapterModule::Reply done) override;
    void ListHistory(const std::shared_ptr<HistoryRequest>& op, QString cursor = {});
    void ApplyHistory(const std::shared_ptr<HistoryRequest>& op);
    void FinishHistory(const std::shared_ptr<HistoryRequest>& op, QJsonObject result, QString error);
    bool HistoryCurrent(const std::shared_ptr<HistoryRequest>& op);
    bool ProjectRootThread(const QJsonObject& native) const;
    void HideTree(const QString& id);
    void CheckTree(const QString& id, std::function<void(QSet<QString>, QString)> checked);
    void CheckDescendants(const std::shared_ptr<TreeCheck>& check, QString cursor = {});
    bool CanManage(const QString& id) const;
    QSet<QString> ProtectedThreads() const;
    QSet<QString> Subtree(const QString& root) const;
    void Removed(QSet<QString> ids);

    void Notify();
    void Fail(const QString& reason);
    bool CheckRoot();
    bool CreatingThread() const { return opening_ && current_.isEmpty(); }
    bool InputBound() const;
    bool CanInput() const;
    bool CanSend() const;
    bool CanSteer() const;
    bool CanQueue() const;
    bool CanRemoveQueued() const;
    void SaveSelection();
    void SavePreferences();
    void RememberPermission(const QString& id, const QString& permission);
    QString ProfileFor(const QString& provider) const;
    void ModelChanged();
    void SettingsUpdated(const QString& id, const QJsonObject& settings);
    void ChangeSettings(const QString& permission, bool plan, bool reconcile);
    void ClearView(const QString& threadId = {});
    void ListThreads(QString cursor = {}, QStringList ids = {}, QSet<QString> seen = {});
    void ListBranches(const std::shared_ptr<Listing>& listing);
    void FilterArchived(const std::shared_ptr<Listing>& listing);
    void ReadNamedEmpty(const std::shared_ptr<Listing>& listing, const QString& id);
    void OpenSelection();
    void ListBranch(const std::shared_ptr<Listing>& listing, const std::shared_ptr<Branch>& branch,
                    QString cursor = {});
    void RestoreSelection(Listing& listing);
    void ListSkills();
    void DiscoverAgent(const QString& parent, const QString& child);
    bool UpdateThread(const QJsonObject& thread, bool listed = false, bool descendant = false);
    void Open(const QString& profileId, bool create, OpenStage stage = OpenStage::Initial);
    void OpenFailure(const QString& reason, bool create);
    void Opened(bool create);
    void LoadPage();
    void LoadItems(const std::shared_ptr<Page>& page, const QString& cursor = {});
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

    QString path_, preferenceWarning_, error_;
    QJsonObject selected_;
    QSet<QString> readOnly_, namedEmpty_;
    bool preferencesReadable_ = true;
    AgentProject project_;
    QHash<QString, Thread> threads_;
    QHash<QString, LiveThread> live_;
    QHash<QString, std::shared_ptr<Steering>> steering_;
    QHash<QString, qint64> receipts_;
    QHash<QString, QHash<QPair<QString, QString>, QJsonArray>> patches_;
    std::shared_ptr<HistoryRequest> history_;
    QSet<QString> renaming_, deleting_, removed_, archived_;
    QHash<QString, Discovery> discovering_;
    QSet<QString> unverifiedRoots_;
    QString listingError_;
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
    QByteArray modelStamp_;
    QJsonValue effort_;
    QJsonObject pendingSettings_;
    Transcript transcript_;
    QJsonArray requests_, skills_;
};

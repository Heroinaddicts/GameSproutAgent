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
    struct Thread {
        QString name, preview, parent, status, activeTurn, lastFinished;
        AgentActivity activity;
        quint64 lastEvent = 0;
        bool nameUpdated = false;
        bool child = false;
        bool direct = false;
        bool posting = false;
        bool fresh = false;
        QJsonObject usage;
        bool busy() const { return status == "active" || !activeTurn.isEmpty(); }
        QString title(const QString& id) const;
    };
    struct Page {
        QList<QJsonObject> turns;
        QSet<QString> cursors;
        QString next;
        Transcript history;
    };
    struct DeleteCheck {
        QString root, project;
        quint64 listing;
        QSet<QString> tree, descendants, cursors;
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
    void CheckDescendants(const std::shared_ptr<DeleteCheck>& check, QString cursor = {});
    bool CanManage(const QString& id) const;
    QSet<QString> ProtectedThreads() const;
    QSet<QString> Subtree(const QString& root) const;
    void Removed(QSet<QString> ids);

    void Notify();
    void Fail(const QString& reason);
    bool CheckRoot();
    bool CreatingThread() const { return opening_ && current_.isEmpty(); }
    bool CanSend() const;
    void SaveSelection();
    void SaveBindings();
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
    void Open(const QString& profileId, bool create);
    void LoadPage();
    void LoadItems(const std::shared_ptr<Page>& page, const QString& cursor = {});
    void PageError(const QString& error);
    void Event(const QString& method, const QJsonObject& params, const QJsonValue& requestId);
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

    QString path_, storageError_, error_;
    QJsonObject bindings_, selected_;
    AgentProject project_;
    QHash<QString, Thread> threads_;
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
    bool settingsChanged_ = false;
    Transcript transcript_;
    QJsonArray requests_, skills_;
};

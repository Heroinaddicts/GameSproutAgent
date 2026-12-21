#pragma once

#include "Header.h"
#include "ProjectReadTools.h"
#include "TicketReceiptIndex.h"
#include "IIsolatedCommand.h"
#include "IsolatedCommand.h"
#include "IReaPreview.h"
#include <QFuture>
#include <QFutureWatcher>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QSet>
#include <QThreadPool>
#include <atomic>
#include <memory>

class IProjectModule;
class ICollaborationModule;
class IAgentTaskModule;
class IAgentRunModule;
class ISessionModule;
class ISessionRoster;
struct AgentProject;
struct AgentCollaborationWork;
struct CollaborationRequest;

class ToolRunModule final : public IToolRunModule, public IIsolatedCommand, public IReaPreview {
private:
#ifdef AGENT_TEST_TICKET_WRITES
    friend struct TicketWriteFixture;
#endif
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    QJsonArray Definitions() const override;
    QJsonObject LearnableReadControls() const override;
    void Execute(const ProjectToolCall& call, Completion completion) override;
    bool PrepareReceipts(const QString& projectId, const QString& sessionId, qint64 number,
                         int revision, QString& error) override;
    QJsonObject ProcessEvidence(const ProjectToolCall& call) const override;
    void ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket, Completion completion) override;
    void ExecuteChildTest(const ProjectToolCall& call, const ChildTest& binding, Completion done) override;
    void InspectLocal(const QString& projectId, const QJsonObject& args,
                      std::shared_ptr<std::atomic_bool> cancelled, Completion done) override;
    QString PreviewRoot(const QString& projectId) const;
    bool BindProjectDrive(ProjectToolCall& call, QString& error) const;
    void ScheduleTicketOutput(ProjectToolCall call, const QStringList& writable, const AgentProject& project,
                              const AgentCollaborationWork& turn, const QMap<qint64,CollaborationRequest>& ledger,
                              const ISessionRoster& roster, Completion completion);
    using Process = std::function<ProjectReadTools::Result(const std::atomic_bool&,const IsolatedCommand::Reserve&)>;
    void Schedule(const ProjectToolCall& call, Completion completion,
                  std::function<ProjectReadTools::Result(const std::atomic_bool&)> operation,
                  const QJsonObject& childTest = {}, const QString& expectedWorkspace = {}, Process process = {});
    void Cancel(const QString& sessionId, const QString& turnId) override;
    QList<ProjectToolRecord> Records(const QString& sessionId) const override;
    QList<ProjectToolRecord> DisplayRecords(const QString& sessionId) override;
    void WhenReady(const QString& sessionId, std::function<void()> ready) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    void RecoverNativeScratch(const QString& directory, const QString& driveIdentity) override;

    struct Job {
        ProjectToolRecord record;
        std::shared_ptr<std::atomic_bool> cancelled;
        QFuture<ProjectReadTools::Result> result;
        QList<Completion> callbacks;
        bool replay = false;
        QString reservation, candidate; // Written by worker, consumed only after QFuture completion.
        QJsonObject lease;
        QString retirement;
    };
    struct Preview {
        QString projectId, root;
        std::shared_ptr<std::atomic_bool> cancelled;
        std::atomic_bool invalidated{false};
        QFuture<ProjectReadTools::Result> result;
        Completion done;
    };
    QList<std::shared_ptr<Preview>> previews_;
    quint64 previewWatch_ = 0;
    QString Directory(const QString& sessionId) const;
    bool Save(const ProjectToolRecord& record, const QString& output, QString& error,
              const QJsonObject& details = {}, const ProjectReadTools::ReadPageEvidence& page = {},
              QByteArray* recovered = nullptr, bool* committed = nullptr) const;
    QList<ProjectToolRecord>& History(const QString& sessionId) const;
    QList<ProjectToolRecord> ReadHistory(const QString& sessionId) const;
    using Load = QFutureWatcher<QList<ProjectToolRecord>>;
    QHash<QString,Load*> loading_;
    QObject loadContext_;
    QThreadPool reader_;
    void Notify(const QString& sessionId);
    void Finish(const std::shared_ptr<Job>& job, bool shuttingDown);

    IProjectModule* projects_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QString root_;
    QMutex recoveryMutex_;
    QSet<QPair<QString,QString>> pendingRecovery_;
    bool recovering_ = false;
    QThreadPool pool_;
    QList<std::shared_ptr<Job>> jobs_;
    const ProjectToolCall* checking_ = nullptr; // Only during synchronous admission checks.
    mutable QHash<QString, QList<ProjectToolRecord>> history_;
    mutable TicketReceiptIndex receipts_;
    mutable QMutex actionsMutex_;
    mutable QSet<QString> actions_, cacheHits_;
    mutable QHash<QString,QHash<QString,qsizetype>> positions_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

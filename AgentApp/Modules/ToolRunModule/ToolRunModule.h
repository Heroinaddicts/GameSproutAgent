#pragma once

#include "Header.h"
#include "ProjectReadTools.h"
#include "IIsolatedCommand.h"
#include "IReaPreview.h"
#include <QFuture>
#include <QFutureWatcher>
#include <QHash>
#include <QThreadPool>
#include <atomic>
#include <memory>

class IProjectModule;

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
    void Execute(const ProjectToolCall& call, Completion completion) override;
    void ExecuteIsolated(const ProjectToolCall& call, const QStringList& writable, const QString& ticket, Completion completion) override;
    void InspectLocal(const QString& projectId, const QJsonObject& args,
                      std::shared_ptr<std::atomic_bool> cancelled, Completion done) override;
    QString PreviewRoot(const QString& projectId) const;
    void Schedule(const ProjectToolCall& call, Completion completion,
                  std::function<ProjectReadTools::Result(const std::atomic_bool&)> operation);
    void Cancel(const QString& sessionId, const QString& turnId) override;
    QList<ProjectToolRecord> Records(const QString& sessionId) const override;
    QList<ProjectToolRecord> DisplayRecords(const QString& sessionId) override;
    void WhenReady(const QString& sessionId, std::function<void()> ready) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    struct Job {
        ProjectToolRecord record;
        std::shared_ptr<std::atomic_bool> cancelled;
        QFuture<ProjectReadTools::Result> result;
        QList<Completion> callbacks;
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
    bool Save(const ProjectToolRecord& record, const QString& output, QString& error, const QJsonObject& details = {}) const;
    QList<ProjectToolRecord>& History(const QString& sessionId) const;
    QList<ProjectToolRecord> ReadHistory(const QString& sessionId) const;
    using Load = QFutureWatcher<QList<ProjectToolRecord>>;
    QHash<QString,Load*> loading_;
    QObject loadContext_;
    QThreadPool reader_;
    void Notify(const QString& sessionId);
    void Finish(const std::shared_ptr<Job>& job, bool shuttingDown);

    IProjectModule* projects_ = nullptr;
    QString root_;
    QThreadPool pool_;
    QList<std::shared_ptr<Job>> jobs_;
    mutable QHash<QString, QList<ProjectToolRecord>> history_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

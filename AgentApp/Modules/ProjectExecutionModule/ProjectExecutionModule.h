#pragma once

#include "Header.h"
#include "IProjectModule.h"
#include "../Shared/BackgroundQueue.h"
#include <QHash>
#include <QObject>
#include <QTimer>

class ProjectExecutionModule final : public IProjectExecutionModule {
public:
    QString Recheck() override;

private:
    struct Entry {
        ProjectExecutionWork work;
        Callback ready, cancelled;
        quint64 sequence = 0;
        bool submitted = false;
        bool confirming = false;
        bool prepared = false;
        enum class Pending { None, Update, Release };
        Pending pending = Pending::None;
        quint64 request = 0;
    };
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;
    QList<ProjectExecutionWork> Work(const QString& project) const override;
    bool Acquire(const QString&, const QString&, const QString&, const QString&, Callback, Callback) override;
    bool Prepare(const QString&, const QString&, const QString&, const QString&, Callback, bool) override;
    bool ReleasePrepared(const QString&) override;
    bool CancelQueued(const QString& actor) override;
    bool Yield(const QString& actor, const QString& turn) override;
    bool Reacquire(const QString& actor, const QString& turn, Callback ready) override;
    void Release(const QString& actor, const QString& turn) override;
    bool Submitting(const QString&, const QString&, quint64, bool) override;
    void AwaitingConfirmation(const QString&, const QString&, quint64) override;
    bool RejectSubmission(const QString&, const QString&, quint64) override;
    void Started(const QString&, const QString&, const QString&, const QString&, const QString&) override;
    void Disconnected() override;
    void Reconcile(const QString&, const QString&, const QString&, const QString&, const QString&, const QSet<QString>&) override;
    void SetRecoveryHandler(std::function<bool(const ProjectExecutionWork&)> handler) override;
    void Remember(const QString&, const QString&, const QString&, const QString&, const QString&) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    void Changed(const QString& project);
    void Pump();
    void CommitRelease(QHash<QString,Entry>::iterator entry);
    void RecordTurn(ProjectExecutionWork work);
    bool Save();
    IProjectModule* projects_ = nullptr;
    QString path_;
    QHash<QString,Entry> entries_;
    QHash<quint64,std::function<void(const QString&)>> listeners_;
    std::function<bool(const ProjectExecutionWork&)> recover_;
    QSet<QString> dirty_;
    QTimer pump_, recovery_;
    AgentApp::BackgroundQueue planner_;
    bool planning_ = false;
    quint64 sequence_ = 0, subscription_ = 0, token_ = 0;
};

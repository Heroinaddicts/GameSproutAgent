#pragma once

#include "Header.h"
#include "ProjectReadTools.h"
#include <QFuture>
#include <QHash>
#include <QThreadPool>
#include <atomic>
#include <memory>

class IProjectModule;

class ToolRunModule final : public IToolRunModule {
private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    QJsonArray Definitions() const override;
    void Execute(const ProjectToolCall& call, Completion completion) override;
    void Cancel(const QString& sessionId, const QString& turnId) override;
    QList<ProjectToolRecord> Records(const QString& sessionId) const override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    struct Job {
        ProjectToolRecord record;
        std::shared_ptr<std::atomic_bool> cancelled;
        QFuture<ProjectReadTools::Result> result;
        QList<Completion> callbacks;
    };
    QString Directory(const QString& sessionId) const;
    bool Save(const ProjectToolRecord& record, const QString& output, QString& error) const;
    QList<ProjectToolRecord>& History(const QString& sessionId) const;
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

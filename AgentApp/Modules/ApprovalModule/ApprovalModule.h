#pragma once

#include "Header.h"
#include <QHash>

class IProjectModule;

class ApprovalModule final : public IApprovalModule {
private:
    struct Entry {
        ProjectCommandRecord record;
        Start start;
        QList<IToolRunModule::Completion> replies;
        QString stopError;
    };
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    QList<ProjectCommandRecord> Records(const QString& sessionId) const override;
    bool Decide(const QString& sessionId, const QString& id, bool allow, QString& error) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    void Submit(const ProjectToolCall& call, const QStringList& command, const QString& reason,
                Start start, IToolRunModule::Completion reply) override;
    void Output(const QString& id, const QString& output) override;
    void Finish(const QString& id, std::optional<int> exitCode, const QString& error) override;
    void StopFailed(const QString& id, const QString& error) override;
    QStringList Cancel(const QString& sessionId, const QString& turnId, bool disconnected, const QString& callId) override;
    void Close(const QString& id, const QString& status, const QString& message = {});
    bool Save(const ProjectCommandRecord& record, QString& error) const;
    void Notify(const QString& sessionId);
    IProjectModule* projects_ = nullptr;
    QString directory_;
    QHash<QString, Entry> entries_;
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextId_ = 0;
};

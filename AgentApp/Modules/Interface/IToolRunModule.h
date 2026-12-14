#pragma once

#include "AgentLauncherApi.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <atomic>
#include <memory>

struct ProjectToolCall {
    QString sessionId;
    QString threadId;
    QString turnId;
    QString callId;
    QString cwd;
    QString name;
    QJsonObject arguments;
    qint64 ticketNumber = 0; // Bound by the host after validating the native turn.
    int ticketRevision = 0;
    QString ticketDirectory; // Trusted metadata outside the project, never supplied by the model.
    std::shared_ptr<std::atomic_bool> cancelled; // Live RPC only. Never part of a persisted receipt.
    QString outputDirectory; // Host-confirmed absolute directory for this turn's @output/ creation only.
};

struct ProjectToolRecord {
    ProjectToolCall call;
    QString status; // running, completed, failed, cancelled
    QString summary;
    qint64 startedMs = 0;
    QString workspaceId, importsVersion; // Host evidence captured before starting a ticket operation.
};

class IToolRunModule : public AgentApp::IAgentModule {
public:
    using Completion = std::function<void(bool, const QString&)>;
    virtual QJsonArray Definitions() const = 0;
    // 主线程接收协议调用和回传结果，文件操作在后台执行。
    virtual void Execute(const ProjectToolCall& call, Completion completion) = 0;
    virtual void Cancel(const QString& sessionId, const QString& turnId) = 0;
    virtual QList<ProjectToolRecord> Records(const QString& sessionId) const = 0;
    // Display snapshots can initially be empty. Subscribe for the completed load.
    // Command replay and write validation must use authoritative Records().
    virtual QList<ProjectToolRecord> DisplayRecords(const QString& sessionId) = 0;
    // Do not admit a new command until cold receipt recovery is authoritative.
    virtual void WhenReady(const QString& sessionId, std::function<void()> ready) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
};

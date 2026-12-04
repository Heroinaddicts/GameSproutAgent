#pragma once

#include "Header.h"
#include "ProjectToolServer.h"
#include "IContextBudgetModule.h"
#include "IApprovalModule.h"
#include "IAgentTaskModule.h"
#include "IAgentRunModule.h"

#include <QHash>
#include <QJsonObject>
#include <QProcess>

#include <memory>

class CodexAdapterModule final : public ICodexAdapterModule {
public:
    void SetListener(Listener listener) override;
    void Open(const QString& sessionId, const QString& cwd, const QString& threadId) override;
    void Send(const QString& sessionId, const QString& text) override;
    void Interrupt(const QString& sessionId) override;
    void InterruptTask(const QString& sessionId, const QString& taskId) override;

private:
    struct Session {
        QString cwd;
        QString threadId;
        QString turnId;
        QHash<QString, QString> streaming;
        bool opening = true;
        bool startingTurn = false;
        bool interrupting = false;
    };
    using Reply = std::function<void(const QJsonObject&, const QString&)>;
    struct Child {
        AgentTaskRecord task;
        QString runId;
        QByteArray batch;
        qsizetype index;
        QString answer;
        bool stopping = false;
        QString turnId;
        int receiptLimit = 2048;
    };
    struct Batch {
        ProjectToolCall parent;
        QList<IToolRunModule::Completion> replies;
        QList<QJsonObject> results;
        qsizetype remaining;
    };

    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;
    void StartServer(const QString& endpoint);
    void ProcessLost(const QString& cause);
    void ReadOutput();
    void Receive(const QJsonObject& message);
    void Write(const QJsonObject& object);
    void Request(const QString& method, const QJsonObject& params, Reply callback);
    void OpenThread(const QString& sessionId);
    void DispatchTool(ProjectToolCall call, IToolRunModule::Completion done);
    void Delegate(const ProjectToolCall& parent, IToolRunModule::Completion done);
    void ChildEvent(const CodexChatEvent& event);
    void ChildActivity(const QString& taskId, const QString& status, const QString& activity);
    void EndChild(const QString& taskId, QString status, QString result);
    void ReturnChild(const QByteArray& batch, qsizetype index, const QJsonObject& result);
    void StopBatch(const ProjectToolCall& parent);
    void StopOwnedChildren(const QString& sessionId, const QString& parentTurnId);
    void RunApproved(const ProjectCommandRecord& record, const ProjectToolCall& call);
    void CancelCommands(const QString& sessionId, const QString& turnId, bool disconnected, const QString& callId = {});
    void Notify(CodexChatEvent event);
    void Failure(const QString& sessionId, const QString& message, bool needsReopen = false);

    Listener listener_;
    IContextBudgetModule* budgets_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    QHash<QString, Child> children_;
    QHash<QByteArray, Batch> batches_;
    struct Capture { QByteArray out, err; bool truncated = false; };
    QHash<QString, Capture> commands_;
    std::unique_ptr<ProjectToolServer> toolServer_;
    std::unique_ptr<QProcess> process_;
    QHash<QString, Session> sessions_;
    QHash<QString, QString> sessionByThread_;
    QHash<int, Reply> pending_;
    QByteArray output_;
    QString model_;
    QString disconnectCause_;
    int nextRequest_ = 0;
    bool ready_ = false;
};

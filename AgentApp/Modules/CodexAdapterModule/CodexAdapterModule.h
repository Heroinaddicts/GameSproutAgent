#pragma once

#include "Header.h"
#include "ProjectToolServer.h"
#include "IContextBudgetModule.h"
#include "IApprovalModule.h"
#include "IAgentTaskModule.h"
#include "IAgentRunModule.h"
#include "ICollaborationModule.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"

#include <QHash>
#include <QJsonObject>
#include <QProcess>
#include <QSet>

#include <memory>

class CodexAdapterModule final : public ICodexAdapterModule {
public:
    void SetListener(Listener listener) override;
    void Open(const QString& sessionId, const QStringList& roots, const QString& threadId, AgentApprovalMode mode) override;
    void Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots) override;
    void Interrupt(const QString& sessionId) override;
    void InterruptTask(const QString& sessionId, const QString& taskId) override;

private:
    struct Session {
        QStringList roots;
        QString threadId;
        AgentApprovalMode mode = AgentApprovalMode::Ask;
        bool policyConfirmed = false;
        QString turnId;
        QHash<QString, QString> streaming;
        QHash<QString, QJsonArray> patchChanges;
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
    void StartTurn(const QString& sessionId, const QString& text);
    void CloseReviewerRoute(const QString& sessionId, const Session& session);
    void ApplyTurnPolicy(const QString& sessionId, const QString& text, AgentApprovalMode mode);
    void SettingsUpdated(const QString& sessionId, const QJsonObject& settings);
    void ContinuePolicyChange(const QString& sessionId);
    void DispatchTool(ProjectToolCall call, IToolRunModule::Completion done);
    void Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done);
    AgentSession ProductSession(const QString& sessionId) const;
    QJsonObject SessionContext(const QString& ownerId, bool includeInbox) const;
    void Delegate(const ProjectToolCall& parent, IToolRunModule::Completion done);
    void ChildEvent(const CodexChatEvent& event);
    void ChildActivity(const QString& taskId, const QString& status, const QString& activity);
    void EndChild(const QString& taskId, QString status, QString result);
    void ReturnChild(const QByteArray& batch, qsizetype index, const QJsonObject& result);
    void StopBatch(const ProjectToolCall& parent);
    void StopOwnedChildren(const QString& sessionId, const QString& parentTurnId);
    static QByteArray NativeRpcKey(const QJsonValue& id);
    bool NativeRequest(const QString& method, const QJsonValue& id, const QJsonObject& params);
    void NativeFileEvent(const QString& sessionKey, const QString& thread, const QString& turn,
                         const QJsonObject& item, bool completed);
    void NativeReviewEvent(const QString& sessionId, const QJsonObject& params, bool completed);
    void NativeCommandEvent(const QString& sessionKey, const QString& thread, const QString& turn,
                            const QJsonObject& item, bool completed);
    void NativeOutput(const QString& sessionKey, const QString& thread, const QString& turn, const QJsonObject& params);
    void ForgetNativeTurn(const QString& thread, const QString& turn);
    void StopNativeCommands(const QString& thread, const QString& turn, QSet<QString> items, const QString& cursor = {});
    void FinishNativeStop(const QByteArray& key, bool terminated);
    void Notify(CodexChatEvent event);
    void Failure(const QString& sessionId, const QString& message, bool needsReopen = false);

    Listener listener_;
    IContextBudgetModule* budgets_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    IApprovalModule* approvals_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    ICollaborationModule* collaboration_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    IProjectModule* projects_ = nullptr;
    ISessionModule* productSessions_ = nullptr;
    QHash<QString, Child> children_;
    QHash<QByteArray, Batch> batches_;
    struct NativeCapture { NativeCommandItem item; QString output; bool terminated = false; };
    struct NativePrompt { QString thread, turn, id; };
    struct NativeStop { NativeCommandItem failedItem; QString output; std::optional<int> code; };
    QHash<QByteArray, NativeCapture> nativeItems_;
    QHash<QByteArray, NativePrompt> nativePrompts_;
    QHash<QByteArray, NativeStop> nativeStops_;
    quint64 connectionGeneration_ = 0;
    std::unique_ptr<ProjectToolServer> toolServer_;
    std::unique_ptr<QProcess> process_;
    QHash<QString, Session> sessions_;
    struct PolicyChange {
        quint64 serial;
        AgentApprovalMode mode;
        QString text;
        bool acknowledged = false;
        bool confirmed = false;
    };
    QHash<QString, PolicyChange> policyChanges_;
    quint64 policySerial_ = 0;
    QHash<QString, QString> sessionByThread_;
    QHash<int, Reply> pending_;
    QByteArray output_;
    QString model_;
    QString disconnectCause_;
    int nextRequest_ = 0;
    bool ready_ = false;
};

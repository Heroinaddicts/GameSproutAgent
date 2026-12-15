#pragma once

#include "Header.h"
#include "ProjectToolServer.h"
#include "DocumentDelivery.h"
#include "NativeSpecBinding.h"
#include "IContextBudgetModule.h"
#include "IApprovalModule.h"
#include "IAgentTaskModule.h"
#include "IAgentRunModule.h"
#include "IAgentHistory.h"
#include "ICollaborationModule.h"
#include "DispatchToolScope.h"
#include "IChangeSetModule.h"
#include "IProjectModule.h"
#include "IModelSettings.h"
#include "IProjectExecutionModule.h"
#include "ISessionModule.h"
#include "../Shared/BackgroundQueue.h"

#include <QHash>
#include <QJsonObject>
#include "CodexTransport.h"
#include <QSet>
#include <QThreadPool>

#include <memory>
#include <optional>

struct CodexApprovalPolicy;
class CodexAdapterModule final : public ICodexAdapterModule, public ICodexRequirementResume {
public:
    void SetListener(Listener listener) override;
    void Open(const QString& sessionId, const QStringList& roots, const QString& threadId, AgentApprovalMode mode) override;
    void Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots,
              CodexInputKind kind = CodexInputKind::User, int frozenSpecRevision = -1) override;
    void ResumeRequirement(const QString& sessionId, const QString& requirementId,
                           const QString& text, AgentApprovalMode mode, const QStringList& roots) override;
    void Interrupt(const QString& sessionId) override;
    void InterruptTask(const QString& sessionId, const QString& taskId) override;
    bool UsesProjectExecution() const override { return true; }

private:
    struct ModelSelection {
        QString profileId, model, baseUrl;
        int contextWindow = 0;
        int maxOutputTokens = 0;
        int outputBudgetTokens = 0;
        bool operator==(const ModelSelection&) const = default;
    };
    struct DirectResume {
        QString project, actor, thread, id;
        qint64 number = 0;
        QString firstTurn, request;
        int specRevision = 0;
        QJsonObject context;
    };
    struct Session {
        QStringList roots;
        QString threadId;
        AgentApprovalMode mode = AgentApprovalMode::Ask;
        ModelSelection model;
        ModelSelection nativeModel;
        int nativeWindow = 0;
        std::optional<AgentContextRole> reviewerRole;
        QJsonObject projectToolConfig;
        QJsonObject effectiveSettings;
        QJsonObject pendingModelResume;
        bool isolatedWorkOrder = false;
        bool isolatedExecutor = false;
        qint64 activeTicket = 0;
        QJsonObject sessionWork;
        std::optional<DirectResume> resume;
        NativeSpecBinding spec;
        QString lastNativeTurn;
        QSet<QString> endedTurns;
        quint64 startRequest = 0;
        QString bindingError;
        bool verifying = false;
        QString turnId;
        DocumentOutput::Policy output;
        DocumentOutput::Publication publication;
        DocumentOutput::History documents;
        QHash<QString, QString> streaming;
        QHash<QString, QJsonArray> patchChanges;
        DispatchToolScope dispatch;
        CollaborationOrigin origin;
        bool opening = true;
        bool startingTurn = false;
        bool interrupting = false;
        bool queued = false;
        bool deliveryPending = false;
    };
    using Reply = std::function<void(const QJsonObject&, const QString&)>;
    void SendInput(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots,
                   CodexInputKind kind, const QString& requirementId, int frozenSpecRevision = -1);
    bool CheckRequirement(DirectResume& resume, QString& error) const;
    bool CaptureSpec(const QString& project, int& revision, QString& error) const;
    bool RestoreSpec(const QString& actor, Session& session, const QJsonArray& history, const QString& turn, QString& error) const;
    bool InheritSpec(const QString& actor, Session& session, QString& error) const;
    bool ConfirmSpec(const QString& actor, Session& session, const QString& turn);
    void NativeTurnStarted(const QString& actor, const QString& thread, const QString& turn);
    bool DispatchSpec(const AgentSession& owner, const Session& session, const CollaborationOrigin& origin,
                      int& revision, QString& error) const;
    bool BindRequirementContext(const QString& project, const Session& session, QJsonObject& facts, QString& error) const;
    void BindDirectTurn(const QString& actor, const QString& thread, const QString& turn);
    using RpcReply = std::function<void(const QJsonObject&)>;
    struct Child {
        AgentTaskRecord task;
        QString runId;
        QByteArray batch;
        qsizetype index;
        QString answer;
        bool stopping = false;
        QString turnId;
        int receiptLimit = 2048;
        bool launched = false;
    };
    struct Batch {
        ProjectToolCall parent;
        QList<IToolRunModule::Completion> replies;
        QList<QJsonObject> results;
        qsizetype remaining;
    };
    struct DelegatingTurn {
        QList<std::function<void()>> replies;
        bool yielded = false;
        bool resuming = false;
    };

    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;
    void StartServer(const QString& endpoint);
    void ProcessLost(const QString& cause);
    void Receive(const QJsonObject& message, bool replay = false);
    struct Resume;
    void Restore(const QString& sessionId, const QJsonObject& thread, bool isChild);
    void RestoreBatch(const std::shared_ptr<Resume>& state);
    void FinishRestore(const QString& id);
    void DrainServerCalls();
    void CancelRestore();
    void Write(const QJsonObject& object);
    void Request(const QString& method, const QJsonObject& params, Reply callback, int timeoutMs = 0);
    void RequestRpc(const QString& method, const QJsonObject& params, RpcReply callback, int timeoutMs);
    void OpenThread(const QString& sessionId);
    void OpenConfiguredThread(const QString& sessionId, const QJsonObject& config);
    void RequestThread(const QString& sessionId, const QJsonObject& config);
    void CheckWorkspace(const QString& sessionId, std::function<void()> ready);
    QJsonObject ThreadParams(const QString& sessionId, const QJsonObject& config, QString& error) const;
    int NativeWindow(const QString& actor, const ModelSelection& model) const;
    bool ResolveModel(const QString& actor, ModelSelection& model, QString& error) const;
    void PrepareTurn(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind);
    QString ExecutionOwner(const QString& actor) const;
    void RecoverExecution(const ProjectExecutionWork& work, bool includeTurns = true);
    AgentContextRole ContextRole(const QString& agentId) const;
    void StartTurn(const QString& sessionId, const QString& text, CodexInputKind kind);
    void CloseReviewerRoute(const QString& sessionId, const Session& session);
    void ApplyTurnPolicy(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind);
    void SettingsUpdated(const QString& sessionId, const QJsonObject& settings);
    void ContinuePolicyChange(const QString& sessionId);
    IAgentTraceWriter* trace_ = nullptr;
    AgentTraceRef TraceRef(const QString& actor, const QString& thread, const QString& turn) const;
    void TraceItem(const AgentTraceRef&, const QJsonObject&, bool completed, qint64 eventMs=-1);
    IToolRunModule::Completion TraceTool(const ProjectToolCall&, IToolRunModule::Completion, qint64 number, int revision = 0);
    struct FileQuery { ProjectToolCall call; IToolRunModule::Completion reply; };
    QHash<QString, QList<FileQuery>> fileQueries_;
    void StartNextQuery(const QString& session);
    void CancelQueuedQueries(const QString& session, const QString& turn = {}, const QString& callId = {});
    void DispatchTool(ProjectToolCall call, IToolRunModule::Completion done, bool dequeued = false);
    std::optional<ProjectToolCall> ActiveWorkspaceOperation(const QString& owner) const;
    void Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done);
    void BindDispatch(const QString& owner, const QString& turnId);
    AgentSession ProductSession(const QString& sessionId) const;
    bool CoordinatesProject(const QString& actor) const;
    bool CanUseTerminal(const QString& actor, const Session& session) const;
    bool CanEditProject(const QString& actor, const Session& session) const;
    std::optional<DocumentOutput::Policy> ResolveOutput(const QString& actor, const Session& session, const QString& text,
                                                         CodexInputKind kind, int ticketRevision, QString& error) const;
    bool CanPublishOutput(const QString& actor, const Session& session) const;
    bool OutputToolAllowed(const QString& actor, const Session& session, const QString& name) const;
    bool PrepareOutputPublication(ProjectToolCall& call, const DocumentOutput::Target& target,
                                  IToolRunModule::Completion& done);
    OutputDraftStore::Slot DraftSlot(const QString& actor, const Session& session) const;
    void DiscardDraft(const QString& actor);
    void PrepareDocument(const QString& actor, const QString& text);
    bool BindContext(const QString& actor, const QString& thread, const QStringList& roots,
                     const CodexApprovalPolicy& policy, const QString& reviewerModel, QString& error,
                     const QString& resumedTurn = {});
    QJsonObject SessionContext(const QString& ownerId, const QStringList& roots, bool includeInbox) const;
    bool RefreshSessionDirectory(QString& error);
    void Delegate(const ProjectToolCall& parent, IToolRunModule::Completion done);
    void StartChild(const QString& taskId);
    void ResumeDelegation(const QString& owner, const QString& turn);
    void WithParentPermit(const QString& owner, const QString& turn, std::function<void()> ready);
    bool HasChildBatch(const QString& owner, const QString& turn) const;
    bool CanYieldParent(const QString& owner, const QString& turn) const;
    bool HasNativeApproval(const QString& actor, const QString& thread, const QString& turn) const;
    void DisconnectChildren(const QString& cause);
    void CancelDetachedChild(const AgentRunRecord& run, const QString& cause);
    void CancelDetachedChildren(const QString& owner, const QString& thread, const QSet<QString>& ended);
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
    IProjectExecutionModule* execution_ = nullptr;
    QSet<QString> recoveringThreads_;
    ISessionModule* productSessions_ = nullptr;
    quint64 sessionDirectorySubscription_ = 0;
    QHash<QString, Child> children_;
    QHash<QPair<QString,QString>,DelegatingTurn> delegating_;
    QHash<QByteArray, Batch> batches_;
    struct NativeCapture { NativeCommandItem item; QString output; bool terminated = false; };
    struct NativePrompt { QString thread, turn, id; };
    struct NativeStop { NativeCommandItem failedItem; QString output; std::optional<int> code; };
    QHash<QByteArray, NativeCapture> nativeItems_;
    QHash<QByteArray, NativePrompt> nativePrompts_;
    QHash<QByteArray, NativeStop> nativeStops_;
    quint64 connectionGeneration_ = 0;
    std::unique_ptr<ProjectToolServer> toolServer_;
    std::unique_ptr<CodexTransport> transport_;
    QThreadPool historyPool_;
    DocumentOutput::DraftQueue drafts_;
    AgentApp::BackgroundQueue workspaceChecks_;
    QHash<QString,std::shared_ptr<Resume>> restoring_;
    std::deque<QJsonObject> deferredServerCalls_;
    QHash<QString, Session> sessions_;
    struct PolicyChange {
        quint64 serial;
        AgentApprovalMode mode;
        QString text;
        CodexInputKind kind;
        bool acknowledged = false;
        bool confirmed = false;
    };
    QHash<QString, PolicyChange> policyChanges_;
    quint64 policySerial_ = 0;
    QHash<QString, QString> sessionByThread_;
    QHash<int, RpcReply> pending_;
    const IModelSettings* modelSettings_ = nullptr;
    ModelSelection legacyModel_;
    QStringList credentialEnvironment_;
    QString localShell_;
    QString disconnectCause_;
    int nextRequest_ = 0;
    quint64 nextStartRequest_ = 0;
    bool ready_ = false;
};

#pragma once

#include "Header.h"
#include "ProjectToolServer.h"
#include "DocumentDelivery.h"
#include "NativeSpecBinding.h"
#include "NativeHistory.h"
#include "NativeWorkspace.h"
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
#include "INativeSkills.h"
#include "IProjectExecutionModule.h"
#include "ISessionModule.h"
#include "../Shared/BackgroundQueue.h"

#include <QDeadlineTimer>
#include <QCache>
#include <QHash>
#include <QMap>
#include <QJsonObject>
#include "CodexTransport.h"
#include <QSet>

#include <atomic>
#include <memory>
#include <optional>

struct CodexApprovalPolicy;
class NativeCommandPublisher;
class CodexAdapterModule final : public ICodexAdapterModule, public ICodexRequirementResume, public ICodexHistoryPages, public INativeSkills {
public:
    bool HasEarlierTurns(const QString& sessionId, const QString& threadId) const override;
    void LoadEarlierTurns(const QString& sessionId, const QString& threadId, Completion done = {}) override;
    void SetListener(Listener listener) override;
    void Open(const QString& sessionId, const QStringList& roots, const QString& threadId, AgentApprovalMode mode) override;
    void Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots,
              CodexInputKind kind = CodexInputKind::User, int frozenSpecRevision = -1,
              const INativeSkills::Selection& skills = {}) override;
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
        NativeWorkspace workspace;
        quint64 workspaceCheck = 0;
        ModelSelection nativeModel;
        int nativeWindow = 0;
        std::optional<AgentContextRole> reviewerRole;
        QSet<QString> dynamicCalls;
        QSet<QString> unsettledCalls; // Native starts without a confirmed successful completion.
        quint64 planVersion = 0;
        QJsonObject effectiveSettings;
        QJsonObject pendingModelResume;
        bool isolatedWorkOrder = false;
        bool isolatedExecutor = false;
        qint64 activeTicket = 0;
        int activeRevision = 0;
        QJsonObject sessionWork;
        INativeSkills::Selection skillChoices;
        QJsonObject previousTurnOutcome; // Only the immediately preceding native failure on this thread.
        bool isolatedDynamicTools = false;
        bool nativeCommands = false;
        quint64 nativeStart = 0;
        std::optional<DirectResume> resume;
        NativeSpecBinding spec;
        QSet<QString> endedTurns;    // Includes reconciled headers, to reject late native notifications.
        QSet<QString> replayedTurns; // Only bodies imported for the current display cursor.
        QString earlier;
        QSet<QString> historyCursors;
        quint64 pageRequest = 0;
        quint64 startRequest = 0;
        QString bindingError, recoverySource;
        bool verifying = false;
        QString turnId;
        DocumentOutput::Policy output;
        DocumentOutput::Publication publication;
        DocumentOutput::History documents;
        QHash<QString, QString> streaming;
        // Agent message deltas carry an item ID but no phase.
        QHash<QString, QString> commentary;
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
                   CodexInputKind kind, const QString& requirementId, int frozenSpecRevision = -1,
                   const INativeSkills::Selection& skills = {});
    bool CheckRequirement(DirectResume& resume, QString& error) const;
    bool CaptureSpec(const QString& project, int& revision, QString& error) const;
    bool RestoreSpec(const QString& actor, Session& session, const QJsonArray& history, const QString& turn, QString& error) const;
    bool InheritSpec(const QString& actor, Session& session, QString& error) const;
    bool ConfirmSpec(const QString& actor, Session& session, const QString& turn);
    void NativeTurnStarted(const QString& actor, const QString& thread, const QString& turn, const QString& clientTurnId);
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
        QHash<QString,QJsonObject> testProofs;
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

#include "NativeQueue.inc"
#include "NativeSkills.inc"
#include "NativeAgents.inc"
#include "NativeMemory.inc"

private:
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;
    void StartServer(const QString& endpoint);
    void ProcessLost(const QString& cause);
    enum class ReceiptSource { Live, Replay, Host };
    void Receive(const QJsonObject& message, ReceiptSource source = ReceiptSource::Live);
    void NativeTurnCompleted(const QString& sessionId, const QString& threadId, const QString& turnId,
                             const QJsonObject& turn, ReceiptSource source);
    QString InterruptVerification(const QString& actor, Session& session);
    bool ConfirmRestoredSubmissions(const QString& actor, Session& session, const QHash<QString,QString>& confirmed,
                                    const QJsonArray& history, const QString& running, QString& error);
    void SubmitPreparedTurn(const QString& sessionId, const QString& text, CodexInputKind kind, QJsonObject params);
    struct Resume;
    struct TopicSearch {
        QString actor, thread, project, cursor, client;
        QSet<QString> visited;
        DocumentOutput::History topic;
        std::function<void(const DocumentOutput::History&, const QString&)> done;
    };
    void FindEarlierTopic(const std::shared_ptr<TopicSearch>& search);
    using ResumeReply = std::function<void(const QJsonObject&, const QString&, bool threadMissing)>;
    void ResumeNativeThread(const QString& actor, const QJsonObject& params, ResumeReply reply,
                            const std::shared_ptr<Resume>& restore = {});
    void ResumeThreadPage(const QString& sessionId, const QJsonObject& params, ResumeReply apply);
    DispatchToolScope HistoryScope(const QString& actor, const QJsonObject& turn) const;
    DispatchToolScope BeginHistoryTurn(const QString& actor, const QString& thread, const QJsonObject& turn);
    CodexChatMessage TraceNativeItem(const QString& actor, const QString& thread, const QString& turn,
                                     const QJsonObject& item, bool terminal, const DispatchToolScope& scope);
    void Restore(const QString& sessionId, const QJsonObject& thread);
    QString AppendTurnOutcome(QVector<CodexChatMessage>& history, const QString& actor,
                              const QString& thread, const QJsonObject& turn) const;
    void RestoreBatch(const std::shared_ptr<Resume>& state);
    NativeHistory::Request HistoryRequest(std::function<bool()> current, int timeoutMs = 30000);
    void FinishRestore(const std::shared_ptr<Resume>& state);
    void DrainServerCalls();
    void CancelRestore();
    void Write(const QJsonObject& object);
    void Request(const QString& method, const QJsonObject& params, Reply callback, int timeoutMs = 0);
    void RequestRpc(const QString& method, const QJsonObject& params, RpcReply callback, int timeoutMs);
    void UnsubscribeAbandonedThread(const QJsonObject& thread);
    void OpenThread(const QString& sessionId);
    void ReadThreadConfig(const QString& sessionId);
    void RequestThread(const QString& sessionId, const QJsonObject& config);
    void CheckWorkspace(const QString& sessionId, std::function<void()> ready);
    QJsonObject ThreadParams(const QString& sessionId, const QJsonObject& config, QString& error) const;
    int NativeWindow(const QString& actor, const ModelSelection& model) const;
    bool ResolveModel(const QString& actor, ModelSelection& model, QString& error) const;
    void PrepareTurn(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind);
    QString ExecutionOwner(const QString& actor) const;
    QSet<QString> PendingClaims(const QString& actor, const QString& thread) const;
    bool RecoverExecution(const ProjectExecutionWork& work);
    AgentContextRole ContextRole(const QString& agentId) const;
    void StartTurn(const QString& sessionId, const QString& text, CodexInputKind kind, const QJsonArray& skills = {});
    void CloseReviewerRoute(const QString& sessionId, const Session& session);
    void ApplyTurnPolicy(const QString& sessionId, const QString& text, AgentApprovalMode mode, CodexInputKind kind);
    void SettingsUpdated(const QString& sessionId, const QJsonObject& settings);
    void ContinuePolicyChange(const QString& sessionId);
    IAgentTraceWriter* trace_ = nullptr;
    AgentTraceRef TraceRef(const QString& actor, const QString& thread, const QString& turn) const;
    void TraceItem(const AgentTraceRef&, const QJsonObject&, bool completed, qint64 eventMs=-1);
    IToolRunModule::Completion TraceTool(const ProjectToolCall&, IToolRunModule::Completion, qint64 number, int revision = 0,
                                         qint64 startedMs = -1, qint64 completedMs = -1);
    struct WorkspaceCall { ProjectToolCall call; IToolRunModule::Completion reply; bool serial; };
    QHash<QString, QList<WorkspaceCall>> workspaceCalls_;
    void StartNextWorkspaceCall(const QString& session);
    void CancelQueuedWorkspaceCalls(const QString& session, const QString& turn, const QString& callId = {});
    void DispatchTool(ProjectToolCall call, IToolRunModule::Completion done, bool dequeued = false);
    std::optional<ProjectToolCall> ActiveWorkspaceOperation(const QString& owner) const;
    void Collaborate(const ProjectToolCall& call, IToolRunModule::Completion done);
    void BindDispatch(const QString& owner, const QString& turnId);
    AgentSession ProductSession(const QString& sessionId) const;
    bool CoordinatesProject(const QString& actor) const;
    bool CanUseTerminal(const QString& actor, const Session& session) const;
    bool CanRunProjectCommands(const QString& actor, const Session& session) const;
    bool CanUseProjectWrite(const QString& actor, const Session& session, const QString& name) const;
    std::optional<DocumentOutput::Policy> ResolveOutput(const QString& actor, const Session& session, const QString& text,
                                                         CodexInputKind kind, int ticketRevision, QString& error) const;
    bool CanPublishOutput(const QString& actor, const Session& session, bool command = false) const;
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
    void StopNativeCommands(const QString& actor, Session& session);
    void FinishNativeStop(const QByteArray& key, bool terminated);
    void RecoverNativeTerminals();
    void Notify(CodexChatEvent event);
    void Failure(const QString& sessionId, const QString& message, bool needsReopen = false, bool threadMissing = false);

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
    struct DetachedRecovery {
        std::function<void()> resume;
        std::function<void(bool reopening)> earlier;
    };
    QHash<QString, std::shared_ptr<DetachedRecovery>> recoveringThreads_;
    ISessionModule* productSessions_ = nullptr;
    quint64 sessionDirectorySubscription_ = 0;
    QHash<QString, Child> children_;
    QHash<QPair<QString,QString>,DelegatingTurn> delegating_;
    QHash<QByteArray, Batch> batches_;
    struct NativeCapture {
        NativeCommandItem item;
        QString output, processId;
        bool terminated = false;
        DocumentOutput::Scratch scratch;
        std::shared_ptr<NativeCommandPublisher> publisher;
    };
    struct NativePrompt { QString thread, turn, id; };
    struct NativeStop {
        NativeCommandItem failedItem;
        QString output;
        std::optional<int> code;
        DocumentOutput::Scratch scratch;
    };
    QHash<QByteArray, NativeCapture> nativeItems_;
    QHash<QByteArray, NativePrompt> nativePrompts_;
    QHash<QByteArray, NativeStop> nativeStops_;
    // A final process event can arrive after both turn completion and the
    // stop RPC. Keep only its cleanup target, never a command or grant.
    struct RetiredCommand { QString processId; DocumentOutput::Scratch scratch; };
    QCache<QByteArray,RetiredCommand> retiredCommands_{128};
    quint64 connectionGeneration_ = 0;
    QJsonArray projectTools_;
    const QJsonArray& ProjectToolDefinitions() const { return projectTools_; }
    QHash<QByteArray,ProjectToolCall> nativeToolRequests_;
    bool NativeToolAllowed(const ProjectToolCall& call, const Session& live) const;
    bool ProjectToolAllowed(const QString& actor, const Session& live, const QString& name) const;
    void NativeToolCall(const QJsonValue& id, const QJsonObject& params);
    void ReplyNativeTool(const QJsonValue& id, bool ok, const QString& text);
    void ResolveNativeTool(const QJsonObject& params);
    void ForgetNativeTools(const QString& thread = {}, const QString& turn = {});
    std::unique_ptr<CodexTransport> transport_;
    quint64 nextPageRequest_ = 0;
    QHash<quint64,Completion> historyRequests_;
    DocumentOutput::DraftQueue drafts_;
    AgentApp::BackgroundQueue workspaceChecks_;
    quint64 nextWorkspaceCheck_ = 0;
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
    QHash<qint64, RpcReply> pending_;
    QMap<qint64, QDeadlineTimer> expiredThreadStarts_;
    const IModelSettings* modelSettings_ = nullptr;
    QString localShell_;
    QString managedShell_;
    QString disconnectCause_;
    qint64 nextRequest_ = 0;
    quint64 nextStartRequest_ = 0;
    bool ready_ = false;
};

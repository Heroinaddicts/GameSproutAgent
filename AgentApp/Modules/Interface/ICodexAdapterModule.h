#pragma once

#include "AgentLauncherApi.h"
#include "AgentApprovalMode.h"
#include "INativeSkills.h"

#include <QHash>
#include <QStringList>
#include <QVector>
#include <functional>

enum class CodexInputKind { User, Collaboration };
enum class CodexRecovery { None, OutputLimit, NoUsableOutput };

struct CodexChatMessage {
    QString id;
    QString role;  // user、assistant、内部 dispatch_attempt，或仅展示的 turn_failure（id = turnId + "/turn_failure"）。
    QString text;
};

// 均在宿主线程回调。消息文本为该 item 的累计值，调用方按 itemId 更新。
struct CodexChatEvent {
    // RestoredTurnResult carries a terminal status/error for one historical turn
    // immediately before the Snapshot for that same thread. It is not a live finish.
    // EarlierHistory supplies display-only messages. It is never a turn outcome or a new snapshot.
    enum Kind { Snapshot, UserMessage, AssistantMessage, TurnStarted, TurnFinished, Failure, InterruptFailed, RestoredTurnResult, QueueCancelled, DispatchAttempt, EarlierHistory };
    Kind kind;
    QString sessionId;
    QString threadId;
    QString turnId;
    QString itemId;
    QString text;
    QVector<CodexChatMessage> history;
    bool needsReopen = false;
    QString lastTurnId;     // Snapshot: recent historical turn, even if it has no text items.
    QString lastTurnStatus; // Snapshot status, "failed" on a verified turn error, or "disconnected" on transport loss.
    QString lastTurnError;  // Snapshot: server error from the last turn.
    QHash<QString, QString> collaborationReceipts; // Snapshot: exact host payload SHA-256 to native turn ID.
    QString clientTurnId; // Native queued submission for TurnStarted or the snapshot's lastTurnId.
    QHash<QString,QString> confirmedTurns; // Snapshot only. Pending submission identities are checked across all native pages.
    bool threadMissing = false; // Failure only. Both native history and live metadata confirmed absence for threadId.
    // Evidence for the scheduler, never a retry instruction. Failure / RestoredTurnResult
    // refer to turnId, Snapshot to lastTurnId. A missing or uncertain outcome grants nothing.
    CodexRecovery recovery = CodexRecovery::None;
};

class ICodexAdapterModule : public AgentApp::IAgentModule {
public:
    using Listener = std::function<void(const CodexChatEvent&)>;
    virtual void SetListener(Listener listener) = 0;
    // The product validates all configured roots before opening and before each turn. The first is the shell cwd.
    virtual void Open(const QString& sessionId, const QStringList& roots, const QString& threadId, AgentApprovalMode mode) = 0;
    // A user submission freezes its revision before admission. Zero means no specification, -1 means unbound.
    virtual void Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QStringList& roots,
                      CodexInputKind kind = CodexInputKind::User, int frozenSpecRevision = -1,
                      const INativeSkills::Selection& skills = {}) = 0;
    void Open(const QString& sessionId, const QString& cwd, const QString& threadId, AgentApprovalMode mode) {
        Open(sessionId, QStringList{cwd}, threadId, mode);
    }
    void Send(const QString& sessionId, const QString& text, AgentApprovalMode mode, const QString& cwd) {
        Send(sessionId, text, mode, QStringList{cwd});
    }
    virtual void Interrupt(const QString& sessionId) = 0;
    virtual void InterruptTask(const QString& sessionId, const QString& taskId) = 0;
    virtual bool UsesProjectExecution() const { return false; }
};

// Native cursors never leave the adapter. Earlier pages feed the trace and
// EarlierHistory before completion, without changing the active turn.
class ICodexHistoryPages {
public:
    virtual ~ICodexHistoryPages() = default;
    virtual bool HasEarlierTurns(const QString& sessionId, const QString& threadId) const = 0;
    using Completion = std::function<void(const QString& error)>;
    virtual void LoadEarlierTurns(const QString& sessionId, const QString& threadId, Completion done = {}) = 0;
};

// Explicit user action only. Keep the selected requirement separate from the
// visible input even when the owner must open a thread or wait for admission.
class ICodexRequirementResume {
public:
    virtual ~ICodexRequirementResume() = default;
    virtual void ResumeRequirement(const QString& sessionId, const QString& requirementId,
                                   const QString& text, AgentApprovalMode mode, const QStringList& roots) = 0;
};

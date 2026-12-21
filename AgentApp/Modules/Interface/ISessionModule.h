#pragma once

#include "AgentApprovalMode.h"
#include "AgentLauncherApi.h"
#include "INativeSkills.h"
#include <QList>
#include <optional>
#include <QString>
#include <QStringList>

struct AgentSession {
    QString id;
    QString projectId;
    QString name;
    QString threadId;
    AgentApprovalMode approvalMode = AgentApprovalMode::Ask;
    QString parentSessionId;  // Empty for the project's main session.
    QString responsibility;
    QString relativeDirectory = QStringLiteral(".");
    QStringList relativeDirectories{relativeDirectory};  // Ordered. The first entry is the default working directory.
    QString modelProfileId;  // Empty inherits the running application's default model profile.
};

struct AgentChatMessage {
    QString role; // user, assistant, or turn_failure (display-only terminal diagnostic).
    QString text;
    QString turnId;
};

struct SessionDispatchReceipt {
    struct Ticket {
        qint64 number;
        QString recipient, status, action, title;
        bool operator==(const Ticket&) const = default;
    };
    qsizetype afterMessage;
    QList<Ticket> tickets;
    QStringList unconfirmedRecipients;
};

// A read-only projection of the transcript. Its rows are never sent to the model.
class ISessionDispatchReceipts {
public:
    virtual ~ISessionDispatchReceipts() = default;
    // [first,end) are message indices in Conversation. afterMessage remains absolute.
    virtual QList<SessionDispatchReceipt> DispatchReceipts(const QString& sessionId, qsizetype first, qsizetype end) const = 0;
};

struct AgentCollaborationWork {
    qint64 number = 0;
    int revision = 0;
    QString kind, phase, turnId, detail; // execute/review; queued/starting/running/waiting/blocked
    bool userStopped = false;
    QString blockerCode; // Host decision for this exact blocked revision, empty while active.
    QString continueBlockReason; // Live display only. Never persisted or used as the request identity.
    bool operator==(const AgentCollaborationWork& other) const {
        return number == other.number && revision == other.revision && kind == other.kind &&
               phase == other.phase && turnId == other.turnId && detail == other.detail &&
               userStopped == other.userStopped && blockerCode == other.blockerCode;
    }
};

struct AgentOutgoingDispatch {
    AgentCollaborationWork work;
    QString owner, ownerName, title, originalRequest;
    bool canContinue = false;
};

// Request recovery only for the exact blocked execution shown in the view.
class ISessionDispatchRecovery {
public:
    virtual ~ISessionDispatchRecovery() = default;
    virtual AgentCollaborationWork RecoverableDispatch(const QString& sessionId) const = 0;
    virtual QList<AgentOutgoingDispatch> OutgoingDispatches(const QString& requester) const = 0;
    virtual bool ContinueDispatch(const QString& sessionId, const AgentCollaborationWork& expected, QString& error) = 0;
};

// One entry per explicit choice in document order. Positions and lengths use
// the UTF-16 offsets shared by QString and QTextCursor, including the '$'.
struct AgentSkillSpan {
    int start = -1;
    QString text;

    static bool ExtendsName(QChar next) {
        return (next.unicode() < 128 && next.isLetterOrNumber()) || next == '_' || next == '-' || next == ':';
    }
    bool Matches(const QString& body, const QString& name) const {
        if (name.isEmpty() || start < 0 || text != '$' + name ||
            start > body.size() - text.size() || QStringView(body).sliced(start, text.size()) != text)
            return false;
        const auto end = start + text.size();
        return end == body.size() || !ExtendsName(body.at(end));
    }
    bool operator==(const AgentSkillSpan&) const = default;
};

struct AgentDraft {
    QString id, threadId, submissionId, text;
    INativeSkills::Selection skills;
    QList<AgentSkillSpan> skillSpans;
};

struct AgentConversation {
    QList<AgentChatMessage> messages;
    bool busy = false;
    QString error;
    bool canInterrupt = false;
    QList<AgentDraft> drafts; // Oldest first. An active submission is hidden until recovery.
    QString lastTurnId;
    bool interrupted = false;
    QString executionPhase; // Project-wide scheduling phase for this session's primary agent.
    QString waitingGoal;    // Locally submitted input while the turn is waiting for admission.
    bool queueCancelled = false;
    bool stopping = false;  // An interrupt is pending for the active native turn.
};

// Explicit user action on a current direct task. Dispatch recovery stays ticket-scoped.
class IRequirementResume {
public:
    virtual ~IRequirementResume() = default;
    virtual bool ResumeRequirement(const QString& projectId, const QString& requirementId, QString& error) = 0;
};

class ISessionModule : public AgentApp::IAgentModule {
public:
    virtual QList<AgentSession> Sessions(const QString& projectId) const = 0;
    virtual QString ActiveSessionId(const QString& projectId) const = 0;
    virtual bool CreateSession(const QString& projectId, const QString& name, QString& error) = 0;
    virtual bool CreateChildSession(const QString& projectId, const QString& name, const QString& responsibility,
                                    const QString& relativeDirectory, QString& error) = 0;
    virtual bool ConfigureChildSession(const QString& sessionId, const QString& name, const QString& responsibility,
                                       const QString& relativeDirectory, QString& error) = 0;
    virtual bool CreateChildSessionWithDirectories(const QString& projectId, const QString& name, const QString& responsibility,
                                                   const QStringList& relativeDirectories, QString& error, const QString& modelProfileId = {}) = 0;
    virtual bool ConfigureChildSessionWithDirectories(const QString& sessionId, const QString& name, const QString& responsibility,
                                                      const QStringList& relativeDirectories, QString& error, std::optional<QString> modelProfileId = std::nullopt) = 0;
    virtual bool SelectSession(const QString& projectId, const QString& sessionId, QString& error) = 0;
    virtual bool SetApprovalMode(const QString& sessionId, AgentApprovalMode mode, QString& error) = 0;
    virtual AgentConversation Conversation(const QString& sessionId) const = 0;
    virtual QList<AgentCollaborationWork> CollaborationWork(const QString& sessionId) const = 0;
    virtual bool Send(const QString& sessionId, const QString& text, QString& error,
                      const INativeSkills::Selection& skills = {}, const QList<AgentSkillSpan>& skillSpans = {},
                      const QString& draftId = {}) = 0;
    // Reading an editable draft leaves the durable original in place. Resubmit
    // with its id or explicitly discard it. A pending claim cannot be taken.
    virtual bool TakeDraft(const QString& sessionId, const QString& id, AgentDraft& draft, QString& error) = 0;
    virtual bool DiscardDraft(const QString& sessionId, const QString& id, QString& error) = 0;
    // Read-only recovery probes must cover hidden claims as well as visible drafts.
    virtual QStringList PendingSubmissionIds(const QString& actor, const QString& thread) const = 0;
    // Call only after the native history uniquely identifies the active submission.
    virtual QString PendingTaskIdentity(const QString& actor, const QString& thread, const QString& submissionId) const = 0;
    // Only a proven local failure before submission or an explicit native rejection may release the claim.
    virtual bool RejectPendingSubmission(const QString& actor, const QString& thread,
                                         const QString& submissionId, QString& error) = 0;
    // Empty sourceTurn selects the pending user input. A nonempty value must
    // resolve to a confirmed native turn in this session's current thread.
    virtual QString TaskIdentity(const QString& sessionId, const QString& threadId, const QString& sourceTurn) const = 0;
    virtual bool Interrupt(const QString& sessionId, QString& error) = 0;
    // Empty ID indicates a list/selection change. All callbacks run on the GUI thread.
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
    // Authenticated dispatch identity, including the tail of a turn whose request
    // already moved to the next participant. An unrelated/manual turn returns number 0.
    virtual AgentCollaborationWork CollaborationTurn(const QString& sessionId, const QString& turnId) const = 0;
    // Only a submitted host event without a native turn ID needs a native tool-output receipt.
    virtual QString PendingCollaborationReceipt(const QString& sessionId) const = 0;
    // Persist the native queue claim or exact automatic event before its one start RPC.
    virtual bool RecordProjectTurnSubmission(const QString& sessionId, const QString& text,
                                             const QString& queuedSubmissionId = {}, const QString& sourceTurn = {}) = 0;
    virtual bool SetModelProfile(const QString& sessionId, const QString& profileId, QString& error) = 0;
    // Exact native turns whose terminal state is needed before a cold snapshot.
    virtual QStringList PendingCollaborationTurns(const QString& sessionId, const QString& threadId) const = 0;
};

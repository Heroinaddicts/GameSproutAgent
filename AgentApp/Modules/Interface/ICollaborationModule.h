#pragma once

#include "AgentLauncherApi.h"
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

// Each event goes to the other participant. received acknowledges delivery only.
struct CollaborationEvent {
    int revision = 0, deliveryVersion = 0;
    QString action, actorId, note, snapshotId, operationId;
    QStringList paths;
    qint64 createdMs = 0;
    bool received = false;
    QString sourceThread, sourceTurn; // Authenticated origin of a coordinator repair, if recorded.
};

struct CollaborationOrigin {
    QString threadId, turnId, userRequest;
    bool operator==(const CollaborationOrigin&) const = default;
};

struct CollaborationRequest {
    qint64 number = 0;
    QString projectId, requesterId, responderId, title, acceptance, taskId, status;
    int revision = 0, deliveryVersion = 0;
    QList<CollaborationEvent> history;
    // Set by the host when an executor requests work from another session.
    qint64 parentNumber = 0;
    int parentRevision = 0;
    CollaborationOrigin origin;
    QJsonObject workflow; // Owned by the host. Never populated from model-supplied receipts.
    QList<QJsonObject> publishedSpecs; // Immutable, signed versions in this project's specification ledger.
};

// Host-only project facts. Session work keys are not dispatch ticket numbers.
class ICollaborationFacts {
public:
    virtual ~ICollaborationFacts() = default;
    virtual bool RequirementFacts(const QString& projectId, QList<CollaborationRequest>& tickets,
                                  QList<QJsonObject>& sessionWork, QString& error) const = 0;
    // Keep the first native turn in turnId and later native IDs in continuationTurns.
    virtual bool BindSessionTurn(const QString& projectId, const QString& actor, const QString& thread,
                                 qint64 number, const QString& turnId, QString& error) = 0;
};

// A user turn can own a development task without sending a collaboration
// request. Its private workspace key is never a ticket in the dispatch ledger.
class ISessionWorkflow {
public:
    virtual ~ISessionWorkflow() = default;
    // The host supplies its turn decision. A standalone continuation may
    // resume an existing task, but must never recreate a finished one.
    // sourceTurn identifies the original request on follow-up, or the preceding
    // topic when directing a paused task. The host binding returns the original
    // sourceTurn and userRequest. The queue keeps the actual new input.
    // Revision zero freezes an empty specification. -1 has no submission binding.
    virtual bool BeginSessionWork(const QString& project, const QString& actor, const QString& thread,
                                  const QString& userRequest, const QString& mode, bool follow,
                                  QJsonObject& binding, QString& error, int frozenSpecRevision = -1,
                                  const QString& sourceTurn = {}) = 0;
    // A native submission and its preparation are persisted together.
    // Only a confirmed turn can replace the current direct task.
    // Restore execution rights only on a matching live native turn.
    virtual QJsonObject PreparedSessionWork(const QString& actor, const QString& thread) const = 0;
    virtual void DiscardSessionPreparation(const QString& actor, const QString& thread) = 0;
    virtual bool ConfirmSessionSubmission(const QString& project, const QString& actor, const QString& thread,
                                          const QString& submission, const QString& turn,
                                          QJsonObject& binding, QString& error, bool restoreActive = false) = 0;
    virtual bool InterruptSessionVerification(const QString& actor, qint64 number, const QString& turn,
                                               QString& error) = 0;
    virtual QJsonObject SessionProgress(const QString& actor) const = 0;
    // Native completion and business acceptance are independent, per attempt.
    virtual QString AcceptanceFailure(const QString& project, const QString& actor,
                                      const QString& thread, const QString& turn) const = 0;
    virtual bool AdvanceSessionWork(const QString& actor, qint64 key, const QString& action,
                                    const QJsonObject& data, QString& error) = 0;
    // Keep the turn's output grant even if the project settings changed while it ran.
    virtual void FinishSessionWork(const QString& actor, qint64 key, const QString& scratchDirectory,
                                   const QString& scratchDriveIdentity, std::function<bool()> current,
                                   std::function<void(QString)> done) = 0;
};

// Tool completion boundary. No MCP route accepts a caller-supplied receipt.
class IWorkflowJournal {
public:
    virtual ~IWorkflowJournal() = default;
    virtual bool ObserveWorkflow(const QString& project, const QString& actor, qint64 number, int revision,
                                 const QString& tool, const QString& callId, bool ok, const QJsonObject& receipt,
                                 QString& error) = 0;
};

// Host-only scheduler input. Keep it separate from the actor-scoped inbox.
class IDispatchLedger {
public:
    virtual ~IDispatchLedger() = default;
    virtual QMap<qint64,CollaborationRequest> DispatchSnapshot() const = 0;
};

// Startup diagnostics for the host. Isolated files remain untouched and are
// verified again on restart. Never advertise their tickets as dispatchable.
class ICollaborationRecovery {
public:
    virtual ~ICollaborationRecovery() = default;
    virtual QStringList RecoveryWarnings() const = 0;
    virtual bool IsQuarantined(qint64 number) const = 0;
    // Empty filters request the broader scope. Unknown ownership blocks all relevant roots.
    virtual bool HasUnreadableTickets(const QString& projectId, const QString& requesterId,
                                      const QString& threadId, const QString& turnId, qint64 rootNumber) const = 0;
};

class ICollaborationModule : public AgentApp::IAgentModule {
public:
    // Includes incoming and outgoing requests. Other sessions in the same project cannot inspect them.
    virtual QList<CollaborationRequest> Requests(const QString& projectId, const QString& sessionId) const = 0;
    virtual bool Create(const QString& projectId, const QString& requesterId, const QString& responderId,
                        const QString& title, const QString& acceptance, const QString& taskId,
                        const QString& operationId, CollaborationRequest& result, QString& error,
                        qint64 parentNumber = 0, int parentRevision = 0,
                        const CollaborationOrigin& origin = {}, int frozenSpecRevision = -1,
                        const QJsonObject& deliveryContract = {}, QString* reuseReason = nullptr) = 0;
    // A workflow transition never consumes a dispatch revision or moves a ticket between actors.
    virtual bool AdvanceWorkflow(const QString& projectId, const QString& actorId, qint64 number, int revision,
                                 const QString& action, const QJsonObject& data, CollaborationRequest& result,
                                 QString& error) = 0;
    // expectedRevision identifies the version shown to the actor. Replaying the same operationId and
    // original input returns the current request without recapturing files or applying another transition.
    // Actions: accept, deliver, return, sign, withdraw. Status: open, accepted, delivered, returned, signed, withdrawn.
    virtual bool Apply(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
                       const QString& action, const QString& note, const QStringList& paths,
                       const QString& operationId, CollaborationRequest& result, QString& error) = 0;
    virtual bool Acknowledge(const QString& projectId, const QString& recipientId, qint64 number,
                             int revision, QString& error) = 0;
    // Notifies both parties by their project id and stable request number, after persistence.
    virtual quint64 Subscribe(std::function<void(const QString&, qint64)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
};

// Optional capability for correcting an already signed delivery. Existing callers retain
// the original Apply ABI. Its ordinary return action still accepts delivered work only.
class ISignedDeliveryRepair {
public:
    virtual ~ISignedDeliveryRepair() = default;
    virtual bool Reopen(const QString& projectId, const QString& requesterId, qint64 number,
                        int signedRevision, int deliveryVersion, const QString& evidence,
                        const QString& operationId, CollaborationRequest& result, QString& error) = 0;
};

// Authenticated ordinary project turns can bind repair follow-ups to the original
// outstanding assignments. The model supplies neither the turn nor the routing table.
class ICoordinatorDeliveryRepair : public ISignedDeliveryRepair {
public:
    virtual bool ReopenFromTurn(const QString& projectId, const QString& requesterId, qint64 number,
                                int signedRevision, int deliveryVersion, const QString& evidence,
                                const QString& operationId, const CollaborationOrigin& feedback,
                                CollaborationRequest& result, QString& error) = 0;
};

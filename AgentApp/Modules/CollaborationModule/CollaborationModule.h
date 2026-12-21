#pragma once

#include "Header.h"
#include "IDispatchWorkspace.h"
#include "../Shared/BackgroundQueue.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QMap>
#include <QSet>

class ISessionRoster;
class IProjectModule;
class IAgentTaskModule;
class IChangeSetModule;
class IToolRunModule;

class CollaborationModule final : public ICollaborationModule, public IDispatchWorkspace, public ICoordinatorDeliveryRepair,
                                  public IDispatchLedger, public IWorkflowJournal, public ISessionWorkflow, public ICollaborationRecovery,
                                  public ICollaborationFacts {
    QMap<qint64,CollaborationRequest> DispatchSnapshot() const override { return records_; }
    QStringList RecoveryWarnings() const override { return recoveryWarnings_; }
    bool IsQuarantined(qint64 number) const override { return quarantined_.contains(number); }
    bool HasUnreadableTickets(const QString&,const QString&,const QString&,const QString&,qint64) const override;
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void LaunchFinished(AgentApp::AgentModuleApi*) override;
    static bool DecodeRecord(const QJsonObject& object, CollaborationRequest& request);
    void Release(AgentApp::AgentModuleApi*) override;
    QList<CollaborationRequest> Requests(const QString& projectId, const QString& sessionId) const override;
    bool RequirementFacts(const QString&, QList<CollaborationRequest>&, QList<QJsonObject>&, QString&) const override;
    bool BindSessionTurn(const QString&, const QString&, const QString&, qint64, const QString&, QString&) override;
    void IndexTicket(const CollaborationRequest& request);
    bool PublishOrigin(const QStringList& origin, qint64 addition, QString& error) const;
    bool RebuildOrigins(QString& error) const;
    void LoadSessionWorkFacts();
    bool ValidHandoff(const CollaborationRequest& ticket) const;
    void IndexSessionWork(const QJsonObject& work, bool current);
    bool Create(const QString& projectId, const QString& requesterId, const QString& responderId, const QString& title,
                const QString& acceptance, const QString& taskId, const QString& operationId,
                CollaborationRequest& result, QString& error, qint64 parentNumber, int parentRevision,
                const CollaborationOrigin& origin, int frozenSpecRevision, const QJsonObject& deliveryContract, QString* reuseReason) override;
    bool AdvanceWorkflow(const QString&, const QString&, qint64, int, const QString&, const QJsonObject&,
                         CollaborationRequest&, QString&) override;
    bool ObserveWorkflow(const QString&, const QString&, qint64, int, const QString&, const QString&, bool,
                         const QJsonObject&, QString&) override;
    bool BeginSessionWork(const QString&, const QString&, const QString&, const QString&, const QString&, bool,
                          QJsonObject&, QString&, int frozenSpecRevision, const QString& sourceTurn) override;
    QJsonObject PreparedSessionWork(const QString&,const QString&) const override;
    void DiscardSessionPreparation(const QString&,const QString&) override;
    bool ConfirmSessionSubmission(const QString&,const QString&,const QString&,const QString&,
                                  const QString&,QJsonObject&,QString&,bool) override;
    bool InterruptSessionVerification(const QString&,qint64,const QString&,QString&) override;
    bool AdvanceSessionWork(const QString&, qint64, const QString&, const QJsonObject&, QString&) override;
    QJsonObject SessionProgress(const QString&) const override;
    QString AcceptanceFailure(const QString&,const QString&,const QString&,const QString&) const override;
    void FinishSessionWork(const QString&, qint64, const QString&, const QString&,
                           std::function<bool()>, std::function<void(QString)>) override;
    bool CommitSessionTurn(const QString&,const QString&,const QString&,qint64,const QString&,QString&,bool);
    bool SaveSessionWork(QJsonObject work, QString& error, bool activate = true);
    void RecordAcceptanceFailure(QJsonObject work, QString& reason);
    QHash<QString,QJsonObject> preparingWork_;
    QHash<QString,QJsonObject> sessionWork_;
    QHash<QString,QString> restoredFailureProjects_;
    QHash<QString,QMap<qint64,QJsonObject>> workByProject_;
    QHash<QStringList,qint64> directByTurn_;
    QHash<QString,qint64> currentWork_;
    bool Apply(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
               const QString& action, const QString& note, const QStringList& paths, const QString& operationId,
               CollaborationRequest& result, QString& error) override;
    bool Acknowledge(const QString& projectId, const QString& recipientId, qint64 number, int revision,
                     QString& error) override;
    bool Reopen(const QString& projectId, const QString& requesterId, qint64 number, int signedRevision,
                int deliveryVersion, const QString& evidence, const QString& operationId,
                CollaborationRequest& result, QString& error) override;
    bool ReopenFromTurn(const QString& projectId, const QString& requesterId, qint64 number, int signedRevision,
                        int deliveryVersion, const QString& evidence, const QString& operationId,
                        const CollaborationOrigin& feedback, CollaborationRequest& result, QString& error) override;
    quint64 Subscribe(std::function<void(const QString&, qint64)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool InProject(const QString& projectId, const QString& sessionId) const;
    bool CoordinatorOwnsTurn(const QString& projectId, const QString& requesterId, const CollaborationOrigin& origin) const;
    QString TicketDirectory(const QString& project, qint64 number) const override;
    bool UsesProjectDirectory(const QString& project, qint64 number) const override;
    bool PrepareWorkspace(const QString& projectId, const QString& sessionId, qint64 number,
                          QString& root, QStringList& writableDirectories, QString& error) override;
    bool DeliverWorkspace(const QString& projectId, const QString& actorId, qint64 number, int revision,
                          const QString& note, const QStringList& paths, const QString& operationId,
                          CollaborationRequest& result, QString& error) override;
    void DeliverAsync(const QString&, const QString&, qint64, int, const QString&, const QStringList&,
                      const QString&, std::function<bool()>, DeliveryReply) override;
    void SignAsync(const QString&, const QString&, qint64, int, const QString&, const QString&,
                   std::function<bool()>, DeliveryReply) override;
    void VerifyAsync(const QString& project, const QString& actor, qint64 number, int revision,
                     const QString& action, const QString& note, const QString& operation,
                     std::function<bool()> stillCurrent, DeliveryReply reply);
    using Verification = std::function<bool(QJsonObject&,QString&)>;
    struct Archive {
        QString id, error;
        QString projectRoot, projectDrive, outputRoot, outputDrive, workspaceId;
    };
    using Capture = std::function<Archive()>;
    AgentApp::BackgroundQueue archives_;
    bool ApplyAction(const QString& projectId, const QString& actorId, qint64 number, int revision, const QString& action,
                     const QString& note, const QStringList& paths, const QString& operationId, CollaborationRequest& result,
                     QString& error, bool fromWorkOrder, int signedVersion = 0, const CollaborationOrigin& feedback = {},
                     Capture* prepare = nullptr, const QString& captured = {},
                     Verification* pending = nullptr, const QJsonObject* checked = nullptr, const QJsonObject& revalidation = {});
    void PrepareCandidate(CollaborationRequest& delivery) const;
    const CollaborationRequest* LatestDelivery(const QList<qint64>& members) const;
    void ScheduleRevalidation(const CollaborationRequest& delivery);
    bool VerificationReady(const CollaborationRequest& ticket, QString& error) const;
    bool CaptureDelivery(const CollaborationRequest& request, const QStringList& paths, bool fromWorkOrder,
                         Capture& capture, QString& error);
    bool CurrentOutput(const QString& project, qint64 number, const Archive& archive, QString& error) const;
    bool Save(const CollaborationRequest& request, QString& error, const QJsonObject& repairTurn = {});
    bool PrepareIntegration(const CollaborationRequest& request, const QJsonObject& deliveryHashes,
                            Verification& verify, QString& error) const;
    void Notify(const QString& projectId, qint64 number);
    IProjectModule* projects_ = nullptr;
    const ISessionRoster* roster_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    const IToolRunModule* tools_ = nullptr;
    QString directory_;
    QStringList recoveryWarnings_;
    QSet<qint64> quarantined_;
    QSet<QStringList> isolatedAssignments_;
    QSet<QStringList> isolatedOperations_;
    struct Damage {
        QString project, requester, thread, turn;
        qint64 root = 0;
    };
    QList<Damage> damagedTickets_;
    QSet<QString> damagedOrigins_;
    QSet<qint64> withdrawn_;
    qint64 lastNumber_ = 0;
    QMap<qint64, CollaborationRequest> records_;
    QHash<QString,QList<qint64>> byProject_;
    QHash<QString,QHash<QString,QList<qint64>>> inboxes_;
    QHash<QStringList,qint64> originRoots_;
    QHash<qint64,qint64> roots_;
    QHash<qint64,QList<qint64>> groups_;
    QHash<qint64,QJsonArray> repairTurns_; // Persisted with the reopened ticket, indexed by its number.
    QHash<QString, QHash<QString, qint64>> operations_; // actor -> operation -> request
    QHash<quint64, std::function<void(const QString&, qint64)>> listeners_;
    quint64 nextToken_ = 0;
};

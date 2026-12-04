#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QString>
#include <QStringList>

// Each event goes to the other participant. received acknowledges delivery only.
struct CollaborationEvent {
    int revision = 0, deliveryVersion = 0;
    QString action, actorId, note, snapshotId, operationId;
    QStringList paths;
    qint64 createdMs = 0;
    bool received = false;
};

struct CollaborationRequest {
    qint64 number = 0;
    QString projectId, requesterId, responderId, title, acceptance, taskId, status;
    int revision = 0, deliveryVersion = 0;
    QList<CollaborationEvent> history;
};

class ICollaborationModule : public AgentApp::IAgentModule {
public:
    // Includes incoming and outgoing requests. Other sessions in the same project cannot inspect them.
    virtual QList<CollaborationRequest> Requests(const QString& projectId, const QString& sessionId) const = 0;
    virtual bool Create(const QString& projectId, const QString& requesterId, const QString& responderId,
                        const QString& title, const QString& acceptance, const QString& taskId,
                        const QString& operationId, CollaborationRequest& result, QString& error) = 0;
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

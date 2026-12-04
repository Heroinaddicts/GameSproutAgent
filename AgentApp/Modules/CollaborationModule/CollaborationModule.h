#pragma once

#include "Header.h"
#include <QHash>
#include <QMap>

class ISessionModule;
class IProjectModule;
class IAgentTaskModule;
class IChangeSetModule;

class CollaborationModule final : public ICollaborationModule {
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    QList<CollaborationRequest> Requests(const QString& projectId, const QString& sessionId) const override;
    bool Create(const QString& projectId, const QString& requesterId, const QString& responderId, const QString& title,
                const QString& acceptance, const QString& taskId, const QString& operationId,
                CollaborationRequest& result, QString& error) override;
    bool Apply(const QString& projectId, const QString& actorId, qint64 number, int expectedRevision,
               const QString& action, const QString& note, const QStringList& paths, const QString& operationId,
               CollaborationRequest& result, QString& error) override;
    bool Acknowledge(const QString& projectId, const QString& recipientId, qint64 number, int revision,
                     QString& error) override;
    quint64 Subscribe(std::function<void(const QString&, qint64)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool InProject(const QString& projectId, const QString& sessionId) const;
    bool Save(const CollaborationRequest& request, QString& error);
    void Notify(const QString& projectId, qint64 number);
    IProjectModule* projects_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    IAgentTaskModule* tasks_ = nullptr;
    IChangeSetModule* changes_ = nullptr;
    QString directory_;
    QMap<qint64, CollaborationRequest> records_;
    QHash<QString, QHash<QString, qint64>> operations_; // actor -> operation -> request
    QHash<quint64, std::function<void(const QString&, qint64)>> listeners_;
    quint64 nextToken_ = 0;
};

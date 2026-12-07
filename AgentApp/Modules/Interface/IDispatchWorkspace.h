#pragma once

#include <QStringList>

struct CollaborationRequest;

// New tickets use the real project; an existing legacy ticket keeps its private copy. File tools enforce
// the assigned directories; external commands always use the isolated command backend.
class IDispatchWorkspace {
public:
    virtual ~IDispatchWorkspace() = default;
    // Ticket metadata and published deliveries live outside the project.
    virtual QString TicketDirectory(const QString&, qint64) const { return {}; }
    virtual bool UsesProjectDirectory(const QString&, qint64) const { return false; }
    virtual bool PrepareWorkspace(const QString& projectId, const QString& sessionId, qint64 number,
                                  QString& root, QStringList& writableDirectories, QString& error) = 0;
    virtual bool DeliverWorkspace(const QString& projectId, const QString& actorId, qint64 number, int revision,
                                  const QString& note, const QStringList& paths, const QString& operationId,
                                  CollaborationRequest& result, QString& error) = 0;
};

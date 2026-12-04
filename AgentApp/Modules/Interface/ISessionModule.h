#pragma once

#include "AgentApprovalMode.h"
#include "AgentLauncherApi.h"
#include <QList>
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
};

struct AgentChatMessage {
    QString role;
    QString text;
};

struct AgentConversation {
    QList<AgentChatMessage> messages;
    bool busy = false;
    QString error;
    bool canInterrupt = false;
    QString unsentText;  // Send accepted locally, but Codex has not acknowledged its user item.
    quint64 unsentRevision = 0;
    QString lastTurnId;
    bool interrupted = false;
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
                                                   const QStringList& relativeDirectories, QString& error) = 0;
    virtual bool ConfigureChildSessionWithDirectories(const QString& sessionId, const QString& name, const QString& responsibility,
                                                      const QStringList& relativeDirectories, QString& error) = 0;
    virtual bool SelectSession(const QString& projectId, const QString& sessionId, QString& error) = 0;
    virtual bool SetApprovalMode(const QString& sessionId, AgentApprovalMode mode, QString& error) = 0;
    virtual AgentConversation Conversation(const QString& sessionId) const = 0;
    virtual bool Send(const QString& sessionId, const QString& text, QString& error) = 0;
    virtual bool Interrupt(const QString& sessionId, QString& error) = 0;
    // Empty ID indicates a list/selection change. All callbacks run on the GUI thread.
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 subscription) = 0;
};

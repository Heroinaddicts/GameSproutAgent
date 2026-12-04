#pragma once

#include "Header.h"
#include "ICodexAdapterModule.h"
#include "IProjectModule.h"

#include <QHash>
#include <QSet>

class SessionModule final : public ISessionModule {
private:
    struct State {
        AgentConversation chat;
        QHash<QString, qsizetype> messagePositions;
        QString queuedText;
        QString unconfirmedText;
        QString turnId;
        bool opened = false;
        bool opening = false;
    };

    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void LaunchFinished(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    QList<AgentSession> Sessions(const QString& projectId) const override;
    QString ActiveSessionId(const QString& projectId) const override { return selected_.value(projectId); }
    bool CreateSession(const QString& projectId, const QString& name, QString& error) override;
    bool CreateChildSession(const QString& projectId, const QString& name, const QString& responsibility,
                            const QString& relativeDirectory, QString& error) override;
    bool ConfigureChildSession(const QString& sessionId, const QString& name, const QString& responsibility,
                               const QString& relativeDirectory, QString& error) override;
    bool CreateChildSessionWithDirectories(const QString& projectId, const QString& name, const QString& responsibility,
                                           const QStringList& relativeDirectories, QString& error) override;
    bool ConfigureChildSessionWithDirectories(const QString& sessionId, const QString& name, const QString& responsibility,
                                              const QStringList& relativeDirectories, QString& error) override;
    bool SelectSession(const QString& projectId, const QString& sessionId, QString& error) override;
    bool SetApprovalMode(const QString& sessionId, AgentApprovalMode mode, QString& error) override;
    AgentConversation Conversation(const QString& sessionId) const override;
    bool Send(const QString& sessionId, const QString& text, QString& error) override;
    bool Interrupt(const QString& sessionId, QString& error) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }

    bool Load(QString& error);
    bool Save(QString& error) const;
    QString ProjectPath(const QString& projectId) const;
    static QString MainSessionId(const QString& projectId);
    void EnsureMainSessions();
    bool NameInUse(const QString& projectId, const QString& name, const QString& exceptId = {}) const;
    bool SetAssignment(AgentSession& session, const QString& name, const QString& responsibility,
                       const QStringList& relativeDirectories, QString& error) const;
    QStringList WorkingDirectories(const QString& projectId, const QStringList& relativeDirectories, QString& error) const;
    void Open(const AgentSession& session);
    void RestoreSelection();
    void Handle(const CodexChatEvent& event);
    static void PreserveUnconfirmed(State& state);
    static void PutMessage(State& state, const QString& itemId, const QString& role, const QString& text);
    void Notify(const QString& id);

    IProjectModule* projects_ = nullptr;
    ICodexAdapterModule* adapter_ = nullptr;
    quint64 projectSubscription_ = 0;
    QString statePath_;
    QList<QString> order_;
    QHash<QString, AgentSession> sessions_;
    QHash<QString, QString> selected_;
    QHash<QString, State> states_;
    QSet<QString> provisionalThreads_;  // Allocated before the first turn has a durable rollout.
    QHash<quint64, std::function<void(const QString&)>> listeners_;
    quint64 nextToken_ = 0;
};

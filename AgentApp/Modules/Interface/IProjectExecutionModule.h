#pragma once

#include "AgentLauncherApi.h"
#include <QList>
#include <QSet>
#include <QString>

struct ProjectExecutionWork {
    QString projectId, owner, actor, threadId, turnId, phase;
    bool ephemeral = false;
};

class IProjectExecutionModule : public AgentApp::IAgentModule {
public:
    using Callback = std::function<void()>;
    // An empty project ID returns the whole client queue in admission order.
    virtual QList<ProjectExecutionWork> Work(const QString& projectId) const = 0;
    // A new actor waits in the client's FIFO. Its callback runs on a later Qt event-loop turn.
    virtual bool Acquire(const QString& project, const QString& owner, const QString& actor, const QString& thread,
                         Callback ready, Callback cancelled) = 0;
    virtual bool CancelQueued(const QString& actor) = 0;
    virtual bool Yield(const QString& actor, const QString& turn) = 0;
    virtual bool Reacquire(const QString& actor, const QString& turn, Callback ready) = 0;
    virtual void Release(const QString& actor, const QString& turn) = 0;
    virtual void Started(const QString& project, const QString& owner, const QString& actor,
                         const QString& thread, const QString& turn) = 0;
    // Commit once before the native start. Only ephemeral threads die with the server.
    virtual bool Submitting(const QString& actor, const QString& thread, bool ephemeral = false) = 0;
    virtual void Disconnected() = 0;
    virtual void Reconcile(const QString& project, const QString& owner, const QString& actor,
                           const QString& thread, const QString& active, const QSet<QString>& terminal) = 0;
    virtual void SetRecoveryHandler(std::function<void(const ProjectExecutionWork&)> handler) = 0;
    virtual quint64 Subscribe(std::function<void(const QString&)> listener) = 0;
    virtual void Unsubscribe(quint64 token) = 0;
    virtual void Remember(const QString& project, const QString& owner, const QString& actor,
                          const QString& thread, const QString& turn) = 0;
    // Reserve admission order before opening. After opening, bind the native
    // enqueue cancellation to that reservation. Acquire never stores the body.
    virtual bool Prepare(const QString& project,const QString& owner,const QString& actor,const QString& thread,
                         Callback cancelled, bool bindOpened = false) = 0;
    // Run the scheduled recovery check now. A release still requires confirmation and a journal commit.
    virtual void Recheck() = 0;
    // A live connection still owns this start. Don't run disconnected recovery on it.
    virtual void AwaitingConfirmation(const QString& actor, const QString& thread) = 0;
};

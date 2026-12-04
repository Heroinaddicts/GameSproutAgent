#pragma once
#include "Header.h"
#include <QHash>
#include <QJsonObject>
#include <QProcess>

class IProjectModule;
class ContextBudgetModule final : public IContextBudgetModule {
    bool Initialize(AgentApp::AgentModuleApi*) override;
    bool Launch(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) override;
    void EnsureEndpoint(Ready ready) override;
    void SetDisconnectHandler(std::function<void(const QString&)> fn) override { disconnected_ = std::move(fn); }
    bool Bind(const QString&, const QString&, QString&, const QString& reviewerModel) override;
    ContextBudgetSnapshot Snapshot(const QString&) const override;
    bool SetTarget(const QString&, int, QString&) override;
    quint64 Subscribe(std::function<void(const QString&)> listener) override;
    void Unsubscribe(quint64 token) override { listeners_.remove(token); }
    void Receive(const QJsonObject&);
    bool Save(QString& error) const;
    void Notify(const QString&);
    void CompleteStartup(const QString& error);
    IProjectModule* projects_ = nullptr;
    QJsonObject sessions_;
    QHash<QString,ContextBudgetSnapshot> measurements_;
    QHash<quint64,std::function<void(const QString&)>> listeners_;
    QList<Ready> waiting_;
    std::function<void(const QString&)> disconnected_;
    QProcess process_;
    quint64 nextId_ = 0;
    int capacity_ = 131072, defaultTarget_ = 131072;
    QString directory_, policy_, endpoint_, diagnostics_;
    QByteArray buffer_;
};

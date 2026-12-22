#pragma once

#include "Header.h"
#include "CodexTransport.h"

#include <QHash>
#include <QMap>
#include <atomic>
#include <memory>

class IModelSettings;
class IProjectModule;
class IToolRunModule;

class CodexAdapterModule final : public ICodexAdapterModule {
public:
    void Request(const QString& method, QJsonObject params, Reply reply) override;
    void Respond(QJsonValue requestId, QJsonObject result, QString error = {}) override;
    quint64 Subscribe(Listener listener) override;
    void Unsubscribe(quint64 subscription) override;
    void Reconnect() override;
    bool Ready() const override { return ready_; }
    QString LastError() const override { return error_; }

private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    void Handshake();
    void Disconnected(QString reason);
    void Send(const QString& method, QJsonObject params, Reply reply);
    void Receive(const QJsonObject& message);
    void Notify(const QString& method, const QJsonObject& params, QJsonValue id = QJsonValue::Undefined);
    void Inspect(const QJsonValue& id, const QJsonObject& params);
    void BindChild(const QString& parent, const QString& child);
    void Unassign(const QString& thread);
    void Forget(const QString& thread, const QString& turn = {});

    struct ClientRequest {
        QString method;
        Reply reply;
    };
    struct ServerRequest {
        QString thread, turn;
        std::shared_ptr<std::atomic_bool> cancelled; // Only for the local REA extension.
    };
    struct Binding {
        QString project, profile, provider;
        QByteArray stamp;
        QString pendingSandbox; // Hot resume awaiting a confirmed permission reduction.
        bool child = false;
        bool reaGuidance = false;
    };

    IProjectModule* projects_ = nullptr;
    IModelSettings* models_ = nullptr;
    IToolRunModule* tools_ = nullptr;
    std::unique_ptr<CodexTransport> transport_;
    bool ready_ = false;
    bool reconnecting_ = false;
    QString error_;
    qint64 handshakeId_ = 0;
    qint64 nextId_ = 0;
    quint64 nextSubscription_ = 0;
    QMap<quint64,Listener> listeners_;
    QMap<qint64,ClientRequest> pending_;
    QHash<QJsonValue,ServerRequest> incoming_;
    QHash<QString,Binding> bindings_;
};

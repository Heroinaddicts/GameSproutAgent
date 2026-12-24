#pragma once

#include "Header.h"
#include "CodexTransport.h"

#include <QHash>
#include <QJsonArray>
#include <QMap>
#include <QSet>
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
    QJsonObject McpStatus(const QString& threadId) const override;

private:
    bool Initialize(AgentApp::AgentModuleApi* api) override;
    bool Launch(AgentApp::AgentModuleApi* api) override;
    void Update(AgentApp::AgentModuleApi*) override;
    void Release(AgentApp::AgentModuleApi*) noexcept override;

    void Handshake();
    void Disconnected(QString reason);
    struct McpRegistration;
    void Send(const QString& method, QJsonObject params, Reply reply,
              std::shared_ptr<McpRegistration> registration = {});
    void PrepareThread(const QString& method, QJsonObject params, Reply reply, const QByteArray& stamp);
    void Dispatch(const QString& method, QJsonObject params, Reply reply,
                  const QByteArray& expectedStamp = {}, std::shared_ptr<McpRegistration> registration = {});
    void CheckSettings(const QString& threadId, Reply reply);
    void Receive(const QJsonObject& message);
    void Notify(const QString& method, const QJsonObject& params, QJsonValue id = QJsonValue::Undefined);
    void BindChild(const QString& parent, const QString& child);
    void RemoveProject(const QString& project);
    void Unassign(const QString& thread);
    void Forget(const QString& thread, const QString& turn = {});

    struct McpQuery {
        QString name;
        QSet<QString> cursors;
        QJsonObject server;
    };
    struct McpServer {
        QJsonArray expected;
        QString status;
        QJsonArray tools;
        std::shared_ptr<McpQuery> query;
        bool suspended = false;
    };
    void McpStartup(const QString& thread, const QString& name = {}, const QString& status = {});
    void McpPage(const QString& thread, const std::shared_ptr<McpQuery>& query, const QString& cursor);
    void PublishMcp(const QString& thread);

    struct ClientRequest {
        QString method;
        Reply reply;
        std::shared_ptr<McpRegistration> registration;
    };
    struct ServerRequest {
        QString thread, turn;
    };
    struct Resume {
        QJsonObject params; // Client selection, before credential and grant injection.
        QByteArray stamp;
        QList<Reply> replies;
        bool retired = false;
    };
    struct SettingsChange {
        QString model, permission;
        QByteArray stamp;
        bool accepted = false;
        bool observed = false;
    };
    struct Binding {
        enum class Subscription { Active, Releasing, Released };
        QString project, profile, provider, model, permission, cwd;
        QByteArray stamp, serviceStamp;
        QString pendingSandbox; // Hot resume awaiting a confirmed permission reduction.
        bool child = false;
        std::shared_ptr<McpRegistration> registration{};
        QMap<QString,McpServer> servers{};
        QJsonObject mcpStatus{};
        std::shared_ptr<SettingsChange> changing{};
        qint64 controlId = 0;
        Subscription subscription = Subscription::Active;
        bool subscribed() const { return subscription == Subscription::Active; }

        void confirmSettings() {
            if (changing && changing->accepted && changing->observed) {
                model = changing->model;
                permission = changing->permission;
                stamp = changing->stamp;
                changing.reset();
            }
        }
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
    QMap<qint64,Reply> resolving_;
    QHash<QString,Resume> resuming_;
    QSet<QString> removedProjects_;
    QHash<QJsonValue,ServerRequest> incoming_;
    QHash<QString,Binding> bindings_;
};

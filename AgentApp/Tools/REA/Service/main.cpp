#include "Dispatcher.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QSemaphore>
#include <QUuid>
#include <cstdio>
#include <thread>
#ifdef Q_OS_WIN
#include <fcntl.h>
#endif

namespace ReaService {
constexpr int MaxFrame=256*1024;
constexpr int MaxPeers=128;
constexpr int MaxPendingBytes=4*1024*1024;
using Json=QJsonObject;

bool identifier(const QString& id) {
    return id.size()==36 && !QUuid::fromString(id).isNull();
}

bool context(const Json& message,const QString& field) {
    if (!message.contains(field)) return true;
    const auto text=message.value(field).toString();
    return !text.isEmpty() && text.size()<=512 && text.isValidUtf16() && !text.contains(QChar::Null);
}

QByteArray line(const Json& value) {
    return QJsonDocument(value).toJson(QJsonDocument::Compact)+'\n';
}

void control(const Json& value) {
    const auto bytes=line(value);
    std::fwrite(bytes.constData(),1,size_t(bytes.size()),stdout);
    std::fflush(stdout);
}

Json frame(const QString& id,const Json& result,bool ok) {
    return {{"id",id},{"ok",ok},{"result",result}};
}

struct Peer {
    QLocalSocket* socket=nullptr;
    QString grant;
    QSet<QString> active;
};

class Service final : public QObject {
    QLocalServer listener;
    QHash<QString,Project> grants;
    QHash<quint64,Peer> peers;
    quint64 serial=0;
    bool initialized=false;
    bool paused=false;
    Dispatcher dispatcher;

    void send(quint64 key,const Json& message) {
        if (!key) return control(message);
        auto* socket=peers.value(key).socket;
        if (!socket) return;
        const auto data=line(message);
        if (socket->bytesToWrite()+data.size()>MaxPendingBytes || socket->write(data)!=data.size())
            socket->abort();
    }

    void finished(const Request& job,const ReaInspect::Result& result) {
        const auto key=job.scope.peer;
        if (key) {
            auto peer=peers.find(key);
            if (peer==peers.end() || !peer->active.remove(job.id)) return;
        }
        send(key,frame(job.id,result.details,result.success));
    }

    void error(quint64 key,const QString& id,const QString& code,const QString& message) {
        send(key,frame(id,ReaInspect::failure(code,message).details,false));
    }

    void disconnectPeer(quint64 key) {
        auto* socket=peers.take(key).socket;
        if (!socket) return;
        socket->deleteLater();
        dispatcher.cancel([&](const Scope& scope,const QString&){return scope.peer==key;},true);
    }

    void pause(bool value) {
        if (paused==value) return;
        paused=value;
        const Json message{{"phase",paused ? "paused" : "resumed"}};
        for (auto it=peers.cbegin(); it!=peers.cend(); ++it) {
            if (grants.contains(it->grant)) send(it.key(),message);
        }
        if (paused) dispatcher.cancel([](const Scope&,const QString&){ return true; },true);
    }

    void accept() {
        while (listener.hasPendingConnections()) {
            auto* socket=listener.nextPendingConnection();
            if (peers.size()>=MaxPeers) {
                socket->abort();
                socket->deleteLater();
                continue;
            }
            const auto key=++serial;
            peers.insert(key,Peer{socket,{},{}});
            socket->setReadBufferSize(MaxFrame+1);
            connect(socket,&QLocalSocket::disconnected,this,[this,key]{ disconnectPeer(key); },Qt::QueuedConnection);
            connect(socket,&QLocalSocket::readyRead,this,[this,key]{ read(key); });
            QTimer::singleShot(10000,socket,[this,key] {
                const auto peer=peers.constFind(key);
                if (peer!=peers.cend() && peer->grant.isEmpty()) peer->socket->abort();
            });
            read(key);
        }
    }

    void read(quint64 key) {
        auto* socket=peers.value(key).socket;
        if (!socket) return;
        while (socket->canReadLine()) {
            const auto bytes=socket->readLine(MaxFrame+1);
            if (!bytes.endsWith('\n') || !request(key,QJsonDocument::fromJson(bytes).object())) {
                socket->disconnectFromServer();
                return;
            }
        }
        if (socket->bytesAvailable()>=MaxFrame) socket->abort();
    }

    // Public endpoint: one grant per connection. There is no bind, launch,
    // project selection, runtime selection or arbitrary tool forwarding here.
    bool request(quint64 key,const Json& message) {
        auto& peer=peers[key];
        const auto token=message.value("grant").toString(), id=message.value("id").toString();
        const auto op=message.value("op").toString();
        if (!grants.contains(token) || (!peer.grant.isEmpty() && peer.grant!=token)) {
            if (identifier(id)) error(key,id,"INVALID_WORKSPACE",QStringLiteral("当前项目授权无效。"));
            return false;
        }
        peer.grant=token;
        if (op=="release") {
            const auto lease=message.value("leaseId").toString();
            if (lease.isEmpty() || !context(message,"leaseId")) return false;
            dispatcher.cancel([&](const Scope& scope,const QString&){
                return scope.peer==key && scope.lease==lease;
            },true);
            return true;
        }
        if (!identifier(id)) return false;
        if (op=="cancel") {
            dispatcher.cancel([&](const Scope& scope,const QString& other){return scope.peer==key && other==id;});
            return true;
        }
        if (peer.active.contains(id)) return false;
        if (paused) {
            error(key,id,"INVALID_WORKSPACE",QStringLiteral("等待重新核实项目授权。"));
            return true;
        }
        if (op=="definition") {
            send(key,frame(id,ReaInspect::Definition(),true));
            return true;
        }
        if (op!="inspect" || !message.value("args").isObject() || !message.contains("threadId") ||
            !context(message,"threadId") || !context(message,"leaseId") ||
            message.size()!=4+int(message.contains("threadId"))+int(message.contains("leaseId"))) {
            error(key,id,"INVALID_ARGUMENT",QStringLiteral("仅接受已授权的 REA 检查参数。"));
            return true;
        }
        auto job=std::make_shared<Request>();
        job->scope={grants.value(token),key,token,message.value("leaseId").toString(),message.value("threadId").toString()};
        job->id=id;
        job->args=message.value("args").toObject();
        peer.active.insert(id);
        dispatcher.submit(std::move(job));
        return true;
    }

public:
    explicit Service(int capacity) : dispatcher(capacity) {
        dispatcher.finish=[this](const Request& job,const auto& result){ finished(job,result); };
        dispatcher.running=[this](const Request& job){ send(job.scope.peer,{{"id",job.id},{"phase","running"}}); };
        connect(&listener,&QLocalServer::newConnection,this,[this]{ accept(); });
    }

    // Only the launching desktop has the inherited control stream. Neither
    // endpoint, authorization, root nor private data path is a process option.
    void owner(const Json& message) {
        const auto op=message.value("op").toString(), id=message.value("id").toString();
        const auto token=message.value("grant").toString(), project=message.value("project").toString();
        if (!initialized && op=="init") {
            auto* app=QCoreApplication::instance();
            const auto data=message.value("data").toString();
            if (!QDir::isAbsolutePath(data)) return;
            app->setProperty("agentapp.reaRoot",message.value("runtime").toString());
            app->setProperty("agentapp.toolTrace",message.value("trace").toBool());
            ToolProcess::hostSettings(app);
            dispatcher.configure(data);
            listener.setSocketOptions(QLocalServer::UserAccessOption);
            listener.setMaxPendingConnections(MaxPeers);
            listener.listen("AgentApp-Rea-"+QUuid::createUuid().toString(QUuid::WithoutBraces));
            initialized=true;
            return;
        }
        if (op=="pause") return pause(true);
        if (op=="resume") return pause(false);
        if (op=="revoke") {
            if (grants.remove(token)) {
                dispatcher.cancel([&](const Scope& scope,const QString&){return scope.grant==token;},true);
                for (const auto& peer : std::as_const(peers))
                    if (peer.grant==token) peer.socket->disconnectFromServer();
            }
            return;
        }
        if (op=="forget") {
            dispatcher.cancel([&](const Scope& scope,const QString&){return !scope.peer && scope.project.id==project;},true);
            return;
        }
        if (!identifier(id)) return;
        if (op=="cancel") {
            dispatcher.cancel([&](const Scope& scope,const QString& other){return !scope.peer && other==id;});
            return;
        }
        Project identity{project,message.value("root").toString(),message.value("drive").toString()};
        if (!initialized || paused || !identity.valid())
            return error(0,id,"INVALID_WORKSPACE",QStringLiteral("无法核实项目根目录。"));
        if (op=="resolve") {
            if (!listener.isListening() || token.size()!=72 || grants.contains(token) || grants.size()>=512)
                return error(0,id,"REA_UNAVAILABLE",QStringLiteral("未能建立私有 REA 授权。"));
            grants.insert(token,identity);
            return control(frame(id,{{"ok",true},{"pipe",listener.fullServerName()}},true));
        }
        if (op!="preview" || !message.value("args").isObject())
            return error(0,id,"INVALID_ARGUMENT",QStringLiteral("无效的 REA 预览请求。"));
        auto job=std::make_shared<Request>();
        job->id=id;
        job->scope={identity,0,{},{},message.value("session").toString()};
        job->args=message.value("args").toObject();
        dispatcher.submit(std::move(job));
    }
};
} // namespace ReaService

int main(int argc,char** argv) {
    using namespace ReaService;
    if (argc!=1) return 2;
#ifdef Q_OS_WIN
    if (GetFileType(GetStdHandle(STD_INPUT_HANDLE))!=FILE_TYPE_PIPE ||
        GetFileType(GetStdHandle(STD_OUTPUT_HANDLE))!=FILE_TYPE_PIPE) return 2;
    _setmode(_fileno(stdin),_O_BINARY);
    _setmode(_fileno(stdout),_O_BINARY);
#endif
    QCoreApplication app(argc,argv);
    const auto capacity=Capacity::current();
    if (!contain(capacity.limit)) return 3;
    Service service(capacity.limit);
    QSemaphore pending(64);
    std::thread owner([&] {
        QByteArray buffer(MaxFrame+2,Qt::Uninitialized);
        while (std::fgets(buffer.data(),int(buffer.size()),stdin)) {
            const auto bytes=QByteArrayView(buffer.constData());
            if (!bytes.endsWith('\n') || bytes.size()>MaxFrame) break;
            const auto message=QJsonDocument::fromJson(bytes.toByteArray()).object();
            if (message.isEmpty()) break;
            pending.acquire();
            QMetaObject::invokeMethod(&service,[&service,&pending,message] {
                service.owner(message);
                pending.release();
            },Qt::QueuedConnection);
        }
        QMetaObject::invokeMethod(&app,&QCoreApplication::quit,Qt::QueuedConnection);
    });
    const int code=app.exec();
    owner.join();
    return code;
}

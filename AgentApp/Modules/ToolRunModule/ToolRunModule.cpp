#include "ToolRunModule.h"
#include "IProjectModule.h"
#include "ReaDefinition.h"
#include "../Shared/ManagedProcess.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/ReaRuntime.h"

#include <QCoreApplication>
#include <QtConcurrent/QtConcurrentRun>
#include <QThreadPool>
#include <utility>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QJsonDocument>
#include <QUuid>
#include <algorithm>
#ifdef Q_OS_WIN
#include <fcntl.h>
#else
#include <sys/stat.h>
#endif

namespace {
using Cancel = std::shared_ptr<std::atomic_bool>;

QString uniqueId() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }

bool sameProject(const AgentProject& a, const AgentProject& b) {
    return a.id == b.id && a.path == b.path && a.rootDriveIdentity == b.rootDriveIdentity;
}

QJsonObject failure(const QString& code, const QString& message) {
    return {{"ok",false},{"code",code},{"message",message}};
}

QJsonObject unavailable() {
    return failure("REA_UNAVAILABLE", QStringLiteral("无法核实或连接随应用部署的 REA 服务，请检查本地安装。"));
}

QJsonObject invalidProject() {
    return failure("INVALID_WORKSPACE", QStringLiteral("项目目录或授权已变化，请重新打开项目。"));
}

QJsonObject stopped() {
    return failure("CANCELLED", QStringLiteral("本次 REA 静态分析已取消。"));
}

QByteArray encode(const QJsonObject& value) {
    return QJsonDocument(value).toJson(QJsonDocument::Compact);
}

// Only the companion from this build may receive the private control stream.
// Pin the exact executable across verification and launch, never search PATH.
struct ServiceImage {
    const QString root = QFileInfo(QCoreApplication::applicationDirPath()).canonicalFilePath();
    ProjectFileAccess::Directory directory{root};
    QString path;
    QFile file;
    bool open(const QByteArray& digest) {
        if (digest.size()!=64 || root.isEmpty() || root.startsWith("//") || directory.resolved!=root) return false;
#ifdef Q_OS_WIN
        path=ProjectFileAccess::resolve(root,"AgentReaService.exe");
#else
        path=ProjectFileAccess::resolve(root,"AgentReaService");
#endif
        if (path.isEmpty() || !QFileInfo(path).isExecutable()) return false;
#ifdef Q_OS_WIN
        // Opening a descriptor with QFile clears the QFile name. Compare
        // the final handle against the pinned launch path, never that name.
        const auto name = ProjectFileAccess::nativeFileName(path);
        const auto h = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ,
                                   FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h==INVALID_HANDLE_VALUE) return false;
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY|_O_BINARY);
        if (fd<0) { CloseHandle(h); return false; }
        if (!file.open(fd,QIODevice::ReadOnly,QFileDevice::AutoCloseHandle)) { _close(fd); return false; }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(h,&info) || info.nNumberOfLinks!=1 ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) ||
            ProjectFileAccess::handlePath(h)!=path) return false;
#else
        file.setFileName(path);
        struct stat info{};
        if (!file.open(QIODevice::ReadOnly) || fstat(file.handle(),&info) ||
            !S_ISREG(info.st_mode) || info.st_nlink!=1) return false;
#endif
        QCryptographicHash hash(QCryptographicHash::Sha256);
        return file.size()>0 && file.size()<=64*1024*1024 && hash.addData(&file) &&
               file.error()==QFileDevice::NoError && hash.result().toHex()==digest &&
               ProjectFileAccess::openedWithin(root,file);
    }
};
}

struct ToolRunModule::Client {
    struct Pending {
        AgentProject project;
        QString grant;
        Cancel cancel;
        Completion preview;
        ServiceCompletion resolve;
        ReaRuntime::Runtime runtime;
        QDeadlineTimer deadline{60000,Qt::PreciseTimer};
        bool cancelled=false;
        bool revoked=false;
    };

    IProjectModule* projects = nullptr;
    quint64 subscription = 0;
    std::unique_ptr<ServiceImage> image;
    ManagedProcess::Writer service;
    QHash<QString,Pending> requests;
    QHash<QString,AgentProject> grants;
    struct Verification {
        Pending pending;
        QFuture<ReaRuntime::Runtime> result;
    };
    ReaRuntime::Verifier runtimeVerifier;
    QThreadPool verifier;
    QList<std::shared_ptr<Verification>> verifying;
    bool broken=false;
    bool paused=false;
    QList<AgentProject> knownProjects;

    bool check(const AgentProject& project) const {
        QString error;
        AgentProject found;
        return projects && projects->ProjectsReady() && !project.id.isEmpty() &&
               projects->CheckProjectRoot(project.id,found,error) && sameProject(project,found);
    }

    bool write(const QJsonObject& value) {
        auto& child=service.process();
        const auto bytes=encode(value)+'\n';
        if (broken || child.state()==QProcess::NotRunning || bytes.size()>256*1024 ||
            child.bytesToWrite()>4*1024*1024 || child.write(bytes)!=bytes.size()) {
            broken=true;
            return false;
        }
        return true;
    }

    bool start() {
        auto& child=service.process();
        if (image) return !broken && child.state()!=QProcess::NotRunning;
        const auto* app=QCoreApplication::instance();
        auto pin=std::make_unique<ServiceImage>();
        if (broken || !pin->open(app->property("agentapp.reaServiceSha256").toByteArray()) ||
            !ManagedProcess::prepare(child)) return false;

        QProcessEnvironment env;
        env.insert("PATH",QDir::toNativeSeparators(pin->root));
#ifdef Q_OS_WIN
        wchar_t windows[MAX_PATH+1]{};
        const auto length=GetWindowsDirectoryW(windows,MAX_PATH+1);
        if (!length || length>MAX_PATH) return false;
        env.insert("SystemRoot",QString::fromWCharArray(windows));
        child.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* args) {
            args->flags|=CREATE_NO_WINDOW;
        });
#endif
        child.setProcessEnvironment(env);
        child.setWorkingDirectory(pin->root);
        const bool trace=app->property("agentapp.toolTrace").toBool();
        if (trace) child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        else child.setStandardErrorFile(QProcess::nullDevice());
        image=std::move(pin);
        child.start(image->path,QStringList{});
        return write({{"op","init"},{"data",projects->DataDirectory()},
                      {"runtime",app->property("agentapp.reaRoot").toString()},{"trace",trace}});
    }

    void revoke(const QString& token) {
        if (grants.remove(token)) write({{"op","revoke"},{"grant",token}});
    }

    void invalidate() {
        if (!projects->ProjectsReady()) {
            if (!paused) {
                paused=true;
                if (image) write({{"op","pause"}});
                for (auto& entry : requests) entry.revoked=true;
                for (const auto& task : verifying) task->pending.revoked=true;
            }
            return;
        }
        const auto list=projects->Projects();
        if (!paused && list==knownProjects) return;
        knownProjects=list;
        const auto missing=[&](const AgentProject& project) {
            return (paused && !check(project)) || std::none_of(list.cbegin(),list.cend(),[&](const auto& current) {
                return sameProject(project,current);
            });
        };
        for (const auto& key : grants.keys()) if (missing(grants.value(key))) revoke(key);
        for (auto& entry : requests) if (missing(entry.project)) entry.revoked=true;
        for (const auto& task : verifying)
            if (missing(task->pending.project)) task->pending.revoked=true;
        for (const auto& project : previews.keys()) {
            if (missing(previews.value(project))) {
                if (image) write({{"op","forget"},{"project",project}});
                previews.remove(project);
            }
        }
        if (paused && image) write({{"op","resume"}});
        paused=false;
    }

    // An inactive but still registered project remains authorized. Retire its
    // preview snapshots on removal even if no request is currently in flight.
    QHash<QString,AgentProject> previews;

    void finish(Pending entry,QJsonObject result) {
        const bool authorized=!entry.revoked && check(entry.project);
        if (result.value("code")!="PROCESS_STOP_FAILED") {
            if (entry.cancel && entry.cancel->load()) result=stopped();
            else if (!authorized) result=invalidProject();
        }
        if (entry.resolve) {
            const auto& rt=entry.runtime;
            const bool verified=authorized && rt.current();
            const auto pipe=result.value("pipe").toString();
            if (verified && result.value("ok").toBool() && !pipe.isEmpty()) {
                grants.insert(entry.grant,entry.project);
                entry.resolve(rt.node,rt.package,pipe,entry.grant);
            } else {
                if (image && !broken && !entry.grant.isEmpty()) write({{"op","revoke"},{"grant",entry.grant}});
                if (verified) entry.resolve(rt.node,rt.package,{},{});
                else entry.resolve({},{},{},{});
            }
        } else {
            entry.preview(result.value("ok").toBool(),QString::fromUtf8(encode(result)));
        }
    }

    void resolve(const QString& projectId,ServiceCompletion done) {
        auto task=std::make_shared<Verification>();
        auto& entry=task->pending;
        QString error;
        if (projectId.isEmpty() || !projects || !projects->ProjectsReady() || verifying.size()>=128 ||
            !projects->CheckProjectRoot(projectId,entry.project,error) || entry.project.id!=projectId ||
            entry.project.path.isEmpty()) return done({},{},{},{});
        entry.resolve=std::move(done);
        const auto root=QCoreApplication::instance()->property("agentapp.reaRoot").toString();
        const bool trace=QCoreApplication::instance()->property("agentapp.toolTrace").toBool();
        task->result=QtConcurrent::run(&verifier,[this,path=entry.project.path,root,trace] {
            const auto engine=runtimeVerifier.runtime(path,root,trace);
            const auto names=ReaRuntime::verifiedCatalog(engine).value("toolFamilies").toObject();
            for (const auto& name : ReaGuidance::tools())
                if (!names.contains(name.toString())) return ReaRuntime::Runtime{};
            return engine;
        });
        verifying.append(task);
    }

    void submit(const QString& projectId,Pending entry,QJsonObject message) {
        QString error;
        if (entry.resolve) {
            if (entry.revoked || !check(entry.project) || !entry.runtime.current())
                return finish(std::move(entry),invalidProject());
        } else if (projectId.isEmpty() || !projects || !projects->ProjectsReady() ||
                   !projects->CheckProjectRoot(projectId,entry.project,error) ||
                   entry.project.id!=projectId || entry.project.path.isEmpty())
            return finish(std::move(entry),invalidProject());
        if (entry.cancel && entry.cancel->load()) return finish(std::move(entry),stopped());
        if (requests.size()>=128 || encode(message).size()>192*1024)
            return finish(std::move(entry),failure("REA_INPUT_LIMIT",QStringLiteral("请求过多或参数超过上限。")));
        if (!start()) return finish(std::move(entry),unavailable());
        const auto id=uniqueId();
        if (entry.resolve) {
            entry.grant=uniqueId()+uniqueId();
            message["grant"]=entry.grant;
        } else previews.insert(projectId,entry.project);
        message["id"]=id;
        message["project"]=projectId;
        message["root"]=entry.project.path;
        message["drive"]=entry.project.rootDriveIdentity;
        if (!write(message)) return finish(std::move(entry),unavailable());
        requests.insert(id,std::move(entry));
    }

    void update() {
        invalidate();
        const auto tasks=verifying;
        for (const auto& task : tasks) {
            if (!task->result.isFinished() || !verifying.removeOne(task)) continue;
            auto& entry=task->pending;
            entry.runtime=task->result.result();
            const auto id=entry.project.id;
            submit(id,std::move(entry),{{"op","resolve"}});
        }
        if (!image) return;
        auto& child=service.process();
        while (!broken && child.canReadLine()) {
            const auto reply=QJsonDocument::fromJson(child.readLine(2*1024*1024)).object();
            const auto id=reply.value("id").toString();
            const auto result=reply.value("result").toObject();
            if (id.isEmpty() || !result.value("ok").isBool() || result.value("ok")!=reply.value("ok")) {
                broken=true;
                break;
            }
            // A timed out request may have a late terminal message. Never
            // confuse it with a different grant or restart the shared service.
            if (requests.contains(id)) finish(requests.take(id),result);
        }
        for (const auto& id : requests.keys()) {
            auto it=requests.find(id);
            if (it==requests.end()) continue;
            auto& entry=it.value();
            const bool expired=entry.deadline.hasExpired();
            if (!entry.cancelled && (expired || entry.revoked || (entry.cancel && entry.cancel->load()))) {
                entry.cancelled=true;
                write({{"op","cancel"},{"id",id}});
            }
            if (expired) finish(requests.take(id),failure("REA_TIMEOUT",QStringLiteral("本次 REA 请求已超时。")));
        }
        if (!broken && child.bytesAvailable()<2*1024*1024 && child.state()!=QProcess::NotRunning) return;
        // No replay. An independent future request can open a fresh service.
        close();
        const auto pending=std::exchange(requests,{});
        for (const auto& item : pending) finish(item,unavailable());
    }

    void close() {
        grants.clear();
        previews.clear();
        if (!image) return;
        broken=!ManagedProcess::finish(service.process(),"REA",2000,3500);
        image.reset();
    }
};

bool ToolRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    client_=std::make_shared<Client>();
    client_->verifier.setMaxThreadCount(1);
    return AgentGetModule(api,client_->projects,ProjectModule)!=nullptr;
}

bool ToolRunModule::Launch(AgentApp::AgentModuleApi*) {
    client_->subscription=client_->projects->Subscribe([this] { client_->invalidate(); });
    return true;
}

QJsonObject ToolRunModule::Definition() const { return ReaInspect::Definition(); }

void ToolRunModule::ResolveReaService(const QString& projectId,ServiceCompletion done) {
    if (!done) return;
    if (!client_) return done({},{},{},{});
    client_->resolve(projectId,std::move(done));
}

void ToolRunModule::RevokeReaService(const QString& grant) {
    if (client_) client_->revoke(grant);
}

bool ToolRunModule::ReaServiceActive(const QString& grant) const {
    if (!client_ || !client_->image || client_->broken || client_->service.process().state()!=QProcess::Running ||
        !client_->projects->ProjectsReady() || !client_->grants.contains(grant)) return false;
    const auto project=client_->grants.value(grant);
    const auto list=client_->projects->Projects();
    return std::any_of(list.cbegin(),list.cend(),[&](const AgentProject& row){ return sameProject(project,row); });
}

void ToolRunModule::InspectLocal(const QString& projectId,const QJsonObject& args,Cancel cancelled,
                                 Completion done,const QString& sessionId) {
    if (!done) return;
    if (!client_) return done(false,QString::fromUtf8(encode(unavailable())));
    Client::Pending entry;
    entry.cancel=std::move(cancelled);
    entry.preview=std::move(done);
    client_->submit(projectId,std::move(entry),{{"op","preview"},{"args",args},{"session",sessionId}});
}

void ToolRunModule::Update(AgentApp::AgentModuleApi*) { if (client_) client_->update(); }

void ToolRunModule::Release(AgentApp::AgentModuleApi*) {
    if (!client_) return;
    if (client_->projects && client_->subscription) client_->projects->Unsubscribe(client_->subscription);
    client_->verifier.clear();
    client_->verifier.waitForDone();
    client_->close();
    client_.reset();
}

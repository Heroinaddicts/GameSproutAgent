#include "CodexAdapterModule.h"
#include "IProjectModule.h"
#include "IToolRunModule.h"
#include "NativeRpcData.h"
#include "../Shared/NativePermissions.h"
#include "../Shared/NativeProvider.h"
#include "../Shared/ReaGuidance.h"
#include "../Shared/ReaRuntime.h"
#include "../../Launcher/AgentSkills.h"
#include "CodexExecutable.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QTimer>
#include <QVariant>
#include <utility>

namespace {
bool nativeEnvironment(const QString& home, bool fixture, QProcessEnvironment& env) {
    if (fixture) {
        const auto inherited = QProcessEnvironment::systemEnvironment();
        for (const auto& key : {"AGENT_PROTOCOL_PYTHON","AGENT_PROTOCOL_SCRIPT","AGENT_FIXTURE_ROOT","AGENT_PROTOCOL_ROOT"})
            if (inherited.contains(key)) env.insert(key,inherited.value(key));
    }
    const auto directory = QDir::toNativeSeparators(home);
    const auto temp = QDir(home).absoluteFilePath(".tmp");
    if (!QDir().mkpath(temp) || ProjectFileAccess::isLink(QFileInfo(temp))) return false;
    for (const auto& key : {"TEMP","TMP","TMPDIR"}) env.insert(key,QDir::toNativeSeparators(temp));
    env.insert("CODEX_HOME",directory);
    env.insert("HOME",directory);
#ifdef Q_OS_WIN
    wchar_t buffer[MAX_PATH + 1]{};
    const auto size = GetSystemDirectoryW(buffer, MAX_PATH + 1);
    if (!size || size > MAX_PATH) return false;
    const auto system = QString::fromWCharArray(buffer,int(size));
    const auto windows = QDir::toNativeSeparators(QFileInfo(system).absolutePath());
    env.insert("USERPROFILE",directory);
    env.insert("APPDATA",directory);
    env.insert("LOCALAPPDATA",directory);
    env.insert("SystemRoot",windows);
    env.insert("SystemDrive",windows.left(2));
    env.insert("WINDIR",windows);
    env.insert("ComSpec",system + "\\cmd.exe");
    env.insert("PATHEXT",".COM;.EXE;.BAT;.CMD");
    env.insert("PATH",QStringList{system,windows,system + "\\Wbem",system + "\\WindowsPowerShell\\v1.0"}.join(';'));
#else
    env.insert("PATH","/usr/bin:/bin:/usr/sbin:/sbin");
#ifdef Q_OS_MACOS
    env.insert("SHELL","/bin/zsh");
    env.insert("ZDOTDIR","/var/empty");
#endif
#endif
    return true;
}

using NativePermissions::sameDirectory;

bool assignedRoot(const IProjectModule& projects, const QString& project, const QString& cwd) {
    if (!projects.ProjectsReady()) return false;
    for (const auto& row : projects.Projects())
        if (row.id == project) return sameDirectory(row.path,cwd);
    return false;
}

QJsonObject mcpSnapshot(const QString& thread, const QString& status, const QJsonArray& tools = {}) {
    QString message;
    if (status == "unknown") message = QStringLiteral("尚未核对当前会话的 REA 资料服务。");
    else if (status == "unregistered") message = QStringLiteral("当前会话未注册 REA 资料服务。");
    else if (status == "disconnected") message = QStringLiteral("Codex 连接已断开。");
    else if (status == "starting") message = QStringLiteral("正在核对 REA 资料工具。");
    else if (status == "cancelled") message = QStringLiteral("REA 资料服务启动已取消。");
    else if (status == "failed") message = QStringLiteral("无法确认完整的 REA 资料工具清单，请检查配套运行包。");
    else if (status == "ready") message = QStringLiteral("REA 资料服务已就绪。");
    return {{"threadId",thread},{"status",status},{"tools",tools},{"message",message}};
}

QJsonObject reaGuidanceServer(const QString& node, const QString& directory) {
    const auto& guidanceTools = ReaGuidance::tools();
    if (guidanceTools.isEmpty() || node.isEmpty() || directory.isEmpty()) return {};

    // Give the documentation server a read-only view of its own package.
    // REA probes user settings at startup. Use an absent path inside that
    // view so it cannot discover the client's settings or a project's files.
    const QDir package(directory);
    const QFileInfo home(package.filePath(".agentapp-no-config"));
    if (home.exists() || ProjectFileAccess::isLink(home)) return {};
    QJsonObject env{{"PATH",QDir::toNativeSeparators(QFileInfo(node).absolutePath())}};
    for (const auto* key : {"HOME","USERPROFILE","LOCALAPPDATA","APPDATA","XDG_CONFIG_HOME",
                            "XDG_CACHE_HOME","TEMP","TMP","TMPDIR"})
        env.insert(key,QDir::toNativeSeparators(home.filePath()));
    const auto cwd = QDir::toNativeSeparators(directory);
    const QJsonArray args{"--permission",QStringLiteral("--allow-fs-read=") + cwd,
                          "--no-addons","--no-global-search-paths","--disallow-code-generation-from-strings",
                          "--max-old-space-size=192",QDir::toNativeSeparators(package.filePath(ReaRuntime::Pins::Script)),"mcp"};
    // Codex enforces enabled_tools on both model and direct MCP calls.
    return {{"command",QDir::toNativeSeparators(node)},{"args",args},{"cwd",cwd},
            {"env",env},{"env_vars",QJsonArray{}},{"enabled",true},{"required",false},{"enabled_tools",guidanceTools}};
}

} // namespace

bool CodexAdapterModule::Initialize(AgentApp::AgentModuleApi* api) {
    projects_ = api->GetAgentModule<IProjectModule>("ProjectModule");
    models_ = dynamic_cast<IModelSettings*>(projects_);
    tools_ = api->GetAgentModule<IToolRunModule>("ToolRunModule");
    return projects_ && models_ && tools_;
}

bool CodexAdapterModule::Launch(AgentApp::AgentModuleApi*) {
    transport_ = std::make_unique<CodexTransport>(
        [this] { Handshake(); },
        [this](const QJsonObject& message) { Receive(message); },
        [this](int code, QString fault) {
            if (!error_.isEmpty()) fault = error_;
            if (fault.isEmpty()) fault = QStringLiteral("Codex 连接已断开（退出码 %1）。").arg(code);
            const bool restart = std::exchange(reconnecting_,false);
            Disconnected(std::move(fault));
            if (restart) Reconnect();
        });
    Reconnect();
    return true;
}

void CodexAdapterModule::Reconnect() {
    if (!transport_) return;
    if (transport_->Active()) {
        if (ready_) {
            ready_ = false;
            reconnecting_ = true;
            error_ = QStringLiteral("正在重新连接 Codex。");
            transport_->Kill();
        }
        return;
    }
    error_.clear();
    const auto application = QCoreApplication::applicationDirPath();
    const auto* app = QCoreApplication::instance();
    QString program;
#ifndef AGENTAPP_MAC_BUNDLE
    program = QDir::fromNativeSeparators(app->property("agentapp.codexProgram").toString());
#endif
    std::optional<CodexTransport::Runtime> runtime;
    const auto bundled = CodexExecutable::bundledPath(application);
    if (program.isEmpty() || QDir::cleanPath(program) == bundled || QFileInfo(program) == QFileInfo(bundled)) {
        program = CodexExecutable::resolve(application);
        runtime.emplace(CodexTransport::Runtime{application,app->property("agentapp.codexManifestSha256").toByteArray()});
    }
    if (!QDir::isAbsolutePath(program) || !QFileInfo(program).isFile() || !QFileInfo(program).isExecutable())
        return Disconnected(QStringLiteral("未找到可执行的 Codex 配套程序，请重新部署应用同级的 codex-runtime 目录。"));

    const auto data = projects_->DataDirectory();
    const auto home = QDir(data).absoluteFilePath("codex");
    if (!QDir::isAbsolutePath(data) || !QDir().mkpath(home) || ProjectFileAccess::isLink(QFileInfo(home)))
        return Disconnected(QStringLiteral("无法建立 Codex 专用数据目录。"));
    QProcessEnvironment env;
    if (!nativeEnvironment(home,!runtime,env))
        return Disconnected(QStringLiteral("无法确定系统程序目录或建立专用临时目录，未启动 Codex。"));

    // The packaged CLI starts a Git/HTTP marketplace sync whenever plugins
    // are enabled. Its app-server subcommand has no sync-only opt-out.
    QStringList args{"-c","features.multi_agent_v2.enabled=true","-c","features.multi_agent_v2_dynamic_tools=true",
                     "-c","agents.enabled=true","-c","features.agent_message_board=true",
                     "-c","features.plugins=false","-c","check_for_update_on_startup=false",
                     "-c","analytics.enabled=false"};
#ifdef Q_OS_WIN
    // Enable the native restricted-token backend. The thread and turn still
    // select their own policies, including later switches to workspace-write.
    args << "-c" << "windows.sandbox=\"unelevated\"";
#endif
    args << "app-server" << "--listen" << "stdio://";
#ifdef Q_OS_MACOS
    if (runtime) args << "--gamesprout-managed-session";
#endif
    transport_->Start(program,args,home,env,runtime);
}

void CodexAdapterModule::Handshake() {
    handshakeId_ = nextId_ + 1;
    QTimer::singleShot(30000,transport_.get(),[this,id=handshakeId_] {
        if (handshakeId_ == id) {
            error_ = QStringLiteral("Codex 初始化超时，请检查运行包后重新连接。");
            transport_->Kill();
        }
    });
    // File changes and approvals use item notifications. No view consumes
    // the additional unified diff for the entire turn.
    Send("initialize",{{"clientInfo",QJsonObject{{"name","gamesprout_agent"},{"version","1.0"}}},
                       {"capabilities",QJsonObject{{"experimentalApi",true},{"requiredHumanApproval",true},
                                                  {"optOutNotificationMethods",QJsonArray{"turn/diff/updated"}}}}},
         [this](QJsonObject,QString error) {
             if (!transport_ || !transport_->Active() || !error_.isEmpty()) return;
             if (!error.isEmpty()) {
                 error_ = std::move(error);
                 transport_->Kill();
                 return;
             }
             transport_->Write({{"method","initialized"}});
             QJsonObject roots;
             if (!AgentSkills::parameters(roots,error)) {
                 error_ = std::move(error);
                 transport_->Kill();
                 return;
             }
             // Extra roots belong to this app-server process. Do not let the
             // first skills/list race registration, including after reconnect.
             Send("skills/extraRoots/set",std::move(roots),[this](QJsonObject,QString failure) {
                 if (!handshakeId_ || !transport_ || !transport_->Active() || !error_.isEmpty()) return;
                 handshakeId_ = 0;
                 if (!failure.isEmpty()) {
                     error_ = std::move(failure);
                     transport_->Kill();
                     return;
                 }
                 ready_ = true;
                 Notify("client/ready",{});
             });
         });
}

void CodexAdapterModule::Disconnected(QString reason) {
    handshakeId_ = 0;
    ready_ = false;
    error_ = reason;
    bindings_.clear();
    for (const auto& request : std::as_const(incoming_))
        if (request.cancelled) request.cancelled->store(true);
    incoming_.clear();
    auto resolving = std::exchange(resolving_,{});
    auto replies = std::exchange(pending_,{});
    for (auto& reply : resolving)
        if (reply) reply({},reason);
    for (auto& pending : replies)
        if (pending.reply) pending.reply({},reason);
    Notify("client/disconnected",{{"message",reason}});
}

void CodexAdapterModule::Release(AgentApp::AgentModuleApi*) noexcept {
    listeners_.clear();
    transport_.reset();
    Disconnected(QStringLiteral("Codex 连接已关闭。"));
}

quint64 CodexAdapterModule::Subscribe(Listener listener) {
    if (!listener) return 0;
    listeners_.insert(++nextSubscription_,std::move(listener));
    return nextSubscription_;
}

void CodexAdapterModule::Unsubscribe(quint64 subscription) {
    listeners_.remove(subscription);
}

void CodexAdapterModule::Notify(const QString& method, const QJsonObject& params, QJsonValue id) {
    const auto keys = listeners_.keys();
    for (const auto key : keys)
        if (const auto listener = listeners_.value(key)) listener(method,params,id);
}

QJsonObject CodexAdapterModule::McpStatus(const QString& thread) const {
    if (!ready_) return mcpSnapshot(thread,"disconnected");
    const auto it = bindings_.constFind(thread);
    if (it == bindings_.cend() || !it->subscribed() || it->project.isEmpty() || !projects_->ProjectsReady() ||
        it->project != projects_->ActiveProjectId() || it->mcpStatus.isEmpty())
        return mcpSnapshot(thread,"unknown");
    return it->mcpStatus;
}

void CodexAdapterModule::PublishMcp(const QString& thread, const QString& status, const QJsonArray& tools) {
    auto it = bindings_.find(thread);
    if (it == bindings_.end()) return;
    const auto next = mcpSnapshot(thread,status,tools);
    if (it->mcpStatus == next) return;
    it->mcpStatus = next;
    if (projects_->ProjectsReady() && it->project == projects_->ActiveProjectId()) Notify("client/mcpStatus",next);
}

void CodexAdapterModule::McpStartup(const QString& thread, const QString& status) {
    auto it = bindings_.find(thread);
    if (it == bindings_.end() || !it->subscribed() || it->project.isEmpty()) return;
    it->mcpQuery.reset();
    if (!it->pendingSandbox.isEmpty()) return PublishMcp(thread,"unknown",{});
    if (!it->reaConfigured) return PublishMcp(thread,"unregistered",{});
    if (status == "failed" || status == "cancelled" || status == "starting")
        return PublishMcp(thread,status,{});

    // Startup may have completed before thread/start returned. On binding,
    // or when Codex reports ready, read this thread's actual registration.
    const auto query = std::make_shared<McpQuery>();
    it->mcpQuery = query;
    PublishMcp(thread,"starting",{});
    McpPage(thread,query,{});
}

void CodexAdapterModule::McpPage(const QString& thread, const std::shared_ptr<McpQuery>& query,
                                 const QString& cursor) {
    if (!ready_ || bindings_.value(thread).mcpQuery != query) return;
    QJsonObject params{{"threadId",thread},{"serverName","rea"},{"detail","toolsAndAuthOnly"}};
    if (!cursor.isEmpty()) params.insert("cursor",cursor);
    Send("mcpServerStatus/list",std::move(params),[this,thread,query](QJsonObject result,QString error) {
        // A newer lifecycle notification, rebind or disconnect owns the thread.
        auto it = bindings_.find(thread);
        if (!ready_ || it == bindings_.end() || it->mcpQuery != query) return;
        const auto finish = [&](const QString& state, const QJsonArray& tools = {}) {
            it->mcpQuery.reset();
            PublishMcp(thread,state,tools);
        };
        if (!error.isEmpty() || !result.value("data").isArray()) return finish("failed");
        for (const auto& value : result.value("data").toArray()) {
            const auto row = value.toObject();
            const auto environment = row.value("environmentId");
            if (row["name"].toString().isEmpty() || (!environment.isNull() && !environment.isString()))
                return finish("failed");
            if (row["name"] != "rea" || !environment.isNull()) continue;
            if (!query->server.isEmpty()) return finish("failed");
            query->server = row;
        }
        const auto next = result.value("nextCursor");
        if (!next.isNull()) {
            const auto key = next.toString();
            if (key.isEmpty() || query->cursors.contains(key)) return finish("failed");
            query->cursors.insert(key);
            return McpPage(thread,query,key);
        }
        const auto& row = query->server;
        const auto runtime = row["runtimeStatus"];
        if (row.isEmpty() || runtime == "disabled") return finish("unregistered");
        if (runtime.isNull()) return finish("unknown");
        if (runtime == "cancelled") return finish("cancelled");
        if (runtime == "starting" || runtime == "notStarted") return finish("starting");
        if (runtime != "connected" || !row["toolsError"].isNull() || !row["tools"].isObject())
            return finish("failed");
        const auto actual = row["tools"].toObject();
        const auto& guidanceTools = ReaGuidance::tools();
        QJsonArray names;
        for (const auto& name : guidanceTools)
            if (actual.value(name.toString()).toObject().value("name") == name) names.append(name);
        finish(names == guidanceTools && actual.size() == names.size() ? "ready" : "failed",names);
    });
}

void CodexAdapterModule::Send(const QString& method, QJsonObject params, Reply reply) {
    const auto id = ++nextId_;
    if (method == "thread/settings/update") {
        auto live = bindings_.find(params.value("threadId").toString());
        if (live != bindings_.end()) live->controlId = id;
    }
    pending_.insert(id,ClientRequest{method,std::move(reply)});
    transport_->Write({{"id",id},{"method",method},{"params",std::move(params)}});
}

void CodexAdapterModule::CheckSettings(const QString& threadId, Reply reply) {
    // SessionModule has verified a loaded idle thread and an empty native
    // queue. A warm resume can drain queued input; never initiate one here
    // automatically or supply any configuration override.
    const auto bound = bindings_.constFind(threadId);
    const auto invalid = QStringLiteral("无法确认原线程的模型和权限，请重新核对会话。");
    AgentModelProfile selected;
    QString error;
    if (bound == bindings_.cend() || !bound->controlId || bound->child || bound->project.isEmpty() ||
        bound->subscription == Binding::Subscription::Releasing ||
        bound->project != projects_->ActiveProjectId() || !assignedRoot(*projects_,bound->project,bound->cwd) ||
        (bound->changing && !bound->changing->accepted) ||
        !NativeProvider::Resolve(*models_,bound->profile,selected,error) ||
        NativeProvider::serviceStamp(selected) != bound->serviceStamp) {
        if (reply) reply({},error.isEmpty() ? invalid : error);
        return;
    }
    Send("thread/resume",{{"threadId",threadId},{"excludeTurns",true}},
         [this,threadId,id=bound->controlId,invalid,reply=std::move(reply)](QJsonObject result,QString failure) {
        auto live = bindings_.find(threadId);
        if (failure.isEmpty()) {
            const auto native = result.value("thread").toObject();
            AgentModelProfile current;
            QString reason;
            if (live == bindings_.end() || live->controlId != id || live->project.isEmpty() ||
                live->project != projects_->ActiveProjectId() || native["projectId"] != live->project ||
                native["id"] != threadId || !native["parentThreadId"].toString().isEmpty() ||
                native["status"].toObject()["type"] != "idle" ||
                !NativeProvider::Resolve(*models_,live->profile,current,reason) ||
                NativeProvider::serviceStamp(current) != live->serviceStamp ||
                !assignedRoot(*projects_,live->project,live->cwd) ||
                !sameDirectory(native["cwd"].toString(),live->cwd) ||
                !sameDirectory(result.value("cwd").toString(),live->cwd) ||
                native["modelProvider"] != live->provider || result.value("modelProvider") != live->provider) {
                failure = invalid;
            } else {
                const auto permission = NativePermissions::effectivePermission(result,live->cwd);
                const auto model = result.value("model").toString();
                if (permission.isEmpty() || model != (live->changing ? live->changing->model : live->model) ||
                    (live->changing && permission != live->changing->permission) ||
                    (!live->subscribed() && (permission != live->permission ||
                        native["canAcceptDirectInput"] != QJsonValue(true))) ||
                    (!live->changing && NativePermissions::isCustom(permission) && permission != live->permission) ||
                    (!live->pendingSandbox.isEmpty() && permission != live->pendingSandbox)) {
                    failure = invalid;
                    if (live->changing && NativePermissions::isCustom(live->changing->permission))
                        Unassign(threadId);
                } else if (live->changing) {
                    live->changing->observed = true;
                    live->confirmSettings();
                } else if (!live->subscribed()) {
                    live->subscription = Binding::Subscription::Active;
                    McpStartup(threadId,{});
                } else {
                    live->permission = permission;
                }
            }
        }
        if (reply) reply(failure.isEmpty() ? result : QJsonObject{},failure);
    });
}

void CodexAdapterModule::Request(const QString& method, QJsonObject params, Reply reply) {
    const auto reject = [&reply](const QString& reason) { if (reply) reply({},reason); };
    if (!ready_) return reject(error_.isEmpty() ? QStringLiteral("Codex 尚未连接。") : error_);
    const auto threadId = params.value("threadId").toString();
    if (params.contains("approvalsReviewer") && params.value("approvalsReviewer") != "user")
        return reject(QStringLiteral("客户端不能主动指定自动审核。"));
    if (method == "thread/resume" && !threadId.isEmpty() && params.size() == 2 &&
        params.value("excludeTurns") == QJsonValue(true))
        return CheckSettings(threadId,std::move(reply));
    const bool opening = method == "thread/start" || method == "thread/resume" || method == "thread/fork";
    if (!opening && !params.contains("permissions"))
        return Dispatch(method,std::move(params),std::move(reply));
    QByteArray modelStamp;
    if (opening) {
        AgentModelProfile selected;
        QString error;
        if (!NativeProvider::Resolve(*models_,params.value("_profileId").toString(),selected,error))
            return reject(error);
        modelStamp = NativeProvider::modelStamp(selected);
        if (!params.contains("permissions"))
            return PrepareThread(method,std::move(params),std::move(reply),modelStamp);
    }

    // Named profiles belong to the effective project catalog. Check a fresh
    // list for this operation, including every page, never a UI-supplied flag.
    const bool settings = method == "thread/settings/update";
    const auto bound = bindings_.value(threadId);
    const auto project = settings ? bound.project : params.value("_projectId").toString();
    const auto cwd = settings ? bound.cwd : params.value("cwd").toString();
    const auto id = params.value("permissions").toString();
    const auto denied = QStringLiteral("该权限配置未获当前项目允许，或项目与会话已变化。请刷新后重新选择。");
    if (!NativePermissions::customId(id) || params.contains("sandbox") || params.contains("sandboxPolicy") ||
        params.value("approvalPolicy") != "on-request" || project.isEmpty() ||
        projects_->ActiveProjectId() != project || !assignedRoot(*projects_,project,cwd) ||
        (!opening && (!settings || params.size() != 3 || !bound.subscribed() || bound.child ||
                      bound.changing || !bound.pendingSandbox.isEmpty())))
        return reject(denied);
    NativeRpcData::checkProfile([this](const QString& rpc,QJsonObject args,Reply done) {
        Send(rpc,std::move(args),std::move(done));
    }, cwd,id,
    [this,method,project,cwd,threadId,stamp=bound.controlId,modelStamp,denied,
     wasBound=bindings_.contains(threadId),params=std::move(params),reply=std::move(reply)]
    (QJsonObject result,QString error) mutable {
        if (!error.isEmpty() && result.isEmpty()) {
            if (reply) reply({},error);
            return;
        }
        const auto live = bindings_.constFind(threadId);
        const bool current = ready_ && projects_->ActiveProjectId() == project && assignedRoot(*projects_,project,cwd) &&
            (wasBound == (live != bindings_.cend())) && (!wasBound || (live->project == project &&
                live->controlId == stamp && !live->child && !live->changing && sameDirectory(live->cwd,cwd)));
        if (current && error.isEmpty())
            return PrepareThread(method,std::move(params),std::move(reply),modelStamp);
        if (reply && current && !result.isEmpty() && method == "thread/resume" && !threadId.isEmpty()) {
            AgentProject verified;
            AgentModelProfile selected;
            QString reason;
            if (projects_->CheckProjectRoot(project,verified,reason) && verified.id == project &&
                sameDirectory(verified.path,cwd) &&
                NativeProvider::Resolve(*models_,params.value("_profileId").toString(),selected,reason) &&
                NativeProvider::modelStamp(selected) == modelStamp &&
                (!wasBound || (live->stamp == modelStamp && live->subscription != Binding::Subscription::Releasing &&
                    live->permission == NativePermissions::profilePermission(params.value("permissions").toString())))) {
                if (wasBound) Unassign(threadId);
                return reply(result,error);
            }
        }
        if (reply) reply({},current && !error.isEmpty() ? error : denied);
    });
}

void CodexAdapterModule::PrepareThread(const QString& method, QJsonObject params, Reply reply,const QByteArray& stamp) {
    if (method == "thread/settings/update")
        return Dispatch(method,std::move(params),std::move(reply));
    const auto project = params.value("_projectId").toString();
    const auto cwd = params.value("cwd").toString();
    if (project.isEmpty() || project != projects_->ActiveProjectId() || !assignedRoot(*projects_,project,cwd)) {
        if (reply) reply({},QStringLiteral("项目或工作目录已变化，请重新打开会话。"));
        return;
    }
    // The tool module verifies the runtime off the GUI thread. Only retain
    // a stamp here; inject credentials after project and model revalidation.
    const auto id = ++nextId_;
    resolving_.insert(id,std::move(reply));
    tools_->ResolveReaRuntime(cwd,[this,guard=QPointer<CodexTransport>(transport_.get()),id,stamp,method,params=std::move(params)]
                                 (QString node,QString package) mutable {
        if (!guard || !resolving_.contains(id)) return;
        auto reply = resolving_.take(id);
        Dispatch(method,std::move(params),std::move(reply),stamp,reaGuidanceServer(node,package));
    });
}

void CodexAdapterModule::Dispatch(const QString& method, QJsonObject params, Reply reply,
                                  const QByteArray& expectedStamp, const QJsonObject& server) {
    const auto reject = [&reply](const QString& reason) { if (reply) reply({},reason); };
    if (!ready_) return reject(error_.isEmpty() ? QStringLiteral("Codex 尚未连接。") : error_);
    const auto threadId = params.value("threadId").toString();
    const auto project = params.take("_projectId").toString();
    const auto profile = params.take("_profileId").toString();
    const auto changed = QStringLiteral("模型服务设置已变更，请重新连接 Codex 后再继续。");
    if (method == "thread/start" || method == "thread/resume" || method == "thread/fork") {
        const bool resume = method == "thread/resume";
        const bool fork = method == "thread/fork";
        if (project.isEmpty() || ((resume || fork) && threadId.isEmpty()))
            return reject(QStringLiteral("缺少 Codex 线程所需的项目或线程标识。"));
        const auto cwd = params.value("cwd").toString();
        QString error;
        AgentProject verified;
        if (projects_->ActiveProjectId() != project || !projects_->CheckProjectRoot(project,verified,error) ||
            verified.id != project || !sameDirectory(verified.path,cwd))
            return reject(QStringLiteral("请先核对 Codex 项目与工作目录。"));
        AgentModelProfile selected;
        if (!NativeProvider::Resolve(*models_,profile,selected,error)) return reject(error);
        if (expectedStamp != NativeProvider::modelStamp(selected)) return reject(changed);
        if (!NativeProvider::Configure(selected,params,error)) return reject(error);
        const auto model = selected.model;
        const auto provider = params.value("modelProvider").toString();
        const bool named = params.contains("permissions");
        const auto sandbox = named ? NativePermissions::profilePermission(params.value("permissions").toString())
                                   : params.value("sandbox").toString();
        const auto approval = params.value("approvalPolicy");
        const bool explicitAccess = named || params.contains("sandbox") || params.contains("approvalPolicy");
        if (explicitAccess && (!NativePermissions::validPermission(sandbox) || named != NativePermissions::isCustom(sandbox) ||
            approval != NativePermissions::approval(sandbox)))
            return reject(QStringLiteral("请核对所选沙箱与审批策略。"));
        Binding binding{project,selected.id,provider,model,sandbox.isEmpty() ? QStringLiteral("read-only") : sandbox,cwd,
                        expectedStamp,
                        NativeProvider::serviceStamp(selected),{}};
        if (resume && named) {
            // A cold resume with overrides bypasses the kernel's persisted
            // profile. Keep the expected selection only for response checks.
            params.remove("permissions");
            params.remove("approvalPolicy");
        }
        if (resume || fork) {
            // The native store owns project assignment and restores the
            // dynamic tool catalog from the source history in both cases.
            params.remove("projectId");
            params.remove("dynamicTools");
            const auto prior = bindings_.constFind(threadId);
            if (prior != bindings_.cend()) {
                if (!prior->project.isEmpty() && prior->project != project)
                    return reject(QStringLiteral("该线程已绑定到其他项目。"));
                // Only a native settings notification or CheckSettings can
                // confirm an accepted change. Never probe using overrides.
                if (prior->subscription == Binding::Subscription::Releasing || prior->changing ||
                    prior->provider != provider || prior->serviceStamp != binding.serviceStamp ||
                    prior->stamp != binding.stamp) return reject(changed);
            }
            if (fork && (params.contains("path") || params.value("ephemeral").toBool() ||
                         params.value("attachToSource").toBool() || !explicitAccess || sandbox == "danger-full-access" ||
                         (prior != bindings_.cend() && (prior->project.isEmpty() || !prior->pendingSandbox.isEmpty()))))
                return reject(QStringLiteral("请先确认来源会话和分支权限。"));
        } else {
            params["projectId"] = project;
            auto definition = tools_->Definition();
            definition["type"] = "function";
            params["dynamicTools"] = QJsonArray{definition};
        }
        auto config = params.value("config").toObject();
        for (const auto& key : config.keys())
            if (key == "mcp_servers" || key.startsWith("mcp_servers."))
                return reject(QStringLiteral("MCP 服务只能由宿主配置。"));
        binding.reaConfigured = !server.isEmpty();
        if (binding.reaConfigured) {
            config.insert("mcp_servers",QJsonObject{{"rea",server}});
            params.insert("config",config);
        }
        Send(method,std::move(params),[this,binding,cwd,threadId,resume,fork,reply=std::move(reply)]
             (QJsonObject result,QString error) mutable {
            if (error.isEmpty()) {
                result.remove("_needsPermissionUpdate");
                const auto native = result.value("thread").toObject();
                const auto id = native.value("id").toString();
                const auto active = bindings_.value(id);
                if (id.isEmpty() || projects_->ActiveProjectId() != binding.project ||
                    (resume && id != threadId) || (!resume && bindings_.contains(id)) ||
                    (fork && (id == threadId || native["forkedFromId"] != threadId ||
                              native["ephemeral"].toBool() || !native["attachedToThreadId"].toString().isEmpty())) ||
                    native["projectId"] != binding.project || !native["parentThreadId"].toString().isEmpty() ||
                    !assignedRoot(*projects_,binding.project,native["cwd"].toString()) ||
                    !sameDirectory(native["cwd"].toString(),cwd) ||
                    (result.contains("cwd") && !sameDirectory(result.value("cwd").toString(),cwd)) ||
                    (!active.project.isEmpty() && active.project != binding.project))
                    error = QStringLiteral("Codex 返回的线程、项目或工作目录与请求不匹配。");
                else if (native["modelProvider"] != binding.provider || result.value("model") != binding.model ||
                         result.value("modelProvider") != binding.provider)
                    error = QStringLiteral("Codex 未确认所选模型与服务，请重新连接后再试。");
                else if (NativePermissions::effectivePermission(result,cwd) != binding.permission) {
                    if (resume && NativePermissions::canRestrict(binding.permission,result)) {
                        binding.pendingSandbox = binding.permission;
                        result.insert("_needsPermissionUpdate",true);
                    } else {
                        if (!NativePermissions::isCustom(binding.permission))
                            error = QStringLiteral("Codex 未确认所选沙箱、审批策略或审核人，未启用该会话。");
                        else if (result.value("activePermissionProfile").toObject().value("id") != binding.permission.mid(8))
                            error = QStringLiteral("原生线程的实际权限配置与所选配置不一致，请重新核对。");
                        else
                            error = QStringLiteral("无法核实该配置的项目写入范围、按需审批或审核人。该会话未启用。");
                    }
                }
                if (error.isEmpty()) {
                    bindings_.insert(id,binding);
                    McpStartup(id,{});
                }
            }
            if (resume && !error.isEmpty()) Unassign(threadId);
            if (!error.isEmpty()) result = {};
            if (reply) reply(std::move(result),std::move(error));
        });
        return;
    }
    if (method == "thread/unsubscribe") {
        auto live = bindings_.find(threadId);
        if (live == bindings_.end() || !live->subscribed() || live->child || live->changing ||
            live->project.isEmpty() || !live->pendingSandbox.isEmpty())
            return reject(QStringLiteral("当前会话尚未完成绑定，不能退订。"));
        const auto token = ++nextId_;
        live->subscription = Binding::Subscription::Releasing;
        live->controlId = token;
        live->mcpQuery.reset();
        // Unsubscribe releases the listener, not necessarily the running
        // thread. Retain its identity until a verified reattach or close.
        return Send(method,std::move(params),[this,threadId,token,reply=std::move(reply)](QJsonObject result,QString error) {
            auto current = bindings_.find(threadId);
            if (current != bindings_.end() && current->controlId == token) {
                if (error.isEmpty() && result.value("status") == "notLoaded") Forget(threadId);
                else if (error.isEmpty() && result.value("status") == "unsubscribed")
                    current->subscription = Binding::Subscription::Released;
                else Unassign(threadId);
            }
            if (reply) reply(std::move(result),std::move(error));
        });
    }
    if ((method == "mcpServer/tool/call" || method == "mcpServer/resource/read") && params.value("server") == "rea") {
        const auto binding = bindings_.constFind(threadId);
        if (binding == bindings_.cend() || !binding->subscribed() || binding->child ||
            !binding->reaConfigured || binding->project.isEmpty() ||
            !binding->pendingSandbox.isEmpty() || !projects_->ProjectsReady() ||
            binding->project != projects_->ActiveProjectId())
            return reject(QStringLiteral("当前会话的 REA 资料查询不可用，请核对配套运行包和项目。"));
    }
    if (method == "thread/messageBoard/read" || method == "hooks/list") {
        const auto selected = projects_->ActiveProjectId();
        const auto invalid = QStringLiteral("请核对当前项目与已打开的根会话。");
        if (selected.isEmpty()) return reject(invalid);
        if (method == "hooks/list" && threadId.isEmpty()) {
            const auto roots = params.value("cwds").toArray();
            if (params.size() != 1 || roots.size() != 1 || !assignedRoot(*projects_,selected,roots.first().toString()))
                return reject(invalid);
        } else {
            const auto live = bindings_.constFind(threadId);
            if (live == bindings_.cend() || !live->subscribed() || live->child || live->project != selected ||
                !assignedRoot(*projects_,selected,live->cwd)) return reject(invalid);
            if (method == "thread/messageBoard/read" &&
                (live->changing || live->permission.isEmpty() || !live->pendingSandbox.isEmpty()))
                return reject(QStringLiteral("请先核对会话的实际权限。"));
        }
        return Send(method,std::move(params),std::move(reply));
    }
    const bool setGoal = method == "thread/goal/set";
    const bool clearGoal = method == "thread/goal/clear";
    if ((setGoal || clearGoal) && (params.value("origin") != "user" || (clearGoal && params.size() != 2)))
        return reject(QStringLiteral("更改目标需要用户明确操作。"));
    const bool pauseOnly = setGoal && params.size() == 3 && params.value("status") == "paused";
    if (method == "thread/queue/delete" || pauseOnly || clearGoal) {
        // Neither withdrawal nor stopping a goal can start a turn. Keep both
        // available if the provider changed or permissions need repair.
        const auto selected = projects_->ActiveProjectId();
        const auto invalid = (clearGoal || pauseOnly)
            ? QStringLiteral("请核对当前项目和目标所属的根会话。")
            : QStringLiteral("请核对当前项目、会话及待撤回的排队消息。");
        if (!projects_->ProjectsReady() || selected.isEmpty() || threadId.isEmpty() ||
            (method == "thread/queue/delete" &&
             (params.size() != 2 || params.value("queuedSubmissionId").toString().trimmed().isEmpty())))
            return reject(invalid);
        const auto prior = bindings_.constFind(threadId);
        if (prior != bindings_.cend() && !prior->project.isEmpty()) {
            if (prior->child || prior->project != selected) return reject(invalid);
            return Send(method,std::move(params),std::move(reply));
        }
        // Cold history may be visible without a successful resume. Check
        // native ownership without loading the thread or granting any input.
        Send("thread/read",{{"threadId",threadId},{"includeTurns",false}},
            [this,selected,threadId,method,invalid,params=std::move(params),reply=std::move(reply)]
            (QJsonObject result,QString error) mutable {
                const auto row = result.value("thread").toObject();
                if (error.isEmpty() && (!ready_ || projects_->ActiveProjectId() != selected ||
                    row["id"] != threadId || row["projectId"] != selected ||
                    !assignedRoot(*projects_,selected,row["cwd"].toString()) ||
                    (row["source"] != "vscode" && row["source"] != "appServer") ||
                    !row["parentThreadId"].toString().isEmpty() ||
                    !row["attachedToThreadId"].toString().isEmpty() || row["ephemeral"].toBool()))
                    error = invalid;
                if (error.isEmpty()) Send(method,std::move(params),std::move(reply));
                else if (reply) reply({},std::move(error));
            });
        return;
    }
    const bool settings = method == "thread/settings/update";
    if (settings || setGoal || method == "thread/compact/start" ||
        method == "turn/start" || method == "turn/steer" || method == "turn/settings/update" ||
        method == "thread/queue/add" || method == "thread/queue/update" || method == "thread/queue/start" ||
        method == "thread/queue/reorder") {
        auto binding = bindings_.find(threadId);
        if (binding == bindings_.end() || !binding->subscribed() || binding->project.isEmpty() || binding->provider.isEmpty())
            return reject(QStringLiteral("请先打开对应项目的 Codex 会话。"));
        // Setting an active goal can start a turn immediately.
        if (setGoal && (binding->child || binding->project != projects_->ActiveProjectId() ||
                        !assignedRoot(*projects_,binding->project,binding->cwd)))
            return reject(QStringLiteral("请先核对目标所属的项目和根会话。"));
        if (binding->changing || (binding->permission.isEmpty() && binding->pendingSandbox.isEmpty()))
            return reject(QStringLiteral("请先核对会话的实际模型和权限。"));
        // No additional roots, environment changes or model overrides may
        // accompany a permission reduction, including during a model switch.
        const auto onlyAccess = [&](const QString& permission) {
            return settings && params.size() == 3 &&
                params.value("approvalPolicy") == NativePermissions::approval(permission) &&
                params.value("sandboxPolicy") == NativePermissions::sandbox(permission);
        };
        if (!binding->pendingSandbox.isEmpty() && !onlyAccess(binding->pendingSandbox))
            return reject(QStringLiteral("请先核对会话的实际权限。"));
        AgentModelProfile current;
        QString error;
        if (!NativeProvider::Resolve(*models_,binding->profile,current,error)) return reject(error);
        const auto stamp = NativeProvider::modelStamp(current);
        const auto mode = params.value("collaborationMode").toObject();
        if ((params.contains("model") && params.value("model") != current.model) ||
            (!mode.isEmpty() && mode["settings"].toObject()["model"] != current.model))
            return reject(changed);
        std::shared_ptr<SettingsChange> change;
        if (stamp != binding->stamp) {
            // A full-access grant belongs to its original model. Confirm the
            // restriction on that model before allowing a separate model RPC.
            if (!settings || !binding->pendingSandbox.isEmpty() ||
                NativeProvider::serviceStamp(current) != binding->serviceStamp) return reject(changed);
            const auto readOnly = QStringLiteral("read-only");
            const bool restrict = binding->permission == "danger-full-access" ||
                                  NativePermissions::isCustom(binding->permission);
            if (restrict) {
                if (!onlyAccess(readOnly))
                    return reject(QStringLiteral("请先将原模型的授权收窄为只读。"));
            } else if (params.size() != 2 || params["model"] != current.model) return reject(changed);
            change = std::make_shared<SettingsChange>(restrict
                ? SettingsChange{binding->model,readOnly,binding->stamp}
                : SettingsChange{current.model,binding->permission,stamp});
        } else if (settings && params.contains("permissions")) {
            // The empty update ACK does not confirm the effective profile.
            change = std::make_shared<SettingsChange>(SettingsChange{binding->model,
                NativePermissions::profilePermission(params.value("permissions").toString()),stamp});
        }
        if (change) {
            binding->changing = change;
            return Send(method,std::move(params),[this,threadId,change,reply=std::move(reply)]
                        (QJsonObject result,QString failure) {
                auto live = bindings_.find(threadId);
                if (live == bindings_.end() || live->changing != change) {
                    if (failure.isEmpty()) failure = QStringLiteral("设置变更时会话绑定已失效。");
                } else if (!failure.isEmpty()) {
                    if (change->observed) live->permission.clear();
                    live->changing.reset();
                } else {
                    change->accepted = true;
                    live->confirmSettings();
                }
                if (reply) reply(failure.isEmpty() ? result : QJsonObject{},failure);
            });
        }
    }
    if (method == "turn/interrupt") {
        for (const auto& request : std::as_const(incoming_))
            if (request.cancelled && request.thread == threadId && request.turn == params.value("turnId").toString())
                request.cancelled->store(true);
    }
    Send(method,std::move(params),std::move(reply));
}

void CodexAdapterModule::Respond(QJsonValue requestId, QJsonObject result, QString error) {
    const auto pending = incoming_.find(requestId);
    if (!ready_ || pending == incoming_.end() || pending->cancelled) return;
    incoming_.erase(pending);
    QJsonObject message{{"id",requestId}};
    if (error.isEmpty()) message.insert("result",result);
    else message.insert("error",QJsonObject{{"code",-32000},{"message",error}});
    transport_->Write(message);
}

void CodexAdapterModule::Forget(const QString& thread, const QString& turn) {
    if (thread.isEmpty()) return;
    if (turn.isEmpty()) bindings_.remove(thread);
    for (auto it = incoming_.begin(); it != incoming_.end();) {
        if (it->thread != thread || (!turn.isEmpty() && it->turn != turn)) {
            ++it;
            continue;
        }
        if (it->cancelled) it->cancelled->store(true);
        it = incoming_.erase(it);
    }
}

void CodexAdapterModule::Unassign(const QString& thread) {
    auto binding = bindings_.find(thread);
    if (binding == bindings_.end()) return;
    // Removing a project does not unload the thread. Keep the service stamp
    // until thread/closed, but revoke input and local inspection immediately.
    binding->project.clear();
    binding->controlId = 0;
    binding->subscription = Binding::Subscription::Released;
    binding->changing.reset();
    binding->mcpQuery.reset();
    binding->mcpStatus = {};
    for (const auto& request : std::as_const(incoming_))
        if (request.thread == thread && request.cancelled) request.cancelled->store(true);
}

void CodexAdapterModule::Receive(const QJsonObject& message) {
    if (reconnecting_ || !error_.isEmpty()) return;
    const auto id = message.value("id");
    const auto method = message.value("method").toString();
    if (method.isEmpty()) {
        const auto number = id.toInteger(-1);
        if (auto pending = pending_.take(number); pending.reply) {
            if (message.contains("error") || !message.contains("result")) {
                const auto error = message.value("error").toObject();
                pending.reply(NativeRpcData::failure(pending.method,error),NativeErrors::rpcFailure(pending.method,error));
            } else
                pending.reply(message.value("result").toObject(),{});
        }
        return;
    }
    const auto params = message.value("params").toObject();
    const auto thread = params.value("threadId").toString();
    if (!id.isUndefined()) {
        if ((!id.isString() && !id.isDouble()) || incoming_.contains(id)) return;
        incoming_.insert(id,ServerRequest{thread,params.value("turnId").toString(),{}});
        if (method == "item/tool/call") return Inspect(id,params);
        if (listeners_.isEmpty()) return Respond(id,{},QStringLiteral("当前没有可处理该请求的客户端。"));
    } else if (method == "modelProvider/authRecoveryStarted" || method == "modelProvider/authRecoveryCompleted" ||
               method == "item/autoApprovalReview/started" || method == "item/autoApprovalReview/completed" ||
               method == "autoApprovalReview/strictReviewRequired") {
        // Review bodies and authentication diagnostics must not cross the
        // plugin boundary. SessionModule uses only scoped state transitions.
        QJsonObject scope{{"threadId",thread},{"turnId",params.value("turnId").toString()}};
        if (method.startsWith("item/")) scope["reviewId"] = params.value("reviewId").toString();
        return Notify(method,scope);
    } else if (method == "mcpServer/startupStatus/updated") {
        // Consume this event locally. The native error and endpoint metadata
        // are not UI text, and scoped servers cannot stand in for our own.
        const auto status = params.value("status").toString();
        if (params.value("name") == "rea" && params.value("environmentId").isNull() &&
            (status == "ready" || status == "starting" || status == "cancelled" || status == "failed"))
            McpStartup(thread,status);
        return;
    } else if (method == "serverRequest/resolved") {
        const auto pending = incoming_.find(params.value("requestId"));
        if (pending != incoming_.end() && pending->thread == thread) {
            if (pending->cancelled) pending->cancelled->store(true);
            incoming_.erase(pending);
        }
    } else if (method == "turn/completed") {
        const auto turn = params.value("turn").toObject().value("id").toString();
        if (!turn.isEmpty()) Forget(thread,turn);
    } else if (method == "thread/settings/updated") {
        auto live = bindings_.find(thread);
        if (live != bindings_.end() && live->subscribed() && !live->child && !live->project.isEmpty()) {
            const auto settings = params.value("threadSettings").toObject();
            const auto permission = settings["modelProvider"] == live->provider &&
                    assignedRoot(*projects_,live->project,live->cwd)
                ? NativePermissions::nativePermission(settings,live->cwd) : QString{};
            if (live->changing) {
                live->changing->observed = settings["model"] == live->changing->model &&
                    permission == live->changing->permission;
                if (!live->changing->observed && NativePermissions::isCustom(live->changing->permission))
                    Unassign(thread);
                else live->confirmSettings();
            } else {
                const bool expected = !NativePermissions::isCustom(permission) || permission == live->permission;
                live->permission = expected && settings["model"] == live->model ? permission : QString{};
            }
        }
    } else if (method == "project/changed" && params.value("changeType") == "deleted") {
        const auto removed = params.value("projectId").toString();
        for (const auto& key : bindings_.keys())
            if (bindings_.value(key).project == removed) Unassign(key);
    } else if (method == "thread/project/updated") {
        if (bindings_.value(thread).project != params.value("projectId").toString()) Unassign(thread);
    } else if (method == "thread/archived") {
        Unassign(thread);
    } else if (method == "thread/closed" || method == "thread/deleted") {
        Forget(thread);
    } else if (method == "thread/started") {
        const auto started = params.value("thread").toObject();
        BindChild(started.value("parentThreadId").toString(),started.value("id").toString());
    } else if (method == "item/started" || method == "item/completed") {
        // A V2 spawn emits activity on its parent without a public thread/start.
        const auto item = params.value("item").toObject();
        if (item.value("type") == "subAgentActivity" && item.value("kind") == "started")
            BindChild(thread,item.value("agentThreadId").toString());
    }
    Notify(method,params,id);
}

void CodexAdapterModule::BindChild(const QString& parent, const QString& child) {
    if (child.isEmpty() || !bindings_.value(child).project.isEmpty()) return;
    const auto source = bindings_.constFind(parent);
    if (source == bindings_.cend() || !source->subscribed() || source->project.isEmpty() || !source->pendingSandbox.isEmpty()) return;
    // The parent identifies the project and whether REA was configured.
    // Native children have their own inventory, never the parent's call rights.
    Binding binding;
    binding.project = source->project;
    binding.child = true;
    binding.reaConfigured = source->reaConfigured;
    bindings_.insert(child,std::move(binding));
    McpStartup(child,{});
}

void CodexAdapterModule::Inspect(const QJsonValue& id, const QJsonObject& params) {
    auto& request = incoming_[id];
    const auto binding = bindings_.value(request.thread);
    auto cancelled = std::make_shared<std::atomic_bool>(false);
    request.cancelled = cancelled;
    auto done = [this,guard=QPointer<CodexTransport>(transport_.get()),id,cancelled](QJsonObject result) {
        if (!guard || !ready_) return;
        const auto pending = incoming_.find(id);
        if (pending == incoming_.end() || pending->cancelled != cancelled) return;
        incoming_.erase(pending);
        if (cancelled->load()) result = IToolRunModule::NativeError(QStringLiteral("本地检查已取消。"));
        transport_->Write({{"id",id},{"result",std::move(result)}});
    };
    const auto tool = params.value("tool").toString();
    if (!binding.subscribed() || binding.project.isEmpty() || !binding.pendingSandbox.isEmpty() ||
        request.turn.isEmpty() || params.value("callId").toString().isEmpty() ||
        tool.isEmpty() || tools_->Definition().value("name") != tool ||
        (params.contains("namespace") && !params.value("namespace").isNull()) ||
        !params.value("arguments").isObject()) {
        done(IToolRunModule::NativeError(QStringLiteral("检查工具、参数或所属项目无效，未执行。")));
        return;
    }
    tools_->InspectNative(binding.project,params.value("arguments").toObject(),std::move(cancelled),std::move(done),
                          QStringLiteral("codex:")+request.thread);
}

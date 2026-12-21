#include "ContextBudgetModule.h"
#include "IAgentRunModule.h"
#include "IModelSettings.h"
#include "IProjectModule.h"
#include "../Shared/ContextWindowPolicy.h"
#include <limits>
#include "AgentStateFile.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QElapsedTimer>
#include <QProcessEnvironment>
#include <QVariant>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif
#include <QUuid>
#include <QDebug>

namespace {
constexpr qsizetype MaxRoutesFrame = 1024 * 1024;

QString estimateLabel(const QString& source) {
    if (source == "service") return QStringLiteral("同服务估算");
    if (source == "local") return QStringLiteral("本地保守估算");
    return QStringLiteral("估算");
}

// The host binds an explicit continuation to the same task. The thread and
// model route alone are not sufficient to identify a task within a session.
QJsonValue bindingTask(const QJsonObject& row) {
    const auto context = row.value("pinnedContext").toObject();
    const auto ticket = context.value("billing_ticket").toInteger();
    if (ticket > 0) return QStringLiteral("ticket:") + QString::number(ticket);
    const auto work = context.value("session_work").toObject();
    if (context.contains("session_work")) {
        // The workflow's id is the persistent slot for a thread. Only the
        // number identifies a particular task (including its continuations).
        const auto id = work.value("id").toString();
        const auto number = work.value("number").toInteger();
        if (id.isEmpty() || number <= 0) return QJsonValue(QJsonValue::Undefined);
        return QStringLiteral("work:") + id + ':' + QString::number(number);
    }
    const auto task = context.value("task_id").toString();
    if (!task.isEmpty()) return task;
    return QJsonValue(QJsonValue::Undefined);
}

void clearTaskUsage(QJsonObject& row) {
    row.remove("taskUsage");
    auto usage = row.value("usage").toObject();
    if (usage.contains("recovery") || usage.contains("recoveryFormatPassed")) {
        usage.remove("recovery");
        usage.remove("recoveryFormatPassed");
        row.insert("usage", usage);
    }
}

void copyRoute(QJsonObject& row, const QJsonObject& parent) {
    if (row.value("modelRoute") != parent.value("modelRoute")) clearTaskUsage(row);
    for (const auto* key : {"modelProfileId","modelRoute","modelRouteError"}) {
        if (parent.contains(key)) row.insert(key,parent.value(key));
        else row.remove(key);
    }
}

QString roleName(AgentContextRole role) {
    switch (role) {
    case AgentContextRole::ProjectLead: return QStringLiteral("project_lead");
    case AgentContextRole::ComponentLead: return QStringLiteral("component_lead");
    case AgentContextRole::Reader: return QStringLiteral("read");
    case AgentContextRole::Tester: return QStringLiteral("test");
    case AgentContextRole::Guardian: return QStringLiteral("guardian");
    }
    return {};
}
}

bool ContextBudgetModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, projects_, ProjectModule);
}

bool ContextBudgetModule::Launch(AgentApp::AgentModuleApi* api) {
    directory_ = QDir(projects_->DataDirectory()).absoluteFilePath("budget");
    if (!QDir().mkpath(directory_)) return false;
    policy_ = QDir(directory_).filePath("sessions.json");
    QJsonObject state;
    QString error;
    if (!AgentApp::StateFile::Load(policy_, state, error, 2)) { qCritical().noquote() << error; return false; }
    if (!state.isEmpty() && (state["version"].toInt() != 2 || !state["agents"].isObject())) return false;
    agents_ = state.value("agents").toObject();
    projectSessions_ = state.value("projectSessions").toObject();
    for (auto it = agents_.begin(); it != agents_.end(); ++it) {
        auto row = it.value().toObject();
        // Only the current host can derive these grants from a live route.
        row.remove("budgetPolicy");
        row.remove("reviewerModel");
        row.remove("reviewBinding");
        row.remove("nativeProcesses");
        it.value() = row;
    }
    settings_ = api->GetAgentModule<IModelSettings>("ProjectModule");
    if (!settings_) { qCritical() << "ProjectModule must provide IModelSettings"; return false; }
    ConfigureRelay();
    InvalidatePersistedRoutes();
    // All modules have finished Initialize by Launch. Publish the mode loaded
    // by ProjectModule even when no agent binding changed across a restart.
    if (!Save(error)) { qCritical().noquote() << error; return false; }
    const QDir scripts(QStringLiteral(":/gamesprout/budget"));
    const auto bundles = scripts.entryList({QStringLiteral("*.py"), QStringLiteral("*.def")}, QDir::Files);
    if (!bundles.contains(QStringLiteral("budget_guard.py")) ||
        !bundles.contains(QStringLiteral("execution_facts.py")) ||
        !bundles.contains(QStringLiteral("process_admission.py")) ||
        !bundles.contains(QStringLiteral("DocumentLimits.def")) ||
        !bundles.contains(QStringLiteral("ReaViewInputs.def")) ||
        !bundles.contains(QStringLiteral("TicketSourceRules.def")) ||
        !bundles.contains(QStringLiteral("TicketTools.def"))) return false;
    for (const QString& name : bundles) {
        QFile resource(scripts.filePath(name));
        if (!resource.open(QIODevice::ReadOnly)) return false;
        const auto bytes = resource.readAll();
        QSaveFile file(QDir(directory_).filePath(name));
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) return false;
    }
    // A killed parent cannot wait for stdin EOF. On Windows the child's cwd
    // stays locked until it exits, even when no budget files remain open.
    process_.setWorkingDirectory(QCoreApplication::applicationDirPath());
    if (!ManagedProcess::prepare(process_)) return false;
    QObject::connect(&process_, &QProcess::started, &process_, [this] {
        if (stopping_) return;
        if (!policyStopError_.isEmpty()) { process_.kill(); return; }
        QString error;
        if (process_.write(relayStartup_) != relayStartup_.size() || !PublishRoutes(error)) {
            diagnostics_ = QStringLiteral("无法写入模型中继的启动参数。");
            process_.kill();
        }
    });
    QObject::connect(&process_, &QProcess::readyReadStandardOutput, &process_, [this] {
        buffer_ += process_.readAllStandardOutput();
        qsizetype pos;
        while ((pos = buffer_.indexOf('\n')) >= 0) {
            const auto row = QJsonDocument::fromJson(buffer_.left(pos)).object();
            buffer_.remove(0, pos + 1);
            Receive(row);
        }
    });
    QObject::connect(&process_, &QProcess::readyReadStandardError, &process_, [this] {
        diagnostics_ = (diagnostics_ + QString::fromUtf8(process_.readAllStandardError())).right(1200);
    });
    QObject::connect(&process_, &QProcess::finished, &process_, [this] {
        if (stopping_) return;
        // The relay can exit before its tokenizer. Do not advertise a new
        // listener, even from a disconnect callback, until both are gone.
        StopRelay(0);
        const bool wasReady = !endpoint_.isEmpty();
        endpoint_.clear();
        if (defaultRoute_.provider == Provider::Basalt) defaultRoute_.capacity = 0;
        for (auto& route : routes_)
            if (route.provider == Provider::Basalt) route.capacity = 0;
        const auto error = !cleanupError_.isEmpty() ? cleanupError_ : policyStopError_.isEmpty()
            ? QStringLiteral("上下文预算服务已退出，请重新打开会话。") + diagnostics_.trimmed()
            : std::exchange(policyStopError_, {});
        CompleteStartup(error);
        if (wasReady && disconnected_) disconnected_(error);
    });
    QObject::connect(&process_, &QProcess::errorOccurred, &process_, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart && !stopping_) {
            const auto reason = process_.errorString();
            StopRelay(0);
            const auto error = !cleanupError_.isEmpty() ? cleanupError_ : policyStopError_.isEmpty()
                ? QStringLiteral("无法启动 Python 预算服务：") + reason
                : std::exchange(policyStopError_, {});
            CompleteStartup(error);
        }
    });
    projectSubscription_ = projects_->Subscribe([this] {
        QString error;
        if (!EnsureExecutionPolicy(error)) qCritical().noquote() << error;
    });
    return projectSubscription_ != 0;
}

void ContextBudgetModule::LaunchFinished(AgentApp::AgentModuleApi* api) {
    // Run recovery depends on the task ledger. Only read terminal records
    // after all launch callbacks, including interrupted-run persistence.
    runs_ = api->GetAgentModule<IAgentRunModule>("AgentRunModule");
    if (!runs_) return;
    runSubscription_ = runs_->SubscribeTerminal([this](const AgentRunRecord& run) {
        if (!IsFinishedBinding(run)) return;
        const auto task = run.taskId;
        const auto reviewer = GuardianContextId(task);
        agents_.remove(task);
        agents_.remove(reviewer);
        QString error;
        if (!PublishPruned(error)) qWarning().noquote() << error;
        Notify(task);
        Notify(reviewer);
    });
    const auto* tasks = api->GetAgentModule<IAgentTaskModule>("AgentTaskModule");
    if (!tasks) return;
    qsizetype pending = 0;
    for (auto it = agents_.constBegin(); it != agents_.constEnd(); ++it) {
        const auto role = it.value().toObject().value("role");
        if (role == "read" || role == "test") ++pending;
    }
    QSet<QString> retired;
    for (const auto& owner : tasks->SessionIds()) {
        if (!pending) break;
        const auto records = runs_->Records(owner);
        for (auto it = records.crbegin(); it != records.crend() && pending; ++it) {
            if (it->sessionId != owner || !IsFinishedBinding(*it)) continue;
            retired.insert(it->taskId);
            retired.insert(GuardianContextId(it->taskId));
            --pending;
        }
    }
    if (retired.isEmpty()) return;
    // Removing each historical task separately repeatedly shifts the
    // remaining JSON entries. Build the live snapshot in one pass instead.
    QJsonObject live;
    for (auto it = agents_.constBegin(); it != agents_.constEnd(); ++it)
        if (!retired.contains(it.key())) live.insert(it.key(),it.value());
    agents_ = std::move(live);
    QString error;
    if (!PublishPruned(error)) qWarning().noquote() << error;
}

bool ContextBudgetModule::IsFinishedBinding(const AgentRunRecord& run) const {
    if (run.status != "completed" && run.status != "failed" &&
        run.status != "cancelled" && run.status != "interrupted") return false;
    const auto row = agents_.value(run.taskId).toObject();
    const auto role = row.value("role");
    if ((role != "read" && role != "test") || run.sessionId.isEmpty() ||
        (row.contains("parentAgent") && row.value("parentAgent") != run.sessionId) ||
        (row.contains("thread") && row.value("thread") != run.threadId)) return false;
    return true;
}

bool ContextBudgetModule::PublishPruned(QString& error) {
    // Never restore a withdrawn grant on a failed disk publication. Save
    // stops the listener and forces a new snapshot before the next binding.
    const auto count = routes_.size();
    PruneRoutes();
    if (!Save(error,true)) return false;
    if (routes_.size() != count && !PublishRoutes(error)) {
        process_.kill();
        return false;
    }
    return true;
}

void ContextBudgetModule::ConfigureRelay() {
    // Do not inherit the desktop's search paths, provider settings or credentials.
    QProcessEnvironment env;
#ifdef Q_OS_WIN
    // QProcess otherwise fills in PATH and SystemRoot from the parent on Windows.
    wchar_t directory[MAX_PATH + 1];
    const auto size = GetSystemWindowsDirectoryW(directory, MAX_PATH + 1);
    const auto root = size && size <= MAX_PATH ? QString::fromWCharArray(directory, size) : QString{};
    env.insert("SystemRoot", root);
    env.insert("PATH", root.isEmpty() ? QString{} : root + QStringLiteral("\\System32"));
    env.insert("WSL_UTF8", "1");
#else
    env.insert("PATH", QStringLiteral(""));
#endif
    process_.setProcessEnvironment(env);

    // Resolve the installed Strata profile relative to the host, never to session data.
    QString strata;
#ifndef Q_OS_MACOS
    QDir path(QCoreApplication::applicationDirPath());
    do {
        const auto candidate = path.filePath("runtime/strata/qwen-local.json");
        if (QFileInfo(candidate).isFile()) { strata = candidate; break; }
    } while (path.cdUp());
#endif

    const auto model = settings_->ActiveModel();
    startupError_ = settings_->ModelSettingsLoadError();
    if (startupError_.isEmpty() && (model.baseUrl.isEmpty() || model.model.isEmpty()))
        startupError_ = QStringLiteral("活动模型服务缺少基础地址或模型 ID");
    if (startupError_.isEmpty() && !model.HasValidApiKey())
        startupError_ = QStringLiteral("模型服务的 API 密钥无法用于 HTTP Bearer 认证。");

    // The default uses the same private pipe and route schema as explicit selections.
    const auto startup = [&strata](const QJsonValue& route) {
        return QJsonDocument(QJsonObject{{"default", route}, {"strata_profile", strata}})
            .toJson(QJsonDocument::Compact) + '\n';
    };
    if (startupError_.isEmpty()) {
        defaultRoute_ = MakeRoute(model);
        relayStartup_ = startup(defaultRoute_.config);
        defaultRoute_.config.remove("api_key");
        if (relayStartup_.size() > 128 * 1024)
            startupError_ = QStringLiteral("模型中继的启动参数过长。");
    }
    if (!startupError_.isEmpty()) {
        // Keep valid named routes available without publishing a fallback.
        defaultRoute_ = {};
        relayStartup_ = startup(QJsonValue::Null);
    }
}

ContextBudgetModule::Route ContextBudgetModule::MakeRoute(const AgentModelProfile& profile) {
    static const QRegularExpression localEndpoint(QStringLiteral(R"(\A(?i:http://(?:127\.0\.0\.1|localhost|\[::1\])):(8081|8082)/v1/?\z)"));
    Route route;
    route.profileId = profile.id;
    const auto match = localEndpoint.match(profile.baseUrl);
    if (match.hasMatch()) route.provider = match.captured(1) == "8082" ? Provider::Basalt : Provider::Strata;
    route.deepseek = ContextWindowPolicy::deepSeekEndpoint(profile.baseUrl);
    route.window = profile.EffectiveContextWindow();
    route.priced = profile.HasDeepSeekPricing();
    route.config = {{"base_url",profile.baseUrl},{"model",profile.model},{"api_key",profile.apiKey},
                    {"context_window",route.window},{"max_output_tokens",profile.maxOutputTokens},
                    {"output_budget_tokens",profile.outputBudgetTokens}};
    if (profile.taskBudgetFen) route.config.insert("task_budget_fen", profile.taskBudgetFen);
    if (profile.dailyBudgetFen) route.config.insert("daily_budget_fen", profile.dailyBudgetFen);
    if (profile.retryLimit >= 0) route.config.insert("retry_limit", profile.retryLimit);
    route.capacity = InitialCapacity(route);
    return route;
}

int ContextBudgetModule::InitialCapacity(const Route& route) {
    if (route.provider != Provider::Remote) return 0;
    return route.window > 0 ? route.window : ContextWindowPolicy::RemoteFallback;
}

const ContextBudgetModule::Route& ContextBudgetModule::BoundRoute(const QJsonObject& row) const {
    static const Route unavailable;
    if (row.contains("modelRouteError")) return unavailable;
    if (!row.contains("modelProfileId") && !row.contains("modelRoute")) return defaultRoute_;
    const auto it = routes_.constFind(row.value("modelRoute").toString());
    return it == routes_.cend() ? unavailable : it.value();
}

bool ContextBudgetModule::SelectRoute(QJsonObject& row, const QString& profileId, QString& error, const QString& parentToken) {
    if (profileId.isEmpty()) {
        row.remove("modelProfileId");
        row.remove("modelRoute");
        row.remove("modelRouteError");
        return true;
    }
    const auto oldId = row.value("modelProfileId").toString();
    const auto oldToken = row.value("modelRoute").toString();
    row["modelProfileId"] = profileId;
    row.remove("modelRoute");
    row.remove("modelRouteError");
    AgentModelProfile profile;
    if (!settings_ || !settings_->ResolveModelProfile(profileId,profile,error)) {
        if (error.isEmpty()) error = QStringLiteral("找不到会话所选的模型配置，请重新选择。");
        row["modelRouteError"] = error;
        return false;
    }
    if (!parentToken.isEmpty()) {
        row["modelRoute"] = parentToken;
        return true;
    }
    const auto route = MakeRoute(profile);
    const auto old = routes_.constFind(oldToken);
    if (oldId == profile.id && old != routes_.cend() && old->config == route.config) {
        row["modelRoute"] = oldToken;
        return true;
    }
    const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    routes_.insert(token,route);
    row["modelRoute"] = token;
    return true;
}

void ContextBudgetModule::InvalidatePersistedRoutes() {
    // The previous host's turn snapshots lived only in its memory. A new turn must
    // bind the explicit profile again, even when its saved ID still exists.
    routes_.clear();
    for (auto it = agents_.begin(); it != agents_.end(); ++it) {
        auto row = it.value().toObject();
        if (!row.contains("modelProfileId") || !row.contains("modelRoute")) continue;
        row.remove("modelRoute");
        row["modelRouteError"] = QStringLiteral("宿主已重启，请重新绑定本回合的模型配置。");
        it.value() = row;
    }
}

bool ContextBudgetModule::PublishRoutes(QString& error) {
    QJsonObject entries;
    for (auto it = routes_.cbegin(); it != routes_.cend(); ++it) entries.insert(it.key(),it->config);
    const QJsonObject frame{{"op","routes"},{"routes",entries}};
    const QByteArray bytes = QJsonDocument(frame).toJson(QJsonDocument::Compact) + '\n';
    if (bytes.size() > MaxRoutesFrame) {
        error = QStringLiteral("会话路由快照超过 1 MiB，请减少活动配置或缩短凭据。");
        return false;
    }
    if (process_.state() == QProcess::Running && process_.write(bytes) != bytes.size()) {
        error = QStringLiteral("无法向上下文中继发布会话路由。");
        return false;
    }
    return true;
}

void ContextBudgetModule::PruneRoutes() {
    QSet<QString> used;
    for (const auto& agent : agents_) used.insert(agent.toObject().value("modelRoute").toString());
    routes_.removeIf([&used](QHash<QString,Route>::iterator it){ return !used.contains(it.key()); });
}

void ContextBudgetModule::EnsureEndpoint(Ready ready) {
    if (!cleanupError_.isEmpty()) { ready({}, cleanupError_); return; }
    QString error;
    if (!EnsureExecutionPolicy(error)) { ready({}, error); return; }
    if (!endpoint_.isEmpty()) { ready(endpoint_, {}); return; }
    waiting_.append(std::move(ready));
    if (process_.state() != QProcess::NotRunning) return;
#ifdef AGENTAPP_MAC_BUNDLE
    const auto root = QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../Resources/python");
    const auto exe = root + "/bin/python3";
    const QDir lib(root + "/lib");
    const auto versions = lib.entryList({QStringLiteral("python3.*")},QDir::Dirs | QDir::NoSymLinks);
    if (QDir(root).canonicalPath() != root || QFileInfo(exe).canonicalFilePath() != exe ||
        versions.size() != 1 || !QFileInfo(lib.filePath(versions.first() + "/os.py")).canonicalFilePath().startsWith(root + "/lib/")) {
        CompleteStartup(QStringLiteral("应用内 Python 解释器或标准库缺失或路径无效，无法启动上下文预算服务。"));
        return;
    }
#else
    const auto interpreter = QCoreApplication::instance()->property("agentapp.pythonProgram");
    const auto exe = interpreter.isValid() ? interpreter.toString() : QString::fromUtf8(BUDGET_PYTHON_EXECUTABLE);
#endif
    if (!QDir::isAbsolutePath(exe) || !QFileInfo(exe).isFile() || !QFileInfo(exe).isExecutable()) {
        CompleteStartup(QStringLiteral("找不到已配置的 Python 3 解释器，无法启动上下文预算服务。"));
        return;
    }
    diagnostics_.clear();
    buffer_.clear();
    QStringList args{"-I", "-S", "-B", "-u"};
#ifndef AGENTAPP_MAC_BUNDLE
    args << QCoreApplication::instance()->property("agentapp.pythonPrefix").toStringList();
#endif
    args << QDir(directory_).filePath("budget_guard.py") << policy_ << "--host-stdin";
    if (!ManagedProcess::prepareWriter(process_, projects_->DataDirectory(), QStringLiteral("relay"))) {
        CompleteStartup(QStringLiteral("无法独占模型中继写入权限，请检查先前进程的回收状态和目录权限。"));
        return;
    }
    process_.start(exe, args);
}

void ContextBudgetModule::CompleteStartup(const QString& error) {
    const auto callbacks = std::exchange(waiting_, {});
    for (const auto& cb : callbacks) cb(endpoint_, error);
}

QJsonObject ContextBudgetModule::ExecutionPolicy() const {
    const bool parallel = projects_->ExecutionMode() == ProjectCollaborationMode::Parallel;
    return {{"version",1},{"mode",parallel ? "parallel" : "serial"}};
}

bool ContextBudgetModule::EnsureExecutionPolicy(QString& error) {
    if (policy_.isEmpty()) { error = QStringLiteral("上下文预算服务尚未初始化。"); return false; }
    if (!policyStopError_.isEmpty()) { error = policyStopError_; return false; }
    return publishedExecutionPolicy_ == ExecutionPolicy() || Save(error);
}

bool ContextBudgetModule::Save(QString& error, bool revoking) {
    const auto execution = ExecutionPolicy();
    auto published = agents_;
    for (auto it = published.begin(); it != published.end(); ++it) {
        auto row = it.value().toObject();
        const auto& route = BoundRoute(row);
        // No route means no published budget. In particular, never interpret
        // an invalidated explicit token as a remote route with default limits.
        if (route.config.isEmpty()) continue;
        // Live local capacity can change on the next request. Publish the
        // configured ceiling and let the relay tighten it after its probe.
        const int capacity = route.provider == Provider::Remote ? InitialCapacity(route) : route.window;
        const int target = row.value("target").toInt();
        const auto policy = ContextWindowPolicy::limits(capacity > 0 ? capacity : std::numeric_limits<int>::max(),
            target, route.deepseek, route.config.value("max_output_tokens").toInt(),
            route.config.value("output_budget_tokens").toInt());
        row["budgetPolicy"] = QJsonObject{{"window", capacity || target ? policy.window : 0},
                                          {"reserve",policy.reserve},{"margin",ContextWindowPolicy::InputMargin}};
        it.value() = row;
    }
    if (AgentApp::StateFile::Save(policy_, {{"agents",published},{"projectSessions",projectSessions_},
                                           {"executionPolicy",execution}}, error, 2)) {
        publishedExecutionPolicy_ = execution;
        return true;
    }
    if (revoking || publishedExecutionPolicy_ != execution) {
        // A failed atomic replace leaves the previous mode or terminal grants
        // readable. Revoke the running listener, including tool continuations.
        publishedExecutionPolicy_ = {};
        error = QStringLiteral("无法发布模型执行策略，已暂停模型请求。") + error;
        if (process_.state() != QProcess::NotRunning) {
            policyStopError_ = error;
            process_.kill();
        }
    }
    return false;
}

bool ContextBudgetModule::SetProjectSessions(const QJsonObject& projects, QString& error) {
    if (projects == projectSessions_) return EnsureExecutionPolicy(error);
    QSet<QString> removed;
    for (auto it = projectSessions_.constBegin(); it != projectSessions_.constEnd(); ++it) {
        QSet<QString> current;
        for (const auto& member : projects.value(it.key()).toArray())
            current.insert(member.toObject().value("id").toString());
        for (const auto& member : it.value().toArray()) {
            const auto id = member.toObject().value("id").toString();
            if (!id.isEmpty() && !current.contains(id) && agents_.value(id).toObject().value("project") == it.key())
                removed.insert(id);
        }
    }
    if (!removed.isEmpty()) {
        for (const auto& id : agents_.keys()) {
            if (removed.contains(id) || removed.contains(agents_.value(id).toObject().value("parentAgent").toString())) {
                agents_.remove(id);
                agents_.remove(GuardianContextId(id));
            }
        }
    }
    projectSessions_ = projects;
    return PublishPruned(error);
}

int ContextBudgetModule::DefaultTarget(AgentContextRole role, const Route& route) {
    if (route.provider == Provider::Remote) return 0;
    switch (role) {
    case AgentContextRole::ProjectLead:
    case AgentContextRole::ComponentLead: return 0;
    case AgentContextRole::Reader: return 8192;
    case AgentContextRole::Tester: return 16384;
    case AgentContextRole::Guardian: return 32768;
    }
    return 32768;
}

void ContextBudgetModule::ApplyDefaultTarget(QJsonObject& row, AgentContextRole role) const {
    if (role == AgentContextRole::ProjectLead || role == AgentContextRole::ComponentLead ||
        !row.contains("target") || row.value("targetAutomatic").toBool()) {
        row["target"] = DefaultTarget(role,BoundRoute(row));
        row["targetAutomatic"] = true;
    }
}

bool ContextBudgetModule::Bind(const QString& id, AgentContextRole role, const QString& thread, QString& error,
                               const QString& reviewerModel, const QString& projectId, const QJsonObject& pinnedContext,
                               const QString& modelProfileId) {
    if (id.isEmpty() || thread.isEmpty()) { error = QStringLiteral("缺少 Agent 或线程标识"); return false; }
    if (!EnsureExecutionPolicy(error)) return false;
    for (auto it = agents_.constBegin(); it != agents_.constEnd(); ++it) {
        if (it.key() != id && it.value().toObject().value("thread") == thread) {
            error = QStringLiteral("该线程已绑定其他 Agent");
            return false;
        }
    }
    const auto prior = agents_;
    const auto priorRoutes = routes_;
    auto row = agents_.value(id).toObject();
    const auto oldToken = row.value("modelRoute");
    const auto previousTask = bindingTask(row);
    const bool threadChanged = row.value("thread") != thread;
    const bool closeReview = row.value("thread") == thread && reviewerModel.isEmpty() && projectId.isEmpty() &&
                             pinnedContext.isEmpty() && modelProfileId.isEmpty();
    QString routeError;
    if (!closeReview) {
        row.remove("nativeProcesses");
        QString parentToken;
        const auto owner = pinnedContext.value("session_id").toString();
        const bool delegated = role == AgentContextRole::Reader || role == AgentContextRole::Tester;
        // A delegated thread can only charge the task that launched it. These
        // claims are relay-only and never go into the child's prompt.
        row.remove("parentAgent");
        row.remove("billingTask");
        row.remove("billingTicket");
        if (delegated && !owner.isEmpty() && owner != id) {
            row["parentAgent"] = owner;
            const auto parent = agents_.value(owner).toObject();
            const auto token = parent.value("modelRoute").toString();
            if (projectId.isEmpty() || parent.value("project") != projectId || parent.value("thread").toString().isEmpty() ||
                parent.contains("modelRouteError") || parent.value("modelProfileId").toString() != modelProfileId ||
                (modelProfileId.isEmpty() ? parent.contains("modelRoute") : !routes_.contains(token))) {
                routeError = QStringLiteral("子任务与父会话的项目或模型绑定不一致，请重新启动该任务。");
            } else {
                parentToken = token;
                const auto ticket = parent.value("pinnedContext").toObject().value("billing_ticket").toInteger();
                if (ticket > 0) row["billingTicket"] = ticket;
                else row.insert("billingTask", bindingTask(parent));
            }
        }
        if (routeError.isEmpty()) {
            SelectRoute(row,modelProfileId,routeError,parentToken);
        } else {
            copyRoute(row,{});
            if (!modelProfileId.isEmpty()) row["modelProfileId"] = modelProfileId;
            row["modelRouteError"] = routeError;
        }
    }
    if (routeError.isEmpty() && !row.contains("modelProfileId") && modelProfileId.isEmpty()) routeError = startupError_;
    row.insert("role", roleName(role));
    if (routeError.isEmpty()) ApplyDefaultTarget(row,role);
    if (!closeReview && pinnedContext.isEmpty()) row.remove("pinnedContext");
    row.insert("thread", thread);
    if (!projectId.isEmpty()) row.insert("project", projectId);
    if (!pinnedContext.isEmpty()) {
        auto facts = pinnedContext;
        facts["agent_id"] = id;
        facts["agent_role"] = roleName(role);
        row["pinnedContext"] = facts;
        if (routeError.isEmpty() && facts.value("native_commands").toBool() &&
            facts.value("session_id") == id && !projectId.isEmpty() &&
            (role == AgentContextRole::ProjectLead || role == AgentContextRole::ComponentLead)) {
            // Turn IDs arrive after Bind. A new binding also invalidates any
            // in-flight command response from an otherwise identical turn.
            row["nativeProcesses"] = QJsonObject{{"binding", QUuid::createUuid().toString(QUuid::WithoutBraces)},
                                                 {"turn", QString{}}, {"ids", QJsonArray{}}};
        }
    }
    const bool taskChanged = threadChanged || previousTask != bindingTask(row);
    const bool usageChanged = taskChanged || oldToken != row.value("modelRoute");
    if (usageChanged) clearTaskUsage(row);
    const auto reviewer = GuardianContextId(id);
    if (reviewerModel.isEmpty() || !routeError.isEmpty()) {
        row.remove("reviewerModel");
        row.remove("reviewBinding");
        if (agents_.contains(reviewer)) {
            auto reviewerRow = agents_.value(reviewer).toObject();
            if (taskChanged) {
                clearTaskUsage(reviewerRow);
                reviewerRow.remove("pinnedContext");
            }
            copyRoute(reviewerRow,row);
            if (routeError.isEmpty()) ApplyDefaultTarget(reviewerRow,AgentContextRole::Guardian);
            agents_.insert(reviewer,reviewerRow);
        }
    }
    else {
        if (row.value("reviewerModel") != reviewerModel || !row.contains("reviewBinding") || usageChanged)
            row.insert("reviewBinding", QUuid::createUuid().toString(QUuid::WithoutBraces));
        row.insert("reviewerModel", reviewerModel);
        auto reviewerRow = agents_.value(reviewer).toObject();
        if (taskChanged || bindingTask(reviewerRow) != bindingTask(row)) clearTaskUsage(reviewerRow);
        reviewerRow["role"] = roleName(AgentContextRole::Guardian);
        reviewerRow["parentAgent"] = id;
        reviewerRow["project"] = row["project"];
        auto facts = row.value("pinnedContext").toObject();
        if (!facts.isEmpty()) {
            facts["agent_id"] = reviewer;
            facts["agent_role"] = reviewerRow["role"];
            reviewerRow["pinnedContext"] = facts;
        } else reviewerRow.remove("pinnedContext");
        copyRoute(reviewerRow,row);
        ApplyDefaultTarget(reviewerRow,AgentContextRole::Guardian);
        agents_.insert(reviewer, reviewerRow);
    }
    agents_.insert(id, row);
    if (agents_ != prior) {
        // Publish both generations before switching the atomic binding on disk. Requests
        // that already resolved the older token may finish with their original route.
        const bool added = routes_.size() != priorRoutes.size();
        const bool revoke = !closeReview && prior.value(id).toObject().contains("nativeProcesses");
        const bool routesReady = !added || PublishRoutes(error);
        if (!routesReady || !Save(error, revoke)) {
            agents_ = prior;
            if (revoke) {
                auto restored = prior.value(id).toObject();
                restored.remove("nativeProcesses");
                agents_.insert(id, restored);
            }
            routes_ = priorRoutes;
            if (added) { QString ignored; PublishRoutes(ignored); }
            if (!routesReady && revoke) { QString ignored; Save(ignored, true); }
            return false;
        }
        const auto size = routes_.size();
        PruneRoutes();
        if (routes_.size() != size && !PublishRoutes(error)) {
            // A relay that missed revocation must not keep accepting stale snapshots.
            process_.kill();
            return false;
        }
        if (usageChanged) {
            Notify(id);
            if (agents_.contains(reviewer)) Notify(reviewer);
        }
    }
    if (!routeError.isEmpty()) { error = routeError; return false; }
    return true;
}

void ContextBudgetModule::NativeProcess(const QString& actor, const QString& thread, const QString& turn,
                                        const QString& processId, bool active) {
    auto row = agents_.value(actor).toObject();
    auto live = row.value("nativeProcesses").toObject();
    const auto bound = live.value("turn").toString();
    if (live.isEmpty() || actor.isEmpty() || thread.isEmpty() || turn.isEmpty() ||
        row.value("thread") != thread || (!bound.isEmpty() && bound != turn)) return;
    if (!active && processId.isEmpty()) {
        row.remove("nativeProcesses");
    } else {
        auto ids = live.value("ids").toArray();
        if (!processId.isEmpty()) {
            bool ok = false;
            const int id = processId.toInt(&ok);
            if (!ok || id <= 0 || QString::number(id) != processId) return;
            auto exited = live.value("exited").toArray();
            if (active) {
                if (ids.contains(id) || exited.contains(id)) return;
                ids.append(id);
            } else {
                if (!ids.contains(id)) return;
                for (qsizetype i = 0; i < ids.size(); ++i) {
                    if (ids.at(i) == id) { ids.removeAt(i); break; }
                }
                // unified_exec may still have the last page to drain after exit.
                exited.append(id);
                live["exited"] = exited;
            }
        } else if (!bound.isEmpty()) return;
        live["turn"] = turn;
        live["ids"] = ids;
        row["nativeProcesses"] = live;
    }
    agents_.insert(actor, row);
    QString error;
    if (!Save(error, true)) qCritical().noquote() << error;
}

ContextBudgetSnapshot ContextBudgetModule::Snapshot(const QString& id, AgentContextRole role, const QString* selectedProfile) const {
    const auto row = agents_.value(id).toObject();
    const auto usage = row.value("usage").toObject();
    ContextBudgetSnapshot s;
    s.requests = usage.value("requests").toInt();
    s.lastRejected = usage.value("rejected").toBool();
    s.lastDecision = usage.value("decision").toString();
    if (!s.lastRejected && !usage.value("id").toString().isEmpty() && !row.contains("modelRouteError")
        && usage.value("modelRoute") == row.value("modelRoute")) {
        s.recovery = usage.value("recovery").toString();
        s.recoveryFormatPassed = !s.recovery.isEmpty() && usage.value("recoveryFormatPassed").toBool();
    }
    const auto mode = usage.value("countMode").toString();
    const int input = usage.value("input").toInt(-1);
    if (mode == "actual" && input >= 0 && usage.value("output").toInt(-1) >= 0) {
        s.lastInputTokens = input;
        s.lastOutputTokens = usage.value("output").toInt();
    } else {
        if (input >= 0 && (mode == "estimate" || mode == "exact")) {
            s.lastInputTokens = input;
            s.preflightCountLabel = mode == "estimate" ? estimateLabel(usage.value("estimateSource").toString())
                                                      : QStringLiteral("提交前精确计数");
        }
        const auto previous = usage.value("previousReported").toObject();
        s.previousReportedInput = previous.value("input").toInt(-1);
        s.previousReportedOutput = previous.value("output").toInt(-1);
    }
    auto route = BoundRoute(row);
    if (selectedProfile && usage.value("modelRoute") != row.value("modelRoute")) s = {};
    const auto totals = row.value("taskUsage").toObject();
    s.taskUsage.requests = totals.value("requests").toInteger(-1);
    s.taskUsage.input = totals.value("input").toInteger(-1);
    s.taskUsage.cached = totals.value("cached").toInteger(-1);
    s.taskUsage.output = totals.value("output").toInteger(-1);
    s.taskUsage.retries = totals.value("retries").toInteger(-1);
    s.taskUsage.unknownRequests = totals.value("unknown_requests").toInteger(0);
    s.taskUsage.heldNanoCny = totals.value("held_nano_cny").toInteger(0);
    s.taskUsage.dailyHeldNanoCny = totals.value("daily_held_nano_cny").toInteger(0);
    if (route.priced) {
        s.taskUsage.costNanoCny = totals.value("cost_nano_cny").toInteger(-1);
        s.taskUsage.dailyCostNanoCny = totals.value("daily_cost_nano_cny").toInteger(-1);
    }
    if (selectedProfile) {
        AgentModelProfile profile;
        QString error;
        if (!settings_ || !settings_->ResolveModelProfile(*selectedProfile, profile, error)) {
            route = {};
            s = {};
        } else if (selectedProfile->isEmpty()) {
            route = defaultRoute_;
            if (row.contains("modelProfileId")) s = {};
        } else if (const auto selected = MakeRoute(profile);
                   row["modelProfileId"].toString() != *selectedProfile || route.config != selected.config) {
            route = selected;
            s = {};
        }
    }
    const QString storedRole = row.value("role").toString(roleName(role));
    const bool sessionLead = storedRole == "project_lead" || storedRole == "component_lead";
    s.targetTokens = sessionLead ? 0 : row.value("target").toInt(DefaultTarget(role,route));
    const int capacity = route.window > 0 ? std::min(route.capacity, route.window) : route.capacity;
    const auto limits = ContextWindowPolicy::limits(capacity, s.targetTokens, route.deepseek,
        route.config["max_output_tokens"].toInt(), route.config["output_budget_tokens"].toInt());
    s.effectiveTokens = limits.window;
    s.hasBinding = !row.value("thread").toString().isEmpty() ||
                   (storedRole == "guardian" && agents_.contains(row.value("parentAgent").toString()));
    s.reserveTokens = limits.reserve;
    s.usesFallbackCapacity = route.provider == Provider::Remote && route.window == 0 && route.capacity > 0;
    if (s.requests && usage["modelRoute"].toString() == row["modelRoute"].toString()
        && usage["effectiveWindow"].toInt() == s.effectiveTokens && usage["outputReserve"].toInt() > 0)
        s.reserveTokens = std::min(s.reserveTokens,usage["outputReserve"].toInt());
    return s;
}

bool ContextBudgetModule::SetTarget(const QString& id, int tokens, QString& error, AgentContextRole role) {
    if (role == AgentContextRole::ProjectLead || role == AgentContextRole::ComponentLead) {
        error = QStringLiteral("主会话和子会话的窗口跟随模型，请在模型服务设置中修改。");
        return false;
    }
    const auto storedRole = agents_.value(id).toObject().value("role");
    if (!storedRole.isUndefined() && storedRole != roleName(role)) {
        error = QStringLiteral("Agent 职责与预算配置不一致");
        return false;
    }
    const bool delegated = role == AgentContextRole::Reader || role == AgentContextRole::Tester;
    const auto& route = BoundRoute(agents_.value(id).toObject());
    const bool largeWindow = ((tokens == 262144 || tokens == 524288) && route.provider == Provider::Basalt) ||
        ((tokens == 262144 || tokens == 524288 || tokens == 1048576) && route.provider == Provider::Remote && route.window >= tokens);
    if (id.isEmpty() || (!largeWindow && !QList<int>{0,8192,16384,32768,65536,131072}.contains(tokens)) ||
        (delegated && (tokens == 0 || tokens > 65536))) {
        error = QStringLiteral("Agent 或上下文档位无效"); return false;
    }
    const auto prior = agents_;
    auto row = agents_.value(id).toObject();
    if (!row.contains("role")) row.insert("role", roleName(role));
    row.insert("target",tokens);
    row.remove("targetAutomatic");
    agents_.insert(id,row);
    if (!Save(error)) { agents_ = prior; return false; }
    Notify(id);
    return true;
}

quint64 ContextBudgetModule::Subscribe(std::function<void(const QString&)> f) {
    listeners_.insert(++nextId_,std::move(f));
    return nextId_;
}
void ContextBudgetModule::Notify(const QString& id) {
    for (const auto token : listeners_.keys()) {
        const auto fn = listeners_.value(token);
        if (fn) fn(id);
    }
}
void ContextBudgetModule::NativeMemory(const QJsonObject& event, const QJsonObject& row) {
    const auto agent = event.value("agent").toString();
    const auto request = event.value("requestId").toString();
    const auto thread = row.value("thread").toString();
    const auto facts = row.value("pinnedContext").toObject();
    const auto token = row.value("modelRoute").toString();
    const auto pid = process_.processId();
    auto reply = [this, pid, agent, request, thread, facts, token](const QJsonObject& result, const QString& error) {
        if (!pid || pid != process_.processId() || process_.state() != QProcess::Running) return;
        const auto current = agents_.value(agent).toObject();
        const bool valid = error.isEmpty() && !current.contains("modelRouteError")
            && current.value("thread") == thread && current.value("modelRoute").toString() == token
            && current.value("pinnedContext").toObject() == facts;
        QJsonObject frame{{"op","memory"},{"requestId",request},{"result",valid ? result : QJsonObject{}}};
        const auto bytes = QJsonDocument(frame).toJson(QJsonDocument::Compact) + '\n';
        if (bytes.size() <= MaxRoutesFrame && process_.write(bytes) != bytes.size()) process_.kill();
    };
    const auto role = facts.value("agent_role").toString();
    const auto project = row.value("project").toString();
    const auto op = event.value("op").toString();
    const auto turn = event.value("turn").toString();
    const auto& route = BoundRoute(row);
    const auto& config = route.config;
    const auto model = config.value("model").toString();
    static const QRegularExpression digest(QStringLiteral("\\A[0-9a-f]{64}\\z"));
    const auto scope = event.value("scope").toString();
    if (!memoryHandler_ || (op != "read" && op != "observe") || turn.isEmpty() || thread.isEmpty()
        || !digest.match(scope).hasMatch() || config.value("base_url").toString().isEmpty()
        || (role != "component_lead" && role != "project_lead") || row.contains("parentAgent")
        || agent.isEmpty() || facts.value("session_id") != agent || facts.value("agent_id") != agent
        || project.isEmpty() || facts.value("project_id") != project || event.value("project") != project
        || event.value("thread") != thread || model.isEmpty() || event.value("model") != model) {
        reply({}, QStringLiteral("记忆分区与当前会话不匹配"));
        return;
    }
    const auto hash = [](const QJsonArray& identity) {
        return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(identity).toJson(QJsonDocument::Compact),
                                                            QCryptographicHash::Sha256).toHex());
    };
    // Always subordinate the filtered menu and evidence digest to the live host grants.
    const QJsonObject partition{{"turnId",turn},{"model",model},
        {"scope",hash({scope,role,facts.value("sandbox"),facts.value("approval_policy"),facts.value("verificationOnly"),
                       facts.value("isolated_work_order"),facts.value("isolated_executor"),facts.value("dispatch_only")})},
        {"project",hash({project,agent,facts.value("workspace_roots")})},
        {"provider",hash({route.profileId,config.value("base_url")})}};
    QJsonObject params{{"threadId",thread},{"partition",partition}};
    if (op == "observe") params.insert("observation",event.value("observation").toObject());
    memoryHandler_(agent, QStringLiteral("thread/memory/") + op, params, std::move(reply));
}

void ContextBudgetModule::Receive(const QJsonObject& event) {
    const auto kind = event.value("kind").toString();
    if (kind == "ready") {
        if (!policyStopError_.isEmpty()) return;
        defaultRoute_.capacity = startupError_.isEmpty() ? std::max(0,event.value("capacity").toInt(InitialCapacity(defaultRoute_))) : 0;
        endpoint_ = event.value("endpoint").toString();
        CompleteStartup({});
        return;
    }
    if (kind == "capacity") {
        const int capacity = event.value("capacity").toInt(-1);
        if (capacity < 0 || !startupError_.isEmpty() || event.contains("modelRoute") || defaultRoute_.capacity == capacity) return;
        defaultRoute_.capacity = capacity;
        for (const auto& id : agents_.keys()) {
            const auto row = agents_.value(id).toObject();
            if (!row.contains("modelProfileId") && !row.contains("modelRoute") && !row.contains("modelRouteError")) Notify(id);
        }
        return;
    }
    const auto id = event.value("agent").toString();
    if (!agents_.contains(id)) return;
    auto row = agents_.value(id).toObject();
    auto usage = row.value("usage").toObject();
    const auto requestId = event.value("requestId").toString();
    const auto token = row.value("modelRoute").toString();
    if (row.contains("modelRouteError") || ((row.contains("modelProfileId") || row.contains("modelRoute")) && !routes_.contains(token))) return;
    if (event.value("modelRoute").toString() != token) return;
    if (kind == "native_memory") {
        NativeMemory(event, row);
        return;
    }
    if (kind == "task_usage") {
        if (event.value("bindingTask") != bindingTask(row)) return;
        // This is an absolute snapshot. It may also follow a failed admission
        // without a matching "checked" event. Never count it as a new request.
        const auto source = event.value("task_usage").toObject();
        QJsonObject totals;
        for (const auto* key : {"requests", "input", "cached", "output", "retries", "unknown_requests",
                                "cost_nano_cny", "daily_cost_nano_cny", "held_nano_cny", "daily_held_nano_cny"}) {
            const qint64 value = source.value(key).toInteger(-1);
            if (value >= 0) totals.insert(key, value);
        }
        const auto previous = row.value("taskUsage").toObject();
        if (!totals.contains("requests") || totals.value("requests").toInteger() < previous.value("requests").toInteger()
            || totals.value("cached").toInteger(-1) > totals.value("input").toInteger(-1)
            || row.value("taskUsage") == totals) return;
        row.insert("taskUsage", totals);
        agents_.insert(id, row);
        QString error;
        if (!Save(error)) qWarning().noquote() << error;
        Notify(id);
        return;
    }
    const auto mode = event.value("countMode").toString();
    const bool measured = mode == "estimate" || mode == "exact";
    QString estimateSource = event.value("estimateSource").toString();
    if (mode != "estimate" || (estimateSource != "service" && estimateSource != "local")) estimateSource.clear();
    if (kind == "usage") {
        if (requestId.isEmpty() || usage.value("id").toString() != requestId || usage.value("modelRoute").toString() != token) return;
        if (event.value("input").toInt(-1) < 0 || event.value("output").toInt(-1) < 0) return;
    } else if (kind == "checked" || kind == "error") {
        if (event.contains("capacity")) {
            auto& route = token.isEmpty() ? defaultRoute_ : routes_[token];
            route.capacity = std::max(0,event.value("capacity").toInt(route.capacity));
        }
        if (usage.value("modelRoute").toString() != token) {
            usage.remove("previousReported");
        } else if (usage.value("countMode") == "actual" && usage.value("input").toInt(-1) >= 0 && usage.value("output").toInt(-1) >= 0) {
            usage["previousReported"] = QJsonObject{{"input",usage.value("input")}, {"output",usage.value("output")}};
        }
        usage.remove("output");
        usage["requests"] = usage.value("requests").toInt() + 1;
        usage["rejected"] = kind == "error" || event.value("rejected").toBool();
        usage["checkedDecision"] = event.value("decision").toString();
        // Only the new request can supply a reminder. Actual usage retains it.
        if (!usage.value("rejected").toBool() && !requestId.isEmpty() && event.value("recovery").isString()) {
            usage.insert("recovery", event.value("recovery"));
            usage.insert("recoveryFormatPassed", event.value("recoveryFormatPassed").toBool());
        } else {
            usage.remove("recovery");
            usage.remove("recoveryFormatPassed");
        }
        usage.insert("id", requestId);
        usage.insert("outputReserve",event.value("reserve").toInt());
        usage.insert("effectiveWindow",event.value("effective").toInt());
        if (token.isEmpty()) usage.remove("modelRoute"); else usage["modelRoute"] = token;
        if (event.contains("workContext")) usage.insert("workContext", event.value("workContext"));
        else usage.remove("workContext");
    } else return;
    // Retain the original policy decision separately so retries and repeated usage reports
    // can replace the displayed measurement without accumulating obsolete summaries.
    if (!usage.contains("checkedDecision")) usage["checkedDecision"] = usage.value("decision").toString();
    QString decision = usage.value("checkedDecision").toString();
    const int input = event.value("input").toInt(-1);
    QString detail;
    if (kind == "usage") {
        usage["output"] = event.value("output");
        usage.remove("previousReported");
        const int counted = usage.value("counted").toInt();
        const auto countedMode = usage.value("countedMode").toString();
        detail = QStringLiteral("服务实际输入 %1").arg(input);
        if (countedMode == "estimate")
            detail += QStringLiteral("（提交前%1 %2）").arg(estimateLabel(usage.value("estimateSource").toString())).arg(counted);
        else if (counted != input && (countedMode == "exact" || counted > 0))
            detail += QStringLiteral("（提交前计数 %1）").arg(counted);
        if (event.value("capped").toBool()) {
            detail += QStringLiteral(" · 已达到输出上限");
            if (!usage.contains("workContext")) detail += QStringLiteral("，已暂停，请核对此前操作的回执后继续");
        }
        usage["countMode"] = QStringLiteral("actual");
    } else {
        if (measured && input >= 0) usage["counted"] = input;
        else usage.remove("counted");
        if (estimateSource.isEmpty()) usage.remove("estimateSource");
        else usage["estimateSource"] = estimateSource;
        if (measured && input >= 0) {
            usage["countedMode"] = mode;
            usage["countMode"] = mode;
            const auto label = mode == "estimate" ? estimateLabel(estimateSource) : QStringLiteral("精确计数");
            if (!decision.contains(label)) detail = QStringLiteral("输入%1 %2").arg(label).arg(input);
        } else {
            usage.remove("countMode");
            usage.remove("countedMode");
        }
    }
    if (!detail.isEmpty()) {
        if (!decision.isEmpty()) decision += QStringLiteral(" · ");
        decision += detail;
    }
    if ((kind == "usage" || measured) && input >= 0) usage["input"] = input;
    else usage.remove("input");
    usage.insert("decision", decision);
    row.insert("usage", usage);
    agents_.insert(id, row);
    QString error;
    if (!Save(error)) qWarning().noquote() << error;
    Notify(id);
}

void ContextBudgetModule::StopRelay(int gracefulMs) {
    stopping_ = true;
    QElapsedTimer timer;
    timer.start();
    if (!ManagedProcess::finish(process_, QStringLiteral("relay"), 1000, gracefulMs)) {
        // prepareWriter installed a persistent fence before launch. Never
        // replace this writer from the disconnect callback after a timeout.
        cleanupError_ = QStringLiteral("模型中继回收等待 %1 毫秒后仍未确认进程组退出。已保留写入保护，请重启以核对。")
            .arg(timer.elapsed());
        qCritical().noquote() << cleanupError_;
    }
    stopping_ = false;
}

void ContextBudgetModule::Release(AgentApp::AgentModuleApi*) {
    if (runs_ && runSubscription_) runs_->Unsubscribe(std::exchange(runSubscription_,0));
    runs_ = nullptr;
    if (projects_ && projectSubscription_) projects_->Unsubscribe(std::exchange(projectSubscription_, 0));
    waiting_.clear();
    disconnected_ = {};
    memoryHandler_ = {};
    listeners_.clear();
    StopRelay(2500);
    process_.disconnect();
    endpoint_.clear();
    policy_.clear();
    publishedExecutionPolicy_ = {};
    policyStopError_.clear();
    routes_.clear();
    relayStartup_.clear();
}

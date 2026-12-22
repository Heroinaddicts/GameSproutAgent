#include "ToolRunModule.h"
#include "IProjectModule.h"
#include "ReaInspect.h"
#include "../Shared/ReaGuidance.h"
#include <QtConcurrent/QtConcurrentRun>
#include <QThreadPool>
#include <QThreadStorage>
#include <algorithm>

namespace {
bool sameProject(const AgentProject& first,const AgentProject& second) {
    return first.id==second.id && first.path==second.path && first.rootDriveIdentity==second.rootDriveIdentity;
}
}

// QProcess and its pinned scratch must live and die on the same thread.
// Each serial pool has one thread. Idle expiry destroys its local cache.
struct ToolRunModule::Worker {
    QThreadStorage<ReaInspect::PageCache*> cache;
    QThreadPool pool;
    AgentProject project;
    QString session;
    QString path,other;
    bool busy=false;

    Worker() {
        pool.setMaxThreadCount(1);
        pool.setExpiryTimeout(30000);
    }
    void revoke() {
        project={};
        session.clear();
        path.clear();
        other.clear();
        pool.start([this] { cache.setLocalData(nullptr); });
    }
};

struct ToolRunModule::Inspection {
    AgentProject project;
    Worker* worker=nullptr;
    std::shared_ptr<std::atomic_bool> cancelled;
    std::atomic_bool invalidated{false};
    InspectionCompletion done;
    QFuture<ReaInspect::Result> result;

};

struct ToolRunModule::Resolution {
    QFuture<ReaRuntime::Runtime> result;
    RuntimeCompletion done;
};

void ToolRunModule::ResolveReaRuntime(const QString& project,RuntimeCompletion done) {
    if (!done) return;
    if (!projects_ || project.isEmpty()) return done({},{});
    auto job=std::make_shared<Resolution>();
    job->done=std::move(done);
    job->result=QtConcurrent::run(&verifier_,[project,root=ToolProcess::hostSettings().reaRoot] {
        const auto engine=ReaRuntime::runtime(project,root);
        const auto families=ReaRuntime::verifiedCatalog(engine).value("toolFamilies").toObject();
        if (ReaGuidance::tools().isEmpty()) return ReaRuntime::Runtime{};
        for (const auto& tool : ReaGuidance::tools())
            if (!families.contains(tool.toString())) return ReaRuntime::Runtime{};
        return engine;
    });
    resolutions_.append(job);
}

bool ToolRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    ToolProcess::hostSettings(QCoreApplication::instance());
    verifier_.setMaxThreadCount(1);
    for (int i=0;i<2;++i) workers_.append(std::make_shared<Worker>());
    return AgentGetModule(api, projects_, ProjectModule) != nullptr;
}

bool ToolRunModule::Launch(AgentApp::AgentModuleApi*) {
    // A background thread belongs to its registered project, independently
    // of the foreground tab. Revocation is permanent for an in-flight call.
    subscription_ = projects_->Subscribe([this] {
        const auto projects = projects_->Projects();
        for (const auto& job : inspections_) {
            if (std::none_of(projects.cbegin(), projects.cend(), [&](const AgentProject& p) { return sameProject(job->project,p); }))
                job->invalidated.store(true);
        }
        for (const auto& worker : workers_) {
            if (!worker->project.id.isEmpty() &&
                std::none_of(projects.cbegin(),projects.cend(),[&](const AgentProject& p) { return sameProject(worker->project,p); }))
                worker->revoke();
        }
    });
    return true;
}

QJsonObject ToolRunModule::Definition() const {
    return ReaInspect::Definition();
}

void ToolRunModule::InspectLocal(const QString& projectId, const QJsonObject& args,
                                 std::shared_ptr<std::atomic_bool> cancelled, Completion done,
                                 const QString& sessionId) {
    if (!done) return;
    inspect(projectId,args,std::move(cancelled),[done=std::move(done)](const ReaInspect::Result& result) {
        done(result.success,result.text);
    },sessionId);
}

void ToolRunModule::InspectNative(const QString& projectId, const QJsonObject& args,
                                  std::shared_ptr<std::atomic_bool> cancelled, NativeCompletion done,
                                  const QString& sessionId) {
    if (!done) return;
    inspect(projectId,args,std::move(cancelled),[done=std::move(done)](const ReaInspect::Result& result) {
        if (!result.success) return done(NativeError(result.text));
        done(QJsonObject{{"success",true},{"structuredContent",result.details}});
    },sessionId);
}

void ToolRunModule::inspect(const QString& projectId, const QJsonObject& args,
                           std::shared_ptr<std::atomic_bool> cancelled, InspectionCompletion done,
                           const QString& sessionId) {
    const auto discard=[&] {
        for (const auto& worker : workers_)
            if (!worker->busy && worker->project.id==projectId && worker->session==sessionId) worker->revoke();
    };
    if (cancelled && cancelled->load()) {
        discard();
        return done(ReaInspect::stopped());
    }
    AgentProject project;
    QString error;
    if (!projects_ || projectId.isEmpty() || !projects_->CheckProjectRoot(projectId, project, error) ||
        project.id != projectId || project.path.isEmpty()) {
        discard();
        return done(ReaInspect::failure("INVALID_WORKSPACE", QStringLiteral("无法确认项目目录，请重新打开项目。")));
    }
    // Routing hint only. The worker still opens both inputs and checks the
    // complete authorization, digest and producer scope before any cache hit.
    const auto path=args.value("path").toString(),other=args.value("other").toString();
    Worker* worker=nullptr;
    bool reuse=false;
    for (const auto& candidate : workers_) {
        if (candidate->busy) continue;
        if (!sessionId.isEmpty() && candidate->session==sessionId && sameProject(candidate->project,project)) {
            const bool sameInputs=candidate->path==path && candidate->other==other;
            if (!reuse || sameInputs) worker=candidate.get();
            reuse=true;
            if (sameInputs) break;
        } else if (!reuse && (!worker || candidate->session.isEmpty())) {
            worker=candidate.get();
        }
    }
    if (!worker)
        return done(ReaInspect::failure("REA_BUSY", QStringLiteral("已有分析正在进行，请稍后重试。")));

    worker->busy=true;
    worker->project=project;
    worker->session=sessionId;
    worker->path=sessionId.isEmpty() ? QString{} : path;
    worker->other=sessionId.isEmpty() ? QString{} : other;
    auto job = std::make_shared<Inspection>();
    job->project = project;
    job->worker=worker;
    job->cancelled = cancelled ? std::move(cancelled) : std::make_shared<std::atomic_bool>(false);
    job->done = std::move(done);
    job->result = QtConcurrent::run(&worker->pool, [job,args,reuse,retain=!sessionId.isEmpty(),data=projects_->DataDirectory()] {
        auto& cache=job->worker->cache;
        if (!reuse) cache.setLocalData(nullptr);
        if (!cache.localData()) cache.setLocalData(new ReaInspect::PageCache);
        const auto stop=[&] {
            return job->cancelled->load() || job->invalidated.load();
        };
        auto result=ReaInspect::Execute(job->project.path,args,stop,job->project.rootDriveIdentity,
                                        data,*cache.localData(),retain);
        if (!retain || stop()) cache.setLocalData(nullptr);
        else if (!result.success) cache.localData()->snapshot.reset();
        return result;
    });
    inspections_.append(job);
}

void ToolRunModule::Update(AgentApp::AgentModuleApi*) {
    const auto pending=resolutions_;
    for (const auto& job : pending) {
        if (!job->result.isFinished() || !resolutions_.removeOne(job)) continue;
        const auto runtime=job->result.result();
        if (runtime.current()) job->done(runtime.node,runtime.package);
        else job->done({},{});
    }
    const auto snapshot = inspections_;
    for (const auto& job : snapshot) {
        if (!job->result.isFinished() || !inspections_.removeOne(job)) continue;
        auto result = job->result.result();
        if (result.details.value("code") != "PROCESS_STOP_FAILED") {
            AgentProject current;
            QString error;
            if (job->cancelled->load()) result = ReaInspect::stopped();
            else if (job->invalidated.load() || !projects_->CheckProjectRoot(job->project.id, current, error) ||
                     !sameProject(job->project,current))
                result = ReaInspect::failure("INVALID_WORKSPACE", QStringLiteral("项目目录已变化，已停止分析。"));
        }
        if (job->invalidated.load() || job->cancelled->load() ||
            result.details.value("code")=="INVALID_WORKSPACE") job->worker->revoke();
        if (!result.success) {
            job->worker->path.clear();
            job->worker->other.clear();
        }
        job->worker->busy=false;
        job->done(result);
    }
}

void ToolRunModule::Release(AgentApp::AgentModuleApi*) {
    if (projects_ && subscription_) projects_->Unsubscribe(subscription_);
    subscription_ = 0;
    verifier_.clear();
    verifier_.waitForDone();
    resolutions_.clear();
    for (const auto& job : inspections_) job->invalidated.store(true);
    for (const auto& worker : workers_) if (!worker->session.isEmpty()) worker->revoke();
    for (const auto& worker : workers_) worker->pool.waitForDone();
    inspections_.clear();
    workers_.clear();
    projects_ = nullptr;
}

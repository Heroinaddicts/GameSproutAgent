#include "ToolRunModule.h"
#include "IProjectModule.h"
#include "ReaInspect.h"
#include <QtConcurrent/QtConcurrentRun>
#include <algorithm>

struct ToolRunModule::Inspection {
    AgentProject project;
    std::shared_ptr<std::atomic_bool> cancelled;
    std::atomic_bool invalidated{false};
    Completion done;
    QFuture<ReaInspect::Result> result;

    bool matches(const AgentProject& other) const {
        return project.id == other.id && project.path == other.path &&
               project.rootDriveIdentity == other.rootDriveIdentity;
    }
};

bool ToolRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    ToolProcess::hostSettings(QCoreApplication::instance());
    pool_.setMaxThreadCount(2);
    return AgentGetModule(api, projects_, ProjectModule) != nullptr;
}

bool ToolRunModule::Launch(AgentApp::AgentModuleApi*) {
    // A background thread belongs to its registered project, independently
    // of the foreground tab. Revocation is permanent for an in-flight call.
    subscription_ = projects_->Subscribe([this] {
        const auto projects = projects_->Projects();
        for (const auto& job : inspections_) {
            if (std::none_of(projects.cbegin(), projects.cend(), [&](const AgentProject& p) { return job->matches(p); }))
                job->invalidated.store(true);
        }
    });
    return true;
}

QJsonObject ToolRunModule::Definition() const {
    return ReaInspect::Definition();
}

void ToolRunModule::InspectLocal(const QString& projectId, const QJsonObject& args,
                                 std::shared_ptr<std::atomic_bool> cancelled, Completion done) {
    if (!done) return;
    if (cancelled && cancelled->load()) return done(false, ReaInspect::stopped().text);
    AgentProject project;
    QString error;
    if (!projects_ || projectId.isEmpty() || !projects_->CheckProjectRoot(projectId, project, error) ||
        project.id != projectId || project.path.isEmpty())
        return done(false, ReaInspect::failure("INVALID_WORKSPACE", QStringLiteral("无法确认项目目录，请重新打开项目。")).text);
    if (inspections_.size() >= pool_.maxThreadCount())
        return done(false, ReaInspect::failure("REA_BUSY", QStringLiteral("已有分析正在进行，请稍后重试。")).text);

    auto job = std::make_shared<Inspection>();
    job->project = project;
    job->cancelled = cancelled ? std::move(cancelled) : std::make_shared<std::atomic_bool>(false);
    job->done = std::move(done);
    job->result = QtConcurrent::run(&pool_, [job, args, data = projects_->DataDirectory()] {
        return ReaInspect::Execute(job->project.path, args, [&] {
            return job->cancelled->load() || job->invalidated.load();
        }, job->project.rootDriveIdentity, data);
    });
    inspections_.append(job);
}

void ToolRunModule::Update(AgentApp::AgentModuleApi*) {
    const auto snapshot = inspections_;
    for (const auto& job : snapshot) {
        if (!job->result.isFinished() || !inspections_.removeOne(job)) continue;
        auto result = job->result.result();
        if (result.details.value("code") != "PROCESS_STOP_FAILED") {
            AgentProject current;
            QString error;
            if (job->cancelled->load()) result = ReaInspect::stopped();
            else if (job->invalidated.load() || !projects_->CheckProjectRoot(job->project.id, current, error) ||
                     !job->matches(current))
                result = ReaInspect::failure("INVALID_WORKSPACE", QStringLiteral("项目目录已变化，已停止分析。"));
        }
        job->done(result.success, result.text);
    }
}

void ToolRunModule::Release(AgentApp::AgentModuleApi*) {
    if (projects_ && subscription_) projects_->Unsubscribe(subscription_);
    subscription_ = 0;
    for (const auto& job : inspections_) job->invalidated.store(true);
    pool_.waitForDone();
    inspections_.clear();
    projects_ = nullptr;
}

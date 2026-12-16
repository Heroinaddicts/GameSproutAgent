#include "ProjectExecutionModule.h"
#include "AgentStateFile.h"

#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <algorithm>

bool ProjectExecutionModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api,projects_,ProjectModule);
}

bool ProjectExecutionModule::Launch(AgentApp::AgentModuleApi*) {
    path_ = QDir(projects_->DataDirectory()).filePath("project-execution.json");
    QJsonObject data;
    QString error;
    if (!AgentApp::StateFile::Load(path_,data,error)) { qCritical().noquote() << error; return false; }
    if (!data.isEmpty() && !data["submitted"].isArray()) return false;
    for (const auto value : data["submitted"].toArray()) {
        const auto row = value.toObject();
        ProjectExecutionWork work{row["project"].toString(),row["owner"].toString(),row["actor"].toString(),
                                  row["thread"].toString(),row["turn"].toString(),"recovering",row["ephemeral"].toBool()};
        if (work.projectId.isEmpty() || work.owner.isEmpty() || work.actor.isEmpty() || work.threadId.isEmpty()
            || entries_.contains(work.actor) || (row.contains("ephemeral") && !row["ephemeral"].isBool())
            || (work.ephemeral && work.actor == work.owner)) return false;
        entries_.insert(work.actor,{work,{},{},++sequence_,true});
    }
    pump_.setSingleShot(true);
    QObject::connect(&pump_,&QTimer::timeout,&pump_,[this]{ Pump(); });
    recovery_.setInterval(3000);
    QObject::connect(&recovery_,&QTimer::timeout,&recovery_,[this]{ Recheck(); });
    subscription_ = projects_->Subscribe([this]{ for (const auto& entry : std::as_const(entries_)) Changed(entry.work.projectId); });
    if (!entries_.isEmpty()) recovery_.start();
    return true;
}

void ProjectExecutionModule::Release(AgentApp::AgentModuleApi*) noexcept {
    pump_.stop();
    recovery_.stop();
    planner_.Close();
    planning_ = false;
    dirty_.clear();
    if (projects_ && subscription_) projects_->Unsubscribe(subscription_);
    listeners_.clear();
    recover_ = {};
    entries_.clear();
}

QList<ProjectExecutionWork> ProjectExecutionModule::Work(const QString& project) const {
    QList<ProjectExecutionWork> result;
    for (const auto& e : entries_) if (project.isEmpty() || e.work.projectId == project) {
        result.append(e.work);
        if (e.confirming) result.last().phase = "recovering";
    }
    std::sort(result.begin(),result.end(),[this](const auto& a,const auto& b){
        return entries_.constFind(a.actor)->sequence < entries_.constFind(b.actor)->sequence;
    });
    return result;
}

bool ProjectExecutionModule::Acquire(const QString& project,const QString& owner,const QString& actor,const QString& thread,
                                     Callback ready,Callback cancelled) {
    if (project.isEmpty() || owner.isEmpty() || actor.isEmpty() || !ready) return false;
    auto prepared = entries_.find(actor);
    if (prepared != entries_.end()) {
        if (prepared->work.phase != "queued" || prepared->ready || prepared->work.projectId != project ||
            prepared->work.owner != owner || (!prepared->work.threadId.isEmpty() && prepared->work.threadId != thread)) return false;
        prepared->work.threadId = thread;
        prepared->ready = std::move(ready);
        prepared->cancelled = std::move(cancelled);
        Changed(project);
        return true;
    }
    entries_.insert(actor,{{project,owner,actor,thread,{},"queued"},std::move(ready),std::move(cancelled),++sequence_});
    Changed(project);
    return true;
}

bool ProjectExecutionModule::Prepare(const QString& project,const QString& owner,const QString& actor,const QString& thread,
                                     Callback cancelled, bool bindOpened) {
    if (project.isEmpty() || owner.isEmpty() || actor.isEmpty() || (bindOpened && thread.isEmpty())) return false;
    auto it = entries_.find(actor);
    if (it != entries_.end()) {
        if (!bindOpened || it->ready || it->work.phase != "queued" || it->work.projectId != project ||
            it->work.owner != owner || (!it->work.threadId.isEmpty() && it->work.threadId != thread)) return false;
        it->work.threadId = thread;
        it->cancelled = std::move(cancelled);
        return true;
    }
    entries_.insert(actor,{{project,owner,actor,thread,{},"queued"},{},std::move(cancelled),++sequence_});
    Changed(project);
    return true;
}

bool ProjectExecutionModule::CancelQueued(const QString& actor) {
    auto it = entries_.find(actor);
    if (it == entries_.end() || it->work.phase != "queued") return false;
    auto entry = entries_.take(actor);
    Changed(entry.work.projectId);
    if (entry.cancelled) entry.cancelled();
    return true;
}

bool ProjectExecutionModule::Yield(const QString& actor,const QString& turn) {
    auto it = entries_.find(actor);
    if (turn.isEmpty() || it == entries_.end() || it->work.phase != "running" || it->work.turnId != turn) return false;
    it->work.phase = "yielded";
    Changed(it->work.projectId);
    return true;
}

bool ProjectExecutionModule::Reacquire(const QString& actor,const QString& turn,Callback ready) {
    auto it = entries_.find(actor);
    if (!ready || turn.isEmpty() || it == entries_.end() || it->work.phase != "yielded" || it->work.turnId != turn) return false;
    it->work.phase = "reacquiring";
    it->ready = std::move(ready);
    it->sequence = ++sequence_;
    Changed(it->work.projectId);
    return true;
}

void ProjectExecutionModule::Release(const QString& actor,const QString& turn) {
    auto it = entries_.find(actor);
    if (it == entries_.end() || it->work.turnId != turn || it->work.phase == "recovering") return;
    const auto entry = entries_.take(actor);
    if (entry.submitted) Save();
    Changed(entry.work.projectId);
}

bool ProjectExecutionModule::Submitting(const QString& actor,const QString& thread,bool ephemeral) {
    auto it = entries_.find(actor);
    if (it == entries_.end() || it->work.phase != "starting" || it->submitted || thread.isEmpty() ||
        (!it->work.threadId.isEmpty() && it->work.threadId != thread) || (ephemeral && it->work.owner == actor)) return false;
    it->work.threadId = thread;
    it->work.ephemeral = ephemeral;
    it->submitted = true;
    if (Save()) return true;
    it->submitted = false;
    return false;
}

void ProjectExecutionModule::AwaitingConfirmation(const QString& actor,const QString& thread) {
    auto it = entries_.find(actor);
    if (it == entries_.end() || !it->submitted || it->confirming ||
        it->work.phase != "starting" || it->work.threadId != thread) return;
    // Retain the existing slot and journal. Only a disconnect hands it to Recheck().
    it->confirming = true;
    Changed(it->work.projectId);
}

void ProjectExecutionModule::Started(const QString& project,const QString& owner,const QString& actor,const QString& thread,const QString& turn) {
    if (project.isEmpty() || actor.isEmpty() || owner.isEmpty() || thread.isEmpty() || turn.isEmpty()) return;
    auto it = entries_.find(actor);
    if (it != entries_.end() && it->work.turnId == turn &&
        (it->work.phase != "recovering" || it->releasePending)) return;
    const bool ephemeral = it != entries_.end() && it->work.projectId == project && it->work.owner == owner &&
                           it->work.threadId == thread && it->work.ephemeral;
    entries_.insert(actor,{{project,owner,actor,thread,turn,"running",ephemeral},{},{},++sequence_,true});
    Save();
    Changed(project);
}

void ProjectExecutionModule::Disconnected() {
    const auto actors = entries_.keys();
    for (const auto& actor : actors) {
        auto it = entries_.find(actor);
        if (it == entries_.end()) continue;
        const auto project = it->work.projectId;
        if (!it->submitted) {
            entries_.erase(it);
        } else {
            it->work.phase = "recovering";
            it->confirming = false;
            it->ready = {};
            it->cancelled = {};
        }
        Changed(project);
    }
    Recheck();
}

void ProjectExecutionModule::Reconcile(const QString& project,const QString& owner,const QString& actor,const QString& thread,
                                       const QString& active,const QSet<QString>& terminal) {
    auto it = entries_.find(actor);
    if (it != entries_.end()) {
        const auto& work = it->work;
        if (work.projectId != project || work.owner != owner ||
            (!work.threadId.isEmpty() && work.threadId != thread)) return;
        if (!work.turnId.isEmpty() && work.turnId != active && !terminal.contains(work.turnId)) return;
    }
    if (!active.isEmpty()) { Started(project,owner,actor,thread,active); return; }
    if (it == entries_.end() || !it->submitted) return;
    if (it->work.turnId.isEmpty() && it->work.phase != "recovering") return;
    CommitReconciledRelease(it);
}

void ProjectExecutionModule::CommitReconciledRelease(QHash<QString,Entry>::iterator it) {
    const auto project = it->work.projectId;
    if (Save(it->work.actor)) {
        entries_.erase(it);
        Changed(project);
        return;
    }
    // Keep the confirmation on this entry. A replacement turn gets its own entry and cannot inherit a retry.
    it->releasePending = true;
    if (it->work.phase != "recovering") {
        it->work.phase = "recovering";
        it->ready = {};
        it->cancelled = {};
        Changed(project);
    }
    if (!recovery_.isActive()) recovery_.start();
}

quint64 ProjectExecutionModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++token_,std::move(listener));
    return token_;
}

void ProjectExecutionModule::Changed(const QString& project) {
    dirty_.insert(project);
    if (!planning_ && !pump_.isActive()) pump_.start(0);
}

void ProjectExecutionModule::Pump() {
    auto projects = std::exchange(dirty_,{});
    struct Candidate { QString actor, phase; quint64 order; bool ready; };
    QList<Candidate> snapshot;
    snapshot.reserve(entries_.size());
    for (const auto& e : std::as_const(entries_))
        snapshot.append({e.work.actor,e.work.phase,e.sequence,bool(e.ready)});
    const auto mode = projects_->ExecutionMode();
    planning_ = true;
    // The short queue must publish a recovery/queue transition on this pump.
    // Only send bulk sorts across threads, never callbacks or mutable entries.
    const bool bulk = snapshot.size() > 16;
    auto plan = [items=std::move(snapshot),mode]() mutable {
        QList<Candidate> result;
        const bool serial = mode == ProjectCollaborationMode::Serial;
        std::sort(items.begin(),items.end(),[](const auto& a,const auto& b){ return a.order<b.order; });
        for (const auto& item : std::as_const(items)) {
            if (serial && (item.phase=="running" || item.phase=="starting" || item.phase=="recovering"))
                return QList<Candidate>{};
            if (item.phase!="queued" && item.phase!="reacquiring") continue;
            // A prepared but not yet open session retains the first position in serial mode.
            if (serial || item.ready) result.append(item);
        }
        if (serial && !result.isEmpty()) result.resize(result.first().ready ? 1 : 0);
        return result;
    };
    auto commit = [this,projects=std::move(projects),mode](const QList<Candidate>& ready) mutable {
        planning_ = false;
        // Reentrant starts change the global gate in serial mode. In parallel
        // mode recheck each actor's generation, including after a cancellation.
        for (const auto& candidate : ready) {
            if ((mode==ProjectCollaborationMode::Serial && !dirty_.isEmpty()) || mode!=projects_->ExecutionMode()) break;
            auto entry=entries_.find(candidate.actor);
            if (entry==entries_.end() || entry->sequence!=candidate.order ||
                entry->work.phase!=candidate.phase || !entry->ready) continue;
            entry->work.phase = entry->work.phase == "queued" ? "starting" : "running";
            auto start=std::move(entry->ready);
            entry->cancelled={};
            projects.insert(entry->work.projectId);
            start();
        }
        if (!dirty_.isEmpty() && !pump_.isActive()) pump_.start(0);
        for (const auto& project : projects) {
            const auto tokens = listeners_.keys();
            for (const auto token : tokens) {
                const auto listener = listeners_.value(token);
                if (listener) listener(project);
            }
        }
    };
    if (bulk) planner_.Post(std::move(plan),std::move(commit));
    else commit(plan());
}

bool ProjectExecutionModule::Save(const QString& releasedActor) const {
    QJsonArray rows;
    for (const auto& e : entries_) if (e.submitted && e.work.actor != releasedActor) {
        const auto& w = e.work;
        rows.append(QJsonObject{{"project",w.projectId},{"owner",w.owner},{"actor",w.actor},{"thread",w.threadId},
                                {"turn",w.turnId},{"ephemeral",w.ephemeral}});
    }
    QString error;
    if (AgentApp::StateFile::Save(path_,{{"submitted",rows}},error)) return true;
    qCritical().noquote() << error;
    return false;
}

void ProjectExecutionModule::SetRecoveryHandler(std::function<void(const ProjectExecutionWork&)> handler) {
    recover_ = std::move(handler);
}

void ProjectExecutionModule::Remember(const QString& project,const QString& owner,const QString& actor,
                                      const QString& thread,const QString& turn) {
    if (project.isEmpty() || owner.isEmpty() || actor.isEmpty() || thread.isEmpty() || entries_.contains(actor)) return;
    // Submitting journals a real start before the native RPC. Launch already
    // restored those entries, including starts still awaiting a turn ID.
    // A dispatch hint alone belongs to foreground receipt reconciliation.
    if (turn.trimmed().isEmpty()) return;
    entries_.insert(actor,{{project,owner,actor,thread,turn,"recovering"},{},{},++sequence_,true});
    Save();
    Changed(project);
    if (!recovery_.isActive()) recovery_.start();
}

void ProjectExecutionModule::Recheck() {
    bool outstanding = false;
    for (const auto& actor : entries_.keys()) {
        auto it = entries_.find(actor);
        if (it == entries_.end() || it->work.phase != "recovering") continue;
        outstanding = true;
        if (it->releasePending) {
            CommitReconciledRelease(it);
        } else if (recover_) {
            const auto work = it->work;
            recover_(work);
        }
    }
    if (outstanding && !recovery_.isActive()) recovery_.start();
    if (!outstanding) recovery_.stop();
}

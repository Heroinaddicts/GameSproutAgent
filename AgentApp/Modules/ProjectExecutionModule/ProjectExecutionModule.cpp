#include "ProjectExecutionModule.h"
#include "AgentStateFile.h"

#include <QDebug>
#include <QDir>
#include <QJsonArray>
#include <QStringList>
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
    // The transport has stopped. A last local commit must not restart native recovery.
    if (std::any_of(entries_.cbegin(),entries_.cend(),[](const Entry& entry) {
            return entry.pending != Entry::Pending::None;
        }) && !Save()) qWarning("Uncommitted execution changes remain for restart reconciliation");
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
        auto& work = result.last();
        using Recovery = ProjectExecutionWork::Recovery;
        if (e.confirming) {
            work.phase = "recovering";
            work.recovery = Recovery::AwaitingConfirmation;
        } else if (e.pending != Entry::Pending::None) {
            work.recovery = Recovery::Save;
        } else if (work.phase == "recovering") {
            work.recovery = recover_ ? Recovery::Reconcile : Recovery::Unavailable;
        }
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
        prepared->prepared = false;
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
        it->prepared = false;
        it->cancelled = std::move(cancelled);
        return true;
    }
    Entry entry{{project,owner,actor,thread,{},"queued"},{},std::move(cancelled),++sequence_};
    entry.prepared = !bindOpened;
    entries_.insert(actor,std::move(entry));
    Changed(project);
    return true;
}

bool ProjectExecutionModule::ReleasePrepared(const QString& actor) {
    auto it = entries_.find(actor);
    if (it == entries_.end() || !it->prepared || it->submitted || it->ready || it->work.phase != "queued")
        return false;
    // A failed preflight belongs to its dispatch. Do not run the user's cancellation callback.
    const auto project = it->work.projectId;
    entries_.erase(it);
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
    if (it == entries_.end() || it->work.turnId != turn || it->work.phase == "recovering" || it->confirming) return;
    CommitRelease(it);
}

bool ProjectExecutionModule::Submitting(const QString& actor,const QString& thread,quint64 request,bool ephemeral) {
    auto it = entries_.find(actor);
    if (!request || it == entries_.end() || it->work.phase != "starting" || it->submitted || thread.isEmpty() ||
        (!it->work.threadId.isEmpty() && it->work.threadId != thread) || (ephemeral && it->work.owner == actor)) return false;
    it->work.threadId = thread;
    it->work.ephemeral = ephemeral;
    it->submitted = true;
    it->request = request;
    if (Save()) return true;
    it->request = 0;
    it->submitted = false;
    return false;
}

void ProjectExecutionModule::AwaitingConfirmation(const QString& actor,const QString& thread,quint64 request) {
    auto it = entries_.find(actor);
    if (!request || it == entries_.end() || it->request != request || !it->submitted || it->confirming ||
        it->work.phase != "starting" || it->work.threadId != thread) return;
    // Retain the existing slot and journal. Only a disconnect hands it to Recheck().
    it->confirming = true;
    Changed(it->work.projectId);
}

bool ProjectExecutionModule::RejectSubmission(const QString& actor,const QString& thread,quint64 request) {
    auto it = entries_.find(actor);
    if (!request || it == entries_.end() || it->request != request || !it->submitted ||
        it->work.phase != "starting" || it->work.threadId != thread || !it->work.turnId.isEmpty()) return false;
    it->request = 0;
    it->confirming = false;
    CommitRelease(it);
    return true;
}

void ProjectExecutionModule::Started(const QString& project,const QString& owner,const QString& actor,const QString& thread,const QString& turn) {
    if (project.isEmpty() || actor.isEmpty() || owner.isEmpty() || thread.isEmpty() || turn.isEmpty()) return;
    auto it = entries_.find(actor);
    if (it != entries_.end()) {
        if (it->work.projectId != project || it->work.owner != owner ||
            (!it->work.threadId.isEmpty() && it->work.threadId != thread)) return;
        if (it->work.turnId == turn &&
            (it->work.phase != "recovering" || it->pending == Entry::Pending::Release)) return;
    }
    RecordTurn({project,owner,actor,thread,turn,"running",it != entries_.end() && it->work.ephemeral});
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
    CommitRelease(it);
}

void ProjectExecutionModule::CommitRelease(QHash<QString,Entry>::iterator it) {
    const auto project = it->work.projectId;
    if (!it->submitted) {
        entries_.erase(it);
        Changed(project);
        return;
    }
    // Keep the confirmed release on this generation until the journal commits.
    // A different native turn replaces the entire Entry, including this retry.
    it->pending = Entry::Pending::Release;
    it->work.phase = "recovering";
    it->ready = {};
    it->cancelled = {};
    if (!Save()) {
        Changed(project);
        if (!recovery_.isActive()) recovery_.start();
    }
}

void ProjectExecutionModule::RecordTurn(ProjectExecutionWork work) {
    // Once the server has started a turn, rolling it back would free a live slot.
    // Keep its real phase and identity. The durable pre-send row survives a crash.
    Entry entry{work,{},{},++sequence_,true};
    entry.pending = Entry::Pending::Update;
    entries_.insert(work.actor,std::move(entry));
    if (!Save()) {
        Changed(work.projectId);
        if (!recovery_.isActive()) recovery_.start();
    }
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

bool ProjectExecutionModule::Save() {
    QJsonArray rows;
    for (const auto& e : std::as_const(entries_)) if (e.submitted && e.pending != Entry::Pending::Release) {
        const auto& w = e.work;
        rows.append(QJsonObject{{"project",w.projectId},{"owner",w.owner},{"actor",w.actor},{"thread",w.threadId},
                                {"turn",w.turnId},{"ephemeral",w.ephemeral}});
    }
    QString error;
    if (!AgentApp::StateFile::Save(path_,{{"submitted",rows}},error)) {
        qCritical().noquote() << error;
        return false;
    }
    // This one atomic replacement includes all pending changes. Publish them
    // together, never by running a delayed release keyed only by actor name.
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->pending != Entry::Pending::None) Changed(it->work.projectId);
        if (it->pending == Entry::Pending::Release) it = entries_.erase(it);
        else {
            it->pending = Entry::Pending::None;
            ++it;
        }
    }
    return true;
}

void ProjectExecutionModule::SetRecoveryHandler(std::function<bool(const ProjectExecutionWork&)> handler) {
    recover_ = std::move(handler);
    for (const auto& e : std::as_const(entries_))
        if (e.work.phase == "recovering") Changed(e.work.projectId);
}

void ProjectExecutionModule::Remember(const QString& project,const QString& owner,const QString& actor,
                                      const QString& thread,const QString& turn) {
    if (project.isEmpty() || owner.isEmpty() || actor.isEmpty() || thread.isEmpty() || entries_.contains(actor)) return;
    // Submitting journals a real start before the native RPC. Launch already
    // restored those entries, including starts still awaiting a turn ID.
    // A dispatch hint alone belongs to foreground receipt reconciliation.
    if (turn.trimmed().isEmpty()) return;
    RecordTurn({project,owner,actor,thread,turn,"recovering"});
    if (!recovery_.isActive()) recovery_.start();
}

QString ProjectExecutionModule::Recheck() {
    QStringList results;
    const auto pending = [](const Entry& entry) { return entry.pending != Entry::Pending::None; };
    if (std::any_of(entries_.cbegin(),entries_.cend(),pending))
        results.append(Save() ? QStringLiteral("已保存执行状态。")
                              : QStringLiteral("保存执行状态失败，已保留执行位，请检查数据目录后重试。"));
    int requested = 0, confirming = 0, unavailable = 0, busy = 0;
    for (const auto& actor : entries_.keys()) {
        auto it = entries_.find(actor);
        if (it == entries_.end()) continue;
        if (it->confirming) ++confirming;
        if (it->work.phase != "recovering" || pending(*it)) continue;
        if (const auto recover = recover_) {
            auto work = it->work;
            work.recovery = ProjectExecutionWork::Recovery::Reconcile;
            if (recover(work)) ++requested;
            else ++busy;
        } else {
            ++unavailable;
        }
    }
    const bool outstanding = std::any_of(entries_.cbegin(),entries_.cend(),[&](const Entry& entry) {
        return pending(entry) || entry.work.phase == "recovering";
    });
    if (outstanding && !recovery_.isActive()) recovery_.start();
    if (!outstanding) recovery_.stop();
    if (requested) results.append(QStringLiteral("已受理 %1 项核对。").arg(requested));
    if (confirming) results.append(QStringLiteral("%1 项仍在等待在线提交确认，暂不能重复核对。").arg(confirming));
    if (unavailable) results.append(QStringLiteral("%1 项核对服务尚未就绪，请稍后重试。").arg(unavailable));
    if (busy) results.append(QStringLiteral("%1 项正在核对或等待线程可用，将自动重试。").arg(busy));
    return results.isEmpty() ? QStringLiteral("当前没有待核对的执行。") : results.join(' ');
}

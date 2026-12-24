#pragma once

#include "ReaInspect.h"
#include "Resources.h"
#include <QDeadlineTimer>
#include <QThreadStorage>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <functional>
#include <vector>

namespace ReaService {
struct Project {
    QString id, root, drive;
    bool operator==(const Project&) const = default;
    bool valid() const {
        if (id.isEmpty() || root.isEmpty() || ProjectFileAccess::isLink(QFileInfo(root))) return false;
        const auto binding=ProjectFileAccess::DriveBinding::forPath(root);
        return binding.matches(drive) && ProjectFileAccess::Directory(root,&binding).resolved==root && binding.current();
    }
};

// Peer 0 is the inherited control stream. Neither a caller-supplied project
// nor a tool argument can influence the grant or impersonate a preview.
struct Scope {
    Project project;
    quint64 peer=0;
    QString grant, lease, thread;
    bool operator==(const Scope&) const = default;
};

struct Request {
    Scope scope;
    QString id;
    QJsonObject args;
    QDeadlineTimer wait{30000,Qt::PreciseTimer};
    QDeadlineTimer total{55000,Qt::PreciseTimer};
    std::atomic_bool cancelled{false};

    bool light() const {
        const auto view=args.value("view").toString();
        return view=="catalog" || view=="inventory";
    }
};

using Task=std::shared_ptr<Request>;

struct State {
    // Destruction order matters. Release the lease only after the worker's
    // last SDK process and snapshot have been closed on their owning thread.
    std::shared_ptr<Lease> permit;
    ReaInspect::PageCache cache;
};

// The event loop owns scopes, queue state and worker assignment. A worker's
// only mutable data outside it is thread-local. Expiry reaps even unobserved
// retained processes after 30 seconds without a request.
struct Worker {
    QThreadStorage<State*> state;
    QThreadPool pool;
    Task active;
    Scope scope;
    QString path,other;
    std::weak_ptr<Lease> permit;
    quint64 sequence=0;
    explicit Worker() {
        pool.setMaxThreadCount(1);
        pool.setExpiryTimeout(30000);
    }
    void forget() {
        if (scope.project.id.isEmpty()) return;
        scope={};
        permit.reset();
        path.clear();
        other.clear();
        if (active) active->cancelled=true;
        pool.start([this]{ state.setLocalData(nullptr); });
    }
};

class Dispatcher final : public QObject {
    QString data;
    ReaRuntime::Verifier verifier;
    std::vector<std::unique_ptr<Worker>> heavy;
    Worker light;
    QList<Task> waiting;
    QTimer admission;
    QTimer idle;
    Contention contention;
    QDeadlineTimer yield;
    quint64 sequence=0;
    bool processing=false;

    template<class F>
    void each(F f) {
        f(light);
        for (const auto& slot : heavy) f(*slot);
    }

    qsizetype next(bool metadata) const {
        for (qsizetype i=0; i<waiting.size(); ++i)
            if (waiting.at(i)->light()==metadata) return i;
        return -1;
    }

    // Rotate the served project, then source, then thread to the tail of
    // its class. Preserve FIFO within each scope, even with one free slot.
    Task take(qsizetype i) {
        const auto job=waiting.takeAt(i);
        const auto& scope=job->scope;
        const auto project=std::stable_partition(waiting.begin(),waiting.end(),[&](const Task& other){
            return job->light()!=other->light() || other->scope.project.id!=scope.project.id;
        });
        const auto source=std::stable_partition(project,waiting.end(),[&](const Task& other){
            return other->scope.peer!=scope.peer || other->scope.grant!=scope.grant;
        });
        std::stable_partition(source,waiting.end(),[&](const Task& other){return other->scope!=scope;});
        return job;
    }

    void trim(bool justCompleted=false) {
        Worker* oldest=nullptr;
        for (const auto& worker : heavy) {
            if (worker->active || worker->permit.expired()) continue;
            if (!oldest || worker->sequence<oldest->sequence) oldest=worker.get();
        }
        if (!oldest) idle.stop();
        else if (!idle.isActive()) idle.start();
        if (!yield.hasExpired() || (!oldest && !justCompleted) || !contention.othersWaiting()) return;
        // An SDK snapshot can live for 30 seconds. When another process is
        // waiting, release idle capacity and give it an admission interval.
        if (oldest) oldest->forget();
        yield=QDeadlineTimer(150,Qt::PreciseTimer);
    }

    Worker* select(const Request& job,int available) {
        const auto path=job.args.value("path").toString();
        const auto other=job.args.value("other").toString();
        Worker* best=nullptr;
        int score=-1;
        for (const auto& slot : heavy) {
            auto& w=*slot;
            if (w.active) continue;
            const auto held=w.permit.lock();
            if (held && held->slot>=available) { w.forget(); continue; }
            // Affinity is a hint. Execute always reopens and authenticates both inputs.
            const bool same=w.scope==job.scope && !job.scope.thread.isEmpty();
            const int priority=same && w.path==path && w.other==other ? 3 :
                same ? 2 : w.scope.project.id.isEmpty() ? 1 : 0;
            if (priority>score || (priority==score && w.sequence<best->sequence)) {
                best=&w;
                score=priority;
            }
        }
        return best;
    }

    void start(Worker& worker,Task job,std::shared_ptr<Lease> permit) {
        const bool retain=!job->light() && !job->scope.thread.isEmpty();
        const bool same=retain && worker.scope==job->scope;
        worker.active=job;
        worker.scope=job->scope;
        worker.sequence=++sequence;
        worker.path=job->args.value("path").toString();
        worker.other=job->args.value("other").toString();
        worker.permit=permit;
        if (job->scope.peer) running(*job);
        worker.pool.start([this,&worker,job,same,retain,permit=std::move(permit)]() mutable {
            auto& state=worker.state;
            if (!same) state.setLocalData(nullptr);
            if (!state.localData()) state.setLocalData(new State);
            auto& local=*state.localData();
            local.permit=std::move(permit);
            const auto stop=[&] { return job->cancelled.load() || job->total.hasExpired(); };
            const auto& project=job->scope.project;
            auto result=ReaInspect::Execute(project.root,job->args,stop,project.drive,data,local.cache,retain,verifier);
            // A rejected input must retire the live SDK session and release
            // its permit, but cannot invalidate other successful pages in
            // the same scope. Every lookup reopens and hashes both inputs.
            if (!result.success && local.cache.snapshot) {
                local.cache.snapshot->close();
                if (local.cache.snapshot->trace.stopFailed)
                    result=ReaInspect::failure("PROCESS_STOP_FAILED",ReaOfficial::message("PROCESS_STOP_FAILED"));
                local.cache.snapshot.reset();
            }
            const bool keep=retain && !stop() && (result.success ||
                (result.details.value("code")!="PROCESS_STOP_FAILED" && local.cache.hasVerifiedPages() && project.valid()));
            if (!keep) state.setLocalData(nullptr);
            else if (!local.cache.snapshot || !local.cache.snapshot->server) local.permit.reset();
            QMetaObject::invokeMethod(this,[this,&worker,job,keep,result=std::move(result)]() mutable {
                worker.active.reset();
                const bool cancelled=job->cancelled.load(), expired=job->total.hasExpired();
                if (result.details.value("code")!="PROCESS_STOP_FAILED") {
                    if (cancelled) result=ReaInspect::stopped();
                    else if (expired) result=timeout();
                }
                if ((!keep && !result.success) || cancelled || expired) worker.forget();
                finish(*job,result);
                if (!job->light()) trim(true);
                pump();
            },Qt::QueuedConnection);
        });
    }

    static ReaInspect::Result timeout() {
        return ReaInspect::failure("REA_TIMEOUT",QStringLiteral("已超过本次 REA 请求的等待或执行期限。"));
    }

    void pump() {
        if (processing) return;
        processing=true;
        for (qsizetype i=waiting.size(); i-->0;) {
            const auto job=waiting.at(i);
            if (!job->cancelled.load() && !job->wait.hasExpired()) continue;
            waiting.removeAt(i);
            finish(*job,job->cancelled.load()?ReaInspect::stopped():timeout());
        }
        if (!light.active) {
            const auto i=next(true);
            if (i>=0) start(light,take(i),{});
        }
        bool blocked=false;
        while (yield.hasExpired()) {
            const auto index=next(false);
            if (index<0) break;
            const auto capacity=Capacity::current();
            const auto task=waiting.at(index);
            auto* worker=select(*task,capacity.available);
            bool failure=!capacity.limit;
            if (!failure && (!worker || !capacity.available)) break;
            std::shared_ptr<Lease> permit;
            if (!failure) {
                permit=worker->permit.lock();
                if (!permit) permit=Lease::acquire(capacity.available,failure);
                if (!permit && !failure) {
                    // All OS slots held. Reassign an idle retained backend
                    // before waiting. Never take a second lease to replace it.
                    for (const auto& slot : heavy) {
                        if (slot->active) continue;
                        auto held=slot->permit.lock();
                        if (held && held->slot<capacity.available) {
                            worker=slot.get();
                            permit=std::move(held);
                            break;
                        }
                    }
                }
            }
            if (failure) {
                waiting.removeAt(index);
                finish(*task,ReaInspect::failure("REA_RESOURCE_UNAVAILABLE",QStringLiteral("无法确认本机分析资源配额。")));
                continue;
            }
            if (!permit) { blocked=true; break; }
            start(*worker,take(index),std::move(permit));
        }
        contention.waiting(blocked);
        if (waiting.isEmpty()) admission.stop();
        else if (!admission.isActive()) admission.start();
        processing=false;
    }

public:
    std::function<void(const Request&,const ReaInspect::Result&)> finish;
    std::function<void(const Request&)> running;
    explicit Dispatcher(int capacity) {
        for (int i=0;i<capacity;++i) heavy.push_back(std::make_unique<Worker>());
        admission.setInterval(50);
        connect(&admission,&QTimer::timeout,this,[this]{ pump(); });
        idle.setInterval(100);
        connect(&idle,&QTimer::timeout,this,[this]{ trim(); });
    }
    void configure(QString directory) { data=std::move(directory); }

    void submit(Task job) {
        // Separate queue budgets for metadata and file work. A single project
        // cannot consume the whole class by opening more threads or grants.
        const bool metadata=job->light();
        int total=0, project=0;
        for (const auto& other : std::as_const(waiting)) {
            if (other->light()!=metadata) continue;
            ++total;
            if (other->scope.project.id==job->scope.project.id) ++project;
        }
        if (total>=(metadata ? 32 : 96) || project>=(metadata ? 8 : 32))
            return finish(*job,ReaInspect::failure("REA_QUEUE_LIMIT",QStringLiteral("本轮待处理的分析请求已达上限。")));
        waiting.append(std::move(job));
        pump();
    }

    template<class Predicate>
    void cancel(Predicate matches,bool clear=false) {
        each([&](Worker& w) {
            if (w.active && matches(w.active->scope,w.active->id)) w.active->cancelled=true;
            if (clear && matches(w.scope,QString{})) w.forget();
        });
        for (const auto& job : waiting)
            if (matches(job->scope,job->id)) job->cancelled=true;
        pump();
    }

    ~Dispatcher() override {
        each([](Worker& w) { if (w.active) w.active->cancelled=true; });
        each([](Worker& w) { w.pool.waitForDone(); });
    }
};
} // namespace ReaService

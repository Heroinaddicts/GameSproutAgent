#pragma once

#include "../../../Modules/Shared/ProjectFileAccess.h"
#include <QTemporaryDir>
#include <QProcessEnvironment>
#include "../../../Modules/Shared/ManagedProcess.h"
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QProcess>
#include <QVariant>
#include <atomic>
#include <cstdio>
#include <optional>

namespace ToolProcess {
enum class Outcome { End, Failed, Timeout, Cancelled };

struct HostSettings {
    QString reaRoot;
    bool trace;
};

// Initialize once on the host thread, before scheduling any tool. Workers
// only read the immutable snapshot. Standalone tools use product defaults.
inline const HostSettings& hostSettings(const QCoreApplication* app = nullptr) {
    static const HostSettings settings{
        app ? app->property("agentapp.reaRoot").toString() : QString{},
        app && app->property("agentapp.toolTrace").toBool()
    };
    return settings;
}

// Copies share an absolute deadline. A subsequent RPC or a short wait never
// starts a new window. A zero budget is observational only.
struct Budget {
    int ms = 0;
    QDeadlineTimer deadline{QDeadlineTimer::Forever};
    Budget() = default;
    explicit Budget(int milliseconds) : ms(milliseconds), deadline(milliseconds,Qt::PreciseTimer) {}
    int slice(int maximum) const { return ms ? int(qMin<qint64>(maximum,deadline.remainingTime())) : maximum; }
};

struct Trace {
    const char* op;
    quint64 call = 0;
    mutable bool stopFailed = false;
    explicit Trace(const char* operation) : op(operation) {
        static std::atomic<quint64> sequence{0};
        if (hostSettings().trace) call = sequence.fetch_add(1,std::memory_order_relaxed) + 1;
    }
};

// Only fixed labels and local counters reach stderr. Never log process
// arguments, request ids, filesystem paths, output or environment values.
class Phase {
public:
    struct Sample { Outcome outcome; qint64 elapsed, remaining; };
private:
    const Trace& trace;
    const char* name;
    Budget budget;
    qint64 startNs = 0;

    static qint64 now() { return QDeadlineTimer::current(Qt::PreciseTimer).deadlineNSecs(); }
    void mark(const char* event,Sample point) const {
        if (!trace.call) return;
        std::fprintf(stderr,"AgentApp tool pid=%lld op=%s phase=%s event=%s elapsed_ms=%lld budget_ms=%d remaining_ms=%lld call=%llu\n",
            static_cast<long long>(QCoreApplication::applicationPid()),trace.op,name,event,
            static_cast<long long>(point.elapsed),budget.ms,static_cast<long long>(point.remaining),
            static_cast<unsigned long long>(trace.call));
        std::fflush(stderr);
    }
public:
    Phase(const Trace& operation,const char* label,Budget window = {})
        : trace(operation),name(label),budget(window) {
        if (trace.call) { startNs=now(); mark("begin",sample()); }
    }
    Phase(const Phase&) = delete;
    Phase& operator=(const Phase&) = delete;
    ~Phase() { finish(Outcome::Failed); }
    const Trace& operation() const { return trace; }
    // Use one monotonic observation for both the commit decision and the
    // diagnostic. A blocked log sink cannot change an already sampled result.
    Sample sample(Outcome outcome = Outcome::End) const {
        if (!trace.call && !budget.ms) return {outcome,0,-1};
        constexpr qint64 nsPerMs=1000000;
        const qint64 at=now();
        // An already expired QDeadlineTimer can use the minimum qint64.
        // Compare before subtracting, then round positive remainders up.
        const qint64 limit=budget.deadline.deadlineNSecs();
        const qint64 remaining=!budget.ms ? -1 : limit<=at ? 0 : 1+(limit-at-1)/nsPerMs;
        if (outcome==Outcome::End && remaining==0) outcome=Outcome::Timeout;
        return {outcome,(at-startNs)/nsPerMs,remaining};
    }
    Outcome finish(Sample point) {
        if (name) {
            switch (point.outcome) {
            case Outcome::End: mark("end",point); break;
            case Outcome::Failed: mark("failed",point); break;
            case Outcome::Timeout: mark("timeout",point); break;
            case Outcome::Cancelled: mark("cancelled",point); break;
            }
            name = nullptr;
        }
        return point.outcome;
    }
    Outcome finish(Outcome outcome = Outcome::End) {
        return name ? finish(sample(outcome)) : outcome;
    }
};

// Only the trusted REA process sees this per-call directory. The host creates
// it under its private data root and pins it until the process has stopped.
class Scratch {
    const Trace& trace;
    std::unique_ptr<ProjectFileAccess::Directory> parent;
    std::unique_ptr<QTemporaryDir> temp;
    std::unique_ptr<ProjectFileAccess::Directory> pin;
public:
    Scratch(const Trace& operation, const QString& data) : trace(operation) {
        const auto drive = ProjectFileAccess::DriveBinding::forPath(data);
        if (!drive.available() || drive.mapped() || QDir(data).isRoot() ||
            ProjectFileAccess::isLink(QFileInfo(data))) return;
        parent = std::make_unique<ProjectFileAccess::Directory>(data);
        if (parent->resolved != data) return;
        temp = std::make_unique<QTemporaryDir>(QDir(data).filePath("rea-XXXXXX"));
        if (!temp->isValid()) return;
        pin = std::make_unique<ProjectFileAccess::Directory>(temp->path());
    }
    bool current() const {
        if (!pin || pin->resolved != temp->path() || ProjectFileAccess::isLink(QFileInfo(temp->path()))) return false;
#ifdef Q_OS_MACOS
        if (!parent->current() || !pin->current()) return false;
#endif
        return true;
    }
    QString path() const { return temp->path(); }
    QString filePath(const QString& relative) const { return temp->filePath(relative); }
    QProcessEnvironment environment(const QString& node) const {
        QProcessEnvironment env;
        const auto root = QDir::toNativeSeparators(path());
        for (const auto key : {"TEMP","TMP","TMPDIR","HOME","USERPROFILE","LOCALAPPDATA","APPDATA","XDG_CACHE_HOME"})
            env.insert(key, root);
        env.insert("PATH", QFileInfo(node).absolutePath());
#ifdef Q_OS_WIN
        wchar_t windows[MAX_PATH+1]{};
        const auto length = GetWindowsDirectoryW(windows, MAX_PATH+1);
        if (length && length <= MAX_PATH) env.insert("SystemRoot",QString::fromWCharArray(windows,int(length)));
#endif
        return env;
    }
    ~Scratch() {
        if (!temp || !temp->isValid()) return;
        if (trace.stopFailed || !current()) {
            temp->setAutoRemove(false);
            return;
        }
        Phase phase(trace,"cleanup");
        pin.reset();
        phase.finish(temp->remove() ? Outcome::End : Outcome::Failed);
    }
};

template<class Stop>
Outcome start(QProcess& process,const QString& program,const QStringList& args,const Stop& stop,
              const Trace& trace,const char* label,int timeoutMs) {
    const Budget budget(timeoutMs);
    Phase phase(trace,label,budget);
    if (stop()) return phase.finish(Outcome::Cancelled);
    if (!ManagedProcess::prepare(process)) return phase.finish(Outcome::Failed);
    process.start(program,args);
    for (;;) {
        if (stop()) return phase.finish(Outcome::Cancelled);
        const int slice = budget.slice(50);
        if (!slice) return phase.finish(Outcome::Timeout);
        if (process.state() == QProcess::Running) return phase.finish();
        if (process.state() != QProcess::Starting) return phase.finish(Outcome::Failed);
        // One start only. Observe the in-flight launch until it settles.
        process.waitForStarted(slice);
    }
}

inline bool stop(QProcess& process,const Trace& trace,int killMs,int gracefulMs = 0) {
    const Budget budget(gracefulMs+killMs);
    Phase phase(trace,"process_stop",budget);
    const bool stopped = ManagedProcess::stop(process,killMs,gracefulMs);
    if (!stopped) trace.stopFailed = true;
    phase.finish(stopped ? Outcome::End : Outcome::Timeout);
    return stopped;
}
}

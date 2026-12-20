#pragma once

#include <QDeadlineTimer>
#include <QProcess>
#include <QThread>
#include <QVariant>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <csignal>
#include <libproc.h>
#include <unistd.h>
#include <vector>
#endif

// For trusted host helpers. A process session is a lifetime boundary only.
// Untrusted workloads still require the isolated Linux supervisor.
namespace ManagedProcess {
#ifdef Q_OS_MACOS
inline constexpr char Session[] = "_agentapp_managed_session";

// The app server may assign a command its own process group. A parent/child
// walk loses such a command when the server exits and launchd adopts it.
// Only signal processes still in the dedicated session we created.
inline bool drainSession(pid_t session,const QDeadlineTimer& deadline) {
    const auto host = ::getsid(0);
    if (host<0 || session<=1 || session==host) return false;
    int empty = 0;
    do {
        const int estimate = ::proc_listpids(PROC_RUID_ONLY,::getuid(),nullptr,0);
        if (estimate<=0) return false;
        std::vector<pid_t> ids(estimate/sizeof(pid_t)+64);
        const int capacity = int(ids.size()*sizeof(pid_t));
        const int bytes = ::proc_listpids(PROC_RUID_ONLY,::getuid(),ids.data(),capacity);
        if (bytes<=0 || bytes%sizeof(pid_t)) return false;
        bool clear = bytes<capacity;
        for (size_t i=0; i<bytes/sizeof(pid_t); ++i) {
            const auto pid = ids[i];
            if (pid<=1) continue;
            const auto sid = ::getsid(pid);
            if (sid<0 && errno!=ESRCH) return false;
            if (sid!=session) continue;
            clear = false;
            if (::kill(pid,SIGKILL) && errno!=ESRCH) return false;
        }
        // A descendant might have forked while this snapshot was being
        // gathered. Require two complete, empty snapshots before release.
        empty = clear ? empty+1 : 0;
        if (empty==2) return true;
        if (!clear) QThread::msleep(5);
    } while (!deadline.hasExpired());
    return false;
}
#endif

inline bool prepare(QProcess& process) {
    if (process.state()!=QProcess::NotRunning) return false;
#ifdef Q_OS_MACOS
    if (process.property(Session).toLongLong() > 1) return false;
    auto params = process.unixProcessParameters();
    params.flags |= QProcess::UnixProcessFlag::CreateNewSession;
    process.setUnixProcessParameters(params);
    if (!process.property(Session).isValid()) {
        process.setProperty(Session,0);
        QObject::connect(&process,&QProcess::started,&process,[&process] {
            // The session can outlive its leader, even with no processes
            // remaining in the original group. Only stop clears this ID.
            process.setProperty(Session,process.processId());
        },Qt::DirectConnection);
    }
#endif
    return true;
}

inline bool stop(QProcess& process,int killMs,int gracefulMs = 0) {
    if (killMs<0 || gracefulMs<0) return false;
    const QDeadlineTimer deadline(qint64(gracefulMs)+killMs,Qt::PreciseTimer);
    if (gracefulMs && process.state()!=QProcess::NotRunning) {
        process.closeWriteChannel();
        process.waitForFinished(gracefulMs);
    }
#ifdef Q_OS_MACOS
    if (process.state()==QProcess::Starting)
        process.waitForStarted(int(deadline.remainingTime()));
    const auto session = pid_t(process.property(Session).toLongLong());
    const bool unconfirmed = session<=1 && process.state()!=QProcess::NotRunning;
#endif
    if (process.state()!=QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(int(deadline.remainingTime()));
    }
    if (process.state()!=QProcess::NotRunning) return false;
#ifdef Q_OS_MACOS
    if (unconfirmed) return false;
    if (session>1) {
        if (!drainSession(session,deadline)) return false;
        process.setProperty(Session,0);
    }
#endif
    return true;
}
} // namespace ManagedProcess

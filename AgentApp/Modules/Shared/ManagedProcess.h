#pragma once

#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QThread>
#include <QUuid>
#include <QVariant>
#include <memory>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <csignal>
#include <libproc.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>
#endif

// For trusted host helpers. A process session is a lifetime boundary only.
// Untrusted workloads still require the isolated Linux supervisor.
namespace ManagedProcess {
// QProcess::~QProcess synchronously waits for a running child. Never enter
// that wait after a failed shutdown, or retain plugin callbacks past unload.
class Writer final {
    std::unique_ptr<QProcess> child = std::make_unique<QProcess>();
public:
    QProcess& process() const { return *child; }
    ~Writer() {
#ifdef Q_OS_MACOS
        if (child->state()!=QProcess::NotRunning) {
            child->disconnect();
            child->setChildProcessModifier({});
            child->kill();
            // Qt owns the remaining notifications. No application code or
            // event loop is needed to enforce the on-disk writer fence.
            QObject::connect(child.get(),SIGNAL(finished(int,QProcess::ExitStatus)),child.get(),SLOT(deleteLater()));
            if (child->state()!=QProcess::NotRunning) child.release();
        }
#endif
    }
};

#ifdef Q_OS_MACOS
inline constexpr char Session[] = "_agentapp_managed_session";
inline constexpr char GuardPath[] = "_agentapp_writer_guard";
inline constexpr char Blocked[] = "_agentapp_writer_blocked";
// Distinct from an empty, short or zero-filled damaged registration.
inline constexpr pid_t Reserved = -0x415050;

// The app server may assign a command its own process group. A parent/child
// walk loses such a command when the server exits and launchd adopts it.
// Only signal processes still in the dedicated session we created.
inline bool drainSession(pid_t session,const QDeadlineTimer& deadline,bool terminate = true) {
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
            if (!terminate) return false;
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

inline QByteArray bootId() {
    char id[37]{};
    size_t size=sizeof(id);
    return !::sysctlbyname("kern.bootsessionuuid",id,&size,nullptr,0) && size==sizeof(id)
        ? QByteArray(id,36) : QByteArray{};
}

// Passive check only. A PID read from storage never grants signal authority.
inline bool retired(qint64 session,const QByteArray& boot) {
    const auto current=bootId();
    const QUuid id(QString::fromLatin1(boot));
    if (session<=1 || session>INT_MAX || current.isEmpty() || boot.size()!=36 || id.isNull()) return false;
    if (id!=QUuid(QString::fromLatin1(current))) return true;
    return ::getsid(pid_t(session))<0 && errno==ESRCH &&
           drainSession(pid_t(session),QDeadlineTimer(250),false);
}

inline QString guardPath(const QString& root,const QString& stage) {
    return QDir(root).filePath("client."+stage+".writer");
}

inline bool registeredWriterGone(int fd,off_t size,qint64 failedExec) {
    char boot[36]{};
    pid_t session=0;
    if (size!=sizeof(boot)+sizeof(session) || ::read(fd,boot,sizeof(boot))!=sizeof(boot) ||
        ::read(fd,&session,sizeof(session))!=sizeof(session) ||
        QUuid(QString::fromLatin1(boot,sizeof(boot))).isNull()) return false;
    if (session==Reserved) return true; // No fork can still hold the exclusive lock.
    return session>1 && (session==failedExec || retired(session,QByteArray(boot,sizeof(boot))));
}

inline bool retireGuard(const QString& path,bool staging,qint64 failedExec=0) {
    const auto name=QFile::encodeName(path);
    const int fd=::open(name.constData(),O_RDONLY|O_NONBLOCK|O_NOFOLLOW_ANY|O_CLOEXEC|O_EXLOCK);
    if (fd<0) return errno==ENOENT;
    struct stat before{}, after{};
    const bool ok=!::fstat(fd,&before) && S_ISREG(before.st_mode) &&
        before.st_uid==::geteuid() && before.st_nlink==1 &&
        (staging || registeredWriterGone(fd,before.st_size,failedExec)) &&
        !::lstat(name.constData(),&after) && before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
        !::unlink(name.constData());
    ::close(fd);
    return ok;
}
#endif

// Called only while holding client.lock, before opening any mutable state.
inline bool recoverWriters(const QString& root,QString& reason) {
#ifdef Q_OS_MACOS
    for (const auto& stage : {QStringLiteral("codex"),QStringLiteral("relay")}) {
        const auto path=guardPath(root,stage);
        if (!retireGuard(path+".prepare",true) || !retireGuard(path,false)) {
            reason=QStringLiteral("%1 写入进程尚未确认退出或保护记录无法核验，已阻止打开资料目录。请稍后重试。")
                .arg(stage);
            return false;
        }
    }
#else
    Q_UNUSED(root)
    Q_UNUSED(reason)
#endif
    return true;
}

inline bool prepare(QProcess& process) {
    if (process.state()!=QProcess::NotRunning) return false;
#ifdef Q_OS_MACOS
    if (process.property(Session).toLongLong()>1 || process.property(Blocked).toBool() ||
        process.property(GuardPath).isValid()) return false;
    auto params = process.unixProcessParameters();
    params.flags |= QProcess::UnixProcessFlag::CreateNewSession;
    process.setUnixProcessParameters(params);
    if (!process.property(Session).isValid()) {
        process.setProperty(Session,0);
        QObject::connect(&process,&QProcess::started,&process,[&process] {
            // The session can outlive its leader, even with no processes
            // remaining in the original group. Only stop clears this ID.
            process.setProperty(Session,process.processId());
            if (process.property(GuardPath).isValid()) process.setChildProcessModifier({});
        },Qt::DirectConnection);
    }
#endif
    return true;
}

// Reserve the second gate while the profile is locked. Record the actual
// session leader before exec, even if the parent dies before Qt emits started.
inline bool prepareWriter(QProcess& process,const QString& root,const QString& stage) {
    if (!prepare(process)) return false;
#ifdef Q_OS_MACOS
    if ((stage!="codex" && stage!="relay") || !QDir::isAbsolutePath(root)) return false;
    const auto path=guardPath(root,stage);
    const auto boot=bootId();
    if (boot.isEmpty()) return false;
    // Never expose a partial writer record. The scratch name can never
    // authorize exec. A shared open file description keeps the reservation
    // locked across fork until registration or child death (CLOEXEC).
    const auto staging=QFile::encodeName(path+".prepare");
    const int fd=::open(staging.constData(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW_ANY|O_EXLOCK|O_NONBLOCK|O_CLOEXEC,0600);
    if (fd<0) return false;
    auto guard=std::make_shared<QFile>();
    if (!guard->open(fd,QIODevice::WriteOnly,QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    if (::write(fd,boot.constData(),36)!=36 || ::write(fd,&Reserved,sizeof(Reserved))!=sizeof(Reserved) ||
        ::renamex_np(staging.constData(),QFile::encodeName(path).constData(),RENAME_EXCL)) {
        ::unlink(staging.constData());
        return false;
    }
    process.setProperty(GuardPath,path);
    process.setChildProcessModifier([guard,fd,&process] {
        const auto pid=::getpid();
        if (::pwrite(fd,&pid,sizeof(pid),36)!=sizeof(pid))
            process.failChildProcessModifier("cannot record managed writer",errno);
    });
#else
    Q_UNUSED(root)
    Q_UNUSED(stage)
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
    if (process.property(GuardPath).isValid()) {
        process.setChildProcessModifier({});
        // FailedToStart is emitted before Qt reaps the forked child. Its
        // exact PID was registered, but exec failed and no writer ran.
        const auto failedExec=session==0 && process.error()==QProcess::FailedToStart ? process.processId() : 0;
        while (!retireGuard(process.property(GuardPath).toString(),false,failedExec)) {
            // The failed child may still hold the inherited descriptor
            // between reporting execve's error and _exit.
            if (failedExec<=1 || deadline.hasExpired()) return false;
            QThread::msleep(2);
        }
        process.setProperty(GuardPath,QVariant{});
    }
#endif
    return true;
}

inline bool finish(QProcess& process,const QString& stage,int killMs,int gracefulMs=0) {
    QElapsedTimer elapsed;
    elapsed.start();
    if (stop(process,killMs,gracefulMs)) return true;
#ifdef Q_OS_MACOS
    process.setProperty(Blocked,true);
#endif
    qCritical().noquote() << QStringLiteral("%1 进程回收等待 %2 毫秒后仍无法确认%3，已保留写入保护，禁止重启该服务。")
        .arg(stage).arg(elapsed.elapsed()).arg(process.state()==QProcess::NotRunning ?
            QStringLiteral("子进程会话清空或保护记录释放") : QStringLiteral("主进程退出"));
    return false;
}
} // namespace ManagedProcess

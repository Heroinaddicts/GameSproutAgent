#pragma once

#include <QThread>
#include <QtGlobal>
#include <algorithm>
#include <memory>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#endif

// A lease authorizes no work. It holds a single operating-system resource
// until the associated backend exits, including periods of retained evidence.
namespace ReaService {
constexpr quint64 MiB=1024*1024;
constexpr int MaxWorkers=8;
constexpr int SlotMiB=768;

struct Capacity {
    int limit=0, available=0;

    static Capacity current() {
#ifdef Q_OS_WIN
        const auto cores=GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
        MEMORYSTATUSEX memory{};
        memory.dwLength=sizeof(memory);
        if (!cores || !GlobalMemoryStatusEx(&memory)) return {};
        const auto total=memory.ullTotalPhys/MiB;
        const auto free=memory.ullAvailPhys/MiB;
#else
        const auto cores=QThread::idealThreadCount();
        const auto page=sysconf(_SC_PAGESIZE);
        const auto pages=sysconf(_SC_PHYS_PAGES);
        if (cores<1 || page<=0 || pages<=0) return {};
        const auto total=quint64(pages)*page/MiB;
#ifdef Q_OS_MACOS
        // The available pages figure on Darwin excludes reclaimable caches.
        const auto free=total/2;
#else
        const auto available=sysconf(_SC_AVPHYS_PAGES);
        if (available<0) return {};
        const auto free=quint64(available)*page/MiB;
#endif
#endif
        const int limit=std::max(1,std::min({MaxWorkers,int(cores/2),int(total/2048)}));
        return {limit,free<=512 ? 0 : std::min(limit,int((free-512)/SlotMiB))};
    }
};

class Lease {
#ifdef Q_OS_WIN
    HANDLE event=nullptr;
#else
    int fd=-1;
#endif
public:
    const int slot;
    explicit Lease(int n) : slot(n) {}
    Lease(const Lease&)=delete;
    ~Lease() {
#ifdef Q_OS_WIN
        if (event) CloseHandle(event);
#else
        if (fd!=-1) close(fd);
#endif
    }

    // Non-blocking. A full machine leaves the original request queued. A
    // failed system call is different from contention and fails closed.
    static std::shared_ptr<Lease> acquire(int count,bool& failed) {
        static unsigned next=0; // service event loop only
        for (int i=0; i<count; ++i) {
            const int n=int(next++%unsigned(count));
            auto lease=std::make_shared<Lease>(n);
#ifdef Q_OS_WIN
            const auto name=QStringLiteral("Local\\GameSprout.AgentApp.Rea.v1.%1").arg(n);
            SetLastError(ERROR_SUCCESS);
            lease->event=CreateEventW(nullptr,TRUE,FALSE,reinterpret_cast<LPCWSTR>(name.utf16()));
            const DWORD status=GetLastError();
            if (!lease->event) { failed=true; return {}; }
            if (status==ERROR_SUCCESS) return lease;
            if (status!=ERROR_ALREADY_EXISTS) { failed=true; return {}; }
#else
            // Flock the same per-user inode. Never remove or replace the
            // lock while another process can open it.
            auto path=QByteArray("/tmp/GameSprout.AgentApp.Rea.v1.")+QByteArray::number(getuid())+'.'+QByteArray::number(n);
            const int fd=lease->fd=open(path.constData(),O_CREAT|O_RDWR|O_NOFOLLOW|O_CLOEXEC,0600);
            struct stat st{};
            if (fd<0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=getuid() ||
                (st.st_mode&077)!=0 || st.st_nlink!=1) { failed=true; return {}; }
            if (!flock(fd,LOCK_EX|LOCK_NB)) return lease;
            if (errno!=EWOULDBLOCK) { failed=true; return {}; }
#endif
        }
        return {};
    }
};

// Existence signals a waiter, not permission to execute. All waiting
// processes retain their own handle so an exit cannot strand the signal.
class Contention {
#ifdef Q_OS_WIN
    static constexpr auto Name=L"Local\\GameSprout.AgentApp.Rea.v1.wait";
    HANDLE signal=nullptr;
#endif
public:
    void waiting(bool value) {
#ifdef Q_OS_WIN
        if (value && !signal) signal=CreateEventW(nullptr,TRUE,FALSE,Name);
        if (!value && signal) {
            CloseHandle(signal);
            signal=nullptr;
        }
#else
        Q_UNUSED(value)
#endif
    }
    bool othersWaiting() const {
#ifdef Q_OS_WIN
        if (signal) return false;
        const auto other=OpenEventW(SYNCHRONIZE,FALSE,Name);
        if (!other) return false;
        CloseHandle(other);
        return true;
#else
        return false;
#endif
    }
    ~Contention() { waiting(false); }
};

// Bound the executor and all of its native children together. Only this
// process joins this job. No name, attach operation or breakaway privilege.
inline bool contain(int limit) {
    if (!limit) return false;
#ifdef Q_OS_WIN
    // The handle lives until process teardown. Closing the final handle of
    // this self-containing job would also terminate the service itself.
    auto job=CreateJobObjectW(nullptr,nullptr);
    if (!job) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    auto& basic=info.BasicLimitInformation;
    basic.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE|JOB_OBJECT_LIMIT_ACTIVE_PROCESS|JOB_OBJECT_LIMIT_JOB_MEMORY;
    basic.ActiveProcessLimit=DWORD(limit+1);
    info.JobMemoryLimit=SIZE_T((quint64(limit)*SlotMiB+512)*MiB);
    if (!SetInformationJobObject(job,JobObjectExtendedLimitInformation,&info,sizeof(info)) ||
        !AssignProcessToJobObject(job,GetCurrentProcess())) {
        CloseHandle(job);
        return false;
    }
#endif
    return true;
}
} // namespace ReaService

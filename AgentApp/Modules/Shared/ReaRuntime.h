#pragma once

#include "ProjectFileAccess.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QScopeGuard>
#include <vector>
#ifdef Q_OS_WIN
#include <QtConcurrent/QtConcurrentMap>
#include <QElapsedTimer>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <future>
#endif
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace ReaRuntime {
namespace Pins {
#define REA_PIN(name, value) inline constexpr char name[]=value;
#include "../../Tools/Skills/dotnet-engineering/scripts/ReaRuntime.def"
#undef REA_PIN
} // namespace Pins

inline bool ordinaryFile(const QString& root,const QFile& file,const ProjectFileAccess::DriveBinding* drive = nullptr) {
    if (!ProjectFileAccess::openedWithin(root,file,drive)) return false;
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION info{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    return GetFileInformationByHandle(handle,&info) && info.nNumberOfLinks==1
        && !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))
        && ProjectFileAccess::handlePath(handle,drive)==file.fileName();
#elif defined(Q_OS_UNIX)
    struct stat info{};
    return ::fstat(file.handle(),&info)==0 && S_ISREG(info.st_mode) && info.st_nlink==1;
#else
    return false;
#endif
}

// Arm the recursive change notification before the first byte is read. A
// signal (including an attribute-only change) permanently retires this proof.
// Also compare the deployment root identity: a watch follows a renamed root.
struct Proof {
#ifdef Q_OS_WIN
    bool trace=false;
    inline static std::atomic<quint64> sequence{};
    const quint64 serial=++sequence;
    mutable std::atomic_bool reported=false;
    QElapsedTimer armed;
    // Only the test host enables tracing. Never log package paths, project
    // identities or request data. A failed policy check has no Win32 error.
    bool reject(const char* stage,DWORD code=ERROR_SUCCESS) const {
        if (trace) {
            std::fprintf(stderr,"AgentApp tool op=rea_runtime phase=%s event=failed win32=%lu\n",stage,code);
            std::fflush(stderr);
        }
        return false;
    }
    HANDLE changes=INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION folder{};
    QString path;
    struct File {
        QString path;
        BY_HANDLE_FILE_INFORMATION info{};
    };
    std::vector<File> files;
    bool identity(const QString& path,BY_HANDLE_FILE_INFORMATION& info,bool directory=true) const {
        auto h=CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (h==INVALID_HANDLE_VALUE) return reject("identity_open",GetLastError());
        const auto close=qScopeGuard([&]{ CloseHandle(h); });
        if (!GetFileInformationByHandle(h,&info)) return reject("identity_stat",GetLastError());
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)!=directory) return reject("identity_type");
        return true;
    }
    explicit Proof(const QString& root,bool diagnostics) : trace(diagnostics),path(ProjectFileAccess::nativeFileName(root)) {
        if (!identity(path,folder)) return;
        if (trace) armed.start();
        changes=FindFirstChangeNotificationW(reinterpret_cast<LPCWSTR>(path.utf16()),TRUE,
            FILE_NOTIFY_CHANGE_FILE_NAME|FILE_NOTIFY_CHANGE_DIR_NAME|FILE_NOTIFY_CHANGE_ATTRIBUTES|
            FILE_NOTIFY_CHANGE_SIZE|FILE_NOTIFY_CHANGE_LAST_WRITE|FILE_NOTIFY_CHANGE_CREATION|FILE_NOTIFY_CHANGE_SECURITY);
        if (changes==INVALID_HANDLE_VALUE) reject("watch_open",GetLastError());
    }
    ~Proof() { if (changes!=INVALID_HANDLE_VALUE) FindCloseChangeNotification(changes); }
    bool unchanged() const {
        if (changes==INVALID_HANDLE_VALUE) return false;
        const auto status=WaitForSingleObject(changes,0);
        if (status==WAIT_TIMEOUT) return true;
        const auto code=status==WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
        if (trace && !reported.exchange(true)) {
            std::fprintf(stderr,"AgentApp tool op=rea_runtime phase=watch event=invalid proof=%llu wait=%lu win32=%lu age_ms=%lld\n",
                         serial,status,code,static_cast<long long>(armed.elapsed()));
            std::fflush(stderr);
        }
        return false;
    }
    bool matches() const {
        BY_HANDLE_FILE_INFORMATION id{};
        return unchanged() && identity(path,id) && id.dwVolumeSerialNumber==folder.dwVolumeSerialNumber &&
            id.nFileIndexHigh==folder.nFileIndexHigh && id.nFileIndexLow==folder.nFileIndexLow;
    }
    // A new name outside the watched directory need not signal its watcher.
    // Recheck the pinned identities once per admission, never in the stop poll.
    bool filesMatch() const {
        for (const auto& file : files) {
            BY_HANDLE_FILE_INFORMATION now{};
            const auto& original=file.info;
            if (!identity(file.path,now,false)) return false;
            if (now.nNumberOfLinks!=1 ||
                now.dwVolumeSerialNumber!=original.dwVolumeSerialNumber ||
                now.nFileIndexHigh!=original.nFileIndexHigh || now.nFileIndexLow!=original.nFileIndexLow ||
                now.nFileSizeHigh!=original.nFileSizeHigh || now.nFileSizeLow!=original.nFileSizeLow ||
                CompareFileTime(&now.ftLastWriteTime,&original.ftLastWriteTime)!=0) return reject("identity_changed");
        }
        return matches() || reject("watch_changed");
    }
#endif
};

struct Runtime {
    QString node, package;
    std::shared_ptr<const Proof> proof;
#ifdef Q_OS_WIN
    // Held only across this use (including an asynchronous hand-off), not by
    // the verification cache. A deployment can be replaced between requests.
    std::shared_ptr<ProjectFileAccess::Directory> rootPin;
#endif
    bool current() const {
#ifdef Q_OS_WIN
        return rootPin && proof && proof->unchanged();
#else
        return !node.isEmpty();
#endif
    }
};

#ifdef Q_OS_WIN
// backend.check_package: depth first, exact (case-sensitive) sibling order,
// UTF-8 relative path, NUL and the binary SHA-256 of each unlinked file.
inline bool checkTree(const QString& package,Proof& proof) {
    QCryptographicHash tree(QCryptographicHash::Sha256);
    int entries=0;
    qint64 remaining=512*1024*1024;
    struct Entry { QByteArray name; qint64 size; QByteArray sha; Proof::File file; };
    QThreadPool pool;
    pool.setMaxThreadCount(8);
    const auto visit=[&](const auto& recurse,const QString& relative,int depth) -> bool {
        if (depth>64 || !proof.unchanged()) return false;
        const auto dir=relative.isEmpty() ? package : package+'/'+relative;
        ProjectFileAccess::Directory pin(dir);
        if (pin.resolved!=dir || ProjectFileAccess::isLink(QFileInfo(dir))) return false;
        const auto pattern=ProjectFileAccess::nativeFileName(dir)+"\\*";
        WIN32_FIND_DATAW info{};
        const auto find=FindFirstFileExW(reinterpret_cast<LPCWSTR>(pattern.utf16()),FindExInfoBasic,&info,
                                         FindExSearchNameMatch,nullptr,0);
        if (find==INVALID_HANDLE_VALUE) return proof.reject("directory_open",GetLastError());
        const auto close=qScopeGuard([&]{ FindClose(find); });
        std::vector<Entry> children;
        do {
            const auto name=QString::fromWCharArray(info.cFileName);
            if (name=="." || name=="..") continue;
            if (++entries>32768 || !name.isValidUtf16() || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return false;
            const bool folder=(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)!=0;
            if (!folder && (info.nFileSizeHigh || (remaining-=info.nFileSizeLow)<0)) return false;
            children.push_back({name.toUtf8(),folder ? -1 : qint64(info.nFileSizeLow),{},{}});
        } while (FindNextFileW(find,&info));
        const auto status=GetLastError();
        if (status!=ERROR_NO_MORE_FILES) return proof.reject("directory_read",status);
        std::sort(children.begin(),children.end(),[](const Entry& a,const Entry& b) { return a.name<b.name; });
        // Read siblings concurrently while the entire directory chain is
        // pinned. Only the traversal thread updates the ordered tree digest.
        const auto readFile=[&](Entry& entry) {
            if (entry.size<0 || !proof.unchanged()) return;
            entry.file.path=ProjectFileAccess::nativeFileName(dir+'/'+QString::fromUtf8(entry.name));
            const auto file=CreateFileW(reinterpret_cast<LPCWSTR>(entry.file.path.utf16()),GENERIC_READ,FILE_SHARE_READ,nullptr,
                OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
            if (file==INVALID_HANDLE_VALUE) { proof.reject("file_open",GetLastError()); return; }
            const auto finish=qScopeGuard([&]{ CloseHandle(file); });
            auto& stat=entry.file.info;
            if (!GetFileInformationByHandle(file,&stat)) { proof.reject("file_stat",GetLastError()); return; }
            if (stat.nNumberOfLinks!=1 || stat.nFileSizeHigh ||
                (stat.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) ||
                stat.nFileSizeLow!=entry.size) return;
            char buffer[32768];
            QCryptographicHash digest(QCryptographicHash::Sha256);
            for (DWORD left=stat.nFileSizeLow;left;) {
                DWORD read=0;
                if (!ReadFile(file,buffer,qMin<DWORD>(left,sizeof(buffer)),&read,nullptr)) {
                    proof.reject("file_read",GetLastError());
                    return;
                }
                if (!read) return;
                digest.addData(QByteArrayView(buffer,read));
                left-=read;
            }
            entry.sha=digest.result();
        };
        if (children.size()>1) QtConcurrent::blockingMap(&pool,children,readFile);
        else if (!children.empty()) readFile(children.front());
        for (auto& entry : children) {
            const auto child=(relative.isEmpty() ? QString{} : relative+'/')+QString::fromUtf8(entry.name);
            if (entry.size<0) {
                if (!recurse(recurse,child,depth+1)) return false;
            } else {
                if (entry.sha.isEmpty()) return false;
                proof.files.push_back(std::move(entry.file));
                tree.addData(child.toUtf8()+'\0');
                tree.addData(entry.sha);
            }
        }
        return true;
    };
    if (!visit(visit,{},0)) return proof.reject(proof.unchanged() ? "tree_walk" : "watch_changed");
    if (tree.result().toHex()!=Pins::TreeSha256) return proof.reject("tree_digest");
    return proof.filesMatch();
}
#endif

inline bool insideProject(QString root,QString path) {
#ifdef Q_OS_WIN
    root = root.toCaseFolded();
    path = path.toCaseFolded();
#endif
    return ProjectFileAccess::within(root,path);
}

// Windows cancels outstanding directory notifications when the issuing
// thread exits. A proof is shared across expiring workers, so arm it from
// one dedicated thread owned by the service (or the desktop verifier).
// Hashing and on-use identity checks still run on the requesting worker.
class Verifier {
#ifdef Q_OS_WIN
    QThreadPool registrar;
    QMutex lock;
    Runtime verified;
#endif
public:
#ifdef Q_OS_WIN
    Verifier() {
        registrar.setMaxThreadCount(1);
        registrar.setExpiryTimeout(-1);
    }
    std::shared_ptr<Proof> arm(const QString& root,bool trace) {
        std::packaged_task<std::shared_ptr<Proof>()> task([root,trace] {
            return std::make_shared<Proof>(root,trace);
        });
        auto result=task.get_future();
        registrar.start(std::move(task));
        return result.get();
    }
#endif
    Runtime runtime(const QString& projectPath,const QString& configuredRoot,bool trace);
};

// Locate only an application-owned deployment. In particular do not run
// node, an npm shim, or a REA installation discovered via the target's cwd.
inline Runtime Verifier::runtime(const QString& projectPath,const QString& configuredRoot,[[maybe_unused]] bool trace) {
#ifdef Q_OS_WIN
    QElapsedTimer timer;
    quint64 serial=0;
    if (trace) timer.start();
    const char* mode="locate";
    const char* previous="absent";
    const char* result="rejected";
    const auto diagnostic=qScopeGuard([&] {
        if (!trace) return;
        std::fprintf(stderr,"AgentApp tool op=rea_runtime phase=%s event=%s previous=%s proof=%llu elapsed_ms=%lld\n",
                     mode,result,previous,serial,static_cast<long long>(timer.elapsed()));
        std::fflush(stderr);
    });
#endif
    const auto project = QDir::cleanPath(QDir::fromNativeSeparators(projectPath));
    if (!QDir::isAbsolutePath(project)) return {};
    QString root = QDir::fromNativeSeparators(configuredRoot);
#ifdef Q_OS_MACOS
    const bool bundled = root.isEmpty();
    const auto resources = QDir::cleanPath(QCoreApplication::applicationDirPath()+"/../Resources");
    if (bundled) root = QDir(resources).filePath("rea");
#else
    if (root.isEmpty()) {
        QDir dir(QCoreApplication::applicationDirPath());
        do {
            const auto candidate = dir.filePath(Pins::RuntimePath);
            if (!insideProject(project,candidate) && QFileInfo(candidate).isDir()) { root=candidate; break; }
        } while (dir.cdUp());
    }
#endif
    if (root.isEmpty() || !QDir::isAbsolutePath(root) || root.startsWith("//") || root.contains('*')) return {};
    root = QDir::cleanPath(root);
#ifdef Q_OS_WIN
    // The launcher can preserve different casing from the filesystem. Pin each
    // local component and use its handle spelling for all strict package checks.
    const auto volume = ProjectFileAccess::DriveBinding::forPath(root);
    if (!volume.available() || volume.mapped()) return {};
    std::vector<std::unique_ptr<ProjectFileAccess::Directory>> pins;
    auto resolved = root.left(3).toUpper();
    for (const auto& part : root.mid(3).split('/')) {
        const auto next = QDir(resolved).filePath(part);
        if (ProjectFileAccess::isLink(QFileInfo(next))) return {};
        pins.push_back(std::make_unique<ProjectFileAccess::Directory>(next));
        resolved = pins.back()->resolved;
        if (resolved.compare(next,Qt::CaseInsensitive) != 0 || !QFileInfo(next).isDir() ||
            ProjectFileAccess::isLink(QFileInfo(next))) return {};
    }
    root = resolved;
#endif
    if (insideProject(project,root) || insideProject(root,project) || QFileInfo(root).canonicalFilePath()!=root ||
        ProjectFileAccess::isLink(QFileInfo(root)))
        return {};
#ifdef Q_OS_WIN
    const auto node = ProjectFileAccess::resolve(root,Pins::WindowsNode);
#elif defined(Q_OS_MACOS)
    const auto node = bundled ? ProjectFileAccess::resolve(resources,"node/bin/node")
                              : ProjectFileAccess::resolve(root,"node");
    if (!QFileInfo(node).isExecutable() || node != QFileInfo(node).canonicalFilePath()
        || insideProject(project,node)) return {};
#else
    const auto node = ProjectFileAccess::resolve(root,"node");
#endif
    const auto package = ProjectFileAccess::resolve(root,Pins::PackagePath);
    if (node.isEmpty() || !QFileInfo(node).isFile() || !QFileInfo(node).isExecutable() ||
        package.isEmpty() || insideProject(package,project)) return {};
#ifdef Q_OS_WIN
    QMutexLocker guard(&lock);
    std::shared_ptr<ProjectFileAccess::Directory> pin=std::move(pins.back());
    if (trace && verified.proof) previous=verified.proof->unchanged() ? "current" : "invalid";
    if (verified.node==node && verified.package==package && verified.proof && verified.proof->matches()) {
        mode="reuse";
        const auto cached=verified.proof;
        serial=cached->serial;
        guard.unlock();
        if (!cached->filesMatch()) return {};
        result="verified";
        return {node,package,cached,std::move(pin)};
    }
    mode="full";
    verified={};
    const auto proof=arm(root,trace);
    serial=proof->serial;
    if (!proof->matches()) { proof->reject("root_identity"); return {}; }
#endif
    QFile executable(node);
    if (!executable.open(QIODevice::ReadOnly) || executable.size() <= 0 ||
        !ordinaryFile(QFileInfo(node).absolutePath(),executable)) {
#ifdef Q_OS_WIN
        proof->reject("node_open");
#endif
        return {};
    }
#ifdef Q_OS_WIN
#if defined(Q_PROCESSOR_ARM_64)
    constexpr auto expected=Pins::NodeArm64;
#elif defined(Q_PROCESSOR_X86_64)
    constexpr auto expected=Pins::NodeX64;
#else
    constexpr auto expected="";
#endif
    QCryptographicHash digest(QCryptographicHash::Sha256);
    if (executable.size()>128*1024*1024 || !digest.addData(&executable) || digest.result().toHex()!=expected) {
        proof->reject("node_digest");
        return {};
    }
    Proof::File executableId{ProjectFileAccess::nativeFileName(node),{}};
    if (!GetFileInformationByHandle(reinterpret_cast<HANDLE>(_get_osfhandle(executable.handle())),&executableId.info)) {
        proof->reject("node_stat",GetLastError());
        return {};
    }
    proof->files.push_back(std::move(executableId));
    if (!checkTree(package,*proof)) return {};
    verified={node,package,proof,{}};
    result="verified";
    return {node,package,proof,std::move(pin)};
#else
    // Other platforms have their own bundled executable and SDK layout.
    const auto pinned=[&](const QString& relative,const char* expectedDigest) {
        QFile file(ProjectFileAccess::resolve(package,relative));
        if (!file.open(QIODevice::ReadOnly) || !ordinaryFile(package,file) || file.size()>1024*1024) return false;
        const auto bytes=file.read(1024*1024);
        return bytes.size()==file.size() && QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()==expectedDigest;
    };
    if (!pinned(Pins::Script,Pins::ScriptSha256) || !pinned("package.json",Pins::MetadataSha256) ||
        !pinned("dist/mcp/main.js",Pins::McpSha256) ||
        !pinned("node_modules/@modelcontextprotocol/client/dist/index.mjs",Pins::ClientSha256) ||
        !pinned("node_modules/@modelcontextprotocol/server/dist/stdio.mjs",Pins::ServerSha256)) return {};
    return {node,package,{}};
#endif
}

// Discovery never grants execution. Check the pinned catalog again before
// serving even a cached page from the official provider.
inline QJsonObject verifiedCatalog(const Runtime& engine) {
    if (engine.node.isEmpty() || engine.package.isEmpty()) return {};
    QFile file(ProjectFileAccess::resolve(engine.package,Pins::Catalog));
    if (!file.open(QIODevice::ReadOnly) || !ordinaryFile(engine.package,file) || file.size()>4*1024*1024)
        return {};
    const auto bytes = file.read(4*1024*1024);
    if (QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()!=Pins::CatalogSha256) return {};
    const auto source = QJsonDocument::fromJson(bytes).object();
    const auto tools = source["tools"].toArray();
    const auto families = source["toolFamilies"].toObject();
    const auto counts = source["identity"].toObject()["counts"].toObject();
    if (source["info"].toObject()["version"]!=Pins::Version || tools.isEmpty() ||
        tools.size()!=counts["mcp_tools"].toInt() || families.size()!=tools.size()) return {};
    return source;
}
} // namespace ReaRuntime

#pragma once

#include "TicketPaths.h"
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QThread>
#include <QUuid>

#ifndef Q_OS_WIN
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

// Own this on the worker running the command. Keep the lease until the process
// tree has stopped and the host has read any receipts it needs to publish.
class CommandScratch final {
public:
    struct Target {
        QString directory;
        QString driveIdentity;
        QString dataDirectory; // Private host registry only. Never passed to a workload.
    };

    explicit CommandScratch(const Target& target,QString name = {}) {
        if (name.isEmpty()) name = QUuid::createUuid().toString(QUuid::Id128);
        if (!validId(name)) return;
        const auto registry = registryRoot(target.dataDirectory,registryPins_,true);
        if (registry.isEmpty()) return;
        const auto root = scratchRoot(target, pins_, true);
        if (root.isEmpty()) return;
        const auto path = QDir(root).filePath(name);
        lease_.setFileName(path + ".lease");
        if (!lease_.open(QIODevice::ReadWrite | QIODevice::NewOnly)) return;
        const auto rollback = qScopeGuard([&] {
            if (!path_.isEmpty()) return;
            if (registration_.isOpen()) registration_.remove();
            if (pins_.current()) lease_.remove();
        });
        if (!lock(lease_) || !ProjectFileAccess::openedWithin(root,lease_,drive()) ||
            !pins_.current() || !makeDirectory(path)) return;
        identity_ = directoryId(path);
        const auto record = stamp(name, identity_);
        if (identity_.isEmpty() || lease_.write(record) != record.size() || !lease_.flush()) {
            QDir().rmdir(path); // Empty, newly created directory only.
            return;
        }
        // No command receives this path before its private registration is
        // durable. The externally visible lease cannot authorize a deletion.
        registration_.setFileName(QDir(registry).filePath(name + ".json"));
        const auto bucket = directoryId(root);
        const auto bytes = QJsonDocument(QJsonObject{{"version",1},{"directory",target.directory},
            {"driveIdentity",target.driveIdentity},{"bucket",QString::fromLatin1(bucket)},
            {"identity",QString::fromLatin1(identity_)}}).toJson(QJsonDocument::Compact);
        if (bucket.isEmpty() || !pins_.current() || !registration_.open(QIODevice::ReadWrite | QIODevice::NewOnly)
            || !lock(registration_) || !ProjectFileAccess::openedWithin(registry,registration_)
            || registration_.write(bytes) != bytes.size() || !registration_.flush()) {
            if (pins_.current()) removeOwned(path,identity_);
            return;
        }
        path_ = path;
    }

    CommandScratch(const CommandScratch&) = delete;
    CommandScratch& operator=(const CommandScratch&) = delete;
    ~CommandScratch() {
        if (!cleanup()) qWarning() << "Deferred cleanup of command scratch" << path_;
    }

    bool isValid() const { return !path_.isEmpty(); }
    QString path() const { return path_; }
    const ProjectFileAccess::DriveBinding* drive() const { return pins_.drive.get(); }
    bool current() const {
        return isValid() && pins_.current() && directoryId(path_) == identity_ &&
               ProjectFileAccess::Directory(path_,drive()).resolved == path_;
    }
    bool pinForExecution() {
        if (!isValid()) return false;
        pin_ = std::make_unique<ProjectFileAccess::Directory>(path_,drive());
        return pin_->resolved == path_ && current();
    }
    QString filePath(const QString& name) const {
        if (!isValid() || !TicketPaths::safeRelative(name) || name == ".") return {};
        return QDir(path_).filePath(name);
    }

    // Only change the command's environment. Other sessions may be running in parallel.
    void apply(QProcessEnvironment& env) const {
        if (!isValid()) return;
        const auto native = QDir::toNativeSeparators(path_);
        for (const auto* key : {"TEMP", "TMP", "TMPDIR", "GOTMPDIR", "AGENTAPP_SCRATCH", "XDG_CACHE_HOME", "DOTNET_CLI_HOME",
                                "HOME", "USERPROFILE", "LOCALAPPDATA", "APPDATA"}) env.insert(key, native);
        for (const auto* key : {"GOCACHE", "GOPATH", "GOMODCACHE", "NUGET_PACKAGES", "CARGO_HOME",
                                "CARGO_TARGET_DIR", "GRADLE_USER_HOME",
                                "NPM_CONFIG_CACHE", "PIP_CACHE_DIR", "PYTHONPYCACHEPREFIX", "XDG_CONFIG_HOME",
                                "XDG_STATE_HOME", "XDG_DATA_HOME", "NUGET_HTTP_CACHE_PATH", "NUGET_PLUGINS_CACHE_PATH"})
            env.insert(key,QDir::toNativeSeparators(filePath(QString::fromLatin1(key).toLower())));
    }

    // WSL can outlive the Windows owner. Fence its registered copy before G,
    // while both locks are held. Only a proven stop may lift the fence.
    bool fenceProcess(bool active) {
        if (!isValid() || !registration_.seek(0)) return false;
        auto record = QJsonDocument::fromJson(registration_.readAll()).object();
        if (record.isEmpty() || registration_.error()!=QFile::NoError) return false;
        if (active) record["unconfirmed"] = true;
        else record.remove("unconfirmed");
        const auto bytes = QJsonDocument(record).toJson(QJsonDocument::Compact);
        return registration_.seek(0) && registration_.write(bytes)==bytes.size()
            && registration_.resize(bytes.size()) && registration_.flush();
    }

#ifdef Q_OS_WIN
    // A guest proof is outside the mounted workspace, inside the exact
    // leased directory. Its contents must still match the READY commitment.
    static QString retirementWitness(const Target& target,const QString& name) {
        if (!validId(name)) return {};
        ProjectFileAccess::DirectoryPins pins;
        auto path=scratchRoot(target,pins,false);
        if (path.isEmpty() || !ProjectFileAccess::pinChild(path,name,false,pins)) return {};
        QFile file(path+"/process.retired");
        if (ProjectFileAccess::isLink(QFileInfo(file)) || !file.open(QIODevice::ReadOnly) ||
            !ProjectFileAccess::openedWithin(path,file,pins.drive.get()) || file.size()!=32) return {};
        const auto bytes=file.read(33);
        if (bytes.size()!=32 || file.error()!=QFile::NoError || !pins.current()) return {};
        return QString::fromLatin1(bytes.toHex());
    }
#endif

    // A failed tree stop is not an abandoned lease. Keep the private
    // registration for diagnosis, and exclude it from automatic recovery.
    void preserve() {
        if (!isValid()) return;
        const auto name = registration_.fileName();
        // Mark it under the registry lock. QFile::rename can close the file
        // before the rename, allowing a concurrent sweep to claim the lease.
        const bool marked = fenceProcess(true);
        if (!registration_.rename(name + ".unconfirmed") && !marked)
            qWarning() << "Unable to mark the unconfirmed process lease" << name;
        path_.clear();
    }

    bool cleanup() {
        if (!isValid()) return true;
        pin_.reset();
        const auto root = QFileInfo(path_).absolutePath();
        ProjectFileAccess::Directory anchor(root,drive());
        if (anchor.resolved != root || ProjectFileAccess::isLink(QFileInfo(root))) return false;
        if (!removeReleased(path_,identity_,pins_)) return false;
        path_.clear();
        return lease_.remove() && registration_.remove();
    }

    static void recover(const Target& target) {
        if (!target.directory.isEmpty()) recoverRegistry(target.dataDirectory,&target);
    }

    static void recoverRegistered(const QString& dataDirectory) {
        recoverRegistry(dataDirectory,nullptr);
    }

#ifdef Q_OS_MACOS
    // Separate, private, comma-free vfkit share. Never expose the caller's
    // output root or registry to the virtual machine.
    static Target exchangeTarget() {
        const auto root=QStringLiteral("/private/tmp/AgentIsolation-%1").arg(::geteuid());
        if (!makeDirectory(root) && errno!=EEXIST) return {};
        if (directoryId(root).isEmpty()) return {};
        const Target target{root,QStringLiteral(""),root};
        // The OS may purge the private temporary root at reboot. Restore
        // the two trusted parents so a lost guest's absence can be checked.
        ProjectFileAccess::DirectoryPins registryPins,pins;
        if (registryRoot(root,registryPins,true).isEmpty() || scratchRoot(target,pins,true).isEmpty()) return {};
        return target;
    }

    int leaseDescriptor() const { return lease_.handle(); }
#endif

#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
    // Only a caller that has proved the managed session empty may retry
    // recovery of this specific previously unconfirmed registration.
    static bool confirmReleased(const Target& target,const QString& name) {
        if (!validId(name) || target.directory.isEmpty()) return false;
        recoverRegistry(target.dataDirectory,&target,name);
        ProjectFileAccess::DirectoryPins registryPins,pins;
        const auto registry=registryRoot(target.dataDirectory,registryPins,false);
        const auto root=scratchRoot(target,pins,false);
        if (registry.isEmpty() || root.isEmpty()) return false;
        const auto path=root+"/"+name, record=registry+"/"+name+".json";
        return absent(path) && absent(path+".lease") && absent(record) && absent(record+".unconfirmed")
            && registryPins.current() && pins.current();
    }
#endif

private:
    static bool validId(const QString& name) {
        static const QRegularExpression id(QStringLiteral("\\A[0-9a-f]{32}\\z"));
        return id.match(name).hasMatch();
    }
    // The registry stays in the host's private local store. In particular it
    // must never opt into the mapped-drive rules used for an output directory.
    static QString registryRoot(const QString& data, ProjectFileAccess::DirectoryPins& pins, bool create) {
        using namespace ProjectFileAccess;
        auto path = QDir::fromNativeSeparators(data);
        if (!QDir::isAbsolutePath(path) || path.startsWith("//") || QDir(path).isRoot()
            || QDir::cleanPath(path) != path || inScratch(path) || isLink(QFileInfo(path))) return {};
        pins.directories.push_back(std::make_unique<Directory>(path));
        if (pins.directories.back()->resolved != path) return {};
        const auto name = QStringLiteral("command-scratch");
        const auto registry = QDir(path).filePath(name);
        if (create && !QFileInfo::exists(registry)) makeDirectory(registry);
        if (!pinChild(path,name,false,pins) || directoryId(path).isEmpty()) return {};
        return path;
    }

    static bool absent(const QString& path) {
#ifdef Q_OS_WIN
        const auto name = ProjectFileAccess::nativeFileName(path);
        return GetFileAttributesW(reinterpret_cast<LPCWSTR>(name.utf16())) == INVALID_FILE_ATTRIBUTES
            && GetLastError() == ERROR_FILE_NOT_FOUND;
#else
        struct stat info{};
        return ::lstat(QFile::encodeName(path).constData(),&info) != 0 && errno == ENOENT;
#endif
    }

    static void recoverRegistry(const QString& data, const Target* selected,const QString& retired = {}) {
        ProjectFileAccess::DirectoryPins registryPins;
        const auto registry = registryRoot(data,registryPins,false);
        if (registry.isEmpty()) return;
        const QStringList filter=retired.isEmpty() ? QStringList{"*.json"}
            : QStringList{retired+".json",retired+".json.unconfirmed"};
        const auto records = QDir(registry).entryInfoList(filter, QDir::Files | QDir::NoSymLinks, QDir::Unsorted);
        for (const auto& info : records) {
            const auto name=info.baseName();
            if (!validId(name) || (!retired.isEmpty() && name!=retired) ||
                (info.fileName()!=name+".json" && (retired.isEmpty() || info.fileName()!=name+".json.unconfirmed")) ||
                ProjectFileAccess::isLink(info)) continue;
            QFile registration(info.absoluteFilePath());
            if (!registration.open(QIODevice::ReadOnly) || !lock(registration) || registration.size() > 256 * 1024
                || !ProjectFileAccess::openedWithin(registry,registration)) continue;
            const auto record = QJsonDocument::fromJson(registration.readAll()).object();
            if (registration.error() != QFile::NoError || record["version"] != 1 ||
                (record.contains("unconfirmed") && (retired.isEmpty() || record["unconfirmed"]!=true))
                || !record["driveIdentity"].isString()) continue;
            const Target target{record["directory"].toString(),record["driveIdentity"].toString(),data};
            if (selected && (target.directory != selected->directory || target.driveIdentity != selected->driveIdentity)) continue;
            const auto bucket = record["bucket"].toString().toLatin1();
            const auto expected = record["identity"].toString().toLatin1();
            if (expected.isEmpty() || bucket.isEmpty()) continue;
            ProjectFileAccess::DirectoryPins pins;
            const auto root = scratchRoot(target,pins,false);
            if (root.isEmpty() || directoryId(root) != bucket || !pins.current()) continue;
            const auto path = QDir(root).filePath(name);
            QFile lease(path + ".lease");
            const QFileInfo leaseInfo(lease);
            if (!leaseInfo.isFile() || ProjectFileAccess::isLink(leaseInfo) || !lease.open(QIODevice::ReadOnly)) {
                if (absent(lease.fileName()) && absent(path) && pins.current()) registration.remove();
                continue;
            }
            if (!lock(lease) || lease.size() > 256
                || !ProjectFileAccess::openedWithin(root,lease,pins.drive.get())
                || lease.readAll() != stamp(name,expected) || lease.error() != QFile::NoError) continue;
            if (removeReleased(path,expected,pins) && lease.remove()) registration.remove();
        }
    }

    // Only an exclusively held lease reaches here. Desktop/WSL descendants
    // can release their final filesystem handles just after the owner exits.
    static bool removeReleased(const QString& path, const QByteArray& identity,
                               const ProjectFileAccess::DirectoryPins& pins) {
#ifdef Q_OS_MACOS
        // The isolation host has a second ownership pin on this directory
        // until it stops touching receipts, even after its caller disappears.
        const int fd=::open(QFile::encodeName(path).constData(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW_ANY|O_CLOEXEC|O_EXLOCK|O_NONBLOCK);
        if (fd<0) return errno==ENOENT && pins.current();
        const auto unlock=qScopeGuard([&]{ ::close(fd); });
        struct stat st{};
        if (::fstat(fd,&st) || id(st)!=identity) return false;
#endif
        for (const auto delay : {0u, 15u, 30u, 60u, 120u, 240u, 480u}) {
            if (delay) QThread::msleep(delay);
            if (!pins.current()) return false;
            if (removeOwned(path,identity)) return true;
            if (directoryId(path) != identity) return false;
        }
        return false;
    }

    static bool makeDirectory(const QString& path) {
#ifdef Q_OS_WIN
        return QDir().mkdir(path);
#else
        return ::mkdir(QFile::encodeName(path).constData(), 0700) == 0;
#endif
    }

    static QString scratchRoot(const Target& target, ProjectFileAccess::DirectoryPins& pins, bool create) {
        using namespace ProjectFileAccess;
        const auto output = QDir::fromNativeSeparators(target.directory);
        if (target.driveIdentity.isNull() || output.isEmpty() || !QDir::isAbsolutePath(output) || QDir(output).isRoot() ||
            QDir::cleanPath(output) != output || output.startsWith("//") || inScratch(output)) return {};
        pins.drive = std::make_shared<DriveBinding>(DriveBinding::forPath(output));
        if (!pins.drive->matches(target.driveIdentity)) return {};
        const std::atomic_bool active{false};
        auto parent = TicketPaths::pinConfiguredDirectory(output,pins,create ? &active : nullptr);
        if (parent.isEmpty()) return {};
        const auto root = QDir(parent).filePath(ScratchName);
        if (create && !QFileInfo::exists(root) && pins.current()) makeDirectory(root);
        if (!pinChild(parent,ScratchName,false,pins) || !pins.current() || directoryId(parent).isEmpty()) return {};
        return parent;
    }

    static QByteArray stamp(const QString& name, const QByteArray& identity) {
        return "AgentApp.CommandScratch/1:" + name.toLatin1() + ':' + identity;
    }

    // A kernel lock is released on abnormal process exit, including when the
    // PID is immediately re-used. The file lives outside the writable scratch.
    static bool lock(QFile& file) {
#ifdef Q_OS_WIN
        OVERLAPPED range{};
        const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
        return LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range);
#else
        return ::flock(file.handle(), LOCK_EX | LOCK_NB) == 0;
#endif
    }

#ifdef Q_OS_WIN
    static QByteArray id(const BY_HANDLE_FILE_INFORMATION& info) {
        return QByteArray::number(info.dwVolumeSerialNumber) + ':' + QByteArray::number(info.nFileIndexHigh)
            + ':' + QByteArray::number(info.nFileIndexLow) + ':' + QByteArray::number(info.ftCreationTime.dwHighDateTime)
            + ':' + QByteArray::number(info.ftCreationTime.dwLowDateTime);
    }

    static QByteArray directoryId(const QString& path) {
        const auto native = ProjectFileAccess::nativeFileName(path);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return {};
        const auto guard = qScopeGuard([&] { CloseHandle(handle); });
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
        return id(info);
    }

    static bool removeOwned(const QString& path, const QByteArray& expected) {
        // Open the link itself, never its target. Pin every ancestor throughout
        // enumeration, and delete by handle instead of reopening a path.
        const auto native = ProjectFileAccess::nativeFileName(path);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),
            FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
        const auto guard = qScopeGuard([&] { CloseHandle(handle); });
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info)) return false;
        const bool link = info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT;
        const bool directory = info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        if (!expected.isEmpty() && (link || !directory || id(info) != expected)) return false;
        if (directory && !link) {
            const QDir dir(path);
            const auto entries = dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                                                QDir::Unsorted);
            for (const auto& child : entries)
                if (!removeOwned(dir.filePath(child), {})) return false;
        }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) {
            if (link || info.nNumberOfLinks != 1) return false;
            FILE_BASIC_INFO attr{};
            attr.FileAttributes = FILE_ATTRIBUTE_NORMAL;
            if (!SetFileInformationByHandle(handle, FileBasicInfo, &attr, sizeof(attr))) return false;
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }
#else
    static QByteArray id(const struct stat& info) {
        return QByteArray::number(qulonglong(info.st_dev)) + ':' + QByteArray::number(qulonglong(info.st_ino));
    }

    static QByteArray directoryId(const QString& path) {
        struct stat info{};
        if (::lstat(QFile::encodeName(path).constData(), &info) || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0077)) return {};
        return id(info);
    }

    static bool removeDirectory(int parent, const char* name, const QByteArray& expected, dev_t device) {
        const int fd = ::openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT;
        DIR* dir = ::fdopendir(fd);
        if (!dir) { ::close(fd); return false; }
        const auto guard = qScopeGuard([&] { ::closedir(dir); });
        struct stat info{};
        if (::fstat(fd, &info) || id(info) != expected || info.st_dev != device) return false;
        while (const auto* entry = ::readdir(dir)) {
            const auto* child = entry->d_name;
            if (!qstrcmp(child, ".") || !qstrcmp(child, "..")) continue;
            struct stat item{};
            if (::fstatat(fd, child, &item, AT_SYMLINK_NOFOLLOW)) return false;
            if (S_ISDIR(item.st_mode)) {
                if (!removeDirectory(fd, child, id(item), device)) return false;
            } else if (::unlinkat(fd, child, 0)) return false;
        }
        return !::fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW)
            && id(info) == expected && !::unlinkat(parent, name, AT_REMOVEDIR);
    }

    static bool removeOwned(const QString& path, const QByteArray& expected) {
        const QFileInfo info(path);
        const auto parent = ::open(QFile::encodeName(info.absolutePath()).constData(),
                                   O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (parent < 0) return false;
        const auto guard = qScopeGuard([&] { ::close(parent); });
        struct stat data{};
        return !::fstat(parent, &data)
            && removeDirectory(parent, QFile::encodeName(info.fileName()).constData(), expected, data.st_dev);
    }
#endif
    ProjectFileAccess::DirectoryPins pins_, registryPins_;
    std::unique_ptr<ProjectFileAccess::Directory> pin_;
    QString path_;
    QByteArray identity_;
    QFile lease_, registration_;
};

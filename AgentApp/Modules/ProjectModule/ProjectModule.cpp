#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "../Shared/ManagedProcess.h"
#include "../Shared/ProjectFileAccess.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>
#include <utility>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
#ifdef Q_OS_MACOS
// Pin each parent before creating a missing component. A pre-existing link
// must not redirect even the first startup's directory creation.
bool prepareProfile(const QString& path) {
    if (path == "/" || path.startsWith("//") || path.split('/').contains("..")) return false;
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    int parent = ::open("/",flags);
    if (parent < 0) return false;
    for (const auto& part : path.split('/',Qt::SkipEmptyParts)) {
        const auto name = QFile::encodeName(part);
        int next = ::openat(parent,name.constData(),flags);
        if (next < 0 && errno == ENOENT &&
            (::mkdirat(parent,name.constData(),0700) == 0 || errno == EEXIST))
            next = ::openat(parent,name.constData(),flags);
        ::close(parent);
        if (next < 0) return false;
        parent = next;
    }
    struct stat info{};
    const bool safe = ::fstat(parent,&info) == 0 && info.st_uid == ::geteuid() && !(info.st_mode & 0022);
    ::close(parent);
    return safe;
}
#endif

QString normalizedPath(QString path) {
    path = QDir::fromNativeSeparators(path.trimmed());
#ifdef Q_OS_MACOS
    path = path.normalized(QString::NormalizationForm_C);
#endif
    if (path.startsWith("//") || path.split('/').contains("..") || path.contains(QChar::Null) ||
        !path.isValidUtf16() || !QFileInfo(path).filesystemFilePath().is_absolute()) return {};
    return QDir::cleanPath(path);
}

QString pathKey(const QString& path) {
#ifdef Q_OS_WIN
    return path.toCaseFolded();
#else
    return path;
#endif
}

// Thread bindings survive removing a project from the desktop list. A drive
// letter reused for a different share must never reopen those bindings.
QString projectId(const QString& path, const QString& driveIdentity) {
    const QJsonArray key{QStringLiteral("AgentApp.Project"), pathKey(path), pathKey(driveIdentity)};
    return QUuid::createUuidV5(QUuid{}, QJsonDocument(key).toJson(QJsonDocument::Compact))
        .toString(QUuid::WithoutBraces);
}

bool validName(const QString& name) {
    return !name.isEmpty() && name == name.trimmed() && name.isValidUtf16() && !name.contains(QChar::Null);
}

// Only opening or using a project probes its directory. Restoring the list
// and editing its labels must also work when a drive is offline.
bool checkRoot(AgentProject& project, QString& error) {
    const auto& path = project.path;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(path);
    if (!drive.available()) {
        error = QStringLiteral("无法访问项目驱动器，请检查连接和映射：%1").arg(path);
        return false;
    }
    if (!project.id.isEmpty() && !drive.matches(project.rootDriveIdentity)) {
        error = QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用：%1").arg(path);
        return false;
    }
    const auto volume = path.left(path.indexOf('/') + 1);
    const auto tail = path.mid(volume.size());
    if (tail.isEmpty() || !ProjectFileAccess::resolve(volume, tail).isEmpty()) {
        const ProjectFileAccess::Directory opened(path, &drive);
        const QFileInfo info(path);
        bool matches = pathKey(opened.resolved) == pathKey(path);
#ifdef Q_OS_MACOS
        if (project.id.isEmpty() && opened.current())
            matches = opened.resolved.compare(path,Qt::CaseInsensitive) == 0;
#endif
        if (matches && info.isDir() && !ProjectFileAccess::isLink(info)) {
            const auto id = projectId(opened.resolved, drive.identity());
            if (!project.id.isEmpty() && project.id != id) {
                error = QStringLiteral("项目标识与已核验的目录不符，请移出列表后重新添加。");
                return false;
            }
            project.id = id;
            project.path = opened.resolved;
            project.rootDriveIdentity = drive.identity();
            return true;
        }
    }
    error = QStringLiteral("项目根目录不存在、不是目录、经过链接或路径已变化：%1").arg(path);
    return false;
}
}

bool ProjectModule::AcquireProfileLock(const QString& path) {
#ifdef Q_OS_WIN
    // The non-inheritable handle owns the lock. A copied file or a recycled
    // PID is irrelevant. Never truncate or unlink the marker on either path.
    const auto name = ProjectFileAccess::nativeFileName(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(name.utf16()), GENERIC_READ | GENERIC_WRITE,
                                    0, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    decltype(lock_) held(handle, &::CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nNumberOfLinks != 1) return false;
    lock_ = std::move(held);
    return true;
#elif defined(Q_OS_MACOS)
    // Atomic open and nonblocking exclusive lock. The descriptor owns the
    // reservation until shutdown completes, including after a previous crash.
    const int fd = ::open(QFile::encodeName(path).constData(),
                          O_RDWR | O_CREAT | O_EXLOCK | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC,0600);
    if (fd < 0) return false;
    auto file = std::make_unique<QFile>(path);
    if (!file->open(fd,QIODevice::ReadWrite,QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    struct stat metadata{};
    if (::fstat(fd,&metadata) || !S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 ||
        metadata.st_uid != ::geteuid() || ProjectFileAccess::handlePath(fd) != path) return false;
    lock_ = std::move(file);
    return true;
#else
    lock_ = std::make_unique<QLockFile>(path);
    lock_->setStaleLockTime(0);
    return lock_->tryLock(0);
#endif
}

bool ProjectModule::Initialize(AgentApp::AgentModuleApi*) {
    const auto configured = QCoreApplication::instance()->property("agentapp.dataDirectory");
    const auto location = configured.isValid() ? configured.toString()
        : QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    // An invalid host path must never redirect an isolated run into the user's profile.
    if ((configured.isValid() && configured.typeId() != QMetaType::QString) ||
        location.contains(QChar::Null) || !location.isValidUtf16() ||
        !QFileInfo(location).filesystemFilePath().is_absolute()) {
        qCritical() << "AgentApp requires an absolute data directory";
        return false;
    }
#ifdef Q_OS_MACOS
    if (!prepareProfile(location)) {
#else
    if (!QDir().mkpath(location)) {
#endif
        qCritical() << "Cannot create AgentApp data directory" << location;
        return false;
    }
    QDir dir(QDir(location).absolutePath());
#ifdef Q_OS_MACOS
    const ProjectFileAccess::Directory opened(dir.path());
    if (!opened.current() || opened.resolved.compare(dir.path(),Qt::CaseInsensitive) != 0) return false;
    dir.setPath(opened.resolved);
#elif defined(Q_OS_WIN)
    const ProjectFileAccess::Directory opened(dir.path());
    if (pathKey(dir.path()) != pathKey(opened.resolved)) return false;
    for (auto parent = dir;;) {
        if (ProjectFileAccess::isLink(QFileInfo(parent.path()))) return false;
        if (parent.isRoot()) break;
        if (!parent.cdUp()) return false;
    }
    dir.setPath(opened.resolved);
#endif
    dataDirectory_ = dir.absolutePath();
    statePath_ = dir.filePath("desktop-projects.json");
    if (!AcquireProfileLock(dir.filePath("client.lock"))) {
        qCritical() << "AgentApp data directory already in use or not writable:" << dataDirectory_;
        return false;
    }
    QString error;
    if (!ManagedProcess::recoverWriters(dataDirectory_, error)) {
        qCritical().noquote() << error;
        return false;
    }
    LoadModelSettings();
    QJsonObject state;
    if (ProjectFileAccess::isLink(QFileInfo(statePath_)) ||
        !AgentApp::StateFile::Load(statePath_, state, error)) {
        qCritical() << "Cannot read AgentApp desktop project list" << error;
        return false;
    }
    if (state.isEmpty()) return true;
    if (state.size() != 3 || !state["activeProject"].isString() || !state["projects"].isArray()) return false;
    QList<AgentProject> projects;
    QSet<QString> ids, paths;
    for (const auto& entry : state["projects"].toArray()) {
        const auto row = entry.toObject();
        const AgentProject project{row["id"].toString(), row["name"].toString(), row["path"].toString(),
                                   row["rootDriveIdentity"].toString()};
        const auto key = pathKey(project.path);
        if (row.size() != 4 || !row["rootDriveIdentity"].isString() ||
            QUuid(project.id).isNull() || ids.contains(project.id) || !validName(project.name) ||
            project.path.isEmpty() || normalizedPath(project.path) != project.path || paths.contains(key)) {
            qCritical() << "Invalid AgentApp desktop project entry";
            return false;
        }
        ids.insert(project.id);
        paths.insert(key);
        projects.append(project);
    }
    const auto active = state["activeProject"].toString();
    if (projects.isEmpty() ? !active.isEmpty() : !ids.contains(active)) return false;
    projects_ = std::move(projects);
    activeId_ = active;
    return true;
}

qsizetype ProjectModule::FindProject(const QString& id, QString& error) const {
    error.clear();
    for (qsizetype i = 0; i < projects_.size(); ++i)
        if (projects_.at(i).id == id) return i;
    error = QStringLiteral("未找到指定项目。");
    return -1;
}

bool ProjectModule::OpenProject(const QString& path, QString& error) {
    error.clear();
    AgentProject project;
    project.path = normalizedPath(path);
    if (project.path.isEmpty()) {
        error = QStringLiteral("请选择有效的项目绝对路径，请勿使用上级目录或直接输入网络共享路径。");
        return false;
    }
    if (!checkRoot(project, error)) return false;
    const auto key = pathKey(project.path);
    for (const auto& existing : std::as_const(projects_)) {
        if (pathKey(existing.path) != key) continue;
        if (existing.rootDriveIdentity.compare(project.rootDriveIdentity, Qt::CaseInsensitive) != 0) {
            error = QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用：%1").arg(project.path);
            return false;
        }
        if (existing.id != project.id) {
            error = QStringLiteral("项目标识与已核验的目录不符，请移出列表后重新添加。");
            return false;
        }
        return SelectProject(existing.id, error);
    }
    project.name = QFileInfo(project.path).fileName().trimmed();
    if (project.name.isEmpty()) project.name = QDir::toNativeSeparators(project.path);
    auto next = projects_;
    next.append(project);
    return Commit(std::move(next), project.id, error);
}

bool ProjectModule::CheckProjectRoot(const QString& id, AgentProject& project, QString& error) {
    const auto index = FindProject(id, error);
    project = {};
    if (index < 0) return false;
    auto checked = projects_.at(index);
    if (!checkRoot(checked, error)) return false;
    project = std::move(checked);
    return true;
}

bool ProjectModule::SelectProject(const QString& id, QString& error) {
    if (FindProject(id, error) < 0) return false;
    return activeId_ == id || Commit(projects_, id, error);
}

bool ProjectModule::RenameProject(const QString& id, const QString& name, QString& error) {
    const auto index = FindProject(id, error);
    if (index < 0) return false;
    const auto label = name.trimmed();
    if (!validName(label)) {
        error = QStringLiteral("请填写有效的项目名称。");
        return false;
    }
    if (projects_.at(index).name == label) return true;
    auto next = projects_;
    next[index].name = label;
    return Commit(std::move(next), activeId_, error);
}

bool ProjectModule::RemoveProject(const QString& id, QString& error) {
    const auto index = FindProject(id, error);
    if (index < 0) return false;
    auto next = projects_;
    next.removeAt(index);
    QString active = activeId_;
    if (active == id)
        active = next.isEmpty() ? QString{} : next.at(qMin(index, next.size()-1)).id;
    return Commit(std::move(next), active, error);
}

bool ProjectModule::Commit(QList<AgentProject> projects, QString activeId, QString& error) {
    QJsonArray rows;
    for (const auto& project : std::as_const(projects))
        rows.append(QJsonObject{{"id", project.id}, {"name", project.name}, {"path", project.path},
                                {"rootDriveIdentity", project.rootDriveIdentity}});
    if (!AgentApp::StateFile::Save(statePath_, {{"activeProject", activeId}, {"projects", rows}}, error))
        return false;
    projects_ = std::move(projects);
    activeId_ = std::move(activeId);
    Notify();
    return true;
}

quint64 ProjectModule::Subscribe(std::function<void()> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void ProjectModule::Notify() {
    const auto keys = listeners_.keys();
    for (const auto token : keys) {
        const auto listener = listeners_.value(token);
        if (listener) listener();
    }
}

void ProjectModule::Release(AgentApp::AgentModuleApi*) noexcept {
    modelListeners_.clear();
    listeners_.clear();
    projects_.clear();
    activeId_.clear();
    lock_.reset();
}

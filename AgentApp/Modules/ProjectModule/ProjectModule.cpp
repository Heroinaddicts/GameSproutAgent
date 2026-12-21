#include "ProjectModule.h"
#include "AgentStateFile.h"
#include "../Shared/ManagedProcess.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/SessionDirectories.h"
#include "../Shared/TicketPaths.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>
#include <algorithm>
#ifdef Q_OS_MACOS
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <tuple>
#include <utility>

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

QString selectedPath(QString path) {
    path = SessionDirectories::normalizedPath(QDir::fromNativeSeparators(path.trimmed()));
    if (path.startsWith("//") || path.split('/').contains("..") || !path.isValidUtf16() ||
        path.contains(QChar::Null) || !QDir::isAbsolutePath(path)) return {};
    return QDir::cleanPath(path);
}

bool validateRoot(const QString& path, const QString& expected, const ProjectFileAccess::DriveBinding& drive,
                  QString& identity, QString& error, QString* spelling = nullptr) {
    if (!drive.available()) {
        error = QStringLiteral("请选择可访问的项目根目录（绝对路径），网络共享请使用已映射的盘符。");
        return false;
    }
    // An explicitly empty identity records a fixed drive. Only an absent
    // field can be bound to the current drive after a successful check.
    identity = expected.isNull() ? drive.identity() : expected;
    return SessionDirectories::checkRoot(path, drive, identity, error, spelling);
}

QString outputPath(const QString& root, const QString& value, QString& error, QString* identity = nullptr) {
    auto path = SessionDirectories::normalizedPath(QDir::fromNativeSeparators(value.trimmed()));
    const bool useDefault = path.isEmpty();
    if (useDefault) path = QStringLiteral("Output");
    if (QDir::isRelativePath(path)) {
        path = QDir::cleanPath(path);
        if (!ProjectFileAccess::validRelative(path)) {
            error = QStringLiteral("输出目录的相对路径无效或超出项目根目录。项目外的目录请填写绝对路径。");
            return {};
        }
        path = QDir(root).filePath(path);
    }
#ifdef Q_OS_WIN
    static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
    const bool absolute = path.contains(drive);
    if (absolute) path[0] = path.at(0).toUpper();
    constexpr int volumeLength = 3;
#else
    const bool absolute = path.startsWith('/') && !path.startsWith("//");
    constexpr int volumeLength = 1;
#endif
    path = QDir::cleanPath(path);
    if (!SessionDirectories::outsideScratch(path, error)) return {};
    const auto relative = path.mid(volumeLength);
    if (!absolute || !relative.isValidUtf16() || (!relative.isEmpty() && !TicketPaths::safeRelative(relative))) {
#ifdef Q_OS_WIN
        error = QStringLiteral("请使用有效的目录路径。网络共享请先映射到盘符，再填写盘符下的目录。");
#else
        error = QStringLiteral("请使用有效的输出目录路径。");
#endif
        return {};
    }
    // Restoring a project must not probe or redirect a disconnected output drive.
    if (!identity) return path;
    if (relative.isEmpty() || relative == ".") {
        error = QStringLiteral("不能将磁盘根目录设为输出目录，请选择一个子目录。");
        return {};
    }
    if (!useDefault && !TicketPaths::allowedName(relative)) {
        error = QStringLiteral("输出路径包含受保护的目录或名称（如 .git、.ssh），请选择其他目录。");
        return {};
    }
    auto current = path.left(volumeLength);
    const auto volume = ProjectFileAccess::DriveBinding::forPath(path);
    if (!volume.available() || (!identity->isNull() && !volume.matches(*identity))) {
        error = QStringLiteral("无法访问磁盘 %1。请确认磁盘已连接，网络驱动器已映射到当前登录用户。")
                    .arg(QDir::toNativeSeparators(current));
        return {};
    }
    for (const auto& part : relative.split('/', Qt::SkipEmptyParts)) {
        current = QDir(current).filePath(part);
        const QFileInfo info(current);
        if (ProjectFileAccess::isLink(info)) {
            error = QStringLiteral("输出目录路径不能经过链接或重解析点：%1").arg(current);
            return {};
        }
        if (!info.exists()) break;
        if (!info.isDir()) {
            error = QStringLiteral("输出目录路径指向文件而非目录：%1").arg(current);
            return {};
        }
#ifdef Q_OS_MACOS
        if (ProjectFileAccess::Directory(current,&volume).resolved != current) {
            error = QStringLiteral("输出目录与磁盘上的路径不一致，请重新选择：%1").arg(current);
            return {};
        }
#endif
        if (volume.mapped() && ProjectFileAccess::Directory(current, &volume).resolved.compare(current, Qt::CaseInsensitive) != 0) {
            error = QStringLiteral("无法核对网络目录 %1，请检查映射和访问权限。").arg(QDir::toNativeSeparators(current));
            return {};
        }
    }
    *identity = volume.identity();
    return path;
}

bool prepareDirectories(const QString& root, QStringList& directories, QString& error) {
#ifdef Q_OS_WIN
    constexpr auto sensitivity = Qt::CaseInsensitive;
#else
    constexpr auto sensitivity = Qt::CaseSensitive;
#endif
    QStringList seen{root};
    for (auto& path : directories) {
        if (!SessionDirectories::normalizeAdditional(path, error)) return false;
        if (seen.contains(path, sensitivity)) {
            error = QStringLiteral("此工作目录已添加：%1").arg(QDir::toNativeSeparators(path));
            return false;
        }
        seen.append(path);
    }
    return true;
}

// Resolve a snapshot only. Project identity, session assignments and the active
// selection belong to the owning thread and never travel through the file system.
bool prepareProject(ProjectSetup& input, const AgentProject& before, AgentProject& next, QString& error) {
    error.clear();
    input.name = input.name.trimmed();
    if (input.name.isEmpty() || input.name.contains(QChar::Null) || !input.name.isValidUtf16()) {
        error = QStringLiteral("请填写有效的项目名称。");
        return false;
    }
    const auto root = before.id.isEmpty() ? selectedPath(input.root) : before.path;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(root);
    next = before;
    next.name = input.name;
    next.path = root;
    if (!validateRoot(root, before.rootDriveIdentity, drive, next.rootDriveIdentity, error, before.id.isEmpty() ? &next.path : nullptr))
        return false;
    if (before.id.isEmpty()) {
        next.initialMainModelProfileId = input.mainModelProfileId;
        for (qsizetype i = 0; i < input.children.size(); ++i) {
            auto& directories = input.children[i].directories;
            const auto absolute = SessionDirectories::resolveChecked(next.path, directories, error, drive);
            if (absolute.isEmpty()) {
                error.prepend(QStringLiteral("第 %1 个子会话：").arg(i + 1));
                return false;
            }
            directories.clear();
            for (const auto& path : absolute) {
                const auto relative = QDir(next.path).relativeFilePath(path);
                if (!directories.contains(relative)) directories.append(relative);
            }
        }
    }
    // Retain only still configured grants. A rename or removal does not
    // depend on an unchanged external directory being online.
    next.directoryDriveIdentities.clear();
    next.additionalDirectories = input.additionalDirectories;
    if (!prepareDirectories(next.path,next.additionalDirectories,error)) return false;
    for (auto& path : next.additionalDirectories) {
        QString identity = next.onProjectVolume(path) ? next.rootDriveIdentity : before.driveIdentityFor(path);
        if (!before.additionalDirectories.contains(path) && !SessionDirectories::checkAdditional(path,error,&path,&identity))
            return false;
        if (!next.onProjectVolume(path) && !identity.isNull()) next.directoryDriveIdentities.insert(path,identity);
    }
#ifdef Q_OS_MACOS
    // Two user entries may resolve to the very same directory on this volume.
    if (!prepareDirectories(next.path,next.additionalDirectories,error)) return false;
#endif
    next.outputDirectory = outputPath(next.path,input.outputDirectory,error);
    if (next.outputDirectory.isEmpty()) return false;
    QString identity = next.driveIdentityFor(next.outputDirectory);
    if (identity.isNull()) identity = before.driveIdentityFor(next.outputDirectory);
    if (SessionDirectories::samePath(next.outputDirectory,before.outputDirectory)) {
        next.outputDirectory = before.outputDirectory;
    } else if (outputPath(next.path,input.outputDirectory,error,&identity).isEmpty()) return false;
    if (!next.onProjectVolume(next.outputDirectory) && !identity.isNull())
        next.directoryDriveIdentities.insert(next.outputDirectory,identity);
    return true;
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
    QDir dir(SessionDirectories::normalizedPath(QDir(location).absolutePath()));
#ifdef Q_OS_MACOS
    const ProjectFileAccess::Directory opened(dir.path());
    if (opened.resolved.isEmpty() || !opened.current() ||
        opened.resolved.compare(dir.path(),Qt::CaseInsensitive) != 0) {
        qCritical() << "Cannot verify AgentApp profile directory" << dir.path();
        return false;
    }
    dir.setPath(opened.resolved);
#elif defined(Q_OS_WIN)
    // Use the spelling returned by Windows for the existing profile. Never turn
    // a reparse point into a trusted root by resolving it here.
    {
        const ProjectFileAccess::Directory opened(dir.path());
        if (dir.path() != opened.resolved && dir.path().compare(opened.resolved, Qt::CaseInsensitive) == 0) {
            auto parent = dir;
            while (!ProjectFileAccess::isLink(QFileInfo(parent.path()))) {
                if (parent.isRoot()) {
                    dir.setPath(opened.resolved);
                    break;
                }
                if (!parent.cdUp()) break;
            }
        }
    }
#endif
    dataDirectory_ = dir.absolutePath();
    statePath_ = dir.filePath("projects.json");
    if (!AcquireProfileLock(dir.filePath("client.lock"))) {
        qCritical() << "AgentApp data directory already in use or not writable:" << dataDirectory_;
        return false;
    }
    QString error;
    if (!ManagedProcess::recoverWriters(dataDirectory_,error)) {
        qCritical().noquote() << error;
        return false;
    }
    LoadModelSettings();
    QJsonObject state;
    if (!AgentApp::StateFile::Load(statePath_, state, error)) {
        qCritical().noquote() << error;
        return false;
    }
    if (state.isEmpty()) return true;
    const auto removed = state.value("removedIds");
    if (!removed.isUndefined() && !removed.isArray()) return false;
    for (const auto& entry : removed.toArray()) {
        if (entry.toString().isEmpty()) return false;
        removedIds_.insert(entry.toString());
    }
    activeId_ = state.value("activeProject").toString();
    if (!state.value("projects").isArray()) return false;
    QSet<QString> ids, childIds;
#ifdef Q_OS_MACOS
    QSet<QString> roots;
#endif
    for (const auto value : state.value("projects").toArray()) {
        const auto row = value.toObject();
        AgentProject project{row.value("id").toString(), row.value("name").toString(), row.value("path").toString(),
                             row.value("initialMainModelProfileId").toString()};
        if (project.id.isEmpty() || project.name.isEmpty() || !QDir::isAbsolutePath(project.path) || ids.contains(project.id) || IsRemoved(project.id))
            return false;
#ifdef Q_OS_MACOS
        if (selectedPath(project.path) != project.path || roots.contains(project.path)) return false;
        roots.insert(project.path);
#endif
        if (!SessionDirectories::outsideScratch(project.path, error)) {
            qCritical().noquote() << error;
            return false;
        }
        const auto identity = row.value("rootDriveIdentity");
        if (!identity.isUndefined()) {
            if (!identity.isString()) return false;
            project.rootDriveIdentity = identity.toString().isEmpty() ? QStringLiteral("") : identity.toString();
        }
        const auto output = row.value("outputDirectory");
        if (!output.isUndefined() && !output.isString()) return false;
        project.outputDirectory = outputPath(project.path, output.toString(), error);
        if (project.outputDirectory.isEmpty()) {
            qCritical().noquote() << error;
            return false;
        }
        const auto extra = row.value("additionalDirectories");
        if (!extra.isUndefined() && !extra.isArray()) return false;
        for (const auto& path : extra.toArray()) project.additionalDirectories.append(path.toString());
        if (!prepareDirectories(project.path, project.additionalDirectories, error)) {
            qCritical().noquote() << error;
            return false;
        }
        const auto drives = row.value("directoryDriveIdentities");
        if (!drives.isUndefined() && !drives.isObject()) return false;
        const auto entries = drives.toObject();
        for (auto it = entries.constBegin(); it != entries.constEnd(); ++it) {
            if (!it.value().isString() || project.onProjectVolume(it.key()) ||
                (it.key() != project.outputDirectory && !project.additionalDirectories.contains(it.key()))) return false;
            const auto share = it.value().toString();
            project.directoryDriveIdentities.insert(it.key(),share.isEmpty() ? QStringLiteral("") : share);
        }
        const auto initial = row.value("initialChildren");
        if (!initial.isUndefined() && !initial.isArray()) return false;
        for (const auto& value : initial.toArray()) {
            const auto child = value.toObject();
            InitialChildSession seed{child.value("id").toString(),
                {child.value("name").toString(), child.value("responsibility").toString(), {}, child.value("modelProfileId").toString()}};
            for (const auto& dir : child.value("directories").toArray())
                seed.assignment.directories.append(dir.toString());
            if (QUuid(seed.id).isNull() || childIds.contains(seed.id) || seed.assignment.name.isEmpty() ||
                seed.assignment.responsibility.isEmpty() || seed.assignment.directories.isEmpty() ||
                seed.assignment.directories.contains(QString())) return false;
            for (auto& dir : seed.assignment.directories) {
                dir.replace('\\', '/');
                if (!ProjectFileAccess::validRelative(dir) || ProjectFileAccess::inScratch(dir)) return false;
            }
            childIds.insert(seed.id);
            initialChildren_[project.id].append(seed);
        }
        ids.insert(project.id);
        projects_.append(project);
    }
    mode_ = state.value("executionMode") == "parallel"
        ? ProjectCollaborationMode::Parallel : ProjectCollaborationMode::Serial;
    return activeId_.isEmpty() || ids.contains(activeId_);
}

bool ProjectModule::OpenProject(const QString& path, QString& error) {
    auto root = selectedPath(path);
#ifdef Q_OS_MACOS
    if (!root.isEmpty()) {
        const auto drive = ProjectFileAccess::DriveBinding::forPath(root);
        if (!SessionDirectories::checkRoot(root,drive,drive.identity(),error,&root)) return false;
    }
#endif
    if (root.isEmpty()) {
        error = QStringLiteral("请选择有效的项目根目录，请勿使用上级目录或直接输入网络共享路径。");
        return false;
    }
    for (const auto& project : std::as_const(projects_)) {
        if (!SessionDirectories::samePath(project.path, root)) continue;
        AgentProject checked;
        return CheckProjectRoot(project.id, checked, error) && SelectProject(checked.id, error);
    }
    auto name = QFileInfo(root).fileName();
    if (name.isEmpty()) name = QDir::toNativeSeparators(root);
    return CreateProject({root, name, {}}, error);
}

bool ProjectModule::CheckProjectRoot(const QString& id, AgentProject& checked, QString& error) {
    const auto project = FindProject(id);
    const auto expected = project.rootDriveIdentity.isNull() && checked.id == project.id && checked.path == project.path
        ? checked.rootDriveIdentity : project.rootDriveIdentity;
    checked = {};
    if (project.id.isEmpty()) {
        error = QStringLiteral("未找到指定项目。");
        return false;
    }
    const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
    QString identity;
    if (!validateRoot(project.path, expected, drive, identity, error)) return false;
    if (project.rootDriveIdentity.isNull()) {
        for (auto& saved : projects_) {
            if (saved.id != project.id) continue;
            saved.rootDriveIdentity = identity;
            if (!Save(error)) {
                saved.rootDriveIdentity = QString{};
                return false;
            }
            break;
        }
    }
    checked = project;
    checked.rootDriveIdentity = identity;
    return true;
}

bool ProjectModule::BindProjectDirectory(const QString& id, const QString& directory,
                                         AgentProject& checked, QString& error) {
    error.clear();
    const auto project = FindProject(id);
    const auto root = project.configuredDirectoryFor(directory);
    checked = {};
    if (project.id.isEmpty() || root.isEmpty()) {
        error = QStringLiteral("该目录不属于项目配置的附加目录或输出目录。");
        return false;
    }
    if (!project.driveIdentityFor(root).isNull()) {
        checked = project;
        return true;
    }
    if (project.onProjectVolume(root)) return CheckProjectRoot(project.id,checked,error);
    QString identity;
    if (project.additionalDirectories.contains(root)) {
        if (!SessionDirectories::checkAdditional(root,error,nullptr,&identity)) return false;
    } else if (outputPath(project.path,root,error,&identity).isEmpty()) return false;
    for (auto& saved : projects_) {
        if (saved.id != project.id) continue;
        saved.directoryDriveIdentities.insert(root,identity);
        if (!Save(error)) {
            saved.directoryDriveIdentities.remove(root);
            return false;
        }
        checked = saved;
        return true;
    }
    error = QStringLiteral("未找到指定项目。");
    return false;
}

bool ProjectModule::CreateProject(const ProjectSetup& setup, QString& error) {
    auto input = setup;
    AgentProject checked;
    return prepareProject(input, {}, checked, error) && CommitCreation(input, checked, error);
}

bool ProjectModule::CommitCreation(const ProjectSetup& setup, AgentProject checked, QString& error) {
    const auto& root = checked.path;
    for (const auto& project : projects_) {
        if (SessionDirectories::samePath(project.path, root)) {
            error = QStringLiteral("这个项目目录已经在左侧项目树中。");
            return false;
        }
    }
    AgentModelProfile profile;
    if (!setup.mainModelProfileId.isEmpty() && !ResolveModelProfile(setup.mainModelProfileId, profile, error)) return false;
    QSet<QString> names{QStringLiteral("项目主会话")};
    QList<InitialChildSession> seeds;
    for (const auto& child : setup.children) {
        ProjectChildSetup entry{child.name.trimmed(), child.responsibility.trimmed(), child.directories, child.modelProfileId};
        const auto field = QStringLiteral("第 %1 个子会话：").arg(seeds.size() + 1);
        if (!entry.modelProfileId.isEmpty() && !ResolveModelProfile(entry.modelProfileId, profile, error)) {
            error.prepend(field);
            return false;
        }
        if (entry.name.isEmpty() || entry.responsibility.isEmpty()) {
            error = field + QStringLiteral("请填写名称与负责的任务。");
            return false;
        }
        if (names.contains(entry.name.toCaseFolded())) {
            error = field + QStringLiteral("会话名称重复：") + entry.name;
            return false;
        }
        names.insert(entry.name.toCaseFolded());
        seeds.append({QUuid::createUuid().toString(QUuid::WithoutBraces), entry});
    }
    const QString previous = activeId_;
    activeId_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    checked.id = activeId_;
    projects_.append(checked);
    if (!seeds.isEmpty()) initialChildren_.insert(activeId_, seeds);
    if (!Save(error)) {
        initialChildren_.remove(activeId_);
        projects_.removeLast();
        activeId_ = previous;
        return false;
    }
    Notify();
    return true;
}

AgentProject ProjectModule::FindProject(const QString& id) const {
    for (const auto& project : projects_)
        if (project.id == id) return project;
    return {};
}

bool ProjectModule::SetOutputDirectory(const QString& id, const QString& directory, QString& error) {
    return UpdateProject(id, FindProject(id).name, directory, error);
}

bool ProjectModule::UpdateProject(const QString& id, const QString& name, const QString& directory, QString& error) {
    const auto before = FindProject(id);
    if (before.id.isEmpty()) {
        error = QStringLiteral("未找到指定项目。");
        return false;
    }
    ProjectSetup input{before.path, name, {}, {}, directory, before.additionalDirectories};
    AgentProject checked;
    return prepareProject(input, before, checked, error) && CommitEdit(before, checked, error);
}

void ProjectModule::SubmitProject(const QString& id, ProjectSetup setup, QObject* request,
                                  std::function<void(QString)> finished) {
    const auto before = FindProject(id);
    if (!id.isEmpty() && before.id.isEmpty()) {
        finished(QStringLiteral("项目已移除。"));
        return;
    }
    validation_.Post([before, setup = std::move(setup)]() mutable {
        QString error;
        AgentProject checked;
        if (!prepareProject(setup, before, checked, error) && error.isEmpty()) error = QStringLiteral("目录检查失败。");
        return std::make_tuple(std::move(setup), checked, error);
    }, [this, before, owner = QPointer<QObject>(request), finished = std::move(finished)](auto result) {
        if (!owner) return;
        auto& [setup, checked, error] = result;
        if (error.isEmpty()) {
            const bool saved = before.id.isEmpty() ? CommitCreation(setup, checked, error) : CommitEdit(before, checked, error);
            if (!saved && error.isEmpty()) error = QStringLiteral("保存项目失败。");
        }
        if (owner) finished(error);
    });
}

bool ProjectModule::CommitEdit(const AgentProject& before, const AgentProject& checked, QString& error) {
    for (auto& project : projects_) {
        if (project.id != before.id) continue;
        if (project.name != before.name || project.outputDirectory != before.outputDirectory || project.path != before.path ||
            project.additionalDirectories != before.additionalDirectories || project.rootDriveIdentity != before.rootDriveIdentity ||
            project.rootDriveIdentity.isNull() != before.rootDriveIdentity.isNull() ||
            project.directoryDriveIdentities != before.directoryDriveIdentities) {
            error = QStringLiteral("项目设置已变更，请重新打开后再编辑。");
            return false;
        }
        if (project.name == checked.name && project.outputDirectory == checked.outputDirectory &&
            project.additionalDirectories == checked.additionalDirectories && !project.rootDriveIdentity.isNull() &&
            project.directoryDriveIdentities == checked.directoryDriveIdentities) return true;
        project = checked;
        if (!Save(error)) {
            project = before;
            return false;
        }
        Notify();
        return true;
    }
    error = QStringLiteral("未找到指定项目。");
    return false;
}

bool ProjectModule::SelectProject(const QString& id, QString& error) {
    for (const auto& project : projects_) {
        if (project.id != id) continue;
        if (activeId_ == id) return true;
        const QString previous = activeId_;
        activeId_ = id;
        if (!Save(error)) {
            activeId_ = previous;
            return false;
        }
        Notify();
        return true;
    }
    error = QStringLiteral("未找到指定项目");
    return false;
}

bool ProjectModule::RegisterRemovalCheck(const std::shared_ptr<const Check>& check) {
    if (!check || !*check || !removalCheck_.expired()) return false;
    removalCheck_ = check;
    return true;
}

bool ProjectModule::RemoveProject(const QString& id, QString& error) {
    error.clear();
    const auto it = std::find_if(projects_.cbegin(), projects_.cend(),
        [&](const AgentProject& project) { return project.id == id; });
    if (it == projects_.cend()) {
        error = QStringLiteral("该项目已从工作区移除。");
        return false;
    }
    const auto check = removalCheck_.lock();
    if (!check || !*check) {
        error = QStringLiteral("无法核对项目会话的执行状态。");
        return false;
    }
    QStringList ids;
    if (!(*check)(id,ids,error)) return false;
    if (ids.isEmpty() || ids.contains(QString{})) {
        error = QStringLiteral("项目会话名册不完整，不能删除。");
        return false;
    }
    ids.append(id);
    const auto index = it - projects_.cbegin();
    const auto previous = activeId_;
    const auto project = projects_.takeAt(index);
    if (activeId_ == id)
        activeId_ = projects_.isEmpty() ? QString{} : projects_.at(qMin(index, projects_.size()-1)).id;
    for (const auto& key : ids) removedIds_.insert(key);
    if (!Save(error)) {
        for (const auto& key : ids) removedIds_.remove(key);
        projects_.insert(index, project);
        activeId_ = previous;
        return false;
    }
    initialChildren_.remove(id);
    Notify();
    return true;
}

bool ProjectModule::Save(QString& error) const {
    QJsonArray rows;
    for (const auto& project : projects_) {
        QJsonObject row{{"id", project.id}, {"name", project.name}, {"path", project.path},
                        {"outputDirectory", project.outputDirectory},
                        {"additionalDirectories", QJsonArray::fromStringList(project.additionalDirectories)}};
        if (!project.rootDriveIdentity.isNull()) row.insert("rootDriveIdentity", project.rootDriveIdentity);
        if (!project.directoryDriveIdentities.isEmpty()) {
            QJsonObject drives;
            for (auto it = project.directoryDriveIdentities.cbegin(); it != project.directoryDriveIdentities.cend(); ++it)
                drives.insert(it.key(),it.value());
            row.insert("directoryDriveIdentities",drives);
        }
        if (!project.initialMainModelProfileId.isEmpty()) row.insert("initialMainModelProfileId", project.initialMainModelProfileId);
        QJsonArray children;
        for (const auto& seed : initialChildren_.value(project.id)) {
            children.append(QJsonObject{{"id", seed.id}, {"name", seed.assignment.name},
                {"responsibility", seed.assignment.responsibility}, {"modelProfileId", seed.assignment.modelProfileId},
                {"directories", QJsonArray::fromStringList(seed.assignment.directories)}});
        }
        if (!children.isEmpty()) row.insert("initialChildren", children);
        rows.append(row);
    }
    QJsonObject state{{"activeProject", activeId_}, {"projects", rows},
        {"executionMode", mode_ == ProjectCollaborationMode::Parallel ? "parallel" : "serial"}};
    if (!removedIds_.isEmpty()) {
        auto keys = removedIds_.values();
        std::sort(keys.begin(), keys.end());
        state["removedIds"] = QJsonArray::fromStringList(keys);
    }
    return AgentApp::StateFile::Save(statePath_, state, error);
}

ProjectCollaborationMode ProjectModule::ExecutionMode() const { return mode_; }

bool ProjectModule::SetExecutionMode(ProjectCollaborationMode mode, QString& error) {
    error.clear();
    if (mode == mode_) return true;
    if (mode != ProjectCollaborationMode::Serial && mode != ProjectCollaborationMode::Parallel) {
        error = QStringLiteral("执行方式无效");
        return false;
    }
    const auto previous = std::exchange(mode_, mode);
    if (!Save(error)) { mode_ = previous; return false; }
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
    validation_.Close();
    modelListeners_.clear();
    listeners_.clear();
    projects_.clear();
    removedIds_.clear();
    removalCheck_.reset();
    initialChildren_.clear();
    mode_ = ProjectCollaborationMode::Serial;
    activeId_.clear();
    lock_.reset();
}

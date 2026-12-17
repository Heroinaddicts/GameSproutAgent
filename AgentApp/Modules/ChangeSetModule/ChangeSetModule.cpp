#include "ChangeSetModule.h"
#include "../Shared/ProjectFileAccess.h"
#include "../Shared/WorkspaceAccess.h"
#include "IProjectModule.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QSaveFile>
#include <algorithm>

namespace {
constexpr int MaxFiles = 32;
constexpr qint64 MaxBytes = 8 * 1024 * 1024;
constexpr qint64 MaxArchiveBytes = (MaxBytes * 4 / 3) + 1024 * 1024;

QString digest(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

bool fail(QString& error, const QString& reason) {
    error = reason;
    return false;
}
}

bool ChangeSetModule::Initialize(AgentApp::AgentModuleApi* api) {
    return AgentGetModule(api, projects_, ProjectModule);
}

bool ChangeSetModule::Launch(AgentApp::AgentModuleApi*) {
    dataDirectory_ = projects_->DataDirectory();
    return !dataDirectory_.isEmpty();
}

QString ChangeSetModule::Root(const QString& id) const {
    for (const auto& project : projects_->Projects())
        if (project.id == id) return project.path;
    return {};
}

QString ChangeSetModule::Directory(const QString& id) const {
    return QDir(dataDirectory_).filePath("change-sets/" + digest(id.toUtf8()));
}

bool ChangeSetModule::Capture(const QString& projectId, const QStringList& paths, QString& snapshotId, QString& error) {
    snapshotId.clear();
    AgentProject project;
    if (!projects_->CheckProjectRoot(projectId,project,error)) return false;
    const auto drive = ProjectFileAccess::DriveBinding::forPath(project.path);
    if (!drive.available() || !drive.matches(project.rootDriveIdentity))
        return fail(error,QStringLiteral("项目驱动器已变化。"));
    return CaptureWorkspace(projectId, project.path, paths, {}, snapshotId, error, &drive);
}

bool ChangeSetModule::CaptureWorkspace(const QString& projectId, const QString& rootPath, const QStringList& paths,
                                       const Validator& validate, QString& snapshotId, QString& error,
                                       const ProjectFileAccess::DriveBinding* drive) {
    error.clear();
    snapshotId.clear();
    if (paths.isEmpty() || paths.size() > MaxFiles)
        return fail(error, QStringLiteral("一次交付可附加 1 至 32 个项目文件。"));
    if (rootPath.isEmpty()) return fail(error, QStringLiteral("项目不存在。"));
    if (rootPath.startsWith("//") || (drive && !drive->available()))
        return fail(error, QStringLiteral("无法确认工作区驱动器。"));
    ProjectFileAccess::Directory root(rootPath,drive);
    if (root.resolved != rootPath || ProjectFileAccess::isLink(QFileInfo(rootPath)))
        return fail(error, QStringLiteral("工作区路径已变化或无法访问。"));
    // Keep all attachment paths reserved until the verified archive is durable.
    // Other attachments and unrelated edits remain independent.
    WorkspaceAccess snapshot;
    QMap<QString,QByteArray> contents;
    qint64 remaining = MaxBytes;
    for (const auto& relative : paths) {
        const auto path = ProjectFileAccess::resolve(rootPath, relative);
        if (path.isEmpty() || !QFileInfo(path).isFile())
            return fail(error, QStringLiteral("交付路径必须是项目内可读的普通文件：") + relative);
        if (!snapshot.acquire(drive ? drive->physicalPath(path) : path,WorkspaceAccess::Read))
            return fail(error,relative + " " + snapshot.reason());
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(rootPath, file, drive))
            return fail(error, QStringLiteral("无法读取项目文件：") + relative);
        const QString name = QDir(rootPath).relativeFilePath(path);
        if (contents.contains(name)) continue;
        const auto bytes = file.read(remaining + 1);
        if (file.error() != QFileDevice::NoError) return fail(error, file.errorString());
        if (bytes.size() > remaining || !file.atEnd())
            return fail(error, QStringLiteral("交付附件合计超过 8 MiB，请缩小文件范围。"));
        remaining -= bytes.size();
        contents.insert(name, bytes);
    }
    if (validate) {
        QList<ChangeSetFile> files;
        files.reserve(contents.size());
        for (auto it = contents.cbegin(); it != contents.cend(); ++it)
            files.append({it.key(), digest(it.value()), it.value()});
        if (!validate(files, error)) return false;
    }
    QJsonArray entries;
    for (auto it = contents.cbegin(); it != contents.cend(); ++it) {
        // External editors do not take host locks. Recheck the bytes after the
        // potentially long validator, even when an identical archive exists.
        const auto path = ProjectFileAccess::resolve(rootPath,it.key());
        QFile current(path);
        if (path.isEmpty() || !QFileInfo(path).isFile() || !current.open(QIODevice::ReadOnly)
            || !ProjectFileAccess::openedWithin(rootPath,current,drive) || current.read(it.value().size()+1) != it.value()
            || current.error() != QFileDevice::NoError || !current.atEnd())
            return fail(error,QStringLiteral("交付校验期间文件已变化或无法读取，请重新验证：") + it.key());
        entries.append(QJsonObject{{"path", it.key()}, {"data", QString::fromLatin1(it.value().toBase64())}});
    }
    const auto bytes = QJsonDocument(QJsonObject{{"version", 1}, {"files", entries}}).toJson(QJsonDocument::Compact);
    const auto id = digest(bytes);
    const QDir directory(Directory(projectId));
    if (!directory.mkpath(".")) return fail(error, QStringLiteral("无法创建项目快照目录。"));
    const auto filename = directory.filePath(id + ".json");
    QFile existing(filename);
    if (existing.open(QIODevice::ReadOnly) && existing.size() == bytes.size() && existing.readAll() == bytes) {
        snapshotId = id;
        return true;
    }
    existing.close();
    QSaveFile archive(filename);
    if (!archive.open(QIODevice::WriteOnly) || archive.write(bytes) != bytes.size() || !archive.commit())
        return fail(error, QStringLiteral("保存交付快照失败：") + archive.errorString());
    snapshotId = id;
    return true;
}

QList<ChangeSetFile> ChangeSetModule::Files(const QString& projectId, const QString& id, QString& error) const {
    return ReadArchive(ArchivePath(projectId,id),id,error);
}

void ChangeSetModule::ReadAsync(const QString& projectId, const QString& id, ReadReply reply) {
    struct Result { QList<ChangeSetFile> files; QString error; };
    reads_.Post([this, path=ArchivePath(projectId,id), id] {
        Result result;
        result.files = ReadArchive(path,id,result.error);
        return result;
    }, [reply=std::move(reply)](const Result& result) { reply(result.files,result.error); });
}

QString ChangeSetModule::ArchivePath(const QString& projectId, const QString& id) const {
    static const QRegularExpression sha(QStringLiteral("^[0-9a-f]{64}\\z"));
    if (Root(projectId).isEmpty() || !sha.match(id).hasMatch()) return {};
    return QDir(Directory(projectId)).filePath(id + ".json");
}

QList<ChangeSetFile> ChangeSetModule::ReadArchive(const QString& path, const QString& id, QString& error) const {
    error.clear();
    if (path.isEmpty()) {
        error = QStringLiteral("无效的项目或快照编号。");
        return {};
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = QStringLiteral("无法打开此项目的交付快照：") + file.errorString();
        return {};
    }
    const auto bytes = file.read(MaxArchiveBytes + 1);
    // Reuse decoding across pages only if every byte still matches the verified archive.
    if (file.error() == QFileDevice::NoError) {
        QMutexLocker lock(&mutex_);
        if (const auto* cached = verified_.object(path); cached && cached->bytes == bytes) return cached->files;
    }
    if (bytes.size() > MaxArchiveBytes || file.error() != QFileDevice::NoError || digest(bytes) != id) {
        error = QStringLiteral("交付快照校验失败。");
        return {};
    }
    const auto document = QJsonDocument::fromJson(bytes).object();
    const auto entries = document.value("files").toArray();
    if (document.value("version").toInt() != 1 || entries.isEmpty() || entries.size() > MaxFiles) {
        error = QStringLiteral("交付快照格式无效。");
        return {};
    }
    QList<ChangeSetFile> result;
    qsizetype cost = bytes.size() + 512;
    for (const auto& entry : entries) {
        const auto row = entry.toObject();
        const auto content = QByteArray::fromBase64(row.value("data").toString().toLatin1());
        const bool text = content.isValidUtf8() && std::none_of(content.cbegin(),content.cend(),[](unsigned char ch) {
            return ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r';
        });
        result.append({row.value("path").toString(), digest(content), content, text});
        cost += content.size() + result.last().path.size() * 2 + 256;
    }
    QMutexLocker lock(&mutex_);
    verified_.insert(path,new Verified{bytes,result},cost);
    return result;
}

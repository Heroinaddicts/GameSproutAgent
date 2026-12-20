#pragma once

#include "ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QUuid>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace WorkspaceBinding {
inline QString store(const QString& dataDir, const QString& projectId) {
    const auto key = QCryptographicHash::hash(projectId.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(dataDir).filePath("workspaces/" + QString::fromLatin1(key));
}

inline QString ticket(const QString& dataDir, const QString& projectId, qint64 number) {
    return QDir(store(dataDir,projectId)).filePath("tickets/" + QString::number(number));
}

inline QJsonObject live(const QString& projectId, const QString& actor, qint64 number,
                        const QString& root, const QStringList& writable, const QString& rootDriveIdentity = {}) {
    QJsonObject result{{"projectId",projectId},{"actorId",actor},{"number",number},{"projectRoot",root},
                       {"writableDirectories",QJsonArray::fromStringList(writable)}};
    if (!rootDriveIdentity.isEmpty()) result["rootDriveIdentity"] = rootDriveIdentity;
    return result;
}

// A binding must exist. Read from the verified handle, without reopening by path.
// The caller compares the identity to the actual request and its authorization.
inline bool load(const QString& ticketDir, QJsonObject& binding, QString& error) {
    binding = {};
    error.clear();
    const auto invalid = [&] {
        error = QStringLiteral("无法确认工单工作区身份，请检查工单目录及 identity.json。");
        return false;
    };
    if (ticketDir.isEmpty() || !QDir::isAbsolutePath(ticketDir) || QDir::fromNativeSeparators(ticketDir).startsWith("//")
        || ProjectFileAccess::isLink(QFileInfo(ticketDir)))
        return invalid();
    ProjectFileAccess::Directory directory(ticketDir);
    if (directory.resolved != ticketDir) return invalid();
    const auto path = ProjectFileAccess::resolve(ticketDir,"identity.json");
    QFile file(path);
    if (path.isEmpty() || !QFileInfo(path).isFile() || !file.open(QIODevice::ReadOnly)
        || !ProjectFileAccess::openedWithin(ticketDir,file)) return invalid();
#ifdef Q_OS_WIN
    BY_HANDLE_FILE_INFORMATION info{};
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (!GetFileInformationByHandle(handle,&info) || info.nNumberOfLinks != 1
        || ProjectFileAccess::handlePath(handle) != path) return invalid();
#elif defined(Q_OS_UNIX)
    struct stat info{};
    if (::fstat(file.handle(),&info) || !S_ISREG(info.st_mode) || info.st_nlink != 1) return invalid();
#endif
    const auto saved = QJsonDocument::fromJson(file.readAll()).object();
    // Persisted tickets always bind the real project. Isolated copies live
    // only in the command scratch directory and never own an identity file.
    const auto root = saved.value("projectRoot").toString();
    if (root.isEmpty() || !QDir::isAbsolutePath(root) || QDir::cleanPath(root) != root
        || root.startsWith("//") || saved.contains("group")) return invalid();
    if (saved.contains("rootDriveIdentity")) {
        const auto share = saved.value("rootDriveIdentity");
        if (!share.isString()
            || (!share.toString().isEmpty() && !share.toString().startsWith("//"))) return invalid();
    }
    const auto id = saved.value("workspaceId").toString();
    const QUuid uuid(id);
    if (file.error() != QFile::NoError || saved.value("version").toInt() != 1
        || uuid.isNull() || (id.compare(uuid.toString(QUuid::WithoutBraces),Qt::CaseInsensitive) != 0
                            && id.compare(uuid.toString(),Qt::CaseInsensitive) != 0)
        || saved.value("projectId").toString().trimmed().isEmpty()
        || saved.value("actorId").toString().trimmed().isEmpty()
        || saved.value("number").toInteger() <= 0) return invalid();
    binding = saved;
    return true;
}
} // namespace WorkspaceBinding

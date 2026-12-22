#pragma once

#include "ProjectFileAccess.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVariant>
#include <vector>
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace ReaRuntime {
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

struct Runtime { QString node, package; };

inline bool insideProject(QString root,QString path) {
#ifdef Q_OS_WIN
    root = root.toCaseFolded();
    path = path.toCaseFolded();
#endif
    return ProjectFileAccess::within(root,path);
}

// Locate only an application-owned deployment. In particular do not run
// node, an npm shim, or a REA installation discovered via the target's cwd.
inline Runtime runtime(const QString& projectPath, const QString& configuredRoot) {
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
            const auto candidate = dir.filePath("runtime/rea");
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
    if (insideProject(project,root) || QFileInfo(root).canonicalFilePath()!=root || ProjectFileAccess::isLink(QFileInfo(root)))
        return {};
#ifdef Q_OS_WIN
    const auto node = ProjectFileAccess::resolve(root,"node.exe");
#elif defined(Q_OS_MACOS)
    const auto node = bundled ? ProjectFileAccess::resolve(resources,"node/bin/node")
                              : ProjectFileAccess::resolve(root,"node");
    if (!QFileInfo(node).isExecutable() || node != QFileInfo(node).canonicalFilePath()
        || insideProject(project,node)) return {};
#else
    const auto node = ProjectFileAccess::resolve(root,"node");
#endif
    const auto package = ProjectFileAccess::resolve(root,"node_modules/rea-agents");
    if (node.isEmpty() || !QFileInfo(node).isFile() || !QFileInfo(node).isExecutable() ||
        package.isEmpty() || insideProject(package,project)) return {};
    QFile executable(node);
    if (!executable.open(QIODevice::ReadOnly) || executable.size() <= 0 ||
        !ordinaryFile(QFileInfo(node).absolutePath(),executable)) return {};
    QFile script(ProjectFileAccess::resolve(package,"scripts/rea.mjs"));
    if (!script.open(QIODevice::ReadOnly) || !ordinaryFile(package,script) || script.size()>1024*1024 ||
        QCryptographicHash::hash(script.read(1024*1024),QCryptographicHash::Sha256).toHex()!=
            "bb35930aaac6a885f9c7dd94fcff7b54d9c3ec720bcb74da9da94682e2604e67") return {};
    QFile metadata(ProjectFileAccess::resolve(package,"package.json"));
    if (!metadata.open(QIODevice::ReadOnly) || !ordinaryFile(package,metadata)
        || metadata.size()>1024*1024) return {};
    const auto info = QJsonDocument::fromJson(metadata.read(1024*1024)).object();
    if (info["name"]!="rea-agents" || info["version"]!="7.1.0") return {};
    return {node,package};
}

// Called from the Qt application thread. Worker callers pass the immutable
// host setting captured at module initialization to the overload above.
inline Runtime runtime(const QString& project) {
    const auto* app = QCoreApplication::instance();
    return runtime(project,app ? app->property("agentapp.reaRoot").toString() : QString{});
}

// Discovery never grants execution. Check the pinned catalog again before
// serving even a cached page from the official provider.
inline QJsonObject verifiedCatalog(const Runtime& engine) {
    if (engine.node.isEmpty() || engine.package.isEmpty()) return {};
    QFile file(ProjectFileAccess::resolve(engine.package,"dist/mcp-catalog.json"));
    if (!file.open(QIODevice::ReadOnly) || !ordinaryFile(engine.package,file) || file.size()>4*1024*1024)
        return {};
    const auto bytes = file.read(4*1024*1024);
    if (QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex()!=
            "2341038f9d9884307d16fbe2744d62cf9e5aab1ef91a278a237303e6d5d24769") return {};
    const auto source = QJsonDocument::fromJson(bytes).object();
    const auto tools = source["tools"].toArray();
    const auto families = source["toolFamilies"].toObject();
    const auto counts = source["identity"].toObject()["counts"].toObject();
    if (source["info"].toObject()["version"]!="7.1.0" || tools.isEmpty() ||
        tools.size()!=counts["mcp_tools"].toInt() || families.size()!=tools.size()) return {};
    return source;
}
} // namespace ReaRuntime

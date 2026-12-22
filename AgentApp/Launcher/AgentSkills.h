#pragma once

#include "../Modules/CodexAdapterModule/CodexExecutable.h"
#include <AgentSkillsManifest.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDirIterator>
#include <QJsonArray>
#include <QSet>

namespace AgentSkills {

// This is a process-local Codex catalog root. Never install into an account,
// a project, or CODEX_HOME. The kernel parses SKILL.md and handles invocation.
inline bool parameters(QJsonObject& params, QString& error) {
    params = {};
    error = QStringLiteral("应用配套的 AgentSkills 不完整或内容已改变，请重新部署。");
    auto base = QCoreApplication::applicationDirPath();
#if defined(Q_OS_MACOS) && defined(AGENTAPP_MAC_BUNDLE)
    if (!base.endsWith(".app/Contents/MacOS")) return false;
    base = QDir::cleanPath(base + "/../Resources");
#endif
    const QDir root(QDir(base).filePath("AgentSkills"));
    if (!QDir::isAbsolutePath(base) || !root.exists() || ProjectFileAccess::isLink(QFileInfo(root.path())))
        return false;
    const ProjectFileAccess::Directory lock(root.path());
    if (lock.resolved.isEmpty()) return false;
    using CodexExecutable::Detail::PackageFile;
    PackageFile manifest(root.filePath("manifest.json"));
    if (!manifest.open() || manifest.file.size() <= 0 || manifest.file.size() > 1024 * 1024) return false;
    const auto bytes = manifest.file.readAll();
    if (!manifest.matches() || manifest.file.error() != QFileDevice::NoError
        || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != AGENTAPP_SKILLS_MANIFEST_SHA256)
        return false;
    const auto package = QJsonDocument::fromJson(bytes).object();
    auto files = package.value("files").toObject();
    if (package.value("schema") != "agentapp-skills-v1" || files.isEmpty()) return false;

    // Codex scans the whole root, so check unlisted files and links too.
    // Use only enumerated paths, never paths supplied by the manifest.
    QSet<QString> expectedDirs;
    for (const auto& path : files.keys())
        for (auto end = path.indexOf('/'); end >= 0; end = path.indexOf('/', end + 1))
            expectedDirs.insert(path.left(end));
    QStringList directories{root.path()};
    while (!directories.isEmpty()) {
        const auto directory = directories.takeLast();
        QDirIterator entries(directory, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
        while (entries.hasNext()) {
            const auto entry = entries.nextFileInfo();
            if (ProjectFileAccess::isLink(entry)) return false;
            const auto relative = root.relativeFilePath(entry.filePath());
            if (entry.isDir()) {
                if (!expectedDirs.remove(relative)) return false;
                directories.append(entry.filePath());
                continue;
            }
            if (relative == "manifest.json") continue;
            const auto expected = files.take(relative).toString();
            PackageFile file(entry.filePath());
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (expected.isEmpty() || !file.open() || !hash.addData(&file.file)
                || !file.matches() || file.file.error() != QFileDevice::NoError
                || hash.result().toHex() != expected.toLatin1()) return false;
        }
    }
    if (!files.isEmpty() || !expectedDirs.isEmpty()) return false;
    params.insert("extraRoots", QJsonArray{root.path()});
    error.clear();
    return true;
}
} // namespace AgentSkills

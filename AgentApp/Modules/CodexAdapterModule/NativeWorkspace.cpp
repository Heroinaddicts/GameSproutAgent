#include "NativeWorkspace.h"
#include "../Shared/TicketOutputScope.h"
#include "../Shared/SessionDirectories.h"

#include <QJsonArray>

NativeWorkspace NativeWorkspace::check(const AgentProject& project, const AgentSession& owner, bool includeAdditional,
                                       const QString& ticketOutput) {
    NativeWorkspace result;
    result.project = project;
    result.ownerId_ = owner.id;
    result.parentId_ = owner.parentSessionId;
    result.directories_ = owner.relativeDirectories;
    if (owner.projectId != project.id || project.id.isEmpty()) {
        result.error = QStringLiteral("未找到该会话的项目");
        return result;
    }
    using ProjectFileAccess::DriveBinding;
    const auto drive = DriveBinding::forPath(project.path);
    if (!SessionDirectories::checkRoot(project.path, drive, project.rootDriveIdentity, result.error)) return result;
    result.roots = SessionDirectories::resolveChecked(project.path, owner.relativeDirectories, result.error, drive);
    if (result.roots.isEmpty()) return result;
    for (const auto& root : result.roots) {
        result.driveIdentities.append(project.rootDriveIdentity);
        if (drive.mapped()) result.aliases_.insert(root, drive.physicalPath(root));
    }
    if (includeAdditional && owner.parentSessionId.isEmpty()) {
        for (auto root : project.additionalDirectories) {
            if (!SessionDirectories::normalizeAdditional(root, result.error)) return result;
            const auto expected = project.driveIdentityFor(root);
            if (expected.isNull()) {
                result.error = QStringLiteral("附加工作目录尚未绑定到已授权的驱动器。");
                return result;
            }
            const auto check = [&](const DriveBinding& binding) {
                if (!SessionDirectories::checkRoot(root, binding, expected, result.error)) return false;
                if (binding.mapped()) result.aliases_.insert(root, binding.physicalPath(root));
                result.roots.append(root);
                result.driveIdentities.append(expected);
                return true;
            };
            if (!(drive.covers(root) ? check(drive) : check(DriveBinding::forPath(root)))) return result;
        }
    }
    if (!ticketOutput.isEmpty()) {
        if (ProjectFileAccess::within(project.path,ticketOutput)) {
            result.ticketPrefix = DocumentOutput::ticketOutputDirectory(project.path,ticketOutput,owner.relativeDirectories,
                                                                        drive,project.outputDirectory);
        } else {
            // Match the saved volume before inspecting any output path. Never append it to roots.
            const auto expected = project.driveIdentityFor(project.outputDirectory);
            if (!expected.isNull())
                result.ticketPrefix = DocumentOutput::detail::externalPrefix(project.path,ticketOutput,owner.relativeDirectories,
                                                                              drive,project.outputDirectory,&expected);
        }
    }
    if (!drive.current()) result.error = QStringLiteral("项目驱动器的映射已变化，请恢复原映射后再使用。");
    return result;
}

bool NativeWorkspace::grantsExternalOutput(const QString& directory) const {
    return !directory.isEmpty() && ProjectOutputPath::isReserved(ticketPrefix) &&
           directory == project.outputDirectory + ticketPrefix.mid(ProjectOutputPath::Prefix.size() - 1);
}

bool NativeWorkspace::current(const IProjectModule& projects, const AgentSession& owner) const {
    if (!error.isEmpty() || roots.isEmpty() || owner.id != ownerId_ || owner.projectId != project.id ||
        owner.parentSessionId != parentId_ || owner.relativeDirectories != directories_) return false;
    for (const auto& live : projects.Projects()) {
        if (live.id != project.id) continue;
        if (live.path != project.path || live.rootDriveIdentity != project.rootDriveIdentity ||
            (ProjectOutputPath::isReserved(ticketPrefix) && live.outputDirectory != project.outputDirectory) ||
            live.additionalDirectories != project.additionalDirectories) return false;
        // First publication can bind a previously unused output volume. It
        // cannot remove or change any grant already used for this workspace.
        for (auto it = project.directoryDriveIdentities.cbegin(); it != project.directoryDriveIdentities.cend(); ++it)
            if (!live.directoryDriveIdentities.contains(it.key()) ||
                live.directoryDriveIdentities.value(it.key()) != it.value()) return false;
        return true;
    }
    return false;
}

QString NativeWorkspace::logical(const QString& path, bool allowChild) const {
    const auto name = QDir::fromNativeSeparators(path);
    if (name.isEmpty() || name.contains(QChar::Null) || !name.isValidUtf16() || name.split('/').contains("..")) return {};
    for (const auto& root : roots) {
        const auto prefix = name.startsWith("//") ? aliases_.value(root) : root;
        if (prefix.isEmpty()) continue;
        if (SessionDirectories::samePath(name, prefix)) return root;
        if (allowChild && ProjectFileAccess::within(prefix,name) && QDir::cleanPath(name) == name)
            return root + name.mid(prefix.size());
    }
    return {};
}

bool NativeWorkspace::normalize(QJsonObject& settings, const QString& sandboxKey, bool isolated) const {
    if (roots.isEmpty()) return false;
    const auto paths = [this, isolated](QJsonObject& object) {
        if (object.contains("cwd")) {
            if (logical(object.value("cwd").toString()) != roots.first()) return false;
            object["cwd"] = roots.first();
        }
        if (!object.contains("runtimeWorkspaceRoots")) return true;
        const auto reported = object.value("runtimeWorkspaceRoots");
        if (!reported.isArray()) return false;
        QStringList normalized;
        for (const auto& path : reported.toArray()) {
            const auto root = logical(path.toString());
            if (root.isEmpty() || normalized.contains(root)) return false;
            normalized.append(root);
        }
        if (!isolated && normalized != roots) return false;
        object["runtimeWorkspaceRoots"] = QJsonArray::fromStringList(normalized);
        return true;
    };
    const auto check = [&paths,isolated](QJsonObject& object) {
        if (!paths(object)) return false;
        const auto environments = object.value("environments");
        if (environments.isUndefined() || environments.isNull()) return true;
        if (!environments.isArray()) return false;
        auto entries = environments.toArray();
        if (entries.isEmpty()) return true;
        if (isolated || entries.size() != 1) return false;
        auto local = entries.first().toObject();
        if (local.value("environmentId") != "local" || !local.contains("cwd") ||
            !local.contains("runtimeWorkspaceRoots") || !paths(local)) return false;
        object["environments"] = QJsonArray{local};
        return true;
    };
    if (!settings.contains("cwd") || !check(settings)) return false;
    auto thread = settings.value("thread").toObject();
    if (!thread.isEmpty()) {
        if (!check(thread)) return false;
        settings["thread"] = thread;
    }
    auto sandbox = settings.value(sandboxKey).toObject();
    if (sandbox.contains("writableRoots")) {
        const auto writable = sandbox.value("writableRoots");
        if (!writable.isArray()) return false;
        QJsonArray normalized;
        for (const auto& path : writable.toArray()) {
            const auto root = logical(path.toString());
            if (root.isEmpty()) return false;
            normalized.append(root);
        }
        sandbox["writableRoots"] = normalized;
        settings[sandboxKey] = sandbox;
    }
    return true;
}

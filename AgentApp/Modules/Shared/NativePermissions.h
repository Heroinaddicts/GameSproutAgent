#pragma once

#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

// The native permissionProfile/list reports selectable profiles, not the
// sandbox and approval actually granted to an individual thread or turn.
namespace NativePermissions {
enum class Access { Read, Workspace, Full };

struct Policy {
    const char* mode;
    const char* profile;
    const char* type;
    const char* approval;
    Access access;
};

inline constexpr Policy policies[] = {
    {"read-only", ":read-only", "readOnly", "on-request", Access::Read},
    {"workspace-write", ":workspace", "workspaceWrite", "on-request", Access::Workspace},
    {"danger-full-access", ":danger-full-access", "dangerFullAccess", "never", Access::Full}
};

// Built-in ids reserve the ':' namespace. Keep user identifiers distinct
// from desktop modes, including a profile literally named "read-only".
inline bool customId(const QString& id) {
    return !id.isEmpty() && !id.startsWith(':') && id == id.trimmed() &&
           !id.contains(QChar::Null) && !id.contains('\r') && !id.contains('\n');
}

inline bool isCustom(const QString& permission) {
    return permission.startsWith("profile:") && customId(permission.mid(8));
}

inline QString profilePermission(const QString& id) {
    for (const auto& row : policies)
        if (id == row.profile) return QString::fromLatin1(row.mode);
    return customId(id) ? QStringLiteral("profile:") + id : QString{};
}

inline const Policy* policy(const QString& permission) {
    for (const auto& row : policies)
        if (permission == row.mode) return &row;
    return nullptr;
}

inline bool validPermission(const QString& permission) {
    return policy(permission) != nullptr || isCustom(permission);
}

inline QString approval(const QString& permission) {
    if (isCustom(permission)) return QStringLiteral("on-request");
    const auto* row = policy(permission);
    return row ? QString::fromLatin1(row->approval) : QString{};
}

inline QJsonObject sandbox(const QString& permission) {
    const auto* row = policy(permission);
    if (!row) return {};
    QJsonObject result{{"type", QString::fromLatin1(row->type)}};
    if (row->access != Access::Full) result.insert("networkAccess", false);
    return result;
}

inline bool apply(QJsonObject& params, const QString& permission, bool settings = false) {
    if (!validPermission(permission)) return false;
    params.remove("sandbox");
    params.remove("sandboxPolicy");
    params.remove("permissions");
    if (isCustom(permission)) params["permissions"] = permission.mid(8);
    else if (settings) params["sandboxPolicy"] = sandbox(permission);
    else params["sandbox"] = permission;
    params["approvalPolicy"] = approval(permission);
    return true;
}

// Compare only with the project root already verified by the host. A path
// expression crossing a link via ".." cannot be proved by lexical cleanup.
inline bool sameDirectory(const QString& path, const QString& cwd) {
    const auto clean = [](QString value) -> QString {
        value = QDir::fromNativeSeparators(value);
#ifdef Q_OS_WIN
        if (value.startsWith("//?/UNC/", Qt::CaseInsensitive)) value = "//" + value.mid(8);
        else if (value.startsWith("//?/")) value.remove(0, 4);
        value = value.toCaseFolded();
#endif
        if (value.startsWith(':') || !QDir::isAbsolutePath(value) || value.split('/').contains("..")) return {};
        return QDir::cleanPath(value);
    };
    const auto root = clean(cwd);
    return !root.isEmpty() && clean(path) == root;
}

// Check the full response form emitted by the pinned kernel. The two
// exclusions narrow native writes. Keep them on the thread, never regenerate
// its effective policy from the UI label when sending a turn.
inline bool workspaceScope(const QJsonObject& sandbox, const QString& cwd) {
    const auto roots = sandbox.value("writableRoots");
    if (!roots.isArray() || !sandbox["excludeTmpdirEnvVar"].isBool() || !sandbox["excludeSlashTmp"].isBool())
        return false;
    for (const auto& root : roots.toArray())
        if (!sameDirectory(root.toString(), cwd)) return false;
    return true;
}

inline QString effective(const QJsonObject& sandbox, const QJsonValue& approval, const QString& cwd,
                         bool named = false) {
    if (!QDir::isAbsolutePath(cwd) || cwd.startsWith(':')) return {};
    for (const auto& row : policies) {
        if (sandbox["type"] != row.type || approval != row.approval) continue;
        if (row.access != Access::Full &&
            (!sandbox["networkAccess"].isBool() || (!named && sandbox["networkAccess"].toBool()))) return {};
        if (row.access == Access::Workspace && !workspaceScope(sandbox, cwd)) return {};
        if (sandbox.size() != (row.access == Access::Full ? 1 : row.access == Access::Read ? 2 : 5)) return {};
        return QString::fromLatin1(row.mode);
    }
    return {};
}

// Routing is a native policy decision. A model can require AutoReview;
// neither reviewer changes the sandbox or enables prompts under Never.
inline bool knownReviewer(const QJsonObject& settings) {
    return settings["approvalsReviewer"] == "user" || settings["approvalsReviewer"] == "auto_review";
}

inline QString confirmed(const QJsonObject& settings, const QJsonObject& policy, const QString& cwd) {
    if (!knownReviewer(settings)) return {};
    const auto profile = settings["activePermissionProfile"];
    const auto selected = profilePermission(profile.toObject()["id"].toString());
    const auto actual = effective(policy, settings["approvalPolicy"], cwd, isCustom(selected));
    if (actual.isEmpty() || profile.isNull() || profile.isUndefined()) return actual;
    if (isCustom(selected)) {
        // Named profiles never imply unattended full access. The effective
        // policy must still fit the verified read/workspace boundary.
        return actual == "danger-full-access" ? QString{} : selected;
    }
    return selected == actual ? actual : QString{};
}

inline QString effectivePermission(const QJsonObject& result, const QString& cwd) {
    return confirmed(result, result["sandbox"].toObject(), cwd);
}

inline QString nativePermission(const QJsonObject& settings, const QString& cwd) {
    if (!sameDirectory(settings["cwd"].toString(), cwd)) return {};
    return confirmed(settings, settings["sandboxPolicy"].toObject(), cwd);
}

// A hot resume may only narrow a recognized, idle native sandbox. Never
// infer permission to send from eligibility to request that change.
inline bool canRestrict(const QString& selected, const QJsonObject& result) {
    const auto* target = policy(selected);
    if (!target || target->access == Access::Full || !knownReviewer(result) ||
        result["thread"].toObject()["status"].toObject()["type"] != "idle" ||
        (result["approvalPolicy"] != "on-request" && result["approvalPolicy"] != "never")) return false;
    const auto actual = result["sandbox"].toObject();
    if (target->access == Access::Workspace && result["activePermissionProfile"].isObject()) {
        const auto id = result["activePermissionProfile"].toObject()["id"].toString();
        const auto* current = policy(profilePermission(id));
        if (!current || actual["type"] != current->type) return false;
    }
    // Reapplying the workspace defaults must never remove a temporary-directory
    // exclusion (or guess when an effective exclusion wasn't reported).
    if (target->access == Access::Workspace && actual["type"] == target->type &&
        (actual["excludeTmpdirEnvVar"] != QJsonValue(false) || actual["excludeSlashTmp"] != QJsonValue(false)))
        return false;
    for (const auto& row : policies)
        if (actual["type"] == row.type)
            return row.access >= target->access && (row.access == Access::Full || actual["networkAccess"].isBool());
    return false;
}
}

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

// An allowed custom profile may impose constraints that have no matching
// desktop permission. Keep it visible without offering a broader substitute.
inline QString profilePermission(const QString& id) {
    for (const auto& row : policies)
        if (id == row.profile) return QString::fromLatin1(row.mode);
    return {};
}

inline const Policy* policy(const QString& permission) {
    for (const auto& row : policies)
        if (permission == row.mode) return &row;
    return nullptr;
}

inline bool validPermission(const QString& permission) {
    return policy(permission) != nullptr;
}

inline QString approval(const QString& permission) {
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

inline QString effective(const QJsonObject& sandbox, const QJsonValue& approval, const QString& cwd) {
    if (!QDir::isAbsolutePath(cwd) || cwd.startsWith(':')) return {};
    for (const auto& row : policies) {
        if (sandbox["type"] != row.type || approval != row.approval) continue;
        if (row.access != Access::Full && sandbox["networkAccess"] != QJsonValue(false)) return {};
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

inline QString effectivePermission(const QJsonObject& result, const QString& cwd) {
    if (!knownReviewer(result)) return {};
    return effective(result["sandbox"].toObject(), result["approvalPolicy"], cwd);
}

inline QString nativePermission(const QJsonObject& settings, const QString& cwd) {
    if (!knownReviewer(settings) || !sameDirectory(settings["cwd"].toString(), cwd)) return {};
    return effective(settings["sandboxPolicy"].toObject(), settings["approvalPolicy"], cwd);
}

// A hot resume may only narrow a recognized, idle native sandbox. Never
// infer permission to send from eligibility to request that change.
inline bool canRestrict(const QString& selected, const QJsonObject& result) {
    const auto* target = policy(selected);
    if (!target || target->access == Access::Full || !knownReviewer(result) ||
        result["thread"].toObject()["status"].toObject()["type"] != "idle" ||
        (result["approvalPolicy"] != "on-request" && result["approvalPolicy"] != "never")) return false;
    const auto actual = result["sandbox"].toObject();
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

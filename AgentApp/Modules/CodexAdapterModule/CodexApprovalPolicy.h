#pragma once

#include "AgentApprovalMode.h"
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

// Names differ between the thread/start sandbox option and the v2 policy object.
struct CodexApprovalPolicy {
    QString sandbox;
    QString type;
    QString approval;
    QString reviewer;

    static CodexApprovalPolicy For(AgentApprovalMode mode, bool terminal) {
        if (!terminal) return {"read-only", "readOnly", "never", "user"};
        if (mode == AgentApprovalMode::FullAccess) return {"danger-full-access", "dangerFullAccess", "never", "user"};
        return {"workspace-write", "workspaceWrite", "on-request", mode == AgentApprovalMode::AutoReview ? "auto_review" : "user"};
    }

    QJsonObject TurnSettings(const QString& thread, const QStringList& roots) const {
        QJsonObject policy{{"type", type}};
        if (type != "dangerFullAccess") policy["networkAccess"] = false;
        if (type == "workspaceWrite") policy["writableRoots"] = QJsonArray::fromStringList(roots.sliced(1));
        return {{"threadId", thread}, {"cwd", roots.first()}, {"approvalPolicy", approval},
                {"approvalsReviewer", reviewer}, {"sandboxPolicy", policy}};
    }

    bool Matches(const QJsonObject& settings, const QString& sandboxKey, const QStringList& roots) const {
        const auto cwd = settings["cwd"].toString();
        // The native absolute path check also rejects drive-relative paths on Windows.
        if (roots.value(0).isEmpty() || cwd.isEmpty() || cwd.contains(QChar::Null) ||
            !QFileInfo(cwd).filesystemFilePath().is_absolute() || QDir(cwd) != QDir(roots.first())) return false;
        const auto box = settings[sandboxKey].toObject();
        // Codex grants workspace-write to cwd implicitly and reports the remaining writable roots separately.
        QSet<QString> expected, actual;
        if (type == "workspaceWrite") {
            for (qsizetype i = 1; i < roots.size(); ++i) expected.insert(QDir::fromNativeSeparators(roots[i]));
        }
        for (const auto& path : box["writableRoots"].toArray()) actual.insert(QDir::fromNativeSeparators(path.toString()));
        return settings["approvalPolicy"] == approval && settings["approvalsReviewer"] == reviewer &&
            box["type"] == type && !box["networkAccess"].toBool() && actual == expected;
    }
};

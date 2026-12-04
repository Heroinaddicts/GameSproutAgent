#pragma once

#include "AgentApprovalMode.h"
#include <QJsonArray>
#include <QJsonObject>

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

    QJsonObject TurnSettings(const QString& thread) const {
        QJsonObject policy{{"type", type}};
        if (type != "dangerFullAccess") policy["networkAccess"] = false;
        return {{"threadId", thread}, {"approvalPolicy", approval}, {"approvalsReviewer", reviewer}, {"sandboxPolicy", policy}};
    }

    bool Matches(const QJsonObject& settings, const QString& sandboxKey) const {
        const auto box = settings[sandboxKey].toObject();
        return settings["approvalPolicy"] == approval && settings["approvalsReviewer"] == reviewer &&
            box["type"] == type && !box["networkAccess"].toBool() && box["writableRoots"].toArray().isEmpty();
    }
};

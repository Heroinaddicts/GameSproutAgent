#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <functional>

// Host-only capability of AgentTaskModule. Never expose the project ledger as a model tool.
class IProjectRequirements {
public:
    virtual ~IProjectRequirements() = default;
    using WorkspaceCallback = std::function<void(const QJsonObject&)>;

    // Zero-based offset, limit 1..100. Returns {items, total}, newest first.
    // Each item includes id, title, sessionId, threadId, turnId, number (direct work
    // key or zero), specRevision, tickets, criteria, plan, evidence, status and reason.
    // verificationOnly describes a group made entirely of verification work.
    // Mixed groups identify each verifier in evidence. Never use this projection
    // to authorize tools: each execution has its own frozen workflow restriction.
    // status, needsConfirmation and candidateId describe historical acceptance.
    // specCriteria is the ordered list to confirm, including the original user
    // goal and active assignments when bound to a native turn.
    // workspaceRequired indicates that current source inputs must be checked
    // separately. Pass the displayed candidateId back unchanged.
    // Status is active, blocked, verifying or completed. The human-readable reason
    // describes the next unmet condition or verified result, never a control token.
    virtual bool RequirementPage(const QString& projectId, int offset, int limit,
                                 QJsonObject& page, QString& error) const = 0;
    // canResume is only a hint for current, unfinished direct work on its original
    // idle thread. A coordinator with assigned sessions cannot resume implementation.
    // Re-read by id and recheck the work key and session before sending.
    // Ticket dispatches have their own recovery path.
    virtual bool Requirement(const QString& projectId, const QString& requirementId,
                             QJsonObject& item, QString& error) const = 0;
    // Host thread only. The callback receives workspaceStatus (current, changed,
    // unknown or not_applicable), workspaceReason, candidateId and confirmed.
    // Pass an empty array for previews. A confirmation requires the complete
    // specCriteria array in its original order and a fresh workspace check.
    virtual void CheckWorkspace(const QString& projectId, const QString& requirementId,
                                const QString& expectedCandidate, const QJsonArray& checkedCriteria,
                                bool confirm, WorkspaceCallback done) = 0;
    // The same criteria check applies. Only available without source requirements.
    virtual bool ConfirmCriteria(const QString& projectId, const QString& requirementId,
                                 const QString& expectedCandidate, const QJsonArray& checkedCriteria,
                                 QString& error) = 0;
    // A project without a saved specification has revision zero.
    virtual bool ProjectSpec(const QString& projectId, QJsonObject& spec, QString& error) const = 0;
    virtual bool SaveProjectSpec(const QString& projectId, int expectedRevision, const QJsonObject& values,
                                 QJsonObject& saved, QString& error) = 0;
};

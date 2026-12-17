#pragma once

#include "AgentApprovalMode.h"
#include "IToolRunModule.h"
#include <QStringList>

namespace ProjectFileAccess { class DriveBinding; }

namespace DocumentOutput {
QString failure(const QString& code, const QString& message);
QString ticketOutputDirectory(const QString& project, const QString& output, const QStringList& scope,
                              const ProjectFileAccess::DriveBinding& drive);

// Validation never changes the incoming tool arguments. A deferred call is
// checked again before the host attaches the actual directory and worker path.
struct Target {
    QString path; // Empty for operations unrelated to ordinary output.
    bool segmented = false;
    QString error;
};

enum class Role { Ordinary, Coordinator, Executor, Reviewer };

// Host-owned workspace for transient files. Its use never grants publication.
struct Scratch {
    QString directory, driveIdentity;
    bool bound() const { return !directory.isEmpty() && !driveIdentity.isNull(); }
};

// The selected destination and restrictions belong to one turn. This is
// independent of both the saved prefix and the app-server connection.
struct Policy {
    QString projectId, directory, turnId;
    QString fileName, ticketPrefix, userRequest;
    bool guarded = false;
    bool readOnly = false;
    bool verificationOnly = false;
    bool projectCommands = false;
    bool parts = false;
    bool partsRequired = false;
    bool hostBound = false;
    bool revision = false;
    bool pathOnly = false;
    bool usesPriorDocument = false;
    QString workflow;
    QString suggestedName;
    QString taskId, sourceTurn;
    bool continuation = false;
    Scratch scratch;

    bool writable(const QString& project, const QStringList& roots, AgentApprovalMode mode) const;
    void restrictToVerification();
    bool allowsTool(Role role, const QString& name, bool mayPublish) const;
    Target check(const ProjectToolCall& call, const QJsonValue& publicNote, bool isolated, bool allowed) const;
    bool acceptsTicketFile(const ProjectToolCall& call, const QStringList& scope) const;
    QString draftKey(const QString& actor, const QString& thread, const QStringList& roots, AgentApprovalMode mode) const;
    void bindParts(QJsonObject& facts, bool sessionWork, bool isolated, const QStringList& sources,
                   const QJsonObject& progress);
    QString instructions() const;
};
} // namespace DocumentOutput

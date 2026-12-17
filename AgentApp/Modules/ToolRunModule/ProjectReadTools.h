#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <atomic>

namespace ProjectFileAccess { class DriveBinding; }

namespace ProjectReadTools {

// Bound the complete UTF-8 result retained by the native client, including
// continuation and the ticket's compact JSON envelope.
inline constexpr int MaxReadPageBytes = 10000;

// Produced by the reader at a real page boundary. Keep this separate from
// details, which a ticket serializes into its public tool result.
struct ReadPageEvidence {
    QString field, version;
    int requested = 0, returned = 0;
};

struct Result {
    bool success;
    QString text;
    QJsonObject details{};
    ReadPageEvidence page{};
    QString publicationDriveIdentity; // Private evidence for crash recovery, never part of public output.
    bool publicationUnverified = false; // The rename may have committed. Never offer a retry draft.
};

inline bool IsEditTool(const QString& name) { return name == "create_file" || name == "edit_file"; }
// Ticket tools reuse only the read schemas. Their own writes require separate authorization.
QJsonArray Definitions(bool includeEdits = false);
// Call on a worker. The product supplies the validated working directory of the owning session.
Result Execute(const QString& workingDirectory, const QString& tool, const QJsonObject& arguments,
               const std::atomic_bool& cancelled, bool ticketPathsOnly = false, const QString& outputDirectory = {},
               const std::atomic_bool* rpcCancelled = nullptr, const QString& rootDriveIdentity = {},
               const ProjectFileAccess::DriveBinding* ticketDrive = nullptr, const QString& outputDriveIdentity = {});

}

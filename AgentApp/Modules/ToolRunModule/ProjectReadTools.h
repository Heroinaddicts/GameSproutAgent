#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <atomic>

namespace ProjectReadTools {

struct Result {
    bool success;
    QString text;
    QJsonObject details{};
};

inline bool IsEditTool(const QString& name) { return name == "create_file" || name == "edit_file"; }
// Ticket tools reuse only the read schemas. Their own writes require separate authorization.
QJsonArray Definitions(bool includeEdits = false);
// Call on a worker. The product supplies the validated working directory of the owning session.
Result Execute(const QString& workingDirectory, const QString& tool, const QJsonObject& arguments,
               const std::atomic_bool& cancelled, bool ticketPathsOnly = false, const QString& outputDirectory = {},
               const std::atomic_bool* rpcCancelled = nullptr);

}

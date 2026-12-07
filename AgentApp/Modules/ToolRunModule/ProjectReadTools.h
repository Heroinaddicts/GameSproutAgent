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

QJsonArray Definitions();
// Call on a worker. The product supplies the validated working directory of the owning session.
Result Execute(const QString& workingDirectory, const QString& tool, const QJsonObject& arguments,
               const std::atomic_bool& cancelled, bool ticketPathsOnly = false);

}

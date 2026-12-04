#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <atomic>

namespace ProjectReadTools {

struct Result {
    bool success;
    QString text;
};

QJsonArray Definitions();
// Call on a worker. The project root is supplied by the session, never by the model.
Result Execute(const QString& projectRoot, const QString& tool, const QJsonObject& arguments,
               const std::atomic_bool& cancelled);

}

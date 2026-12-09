#pragma once

#include <QJsonObject>
#include <QString>

class QTemporaryFile;

namespace ModelCredentials {
bool Read(const QString& directory, const QString& filename, QJsonObject& keys, QString& error);
bool Write(QTemporaryFile& file, const QJsonObject& keys, QString& error);
}

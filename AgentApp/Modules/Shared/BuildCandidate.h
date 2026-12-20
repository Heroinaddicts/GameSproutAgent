#pragma once

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <algorithm>

namespace BuildCandidate {
// Match isolated_exec.candidate_version: paths in Unicode scalar order
// and compact ASCII JSON, including UTF-16 escapes for non-BMP characters.
inline QString version(const QJsonObject& files) {
    auto paths = files.keys();
    std::sort(paths.begin(),paths.end(),[](const QString& a,const QString& b){return a.toUtf8()<b.toUtf8();});
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData("[");
    bool comma = false;
    for (const auto& path : paths) {
        if (comma) hash.addData(",");
        comma = true;
        const auto pair = QString::fromUtf8(QJsonDocument(QJsonArray{path,files.value(path)}).toJson(QJsonDocument::Compact));
        QByteArray bytes;
        for (auto ch : pair) {
            if (ch.unicode() < 127) bytes.append(ch.toLatin1());
            else bytes.append("\\u").append(QByteArray::number(ch.unicode(),16).rightJustified(4,'0'));
        }
        hash.addData(bytes);
    }
    hash.addData("]");
    return QString::fromLatin1(hash.result().toHex());
}
} // namespace BuildCandidate

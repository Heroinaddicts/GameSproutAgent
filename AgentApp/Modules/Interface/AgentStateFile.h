#pragma once

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

// Atomic, versioned local metadata. Transcript contents are owned by Codex.
namespace AgentApp::StateFile {
inline bool Load(const QString& path, QJsonObject& data, QString& error) {
    QFile file(path);
    if (!QFileInfo::exists(path)) return true;
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return false;
    }
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (file.error() != QFileDevice::NoError || parseError.error != QJsonParseError::NoError ||
        !document.isObject() || document.object().value("version").toInt() != 1) {
        error = QStringLiteral("无法读取本地项目数据或版本不兼容：%1").arg(path);
        return false;
    }
    data = document.object();
    return true;
}

inline bool Save(const QString& path, QJsonObject data, QString& error) {
    data.insert("version", 1);
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Indented);
        if (file.write(bytes) == bytes.size() && file.commit()) return true;
    }
    error = QStringLiteral("保存 %1 失败：%2").arg(path, file.errorString());
    return false;
}
}

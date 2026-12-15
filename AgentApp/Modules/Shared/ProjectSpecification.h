#pragma once

#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "ProjectFileAccess.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QLockFile>
#include <limits>

// Host-only project data. A caller binds the project through its own session,
// never through an id or a path taken from a model request.
namespace AgentApp::ProjectSpecification {
inline constexpr int MaxText = 16384;
inline constexpr int MaxItems = 64;
inline constexpr int MaxItemText = 512;

namespace Detail {
inline QJsonObject emptySpec() {
    return {{"revision",0},{"text",QString{}},{"criteria",QJsonArray{}},{"plan",QJsonArray{}}};
}

inline bool fail(QString& error, const QString& message) {
    error = message;
    return false;
}

inline bool validText(const QJsonValue& value, int limit) {
    if (!value.isString()) return false;
    const auto text = value.toString();
    return text.size() <= limit && !text.trimmed().isEmpty() && text.isValidUtf16() && !text.contains(QChar::Null);
}

inline bool valid(const QJsonObject& spec) {
    if (spec.size() != 4 || spec.value("revision").toInt() < 1 || !validText(spec.value("text"), MaxText))
        return false;
    for (const auto* key : {"criteria","plan"}) {
        const auto field = spec.value(key);
        if (!field.isArray() || field.toArray().size() > MaxItems) return false;
        for (const auto& item : field.toArray()) if (!validText(item, MaxItemText)) return false;
    }
    return true;
}

inline bool directory(const IProjectModule& projects, const QString& id, bool create, QString& dir, QString& error) {
    bool known = false;
    for (const auto& p : projects.Projects()) if (p.id == id) { known = true; break; }
    const auto root = projects.DataDirectory();
    if (!known || id.trimmed().isEmpty() || !id.isValidUtf16() || !QDir::isAbsolutePath(root))
        return fail(error, QStringLiteral("无法确认当前项目的规格存储位置。"));
    const auto hash = QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex());
    dir = root;
    for (const auto& part : {QStringLiteral("project-specifications"), hash}) {
        dir = QDir(dir).filePath(part);
        if (ProjectFileAccess::isLink(QFileInfo(dir)) || (create && !QDir().mkpath(dir)) ||
            (QFileInfo::exists(dir) && (!QFileInfo(dir).isDir() || ProjectFileAccess::isLink(QFileInfo(dir)))))
            return fail(error, QStringLiteral("项目规格目录不可用，不能使用链接目录。"));
    }
    return true;
}

inline QString path(const QString& dir, int revision = -1) {
    return QDir(dir).filePath(revision < 0 ? QStringLiteral("current.json") : QString::number(revision) + ".json");
}

inline bool read(const QString& dir, const QString& id, int revision, QJsonObject& spec, QString& error) {
    const auto filename = path(dir,revision);
    const QFileInfo info(filename);
    if (ProjectFileAccess::isLink(info)) return fail(error, QStringLiteral("项目规格不能引用链接文件。"));
    if (!info.exists() && revision < 0) {
        if (QFileInfo::exists(path(dir,1))) return fail(error, QStringLiteral("项目规格当前修订缺失。"));
        spec = emptySpec();
        return true;
    }
    QFile file(filename);
    constexpr qint64 maxBytes = 512 * 1024;
    if (!info.isFile() || !file.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(dir,file))
        return fail(error, QStringLiteral("无法打开项目规格修订。"));
    const auto bytes = file.read(maxBytes+1);
    if (file.error() != QFileDevice::NoError || bytes.size() > maxBytes)
        return fail(error, QStringLiteral("项目规格文件过大或读取失败。"));
    const auto record = QJsonDocument::fromJson(bytes).object();
    const auto content = record.value("spec").toObject();
    if (record.size() != 3 || record.value("version").toInt() != 1 || record.value("projectId") != id ||
        !valid(content) || (revision >= 0 && content.value("revision").toInt() != revision))
        return fail(error, QStringLiteral("项目规格格式、项目身份或修订号不匹配。"));
    spec = content;
    return true;
}
} // namespace Detail

// Read the latest committed specification, or a particular revision for a
// previously submitted requirement. No history scan is needed for either.
inline bool Load(const IProjectModule& projects, const QString& projectId, QJsonObject& spec,
                 QString& error, int revision = -1) {
    spec = {};
    error.clear();
    QString dir;
    if (!Detail::directory(projects, projectId, false, dir, error)) return false;
    QJsonObject current;
    if (!Detail::read(dir, projectId, -1, current, error)) return false;
    const int head = current.value("revision").toInt();
    if (revision < -1 || revision > head) return Detail::fail(error, QStringLiteral("指定的项目规格修订不存在。"));
    if (revision > 0 && revision < head) return Detail::read(dir, projectId, revision, spec, error);
    spec = revision == 0 ? Detail::emptySpec() : current;
    return true;
}

inline bool Save(const IProjectModule& projects, const QString& projectId, int expectedRevision,
                 const QJsonObject& values, QJsonObject& saved, QString& error) {
    auto next = values;
    saved = {};
    error.clear();
    if (expectedRevision < 0 || expectedRevision == (std::numeric_limits<int>::max)() ||
        (next.contains("revision") && next.value("revision").toInt(-1) != expectedRevision))
        return Detail::fail(error, QStringLiteral("项目规格的预期修订号无效。"));
    next.insert("revision", expectedRevision + 1);
    if (!Detail::valid(next))
        return Detail::fail(error, QStringLiteral("规格正文须为 1–16384 字，验收条件与计划各最多 64 项，每项 1–512 字。"));
    QString dir;
    if (!Detail::directory(projects, projectId, true, dir, error)) return false;
    ProjectFileAccess::Directory anchor(dir);
    const auto lockPath = QDir(dir).filePath("save.lock");
    if (anchor.resolved != dir || ProjectFileAccess::isLink(QFileInfo(lockPath)))
        return Detail::fail(error, QStringLiteral("项目规格目录身份不符。"));
    QLockFile lock(lockPath);
    if (!lock.tryLock(0)) return Detail::fail(error, QStringLiteral("项目规格正在保存或暂不可写，请稍后重试。"));
    QJsonObject current;
    if (!Detail::read(dir, projectId, -1, current, error)) return false;
    if (current.value("revision").toInt() != expectedRevision)
        return Detail::fail(error, QStringLiteral("项目规格已更新，请重新加载后再保存。"));
    const auto write = [&](const QString& file, const QJsonObject& spec) {
        return StateFile::Save(file, {{"projectId",projectId},{"spec",spec}}, error);
    };
    // Archive the old head first. The atomic replacement of current.json is
    // the only commit point. An interrupted save can safely retry the archive.
    if (expectedRevision > 0) {
        const auto history = Detail::path(dir, expectedRevision);
        if (QFileInfo::exists(history) || ProjectFileAccess::isLink(QFileInfo(history))) {
            QJsonObject prior;
            if (!Detail::read(dir, projectId, expectedRevision, prior, error)) return false;
            if (prior != current) return Detail::fail(error, QStringLiteral("项目规格历史与当前修订冲突。"));
        } else if (!write(history, current)) return false;
    }
    if (!write(Detail::path(dir), next)) return false;
    saved = next;
    return true;
}

// The relay receives only a bounded, unprivileged projection. Account for
// UTF-8, JSON escaping and the relay's escaping of angle brackets in facts.
inline QJsonObject Projection(const QJsonObject& spec) {
    if (!Detail::valid(spec)) return {};
    bool clipped = false;
    const auto prefix = [&](QString text, int& bytes) {
        const auto encoded = [](const QString& s) {
            auto data = QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact);
            return data.size() + 5 * (data.count('<') + data.count('>'));
        };
        while (!text.isEmpty() && encoded(text) > bytes) {
            clipped = true;
            text.truncate(text.size()/2);
            if (!text.isEmpty() && text.back().isHighSurrogate()) text.chop(1);
        }
        bytes -= int(encoded(text));
        return text;
    };
    int budget = 1536;
    QJsonObject result{{"revision",spec.value("revision")},{"text",prefix(spec.value("text").toString(),budget)}};
    for (const auto* key : {"criteria","plan"}) {
        budget = 1152;
        QJsonArray visible;
        for (const auto& item : spec.value(key).toArray()) {
            if (visible.size() == 8 || budget < 16) { clipped = true; break; }
            visible.append(prefix(item.toString(),budget));
        }
        result.insert(key, visible);
    }
    if (clipped) result.insert("truncated",true);
    return result;
}
} // namespace AgentApp::ProjectSpecification

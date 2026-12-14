#pragma once

#include "OutputDraft.h"
#include "../Shared/ProjectOutputPath.h"
#include <QSaveFile>

namespace OutputDraftStore {
struct Slot {
    QString directory, file, binding;
    Slot(const QString& data, const QString& actor, const QString& key = {})
        : directory(QDir(data).filePath("output-drafts")),
          file(QDir(directory).filePath(digest({actor}) + ".json")), binding(key) {}

    // All methods below run on the adapter's ordered I/O worker. Never use a
    // project path, user-supplied filename or model output as a cache location.
    bool safe() const {
        return !ProjectFileAccess::isLink(QFileInfo(directory)) && !ProjectFileAccess::isLink(QFileInfo(file));
    }
    void discard() const {
        if (safe()) QFile::remove(file);
    }
    bool save(const Draft& draft) const {
        if (binding.isEmpty() || !QDir().mkpath(directory) || !safe()) return false;
        const auto sum = digest({binding,draft.path,draft.nextPart,draft.text});
        const QJsonObject row{{"version",1},{"binding",binding},{"path",draft.path},{"next",draft.nextPart},
                              {"text",draft.text},{"sha256",sum}};
        const auto bytes = QJsonDocument(row).toJson(QJsonDocument::Compact);
        QSaveFile stream(file);
        return stream.open(QIODevice::WriteOnly) && stream.write(bytes) == bytes.size() && stream.commit();
    }
    enum class Result { Missing, Ready, Mismatch, Occupied, Invalid };
    Result load(const QString& destination, Draft& draft) const {
        if (!safe()) return Result::Invalid;
        if (!QFileInfo::exists(file)) return Result::Missing;
        QFile stream(file);
        if (!stream.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(QFileInfo(directory).canonicalFilePath(),stream))
            return Result::Invalid;
        const auto bytes = stream.read(2*1024*1024);
        if (stream.error() != QFileDevice::NoError || !stream.atEnd()) return Result::Invalid;
        stream.close();
        const auto row = QJsonDocument::fromJson(bytes).object();
        if (row["version"].toInt() != 1) return Result::Invalid;
        // A changed grant or destination can be temporary. A read must never
        // consume the checkpoint or silently restart the document at part 1.
        if (destination.isEmpty() || row["binding"] != binding) return Result::Mismatch;
        Draft saved{row["path"].toString(),row["text"].toString(),row["next"].toInt()};
        const auto name = ProjectOutputPath::relative(saved.path);
        if (name.isEmpty() || name.contains('/') || saved.nextPart < 2 || saved.nextPart > 64 ||
            saved.text.isEmpty() || saved.text.size() >= documentLimit || !saved.text.isValidUtf16() ||
            row["sha256"] != digest({binding,saved.path,saved.nextPart,saved.text})) return Result::Invalid;
        draft = std::move(saved);
        // Another session may have published first, or a shutdown may have
        // interrupted cleanup. Do not pay for another response to discover it.
        const QFileInfo target(QDir(destination).filePath(name));
        return target.exists() || ProjectFileAccess::isLink(target) ? Result::Occupied : Result::Ready;
    }
};
}

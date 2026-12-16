#pragma once

#include "OutputDraft.h"
#include "../Shared/DocumentLimits.h"
#include "../Shared/ProjectOutputPath.h"
#include <QSaveFile>

namespace OutputDraftStore {
// A saved prefix must be achievable with non-empty, ordered sections, with
// space for at least one more UTF-16 unit in the final section.
inline bool validPrefix(const Draft& draft) {
    const auto name = ProjectOutputPath::relative(draft.path);
    return !name.isEmpty() && !name.contains('/') && !ProjectOutputPath::isReserved(name) &&
           draft.nextPart >= 2 && draft.nextPart <= DocumentLimits::MaxParts &&
           draft.text.size() >= draft.nextPart - 1 &&
           draft.text.size() <= (draft.nextPart - 1) * DocumentLimits::PartUnits &&
           draft.text.size() < DocumentLimits::DocumentUnits && DocumentLimits::validText(draft.text);
}

// Run on the ordered I/O worker. This is a preflight, not a reservation:
// publication still uses the file tool's exclusive creation checks.
inline bool occupied(const QString& destination, const QString& name) {
    const QFileInfo target(QDir(destination).filePath(name));
    return target.exists() || ProjectFileAccess::isLink(target);
}

inline QString availableName(const QString& destination, const QString& suggested,
                             const QStringList& predecessors) {
    if (suggested.isEmpty() || ProjectOutputPath::relative("@output/" + suggested) != suggested ||
        suggested.contains('/')) return {};
    const QFileInfo info(suggested);
    QString stem = info.completeBaseName();
    const auto extension = info.suffix().isEmpty() ? QString{} : "." + info.suffix();
    // A number can be part of the user's title. Only reuse a shorter stem
    // if the corresponding original was actually published in this chain.
    const auto separator = stem.lastIndexOf('-');
    if (separator > 0 && predecessors.contains(stem.left(separator) + extension)) {
        const auto number = stem.mid(separator + 1);
        if (number.toInt() >= 2 && QString::number(number.toInt()) == number)
            stem.truncate(separator);
    }
    for (int i = 1; i <= 10000; ++i) {
        const auto name = i == 1 ? stem + extension : stem + "-" + QString::number(i) + extension;
        if (predecessors.contains(name)) continue;
        if (!occupied(destination,name)) return name;
    }
    return {};
}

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
        if (binding.isEmpty() || !validPrefix(draft) || !QDir().mkpath(directory) || !safe()) return false;
        const auto sum = digest({binding,draft.path,draft.nextPart,draft.text});
        const QJsonObject row{{"version",1},{"binding",binding},{"path",draft.path},{"next",draft.nextPart},
                              {"text",draft.text},{"sha256",sum}};
        const auto bytes = QJsonDocument(row).toJson(QJsonDocument::Compact);
        QSaveFile stream(file);
        return stream.open(QIODevice::WriteOnly) && stream.write(bytes) == bytes.size() && stream.commit();
    }
    using Result = LoadResult;
    Result load(const QString& destination, Draft& draft) const {
        if (!safe()) return Result::Invalid;
        if (!QFileInfo::exists(file)) return Result::Missing;
        QFile stream(file);
        if (!stream.open(QIODevice::ReadOnly) || !ProjectFileAccess::openedWithin(QFileInfo(directory).canonicalFilePath(),stream))
            return Result::Invalid;
        // Escaped JSON takes at most six bytes per UTF-16 unit plus the envelope.
        const auto bytes = stream.read(6LL * DocumentLimits::DocumentUnits + DocumentLimits::CallBytes);
        if (stream.error() != QFileDevice::NoError || !stream.atEnd()) return Result::Invalid;
        stream.close();
        const auto row = QJsonDocument::fromJson(bytes).object();
        if (row["version"].toInt() != 1) return Result::Invalid;
        // A changed grant or destination can be temporary. A read must never
        // consume the checkpoint or silently restart the document at part 1.
        if (destination.isEmpty() || row["binding"] != binding) return Result::Mismatch;
        Draft saved{row["path"].toString(),row["text"].toString(),row["next"].toInt()};
        if (!validPrefix(saved) || row["sha256"] != digest({binding,saved.path,saved.nextPart,saved.text}))
            return Result::Invalid;
        const auto name = ProjectOutputPath::relative(saved.path);
        draft = std::move(saved);
        // Another session may have published first, or a shutdown may have
        // interrupted cleanup. Do not pay for another response to discover it.
        return occupied(destination,name) ? Result::Occupied : Result::Ready;
    }
};
}

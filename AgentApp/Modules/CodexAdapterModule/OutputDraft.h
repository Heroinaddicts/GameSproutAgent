#pragma once

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

// One private checkpoint per product session. A checkpoint is never a file
// publication or a permission. The adapter checks this turn's grants first.
namespace OutputDraftStore {
inline constexpr qsizetype documentLimit = 64 * 4096;
struct Draft {
    QString path, text;
    int nextPart = 1;
};

inline QString digest(const QJsonArray& values) {
    const auto bytes = QJsonDocument(values).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

// The original turn id doesn't exist yet when the first request is billed.
// Anchor on its predecessor so sending the same prompt again starts a new
// task and replaying the native thread reconstructs the same accounting id.
inline QString taskId(const QString& session, const QString& thread, const QString& predecessor, const QString& prompt) {
    return digest({session,thread,predecessor,prompt});
}

inline QJsonObject progress(const Draft& draft) {
    auto tail = draft.text.right(256);
    if (!tail.isEmpty() && tail.front().isLowSurrogate()) tail.remove(0,1);
    return {{"path",draft.path},{"next_part",draft.nextPart},{"utf16_units",qint64(draft.text.size())},{"tail",tail}};
}

enum class LoadResult { Missing, Ready, Mismatch, Occupied, Invalid };
struct Slot;
}

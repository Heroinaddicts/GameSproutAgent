#pragma once

#include <QHash>
#include <QJsonArray>
#include <QString>

// Host metadata only. Text stays in the native history. A revision of zero is
// a positive decision to use no specification, never a missing association.
struct NativeSpecBinding {
    QString project, actor, thread;
    int revision = -1;
    QString submission, turn, requestHash;

    bool stage(const QString& root, const QString& queuedSubmissionId, const QJsonArray& input,
               const QString& request, QString& error);
    bool confirm(const QString& root, const QString& nativeTurn, QString& error);
    bool read(const QString& root, const QString& nativeTurn, QString& error);
    bool matches(const QString& request) const;
    bool matchesTurn(const QJsonObject& nativeTurn) const;
    // Native claims within the audited headers. Ambiguous or invalid identities are omitted.
    static QHash<QString,QString> confirmedTurns(const QString& thread, const QJsonArray& turns);
    bool reconcile(const QString& root, const QJsonArray& turns, QString& error);
    void cancel(const QString& root) const;
    bool operator==(const NativeSpecBinding&) const = default;
};

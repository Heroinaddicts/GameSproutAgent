#pragma once

#include <QJsonArray>
#include <QString>

// Host metadata only. Text stays in the native history. A revision of zero is
// a positive decision to use no specification, never a missing association.
struct NativeSpecBinding {
    QString project, actor, thread;
    int revision = -1;
    QString submission, turn, previous, inputHash, requestHash;

    bool stage(const QString& root, const QString& predecessor, const QString& text,
               const QString& request, QString& error);
    bool confirm(const QString& root, const QString& nativeTurn, QString& error);
    bool read(const QString& root, const QString& nativeTurn, QString& error);
    bool matches(const QString& request) const;
    bool matchesInput(const QJsonObject& nativeTurn) const;
    bool reconcile(const QString& root, const QJsonArray& turns, QString& error);
    void cancel(const QString& root) const;
    bool operator==(const NativeSpecBinding&) const = default;
};

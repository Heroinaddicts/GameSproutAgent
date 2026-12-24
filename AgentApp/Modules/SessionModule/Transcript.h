#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

// One selected native thread, in memory only. A turn scopes native item IDs.
class Transcript {
public:
    const QJsonArray& rows() const;
    void project(QJsonObject& snapshot) const;
    void clear();
    void item(const QString& turn, const QJsonObject& item, bool complete, bool deferred = false);
    bool loading(const QString& turn, const QString& id, bool pending);
    bool output(const QString& turn, const QString& id, const QJsonObject& entry);
    void terminal(const QJsonObject& turn);
    void update(const QString& method, const QJsonObject& params);
    QHash<QString, QStringList> prepend(Transcript page);
    bool reconcile(const QString& turn, const QStringList& ids, const QJsonArray& entries);

private:
    using Key = QPair<QString, QString>;
    void snapshot(const QString& turn, const QJsonObject& item, bool complete, bool deferred);
    void put(const Key& key, const QString& role, const QString& text, bool append = false);
    // Keep a row's position from the very first fragment. Coalesce only
    // its text, never a status transition, native identity or final value.
    struct Tail {
        QString role, text;
        qsizetype applied = 0;
        bool pure = false;
    };
    mutable QHash<qsizetype, Tail> tails_;
    mutable QJsonArray rows_;
    mutable QSet<qsizetype> dirty_;
    mutable bool reset_ = true;
    mutable qint64 revision_ = 0, base_ = -1;
    mutable QJsonArray changes_;
    mutable QJsonObject appends_;
    QHash<Key, qsizetype> index_;
    QHash<Key, QString> openTypes_;
    QSet<Key> finished_, streamed_, reconciling_;
};

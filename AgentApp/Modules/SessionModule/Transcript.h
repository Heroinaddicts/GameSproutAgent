#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>

// One selected native thread, in memory only. A turn scopes native item IDs.
class Transcript {
public:
    const QJsonArray& rows() const { return rows_; }
    void item(const QString& turn, const QJsonObject& item, bool complete);
    void terminal(const QJsonObject& turn);
    void update(const QString& method, const QJsonObject& params);
    void prepend(Transcript page);

private:
    using Key = QPair<QString, QString>;
    void put(const Key& key, const QString& role, const QString& text, bool append = false);
    QJsonArray rows_;
    QHash<Key, qsizetype> index_;
    QSet<Key> finished_;
};

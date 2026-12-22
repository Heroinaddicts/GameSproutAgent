#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>

// One selected native thread, in memory only. A turn scopes native item IDs.
class Transcript {
public:
    const QJsonArray& rows() const { return rows_; }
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
    QJsonArray rows_;
    QHash<Key, qsizetype> index_;
    QHash<Key, QString> openTypes_;
    QSet<Key> finished_, streamed_, reconciling_;
};

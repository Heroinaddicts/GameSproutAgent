#pragma once
#include "IAgentHistory.h"
#include "HistoryFiles.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

// One producer (the owner of AgentHistoryStore) and one disk writer. Only
// immutable Qt values cross this boundary. No callbacks back into the plugin.
class AgentHistoryJournal final {
public:
    struct Turn {
        AgentTraceTurn info;
        QList<AgentTraceEvent> events; // empty only for indexed, unopened snapshots
        qint64 revision = 0;
        bool incomplete = false;
        bool dirty = false;
    };
    static QString Key(const AgentTraceRef& ref);
    static bool Scan(const QString& directory, QHash<QString,Turn>& turns, HistoryFiles::Isolation* issues);
    static bool Read(const QString& directory, const QString& id, Turn& indexed);

    explicit AgentHistoryJournal(QString directory);
    ~AgentHistoryJournal();
    void Append(const QString& id, const Turn& turn);
    void Publish(const QString& id, const Turn& turn);
    QSet<QString> Drain();

private:
    struct Write {
        QString id;
        AgentTraceRef root;
        qint64 revision;
        bool snapshot;
        QList<AgentTraceEvent> events;
    };
    void Run();
    bool Save(const Write& job);

    const QString directory_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<Write> queue_;
    bool stopping_ = false;
    bool busy_ = false;
    QSet<QString> failed_;
    std::thread writer_;
};

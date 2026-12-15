#pragma once

#include "DocumentHistory.h"
#include "OutputDraft.h"
#include <QSet>
#include <QThreadPool>
#include <functional>

namespace DocumentOutput {
struct Prepared {
    OutputDraftStore::LoadResult result;
    QString key, name, error;
    OutputDraftStore::Draft draft;
};

struct Stage {
    OutputDraftStore::Draft prefix;
    QString text;
};

struct Decision {
    enum Kind { Reject, Save, Publish } kind;
    QString error;
    Stage stage;
};

// Per-turn state, driven only on the adapter thread. Neither proposals nor
// failed writes advance the prefix acknowledged to the model.
class Publication {
public:
    bool beginPreparation(const Policy& policy, bool ordinary);
    QString prepared(Policy& policy, Prepared result, const QString& key, bool mayPublish, bool sessionWork);
    QJsonObject progress() const;
    bool hasStagedCall(const QString& id) const { return stagedCalls_.contains(id); }

    Decision decide(const Target& target, QJsonObject& arguments, bool required,
                    const std::function<bool()>& recorded);
    QString acknowledge(const QString& id, bool saved, OutputDraftStore::Draft next);
    // Returns true only when the durable prefix should be discarded.
    bool complete(const Target& target, bool create, bool ok, const QString& result, History& history);
    QString turnError(const QString& status, const QString& error) const;

private:
    bool checked_ = false;
    bool staging_ = false;
    int publishing_ = 0;
    QSet<QString> stagedCalls_;
    OutputDraftStore::Draft draft_;
};

// A single ordered queue for loads, saves and erases. Only value snapshots
// cross the worker boundary. All callbacks run on the receiver's thread.
class DraftQueue {
public:
    DraftQueue();
    void waitForDone();
    void discard(OutputDraftStore::Slot slot);
    void prepare(QObject* receiver, OutputDraftStore::Slot slot, const QString& destination,
                 const Policy& policy, const QStringList& sources, std::function<void(Prepared)> reply);
    void save(QObject* receiver, OutputDraftStore::Slot slot, Stage stage, std::shared_ptr<std::atomic_bool> cancelled,
              std::function<void(bool,OutputDraftStore::Draft)> reply);

private:
    QThreadPool pool_;
};
} // namespace DocumentOutput

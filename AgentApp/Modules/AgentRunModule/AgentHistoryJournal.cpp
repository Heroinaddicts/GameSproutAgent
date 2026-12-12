#include "AgentHistoryJournal.h"
#include "AgentStateFile.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QSaveFile>
#include <algorithm>

namespace {
QByteArray compact(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QJsonObject identity(const AgentTraceRef& a, qint64 revision) {
    return {{"version",1},{"session",a.sessionId},{"thread",a.parentThreadId},
            {"turn",a.parentTurnId},{"revision",revision}};
}

bool identify(const QJsonObject& o, const QString& id, AgentTraceRef& root) {
    root = {o["session"].toString(), o["thread"].toString(), o["turn"].toString(), {}};
    return o["version"]==1 && !root.sessionId.isEmpty() && !root.parentThreadId.isEmpty() &&
           !root.parentTurnId.isEmpty() && AgentHistoryJournal::Key(root)==id;
}

QJsonObject pack(const AgentTraceEvent& e) {
    QJsonObject row{{"seq",e.sequence},{"ms",e.observedMs},{"actor",e.taskId},{"kind",e.kind},
                    {"item",e.itemId},{"text",e.text},{"ticket",e.ticket},{"action",e.action},{"outcome",e.outcome}};
    if (!e.toolTarget.isEmpty()) row["toolTarget"]=e.toolTarget;
    return row;
}

bool unpack(const QJsonObject& r, QList<AgentTraceEvent>& events) {
    AgentTraceEvent e{r["seq"].toInteger(), r["ms"].toInteger(), r["actor"].toString(),
                      r["kind"].toString(), r["item"].toString(), r["text"].toString(),
                      r["ticket"].toInteger(),r["action"].toString(),r["outcome"].toString(),r["toolTarget"].toObject()};
    if (e.sequence!=events.size()+1 || e.kind.isEmpty() || e.itemId.isEmpty()) return false;
    events.append(std::move(e));
    return true;
}

bool needsRollout(const QList<AgentTraceEvent>& events) {
    const auto state=std::find_if(events.crbegin(),events.crend(),[](const auto& e) {
        return e.taskId.isEmpty() && e.kind=="state";
    });
    if (state!=events.crend())
        return state->itemId=="running" || state->itemId=="unknown" || state->itemId=="disconnected";
    return std::all_of(events.cbegin(),events.cend(),[](const auto& e) {
        return e.kind=="answer" || e.kind=="progress";
    });
}

// The first line is an index in the same atomic file as the body. Ordinary
// JSON readers see a single object. An unindexed import is validated in full.
bool snapshot(const QString& directory, const QString& id, bool indexOnly, AgentHistoryJournal::Turn& t) {
    const auto path=QDir(directory).filePath(id+".json");
    if (indexOnly) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return false;
        auto line=file.readLine(8192);
        if (line.endsWith(",\n")) {
            line.chop(2);
            const auto o=QJsonDocument::fromJson(line+'}').object();
            if (o.contains("incomplete")) {
                if (!identify(o,id,t.info.root) || !o["incomplete"].isBool() || !o["startedMs"].isDouble()) return false;
                t.revision=o["revision"].toInteger();
                t.info.startedMs=o["startedMs"].toInteger();
                t.incomplete=o["incomplete"].toBool();
                return t.revision>0;
            }
        }
    }
    QString error;
    QJsonObject o;
    if (!AgentApp::StateFile::Load(path,o,error) || !identify(o,id,t.info.root)) return false;
    t.revision=o["revision"].toInteger();
    for (const auto value : o["events"].toArray())
        if (!unpack(value.toObject(),t.events)) return false;
    if (t.events.isEmpty()) return false;
    t.info.startedMs=t.events.first().observedMs;
    t.incomplete=needsRollout(t.events);
    return true;
}

bool replay(const QDir& dir, const QString& id, QHash<QString,AgentHistoryJournal::Turn>& turns) {
    QFile file(dir.filePath(id+".pending"));
    if (!file.open(QIODevice::ReadOnly)) return false;
    auto t=turns.value(id);
    if (turns.contains(id) && !AgentHistoryJournal::Read(dir.path(),id,t)) return false;
    const auto checkpoint=t.revision;
    while (!file.atEnd()) {
        const auto line=file.readLine();
        // A crash can tear the last append, never skip a damaged committed row.
        if (!line.endsWith('\n')) break;
        const auto record=QJsonDocument::fromJson(line).object();
        AgentTraceRef ref;
        if (!identify(record,id,ref)) return false;
        const auto revision=record["revision"].toInteger();
        if (revision<1) return false;
        // The process can die after publishing the snapshot but before unlinking the log.
        if (revision<=checkpoint) continue;
        if (revision!=t.revision+1 || !unpack(record["event"].toObject(),t.events)) return false;
        t.revision=revision;
        t.info.root=ref;
    }
    if (file.error()!=QFileDevice::NoError) return false;
    file.close();
    if (t.events.isEmpty()) return file.remove(); // Only an unfinished first write.
    t.info.startedMs=t.events.first().observedMs;
    t.incomplete=needsRollout(t.events);
    t.dirty=true; // queue a fresh atomic snapshot before allowing further appends
    turns.insert(id,std::move(t));
    return true;
}
}

QString AgentHistoryJournal::Key(const AgentTraceRef& a) {
    const auto bytes=QJsonDocument(QJsonArray{a.sessionId,a.parentThreadId,a.parentTurnId}).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

bool AgentHistoryJournal::Scan(const QString& directory, QHash<QString,Turn>& turns) {
    const QDir dir(directory);
    if (!dir.mkpath(".")) return false;
    turns.clear();
    for (const auto& file : dir.entryList({"*.json"},QDir::Files)) {
        const auto id=file.chopped(5);
        Turn t;
        if (!snapshot(directory,id,true,t)) return false;
        turns.insert(id,std::move(t));
    }
    for (const auto& file : dir.entryList({"*.pending"},QDir::Files)) {
        const auto id=file.chopped(8);
        if (id.size()!=64 || !replay(dir,id,turns)) return false;
    }
    return true;
}

bool AgentHistoryJournal::Read(const QString& directory, const QString& id, Turn& indexed) {
    if (!indexed.events.isEmpty()) return true;
    Turn loaded;
    if (!snapshot(directory,id,false,loaded) || loaded.revision!=indexed.revision ||
        loaded.info.startedMs!=indexed.info.startedMs || loaded.incomplete!=indexed.incomplete) {
        qCritical() << "Invalid execution history" << id;
        return false;
    }
    indexed=std::move(loaded);
    return true;
}

AgentHistoryJournal::AgentHistoryJournal(QString directory)
    : directory_(std::move(directory)), writer_([this]{ Run(); }) {}

AgentHistoryJournal::~AgentHistoryJournal() {
    {
        std::lock_guard lock(mutex_);
        stopping_=true;
    }
    changed_.notify_one();
    writer_.join();
}

void AgentHistoryJournal::Append(const QString& id, const Turn& turn) {
    std::lock_guard lock(mutex_);
    if (!queue_.empty() && !queue_.back().snapshot && queue_.back().id==id && queue_.back().events.size()<64) {
        queue_.back().events.append(turn.events.last());
        queue_.back().revision=turn.revision;
    } else {
        queue_.push_back({id,turn.info.root,turn.revision,false,{turn.events.last()}});
    }
    changed_.notify_one();
}

void AgentHistoryJournal::Publish(const QString& id, const Turn& turn) {
    std::lock_guard lock(mutex_);
    queue_.push_back({id,turn.info.root,turn.revision,true,turn.events});
    changed_.notify_one();
}

QSet<QString> AgentHistoryJournal::Drain() {
    std::unique_lock lock(mutex_);
    changed_.wait(lock,[this]{ return queue_.empty() && !busy_; });
    return failed_;
}

void AgentHistoryJournal::Run() {
    std::unique_lock lock(mutex_);
    for (;;) {
        changed_.wait(lock,[this]{ return stopping_ || !queue_.empty(); });
        if (queue_.empty()) return;
        auto job=std::move(queue_.front());
        queue_.pop_front();
        busy_=true;
        const bool blocked=failed_.contains(job.id) && !job.snapshot;
        lock.unlock();
        const bool ok=!blocked && Save(job);
        if (!ok && !blocked) qCritical() << "Cannot persist execution history" << job.id;
        lock.lock();
        if (ok) failed_.remove(job.id);
        else failed_.insert(job.id);
        busy_=false;
        if (queue_.empty()) changed_.notify_all();
    }
}

bool AgentHistoryJournal::Save(const Write& job) {
    const auto base=QDir(directory_).filePath(job.id);
    const auto pending=base+".pending";
    if (!job.snapshot) {
        QFile file(pending);
        if (QFileInfo(pending).isSymLink() || !file.open(QIODevice::WriteOnly | QIODevice::Append)) return false;
        auto rev=job.revision-job.events.size();
        for (const auto& e : job.events) {
            auto record=identity(job.root,++rev);
            record.insert("event",pack(e));
            const auto data=compact(record)+'\n';
            if (file.write(data)!=data.size()) return false;
        }
        return file.flush();
    }

    QSaveFile file(base+".json");
    if (!file.open(QIODevice::WriteOnly)) return false;
    auto header=identity(job.root,job.revision);
    header.insert("startedMs",job.events.first().observedMs);
    header.insert("incomplete",needsRollout(job.events));
    auto prefix=compact(header);
    prefix.chop(1);
    prefix+=",\n\"events\":[";
    if (file.write(prefix)!=prefix.size()) return false;
    for (const auto& e : job.events) {
        const auto data=compact(pack(e));
        if ((e.sequence>1 && !file.putChar(',')) || file.write(data)!=data.size()) return false;
    }
    if (file.write("]}\n",3)!=3 || !file.commit()) return false;
    return !QFileInfo::exists(pending) || QFile::remove(pending);
}

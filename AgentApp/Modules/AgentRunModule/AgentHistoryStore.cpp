#include "AgentHistoryStore.h"
#include <QDateTime>
#include <QDebug>
#include <QDirIterator>
#include <QPointer>
#include "RolloutHistory.h"
#include <QDir>
#include <algorithm>

namespace {
bool terminal(const QString& status) {
    return status=="completed" || status=="failed" || status=="interrupted";
}

bool pending(const AgentTraceEvent& e) {
    return e.taskId.isEmpty() && e.kind=="state" && (e.itemId=="unknown" || e.itemId=="disconnected");
}

// Merge only the two observations of the same main-agent call. In particular
// an error cannot be upgraded by a success-shaped body from an unsuccessful call.
void mergeTicket(AgentTraceEvent& event,const AgentTraceEvent& other) {
    if (other.ticket<=0 || (event.ticket && event.ticket!=other.ticket) ||
        (!event.action.isEmpty() && event.action!=other.action)) return;
    event.ticket=other.ticket;
    event.action=other.action;
    if (event.outcome.isEmpty() || other.outcome=="error" ||
        (event.outcome=="ok" && other.outcome=="delivered")) event.outcome=other.outcome;
    if (event.kind=="tool-start" && !event.action.isEmpty() && event.action!="create")
        event.toolTarget["number"]=event.ticket;
}
} // namespace

AgentHistoryStore::~AgentHistoryStore() { CloseHistory(); }

bool AgentHistoryStore::FlushHistory() {
    if (!writer_) return true;
    const auto failed=writer_->Drain();
    if (failed.isEmpty()) return true;
    // Failed append sequences must never be resumed across a gap. Rebuild
    // the entire affected turn once from the intact owner-side state.
    for (const auto& id : failed) writer_->Publish(id,turns_[id]);
    return writer_->Drain().isEmpty();
}

bool AgentHistoryStore::CloseHistory() {
    if (!writer_) return true;
    readers_.clear();
    readers_.waitForDone();
    displayContext_.reset(); // Also discards completions queued by the old directory.
    displayWaiters_.clear();
    for (auto it=turns_.cbegin(); it!=turns_.cend(); ++it)
        if (it->dirty) writer_->Publish(it.key(),it.value());
    const bool ok=FlushHistory();
    writer_.reset();
    historyDirectory_.clear();
    observers_.clear();
    positions_.clear();
    turns_.clear();
    return ok;
}

AgentHistoryStore::Turn* AgentHistoryStore::Find(const QString& id) const {
    auto it=turns_.find(id);
    if (it==turns_.end() || !AgentHistoryJournal::Read(historyDirectory_,id,it.value())) return nullptr;
    return &it.value();
}

bool AgentHistoryStore::ReadyForDisplay(const AgentTraceRef& actor) const {
    const auto id=AgentHistoryJournal::Key(actor);
    const auto indexed=turns_.constFind(id);
    if (indexed==turns_.cend() || !displayContext_) return false;
    if (!indexed->events.isEmpty()) return true;
    auto& waiters=displayWaiters_[id];
    const bool start=waiters.isEmpty();
    waiters.insert(actor.taskId);
    if (!start) return false;

    // Only the immutable index and path are read on the worker. The context
    // outlives the pool jobs, and queued completions run on the store owner.
    readers_.start([this, target=displayContext_.get(), directory=historyDirectory_, id, turn=*indexed]() mutable {
        const bool ok=AgentHistoryJournal::Read(directory,id,turn);
        QMetaObject::invokeMethod(target,[this, id, ok, turn=std::move(turn)]() mutable {
            const auto waiting=displayWaiters_.take(id);
            auto current=turns_.find(id);
            if (current==turns_.end()) return;
            // An authoritative lookup or a live event may already have won
            // the race. Never replace its state with a late disk snapshot.
            if (current->events.isEmpty()) {
                if (!ok || current->revision!=turn.revision) return;
                current.value()=std::move(turn);
            }
            auto ref=current->info.root;
            QPointer<QObject> context=displayContext_.get();
            for (const auto& task : waiting) {
                ref.taskId=task;
                Notify(ref);
                if (!context) return;
            }
        },Qt::QueuedConnection);
    });
    return false;
}

bool AgentHistoryStore::OpenHistory(const QString& path) {
    if (!CloseHistory() || !AgentHistoryJournal::Scan(path,turns_)) return false;
    historyDirectory_=path;
    writer_=std::make_unique<AgentHistoryJournal>(path);
    readers_.setMaxThreadCount(2);
    displayContext_=std::make_unique<QObject>();
    QHash<QString,QString> incomplete;
    for (auto it=turns_.begin(); it!=turns_.end(); ++it) {
        if (it->dirty) {
            writer_->Publish(it.key(),it.value());
            it->dirty=false;
        }
        if (it->incomplete) incomplete.insert(it->info.root.parentThreadId,it->info.root.sessionId);
    }
    if (incomplete.isEmpty()) return true;
    // Also recover turns whose last notification was lost, even before reconnect.
    const QDir dir(path);
    QDirIterator it(dir.absoluteFilePath("../codex/sessions"), {"rollout-*.jsonl"}, QDir::Files, QDirIterator::Subdirectories);
    while (!incomplete.isEmpty() && it.hasNext()) {
        const auto path = it.next();
        const auto thread = it.fileInfo().completeBaseName().right(36);
        if (incomplete.contains(thread)) {
            const auto session=incomplete.take(thread);
            auto history=ReadRolloutHistory(session,thread,path);
            // Opening one interrupted turn should not hydrate every completed
            // snapshot for that thread. Explicit resume still reconciles all.
            for (auto turn=history.begin(); turn!=history.end();) {
                const auto found=turns_.constFind(AgentHistoryJournal::Key({session,thread,turn.key(),{}}));
                if (found!=turns_.cend() && !found->incomplete) turn=history.erase(turn);
                else ++turn;
            }
            ImportRollout(session,thread,history);
        }
    }
    return true;
}

QSet<QString> AgentHistoryStore::RestoreRollout(const QString& session,const QString& thread,const QString& path) {
    return ImportRollout(session,thread,ReadRolloutHistory(session,thread,path));
}

QSet<QString> AgentHistoryStore::ImportRollout(const QString& session,const QString& thread,
                                              const QHash<QString,QList<AgentTraceEvent>>& history) {
    QSet<QString> restored;
    for (auto it = history.cbegin(); it != history.cend(); ++it) {
        const AgentTraceRef ref{session,thread,it.key(),{}};
        if (!writer_ || it->isEmpty() || it.key().isEmpty()) continue;
        const auto id=AgentHistoryJournal::Key(ref);
        if (turns_.contains(id) && !Find(id)) continue;
        const auto previous=turns_.value(id);
        Turn t{{ref,it->first().observedMs},*it,previous.revision};
        // A fully observed turn already has the timestamps and tool receipts shown live.
        // The journal can spell the same event differently (e.g. an unwrapped tool result).
        const auto& recorded=previous.events;
        const auto bound=std::find_if(recorded.cbegin(),recorded.cend(),[](const auto& e) {
            return e.taskId.isEmpty() && e.kind=="state" && e.itemId=="running" && e.ticket>0;
        });
        if (bound!=recorded.cend() && it->first().ticket && bound->ticket!=it->first().ticket) continue;
        const bool finishedHere=std::any_of(recorded.cbegin(),recorded.cend(),[](const auto& e) {
            return e.taskId.isEmpty() && e.kind=="state" && terminal(e.itemId);
        });
        if (finishedHere) t=previous;
        // Index the first match, preserving the original order when both
        // identifiers and text can match. Keep child receipts separate.
        using Match = QPair<QString,QString>;
        QHash<Match,qsizetype> byItem,byText;
        auto textKey=[&](const AgentTraceEvent& e) -> Match {
            return {!finishedHere && e.kind=="progress" ? QString("answer") : e.kind,e.text};
        };
        auto index=[&](qsizetype i) {
            const auto& e=t.events.at(i);
            if (!e.taskId.isEmpty()) return;
            const Match k{e.kind,e.itemId};
            if (!byItem.contains(k)) byItem.insert(k,i);
            if (!e.kind.startsWith("tool-") && !byText.contains(textKey(e))) byText.insert(textKey(e),i);
        };
        for (qsizetype i=0; i<t.events.size(); ++i) index(i);
        for (const auto& row : finishedHere ? it.value() : recorded) {
            // A generic task_complete never overrides a known native failure.
            if (finishedHere && row.kind=="state" && row.itemId!="running") continue;
            if (!finishedHere && pending(row)) continue;
            if (!row.taskId.isEmpty()) { t.events.append(row); continue; }
            auto match=byItem.value({row.kind,row.itemId},t.events.size());
            if (!row.kind.startsWith("tool-") && (!finishedHere || row.itemId.startsWith("rollout-")))
                match=std::min(match,byText.value(textKey(row),t.events.size()));
            if (match==t.events.size()) {
                t.events.append(row);
                index(match);
            } else if (row.ticket>0) mergeTicket(t.events[match],row);
        }
        if (t.events==recorded) { restored.insert(it.key()); continue; }
        std::stable_sort(t.events.begin(),t.events.end(),[](const auto& a,const auto& b){return a.observedMs<b.observedMs;});
        for (int i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
        if (t.events != previous.events) {
            auto& target=turns_[id];
            target=std::move(t);
            Commit(id,target,ref,true);
        }
        restored.insert(it.key());
    }
    return restored;
}

void AgentHistoryStore::Observe(const AgentTraceRef& a, const QString& kind, const QString& item, const QString& text, qint64 ticket, const QString& action, const QString& outcome, qint64 eventMs, const QJsonObject& toolTarget) {
    if (historyDirectory_.isEmpty() || a.sessionId.isEmpty() || a.parentThreadId.isEmpty() ||
        a.parentTurnId.isEmpty() || kind.isEmpty() || item.isEmpty())
        return;
    const auto id=AgentHistoryJournal::Key(a);
    if (turns_.contains(id) && !Find(id)) return;
    auto& t=turns_[id];
    // Position lookups are local to an actor. Index once after replay or a
    // corrected snapshot instead of rescanning every prior tool per append.
    auto& positions=positions_[id];
    if (positions.isEmpty()) {
        for (qsizetype i=0; i<t.events.size(); ++i) {
            const auto& e=t.events.at(i);
            positions.insert({e.taskId,{e.kind,e.kind=="state" ? QString{} : e.itemId}},i);
        }
    }
    const EventKey current{a.taskId,{kind,kind=="state" ? QString{} : item}};
    const auto last=positions.value(current,-1);
    if (kind=="summary-delta" && positions.contains({a.taskId,{"summary",item}})) return;
    auto metadata = toolTarget;
    QString tool;
    if (kind == "tool-result" && text.size() > TraceTextLimit) {
        const auto start=positions.value({a.taskId,{"tool-start",item}},-1);
        if (start>=0) tool=t.events.at(start).text;
    }
    const QString bounded = BoundedTraceText(kind, text, metadata, tool);
    const bool boundary=a.taskId.isEmpty() && kind=="state" &&
                        (terminal(item) || item=="disconnected" || item=="unknown");
    if (a.taskId.isEmpty() && kind=="state") {
        // A thread snapshot can correct a generic task_complete. Keep one
        // terminal per turn and do not replace a detailed live error by "failed".
        if (last>=0 && terminal(t.events.at(last).itemId)) {
            const auto& e=t.events.at(last);
            if (!terminal(item) || (e.itemId==item && (e.text!=item || bounded==item))) return;
            t.events[last].itemId=item;
            t.events[last].text=bounded;
            Commit(id,t,a,true);
            return;
        }
    }
    if (last>=0) {
        const auto& e=t.events.at(last);
        if (kind=="state" ? e.itemId==item : kind!="summary-delta" || e.text.startsWith(bounded)) return;
    }
    if (boundary && terminal(item) && t.events.removeIf(pending))
        for (qsizetype i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
    const auto now = eventMs<0 ? QDateTime::currentMSecsSinceEpoch() : eventMs;
    if (t.events.isEmpty()) t.info = {{a.sessionId, a.parentThreadId, a.parentTurnId, {}}, now};
    positions.insert(current,t.events.size());
    t.events << AgentTraceEvent{t.events.size() + 1, now, a.taskId, kind, item, bounded,ticket,action,outcome,metadata};
    Commit(id,t,a,boundary);
}

void AgentHistoryStore::Commit(const QString& id, Turn& t, const AgentTraceRef& changed, bool snapshot) {
    ++t.revision;
    t.dirty=!snapshot;
    if (snapshot) {
        positions_.remove(id);
        t.info.startedMs=t.events.first().observedMs;
        writer_->Publish(id,t);
        // An output-limit retry may read the failed turn from a different
        // process immediately. Publish it before notifying the scheduler.
        const auto& last=t.events.constLast();
        const auto assigned=[](const AgentTraceEvent& e) {
            return e.taskId.isEmpty() && e.kind=="state" && e.itemId=="running" && e.ticket>0;
        };
        if (last.kind=="state" && last.itemId=="failed" &&
            std::any_of(t.events.cbegin(),t.events.cend(),assigned) && !FlushHistory())
            qCritical() << "Could not publish the failed turn" << id;
    } else {
        writer_->Append(id,t);
    }
    Notify(changed);
}

void AgentHistoryStore::Notify(const AgentTraceRef& changed) const {
    for (auto token : observers_.keys())
        if (auto cb = observers_.value(token)) cb(changed);
}

QList<AgentTraceTurn> AgentHistoryStore::Turns(const QString& session) const {
    QList<AgentTraceTurn> result;
    for (const auto& t : turns_)
        if (t.info.root.sessionId == session) result << t.info;
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        return a.startedMs != b.startedMs ? a.startedMs < b.startedMs : a.root.parentTurnId < b.root.parentTurnId;
    });
    return result;
}

QList<AgentTraceEvent> AgentHistoryStore::Timeline(const AgentTraceRef& a, qint64 through) const {
    QList<AgentTraceEvent> result;
    if (const auto* it=Find(AgentHistoryJournal::Key(a)))
        for (const auto& e : it->events) {
            if (through >= 0 && e.sequence > through) break;
            if (e.taskId != a.taskId) continue;
            auto visible = e;
            if (e.kind == "summary" || e.kind == "summary-delta") {
                visible.kind = "summary";
                result.removeIf(
                    [&](const AgentTraceEvent& old) { return old.kind == "summary" && old.itemId == e.itemId; });
            }
            result << visible;
        }
    return result;
}

QList<AgentTraceNode> AgentHistoryStore::Agents(const AgentTraceRef& a, qint64 through) const {
    QList<AgentTraceNode> nodes;
    const auto* it=Find(AgentHistoryJournal::Key(a));
    if (!it) return nodes;
    nodes << AgentTraceNode{{}, QStringLiteral("主 Agent"), {}, {}};
    for (const auto& e : it->events) {
        if (through >= 0 && e.sequence > through) break;
        if (e.kind == "created") nodes << AgentTraceNode{e.taskId, e.text, "queued", {}};
        auto n = std::find_if(nodes.begin(), nodes.end(), [&](const auto& node) { return node.taskId == e.taskId; });
        if (n == nodes.end()) continue;
        if (e.kind == "state") {
            n->status = e.itemId;
            if (e.text == e.itemId) continue;
        }
        n->activity = e.text;
    }
    return nodes;
}

quint64 AgentHistoryStore::SubscribeTrace(std::function<void(const AgentTraceRef&)> cb) {
    if (!cb) return 0;
    observers_.insert(++nextObserver_, std::move(cb));
    return nextObserver_;
}

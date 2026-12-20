#include "AgentHistoryStore.h"
#include "IIsolatedCommand.h"
#include <QDateTime>
#include <algorithm>

namespace {
// A file read page can contain 16K of source plus JSON and line metadata.
constexpr qsizetype TraceTextLimit = 16384;
QString BoundedTraceText(const QString& kind, const QString& text, QJsonObject& metadata, const QString& tool) {
    const bool receipt = kind == "tool-result";
    const qsizetype limit = receipt && IIsolatedCommand::IsFileQuery(tool) ? 128 * 1024 : TraceTextLimit;
    if (receipt && text.size() > limit) metadata["receiptTruncated"] = true;
    return text.left(limit);
}

bool terminal(const QString& status) {
    return status=="completed" || status=="failed" || status=="interrupted";
}

bool pending(const AgentTraceEvent& e) {
    return e.taskId.isEmpty() && e.kind=="state" && (e.itemId=="unknown" || e.itemId=="disconnected");
}

// The live callback and the native page can observe the same call. A failed
// receipt must keep its own body and exit metadata, even outside a ticket.
void mergeObservation(AgentTraceEvent& event,const AgentTraceEvent& other) {
    if ((event.ticket && event.ticket!=other.ticket) ||
        (!event.action.isEmpty() && event.action!=other.action)) return;
    if (event.kind=="tool-result" && other.outcome=="error" && event.outcome!="error") {
        event.outcome=other.outcome;
        event.text=other.text;
        event.toolTarget=other.toolTarget;
    }
    if (other.ticket<=0) return;
    event.ticket=other.ticket;
    event.action=other.action;
    if (event.outcome.isEmpty() ||
        (event.outcome=="ok" && other.outcome=="delivered")) event.outcome=other.outcome;
    if (event.kind=="tool-start" && !event.action.isEmpty() && event.action!="create")
        event.toolTarget["number"]=event.ticket;
}
} // namespace

void AgentHistoryStore::ResetHistory() {
    observers_.clear();
    threadTurns_.clear();
    orderedTurns_.clear();
    turns_.clear();
}

const AgentHistoryStore::Turn* AgentHistoryStore::Find(const AgentTraceRef& ref) const {
    const auto it=turns_.constFind(Key(ref));
    return it==turns_.cend() ? nullptr : &it.value();
}

void AgentHistoryStore::Observe(const AgentTraceRef& a, const QString& kind, const QString& item, const QString& text, qint64 ticket, const QString& action, const QString& outcome, qint64 eventMs, const QJsonObject& toolTarget) {
    if (a.sessionId.isEmpty() || a.parentThreadId.isEmpty() ||
        a.parentTurnId.isEmpty() || kind.isEmpty() || item.isEmpty())
        return;
    auto& t=turns_[Key(a)];
    const bool header=a.taskId.isEmpty() && kind=="state" && item=="running";
    const bool firstHeader=header && !t.hasHeader;
    if (header) t.hasHeader=true;
    if (header && ticket>0) {
        if (!t.assignment) t.assignment=ticket;
        else if (t.assignment!=ticket) t.assignment=-1;
    }
    // Item identities are local to a single actor and turn. Rebuild the
    // position map only when a correction has changed the sequence.
    auto& positions=t.positions;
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
    const auto now = eventMs<0 ? QDateTime::currentMSecsSinceEpoch() : eventMs;
    // On restart a child receipt or a reconciliation result can arrive before
    // the native page. Its timestamp must not become the parent start time.
    if (firstHeader && !t.events.isEmpty()) {
        t.events.removeIf(pending);
        t.events.prepend(AgentTraceEvent{1,now,{},kind,item,bounded,ticket,action,outcome,metadata});
        for (qsizetype i=1; i<t.events.size(); ++i) t.events[i].sequence=i+1;
        Commit(t,a,true);
        return;
    }
    const bool boundary=a.taskId.isEmpty() && kind=="state" &&
                        (terminal(item) || item=="disconnected" || item=="unknown");
    if (a.taskId.isEmpty() && kind=="state") {
        // A resumed native turn starts with its original running header. It is
        // not another launch, even when an offline marker followed that header.
        if (item=="running" && last>=0 && pending(t.events.at(last))) {
            const auto start=std::find_if(t.events.cbegin(),t.events.cend(),[](const auto& e) {
                return e.taskId.isEmpty() && e.kind=="state" && e.itemId=="running";
            });
            if (start!=t.events.cend()) {
                const auto index=start-t.events.cbegin();
                if (ticket>0 && !start->ticket) t.events[index].ticket=ticket;
                t.events.removeIf(pending);
                for (qsizetype i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
                Commit(t,a,true);
                return;
            }
        }
        // A completed snapshot may fill gaps after a previously observed
        // terminal. Keep one boundary after the restored main-agent items.
        if (last>=0 && terminal(t.events.at(last).itemId)) {
            if (!terminal(item)) return;
            const auto& e=t.events.at(last);
            const bool correct=e.itemId!=item ||
                ((e.text.isEmpty() || e.text==item) && !bounded.isEmpty() && bounded!=item);
            auto end=t.events.size()-1;
            while (end>last && !t.events.at(end).taskId.isEmpty()) --end;
            if (!correct && end==last) return;
            if (correct) {
                t.events[last].itemId=item;
                t.events[last].text=bounded;
            }
            if (end!=last) {
                t.events.move(last,end);
                for (auto i=last; i<=end; ++i) t.events[i].sequence=i+1;
            }
            Commit(t,a,true);
            return;
        }
    }
    if (last>=0) {
        const auto& e=t.events.at(last);
        if (kind=="state" ? e.itemId==item : kind!="summary-delta" || e.text.startsWith(bounded)) {
            // A native item may be delivered before the matching host receipt.
            // Enrich that same event, retaining its original position.
            if (a.taskId.isEmpty() && (ticket>0 || (kind=="tool-result" && outcome=="error"))) {
                auto merged=e;
                mergeObservation(merged,{0,0,{},kind,item,bounded,ticket,action,outcome,metadata});
                if (merged!=e) {
                    t.events[last]=std::move(merged);
                    Commit(t,a,true);
                }
            }
            return;
        }
    }
    if (boundary && terminal(item) && t.events.removeIf(pending))
        for (qsizetype i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
    if (t.events.isEmpty()) t.info.root={a.sessionId,a.parentThreadId,a.parentTurnId,{}};
    // A receipt may have survived without its start. Place just that orphan
    // after the newly recovered native item. Already paired (possibly
    // overlapping) calls and the other actors keep their relative order.
    const auto orphan=kind=="tool-start" ? positions.value({a.taskId,{"tool-result",item}},-1) : -1;
    positions.insert(current,t.events.size());
    t.events << AgentTraceEvent{t.events.size() + 1, now, a.taskId, kind, item, bounded,ticket,action,outcome,metadata};
    if (orphan>=0) {
        t.events.move(orphan,t.events.size()-1);
        for (auto i=orphan; i<t.events.size(); ++i) t.events[i].sequence=i+1;
    }
    Commit(t,a,boundary || orphan>=0);
}

void AgentHistoryStore::Commit(Turn& t, const AgentTraceRef& changed, bool reindex) {
    const auto& ref=t.info.root;
    const auto started=t.events.first().observedMs;
    // Child-only associations and unresolved submissions can be queried by
    // identity, but must not displace the adapter's earlier-page cursor.
    const bool visible=t.indexed || t.hasHeader ||
        (changed.taskId.isEmpty() && t.events.last().kind!="receipt" && !pending(t.events.last()));
    if (visible && (!t.indexed || started!=t.info.startedMs)) {
        auto& index=threadTurns_[ref.sessionId][ref.parentThreadId];
        if (t.indexed) index.remove({t.info.startedMs,ref.parentTurnId});
        index.insert({started,ref.parentTurnId},Key(ref));
        t.indexed=true;
        orderedTurns_.remove(ref.sessionId);
    }
    t.info.startedMs=started;
    if (reindex) t.positions.clear();
    Notify(changed);
}

void AgentHistoryStore::Notify(const AgentTraceRef& changed) const {
    for (auto token : observers_.keys())
        if (auto cb = observers_.value(token)) cb(changed);
}

std::optional<AgentTraceTurn> AgentHistoryStore::FindTurn(const AgentTraceRef& ref) const {
    if (ref.sessionId.isEmpty() || ref.parentThreadId.isEmpty() || ref.parentTurnId.isEmpty()) return std::nullopt;
    const auto* found=Find(ref);
    if (!found) return std::nullopt;
    return found->info;
}

QStringList AgentHistoryStore::PublicProgress(const AgentTraceRef& root, qint64 ticket) const {
    if (ticket<=0 || !root.taskId.isEmpty() || root.sessionId.isEmpty() ||
        root.parentThreadId.isEmpty() || root.parentTurnId.isEmpty()) return {};
    const auto* turn=Find(root);
    if (!turn || turn->assignment!=ticket || turn->info.root!=root) return {};
    QStringList notes;
    for (const auto& event : turn->events) {
        if (!event.taskId.isEmpty() || event.kind!="progress") continue;
        auto note=event.text.trimmed().left(600);
        if (!note.isEmpty() && note.back().isHighSurrogate()) note.chop(1);
        if (note.isEmpty() || notes.contains(note)) continue;
        if (notes.size()==3) notes.removeFirst();
        notes.append(note);
    }
    return notes;
}

AgentTracePage AgentHistoryStore::TurnPage(const QString& session, const QString& thread,
                                           const QString& before, int limit) const {
    AgentTracePage page;
    const auto owner=threadTurns_.constFind(session);
    if (owner==threadTurns_.cend() || thread.isEmpty() || limit<=0) return page;
    const auto index=owner->constFind(thread);
    if (index==owner->cend()) return page;
    auto cursor=index->cend();
    if (!before.isEmpty()) {
        const auto anchor=FindTurn({session,thread,before,{}});
        if (!anchor) return page;
        cursor=index->constFind({anchor->startedMs,before});
        if (cursor==index->cend()) return page;
    }
    while (cursor!=index->cbegin() && page.turns.size()<limit) {
        --cursor;
        page.turns.append(turns_.constFind(cursor.value())->info);
    }
    page.hasEarlier=cursor!=index->cbegin();
    std::reverse(page.turns.begin(),page.turns.end());
    return page;
}

QList<AgentTraceTurn> AgentHistoryStore::Turns(const QString& session) const {
    const auto cached = orderedTurns_.constFind(session);
    if (cached != orderedTurns_.cend()) return *cached;
    const auto threads = threadTurns_.constFind(session);
    if (threads == threadTurns_.cend()) return {};
    QList<AgentTraceTurn> result;
    for (const auto& index : *threads)
        for (const auto& id : index) result.append(turns_.constFind(id)->info);
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
        if (a.startedMs != b.startedMs) return a.startedMs < b.startedMs;
        if (a.root.parentTurnId != b.root.parentTurnId) return a.root.parentTurnId < b.root.parentTurnId;
        return a.root.parentThreadId < b.root.parentThreadId;
    });
    orderedTurns_.insert(session, result);
    return result;
}

QList<AgentTraceEvent> AgentHistoryStore::Timeline(const AgentTraceRef& a, qint64 through) const {
    QList<AgentTraceEvent> result;
    const auto* turn = Find(a);
    if (!turn) return result;
    // Projections use contiguous one-based sequences. Only the last
    // update of each summary at the requested cutoff belongs in the projection.
    QSet<QString> summaries;
    const auto& events = turn->events;
    auto end = through < 0 ? events.size() : std::min<qint64>(events.size(), through);
    while (end > 0) {
        const auto& e = events.at(--end);
        if (e.taskId != a.taskId) continue;
        if (e.kind == "summary" || e.kind == "summary-delta") {
            if (summaries.contains(e.itemId)) continue;
            summaries.insert(e.itemId);
            result.append(e);
            result.last().kind = "summary";
        } else {
            result.append(e);
        }
    }
    std::reverse(result.begin(), result.end());
    return result;
}

QList<AgentTraceNode> AgentHistoryStore::Agents(const AgentTraceRef& a, qint64 through) const {
    QList<AgentTraceNode> nodes;
    const auto* it=Find(a);
    if (!it) return nodes;
    nodes << AgentTraceNode{{}, QStringLiteral("主 Agent"), {}, {}};
    QHash<QString, qsizetype> actorIndex{{QString{}, 0}};
    for (const auto& e : it->events) {
        if (through >= 0 && e.sequence > through) break;
        if (e.kind == "created" && !actorIndex.contains(e.taskId)) {
            actorIndex.insert(e.taskId, nodes.size());
            nodes << AgentTraceNode{e.taskId, e.text, "queued", {}};
        }
        const auto index = actorIndex.value(e.taskId, -1);
        if (index < 0) continue;
        auto& node = nodes[index];
        if (e.kind == "state") {
            node.status = e.itemId;
            node.activity = e.text == e.itemId ? QString{} : e.text;
        } else if (!terminal(node.status) && node.status!="cancelled" &&
                   node.status!="unknown" && node.status!="disconnected") {
            // Child receipts and late tool events still belong on the timeline.
            // They cannot stand in for the owning turn's failure or pending state.
            node.activity = e.text;
        }
    }
    return nodes;
}

quint64 AgentHistoryStore::SubscribeTrace(std::function<void(const AgentTraceRef&)> cb) {
    if (!cb) return 0;
    observers_.insert(++nextObserver_, std::move(cb));
    return nextObserver_;
}

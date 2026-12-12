#include "AgentHistoryStore.h"
#include "AgentStateFile.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDirIterator>
#include "RolloutHistory.h"
#include <QDir>
#include <QJsonArray>
#include <algorithm>

namespace {
QString key(const AgentTraceRef& a) {
    const auto bytes =
        QJsonDocument(QJsonArray{a.sessionId, a.parentThreadId, a.parentTurnId}).toJson(QJsonDocument::Compact);
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}
QJsonObject pack(const AgentTraceEvent& e) {
    QJsonObject row{{"seq", e.sequence}, {"ms", e.observedMs}, {"actor", e.taskId},
            {"kind", e.kind},    {"item", e.itemId},   {"text", e.text}, {"ticket",e.ticket}, {"action",e.action}, {"outcome",e.outcome}};
    if (!e.toolTarget.isEmpty()) row["toolTarget"]=e.toolTarget;
    return row;
}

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

bool AgentHistoryStore::OpenHistory(const QString& path) {
    const QDir dir(path);
    if (!dir.mkpath(".")) return false;
    historyDirectory_ = path;
    turns_.clear();
    for (const auto& file : dir.entryList({"*.json"}, QDir::Files)) {
        QJsonObject o;
        QString error;
        if (!AgentApp::StateFile::Load(dir.filePath(file), o, error)) {
            qCritical().noquote() << error;
            return false;
        }
        Turn t;
        t.info.root = {o["session"].toString(), o["thread"].toString(), o["turn"].toString(), {}};
        const auto id = key(t.info.root);
        if (file != id + ".json" || !o["events"].isArray()) return false;
        for (const auto value : o["events"].toArray()) {
            const auto r = value.toObject();
            AgentTraceEvent e{r["seq"].toInteger(), r["ms"].toInteger(),  r["actor"].toString(),
                              r["kind"].toString(), r["item"].toString(), r["text"].toString(),
                              r["ticket"].toInteger(),r["action"].toString(),r["outcome"].toString(),r["toolTarget"].toObject()};
            if (e.sequence != t.events.size() + 1 || e.kind.isEmpty() || e.itemId.isEmpty()) return false;
            t.events << e;
        }
        if (t.events.isEmpty()) return false;
        t.info.startedMs = t.events.first().observedMs;
        turns_.insert(id, std::move(t));
    }
    // Also recover turns whose last notification was lost, even before reconnect.
    QHash<QString,QString> incomplete;
    for (const auto& t : std::as_const(turns_)) {
        const auto state=std::find_if(t.events.crbegin(),t.events.crend(),[](const auto& e) {
            return e.taskId.isEmpty() && e.kind=="state";
        });
        if ((state!=t.events.crend() && (pending(*state) || state->itemId=="running")) ||
            std::all_of(t.events.cbegin(),t.events.cend(),[](const auto& e){return e.kind=="answer" || e.kind=="progress";}))
            incomplete.insert(t.info.root.parentThreadId,t.info.root.sessionId);
    }
    QDirIterator it(dir.absoluteFilePath("../codex/sessions"), {"rollout-*.jsonl"}, QDir::Files, QDirIterator::Subdirectories);
    while (!incomplete.isEmpty() && it.hasNext()) {
        const auto path = it.next();
        const auto thread = it.fileInfo().completeBaseName().right(36);
        if (incomplete.contains(thread))
            RestoreRollout(incomplete.take(thread),thread,path);
    }
    return true;
}

QSet<QString> AgentHistoryStore::RestoreRollout(const QString& session,const QString& thread,const QString& path) {
    QSet<QString> restored;
    const auto history = ReadRolloutHistory(session,thread,path);
    for (auto it = history.cbegin(); it != history.cend(); ++it) {
        const AgentTraceRef ref{session,thread,it.key(),{}};
        const auto id = key(ref);
        Turn t{{ref,it->first().observedMs},*it};
        const auto previous = turns_.value(id);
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
        if (finishedHere) {
            t=previous;
            for (const auto& row : it.value()) {
                // task_complete also closes failed native turns. Never let this
                // generic boundary overwrite the live failure or interruption.
                if (row.kind=="state" && row.itemId!="running") continue;
                auto match=std::find_if(t.events.begin(),t.events.end(),[&](const auto& e) {
                    return e.taskId.isEmpty() && e.kind==row.kind &&
                           (e.itemId==row.itemId || (!row.kind.startsWith("tool-") &&
                            row.itemId.startsWith("rollout-") && e.text==row.text));
                });
                if (match==t.events.end()) t.events.append(row);
                else mergeTicket(*match,row);
            }
            if (t.events==recorded) { restored.insert(it.key()); continue; }
        } else for (const auto& e : recorded) {
            // A late disconnect can be timestamped after the native terminal.
            // It is only a placeholder until that terminal is known.
            if (pending(e)) continue;
            if (!e.taskId.isEmpty()) { t.events.append(e); continue; }
            auto match=std::find_if(t.events.begin(),t.events.end(),[&](const auto& row) {
                if (!row.taskId.isEmpty()) return false;
                if (row.kind == e.kind && row.itemId == e.itemId) return true;
                if (e.kind.startsWith("tool-")) return false;
                if ((e.kind=="answer" || e.kind=="progress") && (row.kind=="answer" || row.kind=="progress"))
                    return row.text == e.text;
                return row.kind == e.kind && row.text == e.text;
            });
            if (match==t.events.end()) t.events.append(e);
            else mergeTicket(*match,e);
        }
        std::stable_sort(t.events.begin(),t.events.end(),[](const auto& a,const auto& b){return a.observedMs<b.observedMs;});
        for (int i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
        if (t.events != previous.events && !Commit(id,t,ref)) continue;
        restored.insert(it.key());
    }
    return restored;
}

void AgentHistoryStore::Observe(const AgentTraceRef& a, const QString& kind, const QString& item, const QString& text, qint64 ticket, const QString& action, const QString& outcome, qint64 eventMs, const QJsonObject& toolTarget) {
    if (historyDirectory_.isEmpty() || a.sessionId.isEmpty() || a.parentThreadId.isEmpty() ||
        a.parentTurnId.isEmpty() || kind.isEmpty() || item.isEmpty())
        return;
    const auto id = key(a);
    auto t = turns_.value(id);
    auto metadata = toolTarget;
    QString tool;
    if (kind == "tool-result" && text.size() > TraceTextLimit) {
        const auto start = std::find_if(t.events.crbegin(), t.events.crend(), [&](const auto& e) {
            return e.taskId == a.taskId && e.itemId == item && e.kind == "tool-start";
        });
        if (start != t.events.crend()) tool = start->text;
    }
    const QString bounded = BoundedTraceText(kind, text, metadata, tool);
    if (a.taskId.isEmpty() && kind=="state") {
        // A thread snapshot can correct a generic task_complete. Keep one
        // terminal per turn and do not replace a detailed live error by "failed".
        const auto last=std::find_if(t.events.rbegin(),t.events.rend(),[](const auto& e) {
            return e.taskId.isEmpty() && e.kind=="state";
        });
        if (last!=t.events.rend() && terminal(last->itemId)) {
            if (!terminal(item) || (last->itemId==item && (last->text!=item || bounded==item))) return;
            last->itemId=item;
            last->text=bounded;
            Commit(id,t,a);
            return;
        }
        if (terminal(item) && t.events.removeIf(pending))
            for (qsizetype i=0; i<t.events.size(); ++i) t.events[i].sequence=i+1;
    }
    // Completed items are authoritative, even if a final summary corrects a longer streamed draft.
    for (auto it = t.events.crbegin(); it != t.events.crend(); ++it) {
        if (it->taskId != a.taskId) continue;
        if (kind == "state" && it->kind == "state") {
            if (it->itemId == item) return;
            break;
        }
        if (it->itemId != item) continue;
        if (kind == "summary-delta" && it->kind == "summary") return;
        if (it->kind != kind) continue;
        if (kind != "summary-delta" || it->text.startsWith(bounded)) return;
        break;
    }
    const auto now = eventMs<0 ? QDateTime::currentMSecsSinceEpoch() : eventMs;
    if (t.events.isEmpty()) t.info = {{a.sessionId, a.parentThreadId, a.parentTurnId, {}}, now};
    t.events << AgentTraceEvent{t.events.size() + 1, now, a.taskId, kind, item, bounded,ticket,action,outcome,metadata};
    Commit(id,t,a);
}

bool AgentHistoryStore::Commit(const QString& id,const Turn& t,const AgentTraceRef& changed) {
    const auto a=t.info.root;
    QJsonArray rows;
    for (const auto& e : t.events)
        rows.append(pack(e));
    QString error;
    if (!AgentApp::StateFile::Save(
            QDir(historyDirectory_).filePath(id + ".json"),
            {{"session", a.sessionId}, {"thread", a.parentThreadId}, {"turn", a.parentTurnId}, {"events", rows}},
            error)) {
        qCritical().noquote() << error;
        return false;
    }
    turns_.insert(id, t);
    for (auto token : observers_.keys())
        if (auto cb = observers_.value(token)) cb(changed);
    return true;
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
    const auto it = turns_.constFind(key(a));
    if (it != turns_.cend())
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
    const auto it = turns_.constFind(key(a));
    if (it == turns_.cend()) return nodes;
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

#include "AgentRunModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "IToolRunModule.h"
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QSet>
#include <algorithm>

namespace {
bool active(const QString& status) {
    return status == "queued" || status == "starting" || status == "running" || status == "waiting_approval" || status == "stopping";
}

bool terminal(const QString& status) {
    return status == "completed" || status == "failed" || status == "cancelled" || status == "interrupted";
}

AgentRunRecord newRun(const AgentTaskRecord& task) {
    AgentRunRecord r;
    r.id = "run-" + task.id;
    r.taskId = task.id;
    r.sessionId = task.sessionId;
    r.parentThreadId = task.parentThreadId;
    r.status = "queued";
    r.activity = QStringLiteral("等待项目调度");
    r.startedMs = QDateTime::currentMSecsSinceEpoch();
    return r;
}
}

bool AgentRunModule::Initialize(AgentApp::AgentModuleApi* api) {
    tools_=api->GetAgentModule<IToolRunModule>("ToolRunModule");
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, tasks_, AgentTaskModule)) return false;
    // The task ledger must be loaded before reconciling an interrupted dispatch.
    return GSRegLaunchedCallback(tasks_, [this](AgentApp::AgentModuleApi*) { return Load(); });
}

bool AgentRunModule::Launch(AgentApp::AgentModuleApi*) { return true; }

QList<AgentTraceEvent> AgentRunModule::Timeline(const AgentTraceRef& actor, qint64 through) const {
    auto events=AgentHistoryStore::Timeline(actor,through);
    if (!tools_) return events;
    QHash<QString,qsizetype> starts;
    for (qsizetype i=0; i<events.size(); ++i) {
        // Native executions are owned by the command ledger. Their original
        // command may not have a display-safe target; no MCP lookup can fill it.
        if (events[i].kind=="tool-start" && events[i].toolTarget.isEmpty() &&
            events[i].text!="commandExecution" && events[i].text!="fileChange")
            starts.insert(events[i].itemId,i);
    }
    if (starts.isEmpty()) return events;
    const auto run=records_.value("run-"+actor.taskId);
    const auto thread=actor.taskId.isEmpty() ? actor.parentThreadId : run.threadId;
    const auto turn=actor.taskId.isEmpty() ? actor.parentTurnId : run.turnId;
    for (const auto& record : tools_->DisplayRecords(actor.sessionId)) {
        const auto& call=record.call;
        if (call.threadId!=thread || call.turnId!=turn) continue;
        const auto it=starts.constFind(call.callId);
        if (it!=starts.cend() && events[*it].text==call.name)
            events[*it].toolTarget=AgentToolTarget(call.arguments);
    }
    return events;
}

bool AgentRunModule::Load() {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("agent-runs"));
    directory_ = dir.absolutePath();
    if (!dir.mkpath(".")) return false;
    if (!OpenHistory(QDir(projects_->DataDirectory()).filePath("agent-history"))) return false;
    QSet<QString> threads;
    for (const auto& session : tasks_->SessionIds()) {
        for (const auto& task : tasks_->Records(session)) {
            AgentRunRecord r = newRun(task);
            QJsonObject obj;
            QString error;
            if (!AgentApp::StateFile::Load(dir.filePath(r.id + ".json"), obj, error)) {
                qCritical().noquote() << error;
                return false;
            }
            // A crash between saving the task and creating the first run leaves only the task file.
            if (!obj.isEmpty()) {
                r.threadId = obj["thread"].toString();
                r.turnId = obj["turn"].toString();
                r.status = obj["status"].toString();
                r.activity = obj["activity"].toString();
                r.result = obj["result"].toString();
                r.receipt = obj["receipt"].toObject();
                r.startedMs = obj["startedMs"].toInteger();
                r.updatedMs = obj["updatedMs"].toInteger();
                if (obj["id"] != r.id || obj["task"] != r.taskId || obj["session"] != session ||
                    obj["parentThread"] != r.parentThreadId || (!active(r.status) && !terminal(r.status)) ||
                    (obj.contains("receipt") && !obj["receipt"].isObject()) ||
                    (!r.threadId.isEmpty() && (threads.contains(r.threadId) || r.threadId == r.parentThreadId)) ||
                    (!r.turnId.isEmpty() && r.threadId.isEmpty())) {
                    qCritical() << "Invalid agent run record" << r.id;
                    return false;
                }
                if (!r.threadId.isEmpty()) threads.insert(r.threadId);
            }
            // A saved queue record predates the durable starting marker and thread/start.
            if (terminal(r.status) || (!obj.isEmpty() && r.AwaitingLaunch())) {
                records_.insert(r.id, r);
                sessionRuns_[session].append(r.id);
                orderedRuns_.remove(session);
                RecordHistory(r, task);
                continue;
            }
            r.status = "interrupted";
            r.result = obj.isEmpty() ? QStringLiteral("客户端在任务登记后关闭，子 Agent 尚未启动。")
                                     : QStringLiteral("客户端连接已关闭，无法确认子 Agent 的最终结果。");
            r.activity.clear();
            if (!Store(r, error)) { qCritical().noquote() << error; return false; }
        }
    }
    return true;
}

bool AgentRunModule::Store(AgentRunRecord r, QString& error) {
    r.updatedMs = QDateTime::currentMSecsSinceEpoch();
    const QJsonObject obj{{"id", r.id}, {"task", r.taskId}, {"session", r.sessionId},
                          {"parentThread", r.parentThreadId}, {"thread", r.threadId}, {"turn", r.turnId},
                          {"status", r.status}, {"activity", r.activity}, {"result", r.result},
                          {"startedMs", r.startedMs}, {"updatedMs", r.updatedMs}, {"receipt", r.receipt}};
    if (!AgentApp::StateFile::Save(QDir(directory_).filePath(r.id + ".json"), obj, error)) return false;
    if (!records_.contains(r.id)) sessionRuns_[r.sessionId].append(r.id);
    records_.insert(r.id, r);
    orderedRuns_.remove(r.sessionId);
    for (const auto& task : tasks_->Records(r.sessionId)) if (task.id == r.taskId) {
        RecordHistory(r, task);
        break;
    }
    for (const auto token : listeners_.keys()) {
        const auto callback = listeners_.value(token);
        if (callback) callback(r.sessionId);
    }
    return true;
}

void AgentRunModule::RecordHistory(const AgentRunRecord& r, const AgentTaskRecord& task) {
    const AgentTraceRef ref{r.sessionId, task.parentThreadId, task.parentTurnId, task.id};
    Observe(ref, "created", "task", task.spec.title);
    Observe(ref, "state", r.status, r.activity.isEmpty() ? r.result : r.activity);
    if (terminal(r.status))
        Observe({r.sessionId, task.parentThreadId, task.parentTurnId, {}}, "receipt", task.id,
                task.spec.title + " · " + r.status);
}

bool AgentRunModule::Begin(const AgentTaskRecord& task, AgentRunRecord& run, QString& error) {
    const auto tasks = tasks_->Records(task.sessionId);
    const auto match = std::find_if(tasks.cbegin(), tasks.cend(), [&](const auto& item) { return item.id == task.id; });
    if (match == tasks.cend() || match->parentThreadId != task.parentThreadId ||
        match->parentTurnId != task.parentTurnId || match->callId != task.callId ||
        match->spec != task.spec || match->cwd != task.cwd) {
        error = QStringLiteral("子 Agent 执行找不到对应会话的原始任务。");
        return false;
    }
    auto r = newRun(*match);
    if (!records_.contains(r.id) && !Store(r, error)) return false;
    run = records_.value(r.id);
    return true;
}

bool AgentRunModule::Update(const QString& id, const QString& thread, const QString& turn,
                            const QString& status, const QString& activity, QString& error) {
    auto it = records_.constFind(id);
    if (it == records_.cend() || !active(it->status) || !active(status) ||
        (status == "queued" && (!it->AwaitingLaunch() || !thread.isEmpty() || !turn.isEmpty())) ||
        (status == "starting" && it->status != "starting" && it->status != "queued") ||
        (it->status == "stopping" && status != "stopping")) {
        error = QStringLiteral("子 Agent 执行已结束或状态过期。");
        return false;
    }
    auto r = *it;
    if ((!thread.isEmpty() && (thread == r.parentThreadId || (!r.threadId.isEmpty() && thread != r.threadId))) ||
        (!turn.isEmpty() && !r.turnId.isEmpty() && r.turnId != turn) ||
        (!turn.isEmpty() && thread.isEmpty() && r.threadId.isEmpty())) {
        error = QStringLiteral("子 Agent 的 thread 或 turn 与已登记的执行不符。");
        return false;
    }
    if (!thread.isEmpty() && r.threadId.isEmpty()) {
        for (const auto& other : records_) {
            if (other.threadId == thread) { error = QStringLiteral("该 thread 已经绑定其他任务。"); return false; }
        }
        r.threadId = thread;
    }
    if (!turn.isEmpty()) r.turnId = turn;
    if (it->threadId == r.threadId && it->turnId == r.turnId && r.status == status && r.activity == activity) return true;
    r.status = status;
    r.activity = activity;
    return Store(r, error);
}

bool AgentRunModule::StopFailed(const QString& id, const QString& activity, QString& error) {
    auto it = records_.constFind(id);
    if (it == records_.cend() || it->status != "stopping") {
        error = QStringLiteral("该子 Agent 当前没有等待确认的停止请求。");
        return false;
    }
    auto r = *it;
    r.status = "running";
    r.activity = activity;
    return Store(r, error);
}

bool AgentRunModule::Finish(const QString& id, const QString& status, const QString& result, QString& error,
                            const QJsonObject& receipt) {
    auto it = records_.constFind(id);
    if (it == records_.cend() || !terminal(status)) {
        error = QStringLiteral("子 Agent 执行不存在或结束状态无效。");
        return false;
    }
    if (terminal(it->status)) {
        if (it->status == status && it->result == result && it->receipt == receipt) return true;
        error = QStringLiteral("子 Agent 已经结束，不能覆盖原结果。");
        return false;
    }
    auto r = *it;
    r.status = status;
    r.result = result;
    r.receipt = receipt;
    r.activity.clear();
    return Store(r, error);
}

QList<AgentRunRecord> AgentRunModule::Records(const QString& sessionId) const {
    const auto cached = orderedRuns_.constFind(sessionId);
    if (cached != orderedRuns_.cend()) return *cached;
    const auto ids = sessionRuns_.constFind(sessionId);
    if (ids == sessionRuns_.cend()) return {};
    QList<AgentRunRecord> rows;
    rows.reserve(ids->size());
    for (const auto& id : *ids) rows.append(records_.value(id));
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.startedMs < b.startedMs || (a.startedMs == b.startedMs && a.id < b.id);
    });
    orderedRuns_.insert(sessionId, rows);
    return rows;
}

quint64 AgentRunModule::Subscribe(std::function<void(const QString&)> listener) {
    if (!listener) return 0;
    listeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void AgentRunModule::Release(AgentApp::AgentModuleApi*) noexcept {
    // Join before unloading the plugin, including partial initialization.
    if (!CloseHistory()) qCritical("Not all execution history could be saved");
    listeners_.clear();
    sessionRuns_.clear();
    orderedRuns_.clear();
    records_.clear();
    tasks_ = nullptr;
    tools_ = nullptr;
    projects_ = nullptr;
}

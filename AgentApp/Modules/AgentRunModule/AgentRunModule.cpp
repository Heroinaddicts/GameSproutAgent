#include "IProjectExecutionModule.h"
#include "AgentRunModule.h"
#include "AgentStateFile.h"
#include "IProjectModule.h"
#include "../Shared/AgentRecordLoader.h"
#include <QDateTime>
#include <QDir>
#include <QSet>
#include <algorithm>
#include <utility>

namespace {
bool active(const QString& status) {
    return status == "queued" || status == "starting" || status == "running" || status == "waiting_approval" || status == "stopping";
}

bool terminal(const QString& status) {
    return status == "completed" || status == "failed" || status == "cancelled" || status == "interrupted";
}

// A delegated task returns a bounded receipt to its parent. This is the
// idempotent reply. Its full, live presentation is not a second durable result.
bool boundReceipt(const QJsonObject& receipt, const QString& task, const QString& status) {
    return receipt["task_id"]==task && receipt["status"]==status && receipt["message"].isString() &&
           (!receipt.contains("agent_answer") || (receipt["agent_answer"].isString() &&
             receipt["answer_truncated"].isBool() && receipt["evidence"].isArray()));
}

QString receiptSummary(const QJsonObject& receipt) {
    QStringList lines;
    const auto answer=receipt["agent_answer"].toString();
    if (!answer.isEmpty()) lines << answer;
    if (receipt["answer_truncated"].toBool()) lines << QStringLiteral("（子任务回执仅保留了部分回复）");
    const auto message=receipt["message"].toString();
    if (!message.isEmpty()) lines << message;
    for (const auto& value : receipt["evidence"].toArray()) {
        const auto row=value.toObject();
        lines << QStringLiteral("%1 · %2 · %3").arg(row["tool"].toString(),row["status"].toString(),
            row["path"].toString(row["command"].toString()));
        if (!row["excerpt"].toString().isEmpty()) lines << row["excerpt"].toString();
    }
    return lines.join('\n');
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
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, tasks_, AgentTaskModule)) return false;
    // The task ledger must be loaded before reconciling an interrupted dispatch.
    return GSRegLaunchedCallback(tasks_, [this](AgentApp::AgentModuleApi*) { return Load(); });
}

bool AgentRunModule::Launch(AgentApp::AgentModuleApi*) { return true; }

void AgentRunModule::LaunchFinished(AgentApp::AgentModuleApi* api) {
    // The scheduler owns outstanding submissions. A missing native page
    // supplies neither a terminal result nor permission to dispatch again.
    const auto* execution=api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    if (!execution) return;
    for (const auto& work : execution->Work({})) {
        if (work.phase!="recovering" || work.ephemeral || work.owner!=work.actor || work.turnId.isEmpty()) continue;
        Observe({work.owner,work.threadId,work.turnId,{}},"state","unknown",
                QStringLiteral("上次执行的结果尚未核对。"),0,{},{},0);
    }
}

bool AgentRunModule::Load() {
    const QDir dir(QDir(projects_->DataDirectory()).filePath("agent-runs"));
    directory_ = dir.absolutePath();
    if (!HistoryFiles::prepare(dir)) return false;

    // Inspect every filename and claimed owner before restoring any missing
    // run. A renamed or orphaned record is not evidence of an unstarted task.
    QHash<QString, AgentTaskRecord> tasks;
    QStringList taskOrder;
    for (const auto& session : tasks_->SessionIds()) {
        for (const auto& task : tasks_->Records(session)) {
            const auto id = "run-" + task.id;
            tasks.insert(id, task);
            taskOrder.append(id);
        }
    }
    QHash<QString, AgentRunRecord> restored;
    QHash<QString, int> threads;
    const auto files = dir.entryInfoList({"*.json"}, HistoryFiles::entries);
    const auto open = [](const QFileInfo& file, QFile& input) {
        return HistoryFiles::regular(file) && input.open(QIODevice::ReadOnly);
    };
    AgentRecordLoader::forEach(files, open, [&](const QFileInfo& file, const AgentRecordLoader::Record& record) {
        const auto id = file.completeBaseName();
        const auto task = tasks.constFind(id);
        const auto& obj = record.object;
        AgentRunRecord r;
        r.id = obj["id"].toString();
        r.taskId = obj["task"].toString();
        r.sessionId = obj["session"].toString();
        r.parentThreadId = obj["parentThread"].toString();
        r.threadId = obj["thread"].toString();
        r.turnId = obj["turn"].toString();
        r.status = obj["status"].toString();
        r.activity = obj["activity"].toString();
        r.receipt = obj["receipt"].toObject();
        const bool bound=boundReceipt(r.receipt,r.taskId,r.status);
        r.result = bound ? receiptSummary(r.receipt) : obj["result"].toString();
        r.startedMs = obj["startedMs"].toInteger();
        r.updatedMs = obj["updatedMs"].toInteger();
        if (record.error != QFileDevice::NoError || obj["version"] != 1 || task == tasks.cend() ||
            file.fileName() != r.id + ".json" || r.taskId != task->id || r.sessionId != task->sessionId ||
            r.parentThreadId != task->parentThreadId || (!active(r.status) && !terminal(r.status)) ||
            !obj["thread"].isString() || !obj["turn"].isString() || !obj["activity"].isString() ||
            !obj["receipt"].isObject() || r.startedMs <= 0 || r.updatedMs <= 0 ||
            (bound ? obj.contains("result") : !obj["result"].isString()) ||
            (!bound && (r.receipt.contains("task_id") || r.receipt.contains("agent_answer"))) ||
            r.threadId == r.parentThreadId || (!r.turnId.isEmpty() && r.threadId.isEmpty()) ||
            // Finish is the only transition that attaches a result or receipt.
            // A contradictory active record must never be rewritten as interrupted.
            (active(r.status) && (!r.result.isEmpty() || !r.receipt.isEmpty())) ||
            (terminal(r.status) && !r.activity.isEmpty()) ||
            (r.status == "queued" && !r.AwaitingLaunch())) {
            runIssues_.add(id, "run-");
            runIssues_.blocked.insert(r.id.toLower());
            runIssues_.blocked.insert("run-" + r.taskId.toLower());
            return;
        }
        if (!r.threadId.isEmpty()) ++threads[r.threadId];
        restored.insert(id, r);
    });

    // Reconstruct sibling nodes in task creation order, independent of hash seed.
    for (const auto& id : std::as_const(taskOrder)) {
        const auto task = tasks.constFind(id);
        const bool found = restored.contains(id);
        if (!found && runIssues_.blocked.contains(id)) continue;
        auto r = found ? restored.value(id) : newRun(*task);
        if (threads.value(r.threadId) > 1) {
            runIssues_.add(id, "run-");
            continue;
        }
        // An invalid alias cannot suppress a valid, independently matched record.
        runIssues_.blocked.remove(id);
        if (found && (terminal(r.status) || r.AwaitingLaunch())) {
            records_.insert(id, r);
            sessionRuns_[r.sessionId].append(id);
            orderedRuns_.remove(r.sessionId);
            RecordHistory(r, *task, true);
            continue;
        }
        r.status = "interrupted";
        r.result = found ? QStringLiteral("客户端连接已关闭，无法确认子 Agent 的最终结果。")
                         : QStringLiteral("客户端在任务登记后关闭，子 Agent 尚未启动。");
        r.activity.clear();
        QString error;
        if (!Store(r, error, found)) {
            if (!HistoryFiles::prepare(dir)) return false;
            runIssues_.add(id, "run-");
        }
    }
    return true;
}

QStringList AgentRunModule::TaskRecoveryWarnings() const {
    QStringList result;
    if (runIssues_.count)
        result << QStringLiteral("已隔离 %1 条异常的子 Agent 运行记录（%2），请检查原文件并在修复后重启。")
                      .arg(runIssues_.count).arg(runIssues_.location("agent-runs"));
    return result;
}

bool AgentRunModule::Store(AgentRunRecord r, QString& error, bool restoring) {
    const QFileInfo target(QDir(directory_), r.id + ".json");
    if (runIssues_.blocked.contains(r.id) || ProjectFileAccess::isLink(target) ||
        ProjectFileAccess::isLink(QFileInfo(directory_)) ||
        (!restoring && !records_.contains(r.id) && target.exists())) {
        error = QStringLiteral("子 Agent 运行记录异常，已保留原文件。请修复历史记录后重启。");
        return false;
    }
    r.updatedMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject obj{{"id", r.id}, {"task", r.taskId}, {"session", r.sessionId},
                          {"parentThread", r.parentThreadId}, {"thread", r.threadId}, {"turn", r.turnId},
                          {"status", r.status}, {"activity", r.activity},
                          {"startedMs", r.startedMs}, {"updatedMs", r.updatedMs}, {"receipt", r.receipt}};
    if (!boundReceipt(r.receipt,r.taskId,r.status)) obj["result"]=r.result;
    if (!AgentApp::StateFile::Save(target.filePath(), obj, error)) return false;
    const bool first = !records_.contains(r.id);
    if (first) sessionRuns_[r.sessionId].append(r.id);
    records_.insert(r.id, r);
    orderedRuns_.remove(r.sessionId);
    for (const auto& task : tasks_->Records(r.sessionId)) if (task.id == r.taskId) {
        RecordHistory(r, task, first);
        break;
    }
    for (const auto token : listeners_.keys()) {
        const auto callback = listeners_.value(token);
        if (callback) callback(r.sessionId);
    }
    return true;
}

void AgentRunModule::RecordHistory(const AgentRunRecord& r, const AgentTaskRecord& task, bool first) {
    const AgentTraceRef ref{r.sessionId, task.parentThreadId, task.parentTurnId, task.id};
    if (first) Observe(ref, "created", "task", task.spec.title,0,{},{},task.createdMs);
    Observe(ref, "state", r.status, r.activity.isEmpty() ? r.result : r.activity,0,{},{},r.updatedMs);
    if (terminal(r.status))
        Observe({r.sessionId, task.parentThreadId, task.parentTurnId, {}}, "receipt", task.id,
                task.spec.title + " · " + r.status,0,{},{},r.updatedMs);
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
    const bool bound=boundReceipt(receipt,it->taskId,status);
    if (!bound && (receipt.contains("task_id") || receipt.contains("agent_answer"))) {
        error = QStringLiteral("子任务回执的任务身份、结束状态或内容无效。");
        return false;
    }
    if (terminal(it->status)) {
        if (it->status == status && it->receipt == receipt && (bound || it->result == result)) return true;
        error = QStringLiteral("子 Agent 已经结束，不能覆盖原结果。");
        return false;
    }
    auto r = *it;
    r.status = status;
    r.result = result;
    r.receipt = receipt;
    r.activity.clear();
    const auto tokens = terminalListeners_.keys();
    if (!Store(r, error)) return false;
    if (!tokens.isEmpty()) {
        // Store assigns the durable timestamp. Keep this value stable even
        // when a listener starts a sibling or unsubscribes another listener.
        const auto saved = records_.value(r.id);
        for (const auto token : tokens) {
            const auto callback = terminalListeners_.value(token);
            if (callback) callback(saved);
        }
    }
    return true;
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

quint64 AgentRunModule::SubscribeTerminal(std::function<void(const AgentRunRecord&)> listener) {
    if (!listener) return 0;
    terminalListeners_.insert(++nextToken_, std::move(listener));
    return nextToken_;
}

void AgentRunModule::Release(AgentApp::AgentModuleApi*) noexcept {
    ResetHistory();
    listeners_.clear();
    terminalListeners_.clear();
    sessionRuns_.clear();
    orderedRuns_.clear();
    records_.clear();
    runIssues_ = {};
    tasks_ = nullptr;
    projects_ = nullptr;
}

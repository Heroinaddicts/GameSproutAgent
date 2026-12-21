#include "IAgentRunModule.h"
#include "../Modules/Shared/SessionActivity.h"
#include <QVariant>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QScopeGuard>
#include <algorithm>
#include <stdexcept>

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class AgentTaskStateView final : public AgentApp::IAgentView {
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    bool finished_ = false;

    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, tasks_, AgentTaskModule) && AgentGetModule(api, runs_, AgentRunModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void Release(AgentApp::AgentViewApi*) override {}

    void CheckActivity(const AgentTaskSpec& spec, bool first) {
        // Reuse the queued call ID across two other turns and the same parent thread across sessions.
        const auto other = [&](const QString& thread, const QString& turn) {
            ProjectToolCall owner{"queue-owner",thread,turn,"queued","/project","delegate_tasks",{}};
            AgentTaskRecord task;
            AgentRunRecord run;
            QString error;
            bool created = false;
            check(tasks_->Create(owner,spec,task,created,error) && created == first && runs_->Begin(task,run,error),
                  "Could not persist separate parent turn");
            return task.id;
        };
        const auto later = other("editor-thread","turn-2");
        const auto elsewhere = other("other-thread","turn-1");
        const auto capture = [&](const AgentTraceRef& ref) { return SessionActivity::capture(*tasks_,*runs_,ref); };
        const auto queue = capture({"queue-owner","editor-thread","turn-1",{}});
        check(queue.tasks.size() == 3 && queue.runs.size() == 3 &&
              queue.runFor(later).id.isEmpty() && queue.runFor(elsewhere).id.isEmpty(),
              "Sibling activity leaked across parent threads or turns");
        for (const auto& task : queue.tasks)
            check(queue.runFor(task.id).taskId == task.id, "Lost the run belonging to a sibling");
        const auto next = capture({"queue-owner","editor-thread","turn-2",{}});
        check(next.tasks.size() == 1 && next.tasks.first().id == later && next.runs.size() == 1 &&
              next.runFor(later).id == next.runs.first().id, "Next turn selected the wrong child");
        const auto editor = capture({"editor","editor-thread","turn-1",{}});
        check(editor.tasks.size() == 2 && editor.runs.size() == 2 &&
              editor.runFor(queue.tasks.first().id).id.isEmpty(), "Mixed activity between sessions");
        const auto selected = capture({"editor","editor-thread","turn-1",editor.tasks.first().id});
        check(selected.tasks.size() == 2 && selected.runs.size() == 2, "Selecting a child hid its siblings");
        for (const auto& run : editor.runs)
            check(selected.runFor(run.taskId).id == run.id, "Child turn displaced its parent turn");
        const auto incomplete = capture({"editor","editor-thread",{},{}});
        check(incomplete.tasks.isEmpty() && incomplete.runs.isEmpty(), "Missing parent turn exposed activity");
    }

    void CheckDamaged(const QString& pass, ProjectToolCall owner, const AgentTaskSpec& spec) {
        const bool seed = pass == "damage-seed";
        const auto* taskRecovery = dynamic_cast<IAgentTaskRecovery*>(tasks_);
        const auto* runRecovery = dynamic_cast<IAgentTaskRecovery*>(runs_);
        check(taskRecovery && runRecovery,"Missing task/run recovery interfaces");
        const auto taskWarnings = taskRecovery->TaskRecoveryWarnings();
        const auto runWarnings = runRecovery->TaskRecoveryWarnings();
        const auto warnings = (taskWarnings + runWarnings).join(' ');
        check(taskWarnings.isEmpty() == seed && runWarnings.isEmpty() == seed &&
              !warnings.contains("private-canary") && (seed || !warnings.trimmed().isEmpty()),
              "Missing recovery warning or disclosed private task content");
        const QDir profile(QCoreApplication::instance()->property("agentapp.dataDirectory").toString());
        const auto damage = [&](const QString& relative, bool torn, const QString& field) {
            QFile file(profile.filePath(relative + ".json"));
            check(file.open(QIODevice::ReadOnly),"Missing genuine task/run seed");
            auto row = QJsonDocument::fromJson(file.readAll()).object();
            file.close();
            check(row["session"] == owner.sessionId,"Wrong seed identity");
            if (field == "status") {
                check(row["status"] == "completed" && !row["result"].toString().isEmpty() &&
                      !row["receipt"].toObject().isEmpty(),"Incomplete terminal seed");
                row["status"] = "running";
            } else {
                row["session"] = "foreign";
                row[field] = "private-canary";
            }
            auto bytes = QJsonDocument(row).toJson(QJsonDocument::Compact);
            if (torn) bytes.chop(1);
            check(file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size()
                  && file.flush(),"Cannot inject damaged history");
        };
        for (const auto& slot : QStringList{"healthy","task-torn","task-mismatch","run-torn","run-mismatch",
                                            "run-running","later"}) {
            if (seed && slot == "later") continue;
            owner.callId = slot;
            QString error;
            AgentTaskRecord task;
            AgentRunRecord run;
            bool created = false;
            if (!seed && slot.startsWith("task-")) {
                check(!tasks_->Create(owner,spec,task,created,error) && !created && !error.isEmpty(),
                      "Damaged task was returned or overwritten");
                if (slot == "task-mismatch") {
                    auto alias = owner;
                    alias.sessionId = "foreign";
                    error.clear();
                    check(!tasks_->Create(alias,spec,task,created,error) && !created && !error.isEmpty(),
                          "Mismatched task was recreated under its forged identity");
                }
                continue;
            }
            const bool fresh = seed || (slot == "later" && pass == "damage-isolate");
            check(tasks_->Create(owner,spec,task,created,error) && created == fresh,
                  "Healthy task was lost or duplicated during recovery");
            if (!seed && slot.startsWith("run-")) {
                check(!runs_->Begin(task,run,error) && !error.isEmpty(),
                      "Damaged run was returned or made runnable");
                continue;
            }
            check(runs_->Begin(task,run,error),"Cannot access healthy run");
            if (fresh) {
                check(runs_->Update(run.id,"child-"+slot,"turn-"+slot,"running","Checking",error) &&
                      runs_->Finish(run.id,"completed",slot,error,{{"tool","read_file"},{"ok",true}}),
                      "Cannot persist healthy run");
                if (slot.startsWith("task-")) damage("agent-tasks/" + task.id,slot.endsWith("torn"),"goal");
                if (slot.startsWith("run-")) damage("agent-runs/" + run.id,slot.endsWith("torn"),
                                                    slot == "run-running" ? "status" : "result");
            } else {
                check(run.status == "completed" && run.result == slot && !run.AwaitingLaunch(),
                      "Healthy completed run was lost or replayed");
            }
        }
        if (!seed) {
            check(tasks_->Records("foreign").isEmpty() && runs_->Records("foreign").isEmpty() &&
                  tasks_->Records(owner.sessionId).size() == 5 && runs_->Records(owner.sessionId).size() == 2,
                  "Quarantined task or run leaked into active history");
        }

        // A late file may claim a missing run from the first batch. Only a
        // genuinely absent run may be reconstructed as interrupted.
        constexpr int count = 321;
        owner.sessionId = "batch";
        QString error;
        if (seed) {
            for (int i = 0; i < count; ++i) {
                owner.callId = QString::number(i);
                AgentTaskRecord task;
                bool created = false;
                check(tasks_->Create(owner,spec,task,created,error) && created,"Cannot seed recovery batches");
            }
        }
        auto rows = tasks_->Records(owner.sessionId);
        check(rows.size() == (seed ? count : count-1) &&
              std::is_sorted(rows.cbegin(),rows.cend(),[](const auto& a,const auto& b) {
                  return a.createdMs < b.createdMs || (a.createdMs == b.createdMs && a.id < b.id);
              }),"Lost or reordered tasks across recovery batches");
        std::sort(rows.begin(),rows.end(),[](const auto& a,const auto& b) { return a.id < b.id; });
        const auto runFile = [&](const QString& id) { return profile.filePath("agent-runs/run-"+id+".json"); };
        AgentRunRecord run;
        if (seed) {
            for (int i = 0; i < count; ++i)
                if (i != 1) check(runs_->Begin(rows[i],run,error),"Cannot seed queued run");
            check(QFile::rename(runFile(rows.first().id),runFile(QString(64,'f'))),"Cannot move run to final batch");
            damage("agent-tasks/"+rows.last().id,true,"goal");
        } else {
            auto restored = runs_->Records(owner.sessionId);
            check(restored.size() == count-2 &&
                  !runs_->Begin(rows.first(),run,error) && !error.isEmpty() &&
                  !QFile::exists(runFile(rows.first().id)),"Replaced an earlier run claimed by a late file");
            std::sort(restored.begin(),restored.end(),[](const auto& a,const auto& b) { return a.taskId < b.taskId; });
            for (int i = 1; i < rows.size(); ++i) {
                const auto& row = restored.at(i-1);
                check(row.taskId == rows[i].id &&
                      (i == 1 ? row.status == "interrupted" && row.threadId.isEmpty() : row.AwaitingLaunch()),
                      "Lost a queued run or replayed a missing run across batches");
            }
        }
    }

    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        const auto pass = qEnvironmentVariable("AGENT_TEST_TASK_PASS");
        const bool first = pass == "first";
        QString error;
        AgentTaskSpec spec{"", "Find the declaration", "src/", "File A", "Return file and line", "read", 8192};
        ProjectToolCall owner{"editor", "editor-thread", "turn-1", "call-1:0", "/project", "delegate_tasks", {}};
        if (pass.startsWith("damage-")) {
            CheckDamaged(pass,owner,spec);
            std::puts("Verified task lifecycle");
            QCoreApplication::quit();
            return;
        }
        QStringList notifications;
        QList<AgentRunRecord> terminal;
        const QDir profile(QCoreApplication::instance()->property("agentapp.dataDirectory").toString());
        const auto changes = runs_->Subscribe([&](const QString& session) {
            notifications.append(session);
        });
        const auto ends = runs_->SubscribeTerminal([&](const AgentRunRecord& row) {
            check(!notifications.isEmpty() && notifications.last()==row.sessionId,"Terminal before ordinary update");
            QFile file(profile.filePath("agent-runs/" + row.id + ".json"));
            check(file.open(QIODevice::ReadOnly),"Missing durable terminal record");
            const auto saved=QJsonDocument::fromJson(file.readAll()).object();
            check(saved["status"]==row.status && saved["updatedMs"].toInteger()==row.updatedMs &&
                  saved["receipt"].toObject()==row.receipt,"Terminal record preceded persistence");
            const auto records=runs_->Records(row.sessionId);
            check(std::any_of(records.begin(),records.end(),[&](const auto& current) {
                return current.id==row.id && current.status==row.status && current.updatedMs==row.updatedMs;
            }),"Terminal notification preceded in-memory state");
            notifications.append("finish");
            terminal.append(row);
        });
        check(changes && ends && changes!=ends && !runs_->SubscribeTerminal({}),"Invalid terminal subscription");
        const auto unsubscribe=qScopeGuard([&] { runs_->Unsubscribe(changes); runs_->Unsubscribe(ends); });
        int removed=0;
        const auto stale=runs_->SubscribeTerminal([&](const AgentRunRecord&) { ++removed; });
        check(stale && stale!=ends && stale!=changes,"Missing separate subscription token");
        runs_->Unsubscribe(stale);
        AgentTaskRecord task;
        bool created = false;
        check(tasks_->Create(owner, spec, task, created, error) && created == first, "Idempotent task create failed");
        check(task.spec.title == spec.goal, "Missing fallback title");
        AgentRunRecord run;
        const QJsonObject receipt{{"tool", "read_file"}, {"evidence", QJsonArray{"src/a.cpp", 2}}};
        check(runs_->Begin(task, run, error), "Missing task run");
        auto changed = spec;
        changed.goal = "Other goal";
        AgentTaskRecord duplicate;
        check(!tasks_->Create(owner, changed, duplicate, created, error), "Changed replay accepted");
        changed = spec;
        changed.budgetTokens = 131072;
        check(!tasks_->Create(owner, changed, duplicate, created, error), "Unexpected child budget accepted");
        auto forged = task;
        forged.sessionId = "runtime";
        check(!runs_->Begin(forged, run, error), "Task leaked across sessions");

        // All three slots have no acknowledged thread ID. Only one was never submitted.
        for (const auto& slot : {QStringLiteral("queued"), QStringLiteral("submitted"), QStringLiteral("cancelled")}) {
            auto slotOwner = owner;
            slotOwner.sessionId = "queue-owner";
            slotOwner.callId = slot;
            AgentTaskRecord slotTask;
            AgentRunRecord slotRun;
            check(tasks_->Create(slotOwner, spec, slotTask, created, error) && created == first &&
                  runs_->Begin(slotTask, slotRun, error), "Lost original queue identity");
            if (first) {
                check(slotRun.AwaitingLaunch(), "New slot missing its durable queue record");
                if (slot == "submitted") {
                    check(runs_->Update(slotRun.id, {}, {}, "starting", "thread/start sent", error) &&
                          !runs_->Update(slotRun.id, {}, {}, "queued", "unsafe replay", error),
                          "A submitted slot can be queued again before thread/start replies");
                } else if (slot == "cancelled") {
                    check(runs_->Finish(slotRun.id, "cancelled", "Cancelled in queue", error),
                          "Could not cancel before submission");
                }
            } else if (slot == "queued") {
                check(slotRun.AwaitingLaunch() && runs_->Update(slotRun.id, {}, {}, "starting", "parent retry", error),
                      "An original queued slot could not start after recovery");
                check(runs_->Begin(slotTask, slotRun, error) && !slotRun.AwaitingLaunch(),
                      "A repeated authenticated task lookup would launch a slot twice");
            } else {
                check(slotRun.status == (slot == "submitted" ? "interrupted" : "cancelled") && !slotRun.AwaitingLaunch() &&
                      !runs_->Update(slotRun.id, {}, {}, "starting", "unsafe replay", error),
                      "A cancelled or possibly submitted slot became runnable after restart");
            }
        }

        if (first) {
            check(runs_->Update(run.id, "child-thread", "child-turn", "running", "Reading src", error), "Cannot bind thread");
            check(!runs_->Update(run.id, "new-thread", "", "running", "X", error), "Wrong thread accepted");
            check(!runs_->Update(run.id, "", "new-turn", "running", "X", error), "Wrong turn accepted");
            const auto file=profile.filePath("agent-runs/" + run.id + ".json");
            const auto old=file+".held";
            check(QFile::rename(file,old) && QDir().mkdir(file),"Cannot block terminal commit");
            notifications.clear();
            check(!runs_->Finish(run.id,"completed","src/a.cpp:2",error,receipt) && !error.isEmpty() &&
                  notifications.isEmpty() && terminal.size()==1 && terminal.first().status=="cancelled",
                  "Uncommitted terminal event or duplicate activity event");
            check(QDir().rmdir(file) && QFile::rename(old,file),"Cannot restore run file");
            check(runs_->Finish(run.id, "completed", "src/a.cpp:2", error, receipt), "Missing final result");
            check(runs_->Finish(run.id, "completed", "src/a.cpp:2", error, receipt), "Duplicate completion failed");
            check(!runs_->Finish(run.id, "completed", "src/a.cpp:2", error), "Lost receipt on duplicate completion");
            check(!runs_->Finish(run.id, "failed", "X", error), "Overwrote final result");
            check(notifications==QStringList{"editor","finish"} && terminal.size()==2 &&
                  terminal.last().id==run.id && terminal.last().receipt==receipt,
                  "Terminal notifications were lost, replayed or reordered");
            owner.callId = "call-1:1";
            check(tasks_->Create(owner, spec, task, created, error) && created && runs_->Begin(task, run, error),
                  "Missing sibling task");
            check(!runs_->Update(run.id, "child-thread", "", "running", "", error), "Reused child thread");
            check(runs_->Update(run.id, "child-2", "", "waiting_approval", "CTest", error), "Missing waiting state");
            check(runs_->Update(run.id, "", "", "stopping", "", error), "Missing stopping state");
            check(!runs_->Update(run.id, "", "", "running", "", error), "Obsolete activity revived stopping task");
            check(runs_->StopFailed(run.id, "Backend rejected the interrupt", error), "Lost rejected stop");
            check(!runs_->StopFailed(run.id, "", error), "Late interrupt reply changed a running task");
            check(runs_->Update(run.id, "", "", "stopping", "", error), "Cannot retry rejected stop");
            owner.sessionId = "runtime";
            owner.threadId = "runtime-thread";
            check(tasks_->Create(owner, spec, task, created, error) && created, "Missing task without run");
            check(runs_->Records("runtime").isEmpty(), "Synthetic run created before dispatch");
        } else {
            check(run.status == "completed" && run.result == "src/a.cpp:2" && run.receipt == receipt &&
                  run.threadId == "child-thread" && run.turnId == "child-turn", "Lost prior result");
            const auto siblings = runs_->Records("editor");
            check(siblings.size() == 2 && tasks_->Records("editor").size() == 2, "Lost siblings on recovery");
            bool interrupted = false;
            for (const auto& r : siblings)
                if (r.threadId == "child-2") interrupted = r.status == "interrupted" && !r.result.isEmpty();
            check(interrupted, "Interrupted child was relaunched");
            const auto orphan = runs_->Records("runtime");
            check(orphan.size() == 1 && orphan.first().status == "interrupted" && orphan.first().threadId.isEmpty(),
                  "Lost task interrupted before thread creation");
            check(tasks_->Records("").isEmpty() && runs_->Records("another-session").isEmpty(), "Exposed another session");
        }
        CheckActivity(spec,first);
        check(!removed && terminal.size()==(first ? 2 : 0),"Activity, restart or unsubscription replayed a terminal event");
        std::puts("Verified task lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(AgentTaskStateView)

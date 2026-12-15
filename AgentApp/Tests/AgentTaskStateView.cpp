#include "IAgentRunModule.h"
#include "../Modules/Shared/SessionActivity.h"
#include <QCoreApplication>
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

    void Update(AgentApp::AgentViewApi*) override {
        if (finished_) return;
        finished_ = true;
        const bool first = qEnvironmentVariable("AGENT_TEST_TASK_PASS") == "first";
        QString error;
        AgentTaskSpec spec{"", "Find the declaration", "src/", "File A", "Return file and line", "read", 8192};
        ProjectToolCall owner{"editor", "editor-thread", "turn-1", "call-1:0", "/project", "delegate_tasks", {}};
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
            check(runs_->Finish(run.id, "completed", "src/a.cpp:2", error, receipt), "Missing final result");
            check(runs_->Finish(run.id, "completed", "src/a.cpp:2", error, receipt), "Duplicate completion failed");
            check(!runs_->Finish(run.id, "completed", "src/a.cpp:2", error), "Lost receipt on duplicate completion");
            check(!runs_->Finish(run.id, "failed", "X", error), "Overwrote final result");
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
        std::puts("Verified task lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(AgentTaskStateView)

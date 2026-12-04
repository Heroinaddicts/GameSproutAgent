#include "IAgentRunModule.h"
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
        std::puts("Verified task lifecycle");
        QCoreApplication::quit();
    }
};
}
AgentViewInstance(AgentTaskStateView)

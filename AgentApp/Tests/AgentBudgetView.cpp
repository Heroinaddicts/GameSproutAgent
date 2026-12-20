#include "IContextBudgetModule.h"
#include "../Modules/Shared/ContextWindowPolicy.h"
#include "AgentPresentation.h"
#include "IProjectModule.h"
#include "IModelSettings.h"
#include <QApplication>
#include <QFile>
#include <QElapsedTimer>
#include <QFileInfo>
#include "IAgentRunModule.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

void checkWindows() {
    using ContextWindowPolicy::limits;
    const auto reader = limits(1048576,8192,true);
    const auto test = limits(1048576,16384,true);
    const auto medium = limits(131072,0,true);
    const auto large = limits(1048576,0,true);
    require(reader.window == 8192 && reader.reserve == 2048 && reader.input() == 6136 && reader.compact() == 5727 &&
            test.window == 16384 && test.reserve == 4096 && test.input() == 12280 && test.compact() == 11461,
            "Delegated agents must use their own window before reserving output");
    require(medium.reserve == 16384 && medium.input() == 114680 && medium.compact() == 110584 &&
            medium.compact(99999) == 99999 && medium.compact(999999) == medium.compact() &&
            large.reserve == 16384 && large.input() == 1032184 && large.compact() == 943718,
            "Native compaction must precede relay admission limits and respect earlier user thresholds");
    require(limits(98304,0,false).compact() == 88473 && limits(8192,65536,true,4096,1024).reserve == 1024 &&
            limits(131072,0,true,2048,4096).reserve == 2048 && limits(8,0,false).compact() == 0,
            "Model capacity or the configured per-response limits were ignored");
}

class AgentBudgetView final : public AgentApp::IAgentView {
    IContextBudgetModule* budgets_ = nullptr;
    IProjectModule* projects_ = nullptr;
    bool done_ = false;
    IAgentTaskModule* tasks_ = nullptr;
    IAgentRunModule* runs_ = nullptr;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        if (!AgentGetModule(api, budgets_, ContextBudgetModule) || !AgentGetModule(api, projects_, ProjectModule))
            return false;
        if (qEnvironmentVariableIsSet("AGENT_BUDGET_SCALE") &&
            (!AgentGetModule(api,tasks_,AgentTaskModule) || !AgentGetModule(api,runs_,AgentRunModule))) return false;
        const auto* settings = api->GetAgentModule<IModelSettings>("ProjectModule");
        return settings && settings->ModelSettingsLoadError().isEmpty() &&
               settings->ActiveModel().id == qEnvironmentVariable("AGENT_BUDGET_PROFILE");
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}
    void checkTaskBindings() {
        QString error;
        const auto lead = AgentContextRole::ProjectLead;
        const auto component = AgentContextRole::ComponentLead;
        const auto guardian = GuardianContextId("task-main");
        const auto totals = [&](const QString& id) { return budgets_->Snapshot(id).taskUsage.requests; };
        require(budgets_->Bind("task-main", lead, "task-thread", error, "local", "fixture-project",
                               {{"task_id","first"},{"responsibility","continue"}}) &&
                budgets_->Bind("task-main", lead, "task-thread", error) &&
                totals("task-main") == 6 && totals(guardian) == 2,
                "Continuation or reviewer teardown erased current task totals");
        const auto prior = budgets_->Snapshot("task-main").taskUsage;
        require(prior.heldNanoCny == 8000000 && prior.dailyHeldNanoCny == 13000000 &&
                prior.unknownRequests == 1 && budgets_->Snapshot(guardian).taskUsage.heldNanoCny == 0,
                "Persisted reservations disappeared or leaked into reviewer totals");
        require(budgets_->Snapshot("task-main").recovery == "batch" &&
                budgets_->Snapshot(guardian).recovery == "checkpoint", "Continuation lost current reminders");
        bool refreshed = false, reviewRefreshed = false;
        const auto listener = budgets_->Subscribe([&](const QString& id) {
            if (id == "task-main") refreshed = totals(id) < 0;
            if (id == guardian) reviewRefreshed = totals(id) < 0;
        });
        const bool switched = budgets_->Bind("task-main", lead, "task-thread", error, "local", "fixture-project",
                                             {{"task_id","second"}});
        budgets_->Unsubscribe(listener);
        require(switched && refreshed && reviewRefreshed, "Changing tasks did not refresh both usage displays");
        const auto rebound = budgets_->Snapshot("task-main");
        require(rebound.taskUsage.heldNanoCny == 0 && rebound.taskUsage.dailyHeldNanoCny == 0,
                "A different task inherited the old usage snapshot");
        require(rebound.recovery.isEmpty() && !rebound.recoveryFormatPassed && rebound.requests == 6 &&
                budgets_->Snapshot(guardian).recovery.isEmpty(), "Task switch retained prior reminders or lost request counts");
        const auto work = [&](int number) {
            return budgets_->Bind("work-main", component, "work-thread", error, {}, "fixture-project",
                                  {{"session_work",QJsonObject{{"number",number},{"id","11111111-1111-1111-1111-111111111111"}}}});
        };
        require(work(1) && totals("work-main") == 4 && work(2) && totals("work-main") < 0,
                "Different workflow tasks in the same thread reused its previous totals");
        require(budgets_->Bind("unbound-main", component, "plain-thread", error, {}, "fixture-project",
                               {{"responsibility","synthetic"}}) && totals("unbound-main") == 5 &&
                budgets_->Bind("unbound-main", component, "plain-thread", error, {}, "fixture-project",
                               {{"task_id","new"}}) && totals("unbound-main") < 0,
                "Missing task IDs must match only other unbound samples");
        const auto ticket = [&](int number) {
            return budgets_->Bind("ticket-main",component,"ticket-thread",error,{},"fixture-project",
                                   {{"billing_ticket",number},{"isolated_work_order",true}});
        };
        require(ticket(7) && totals("ticket-main") == 3 && ticket(8) && totals("ticket-main") < 0,
                "Usage from another work order survived on the same thread");
    }
    void checkDelegation() {
        QString error;
        const auto reader = AgentContextRole::Reader;
        const auto guardian = GuardianContextId("owner");
        const auto bind = [&](const QString& profile, const QJsonObject& facts) {
            return budgets_->Bind("owner", AgentContextRole::ProjectLead, "parent-thread", error, "deepseek-flash",
                                  "p", facts, profile) &&
                   budgets_->Bind("worker", reader, "worker-thread", error, {}, "p",
                                  {{"session_id","owner"}}, profile);
        };
        const auto worker = [&] {
            QFile file(projects_->DataDirectory() + "/budget/sessions.json");
            require(file.open(QIODevice::ReadOnly), "Cannot read delegated binding");
            return QJsonDocument::fromJson(file.readAll()).object()["agents"].toObject()["worker"].toObject();
        };
        require(budgets_->SetTarget("worker",8192,error,reader) && bind("large",{{"task_id","task-a"}}),
                "Could not bind the parent, temporary agent and reviewer to the remote model");
        const auto main = budgets_->Snapshot("owner");
        const auto review = budgets_->Snapshot(guardian, AgentContextRole::Guardian);
        const auto child = budgets_->Snapshot("worker",reader);
        require(main.effectiveTokens == 1048576 && main.reserveTokens == 16384 &&
                review.targetTokens == 0 && review.effectiveTokens == main.effectiveTokens &&
                review.reserveTokens == main.reserveTokens && child.effectiveTokens == 8192 && child.reserveTokens == 2048,
                "Automatic review or role window diverged from the model");
        require(worker()["billingTask"] == "task-a" && !worker()["pinnedContext"].toObject().contains("billingTask") &&
                bind("large",{{"billing_ticket",9}}) && worker()["billingTicket"].toInteger() == 9 &&
                !worker().contains("billingTask") && !worker()["pinnedContext"].toObject().contains("billing_ticket"),
                "Delegated billing leaked into model facts or retained an old task");
        require(budgets_->SetTarget("worker",65536,error,reader) &&
                bind("small",{{"session_work",QJsonObject{{"id","slot"},{"number",1}}}}) &&
                worker()["billingTask"] == "work:slot:1" && !worker().contains("billingTicket"),
                "A session workflow retained another order's billing identity");
        for (const auto& id : QStringList{"owner","worker",guardian}) {
            const auto current = budgets_->Snapshot(id);
            require(current.effectiveTokens == 8192 && current.reserveTokens == 1024,
                    "Model change did not update all role windows and response caps");
        }
        require(bind("small",{{"session_work",QJsonObject{{"id","slot"},{"number",2}}}}) &&
                worker()["billingTask"] == "work:slot:2" && bind("small",{{"task_id","after-work"}}) &&
                worker()["billingTask"] == "after-work" && !worker().contains("billingTicket"),
                "Transition out of direct work retained stale charges");
        require(!budgets_->Bind("worker", reader, "worker-thread", error, {}, "other",
                                {{"session_id","owner"}}, "small") &&
                !worker().contains("billingTask") && !worker().contains("billingTicket"),
                "Cross-project binding retained the former task's billing identity");
    }
    void checkScale() {
        const int count=qEnvironmentVariableIntValue("AGENT_BUDGET_SCALE");
        const auto path=projects_->DataDirectory()+"/budget/sessions.json";
        const auto bindings=[&] {
            QFile file(path);
            require(file.open(QIODevice::ReadOnly),"Cannot inspect published budget state");
            return QJsonDocument::fromJson(file.readAll()).object()["agents"].toObject();
        };
        const auto initial=bindings();
        require(initial.size()==2 && initial.contains("owner") && initial.contains("guardian/owner"),
                "Cold recovery retained terminal children or removed active sessions");
        require(runs_->Records("owner").size()==count && tasks_->Records("owner").size()==count,
                "Missing original task or run during cold recovery");
        QString error;
        QElapsedTimer timer;
        timer.start();
        for (int i=0;i<20;++i)
            require(budgets_->Bind("owner",AgentContextRole::ProjectLead,"parent",error,"local","p",
                                   {{"task_id",QString::number(i).rightJustified(64,'0')}}),"Publication failed");
        const auto publish=timer.nsecsElapsed();
        timer.restart();
        for (int i=0;i<1000;++i)
            require(budgets_->Snapshot("owner").hasBinding,"Live binding lost after recovery");
        const auto read=timer.nsecsElapsed();
        const auto bytes=QFileInfo(path).size();
        ProjectToolCall call{"owner","parent","live","live-check","/project","delegate_tasks",{}};
        AgentTaskSpec spec{"Read","Check source","src/","sample","List results","read",8192};
        AgentTaskRecord task;
        AgentRunRecord run;
        bool created=false;
        require(tasks_->Create(call,spec,task,created,error) && created && runs_->Begin(task,run,error) &&
                runs_->Update(run.id,"live-child","live-turn","running","started",error) &&
                budgets_->Bind(task.id,AgentContextRole::Reader,"live-child",error,{},"p",{{"session_id","owner"}}) &&
                bindings().contains(task.id),"Live binding was never admitted");
        require(runs_->Update(run.id,{},{},"running","inspecting",error) && bindings().contains(task.id),
                "An activity event withdrew an active binding");
        require(runs_->Finish(run.id,"completed","ok",error) && !bindings().contains(task.id) &&
                !budgets_->Snapshot(task.id,AgentContextRole::Reader).hasBinding,
                "Terminal notification failed to withdraw the live binding");
        std::printf("E3 count=%d publish20_ns=%lld read1000_ns=%lld bytes=%lld\n",count,
                    static_cast<long long>(publish),static_cast<long long>(read),static_cast<long long>(bytes));
    }
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
        if (runs_) {
            checkScale();
            QCoreApplication::quit();
            return;
        }
        checkWindows();
        checkDelegation();
        AgentTaskUsage task;
        require(AgentPresentation::taskUsage(task).isEmpty(), "Missing totals displayed as measured totals");
        task.requests = 6;
        task.input = 851234;
        task.output = 3456;
        const auto unpriced = AgentPresentation::taskUsage(task);
        require(unpriced.contains(QStringLiteral("6 次请求")) && unpriced.contains(QStringLiteral("输入 851234")) &&
                unpriced.contains(QStringLiteral("输出 3456")) && !unpriced.contains(QStringLiteral("缓存命中")) &&
                !unpriced.contains(QStringLiteral("预估")), "Unknown cache usage or price displayed as zero");
        task.cached = 640000;
        task.costNanoCny = 250100000;
        task.dailyCostNanoCny = 12345600000LL;
        task.retries = 1;
        const auto priced = AgentPresentation::taskUsage(task);
        require(!priced.contains(QStringLiteral("占额")) &&
                !AgentPresentation::taskUsageNote(task).contains(QStringLiteral("占额")),
                "Zero reservations cluttered a settled receipt");
        require(priced.contains(QStringLiteral("缓存命中 640000")) && priced.contains(QStringLiteral("重试 1 次")) &&
                priced.contains(QStringLiteral("预估 ¥0.2501")) &&
                AgentPresentation::taskUsageNote(task).contains(QStringLiteral("¥12.3456")) &&
                AgentPresentation::estimatedYuan(2000).contains(QStringLiteral("不足")),
                "Task and daily amounts, retries or cached input displayed incorrectly");
        task.unknownRequests = 1;
        task.heldNanoCny = 8000000;
        task.dailyHeldNanoCny = 13000000;
        const auto held = AgentPresentation::taskUsage(task);
        require(held.contains(QStringLiteral("本任务未知占额 ¥0.0080")) &&
                held.contains(QStringLiteral("当日未知占额 ¥0.0130")) &&
                held.contains(QStringLiteral("已计价部分预估 ¥0.2501")) &&
                AgentPresentation::taskUsageNote(task).contains(QStringLiteral("¥12.3456")),
                "Unknown reservations were merged into estimated task or daily spend");
        require(AgentPresentation::taskUsage(task).contains(QStringLiteral("已计价部分预估")) &&
                AgentPresentation::taskUsage(task).contains(QStringLiteral("1 次未回报用量，统计不完整")),
                "Partial usage was presented as a complete bill");
        task.unknownRequests = task.requests;
        require(!AgentPresentation::taskUsage(task).contains(QStringLiteral("预估")) &&
                AgentPresentation::taskUsage(task).contains(QStringLiteral("¥0.0080")),
                "A task without a single reported usage was shown with a price");
        const auto estimated = budgets_->Snapshot("estimated");
        const auto reported = budgets_->Snapshot("reported");
        const auto uncounted = budgets_->Snapshot("uncounted");
        const auto estimateText = AgentPresentation::budgetUsage(estimated);
        require(estimated.lastInputTokens == 1234 && estimated.lastOutputTokens < 0 &&
                estimateText.contains(QStringLiteral("本地保守估算输入 1234")) && !estimateText.contains(QStringLiteral("输出 0")),
                "Admission estimate with no response usage displayed a known output");
        require(reported.lastInputTokens == 250 && reported.lastOutputTokens == 0 &&
                AgentPresentation::budgetUsage(reported).contains(QStringLiteral("服务回报用量：输入 250 / 输出 0")),
                "Lost the zero output actually reported by the service");
        require(estimateText.contains(QStringLiteral("已提醒模型缩短分段")) && !estimateText.contains(QStringLiteral("校验通过")) &&
                AgentPresentation::budgetUsage(reported).endsWith(QStringLiteral("已提醒模型避免重复读取（此前格式校验通过）")),
                "A model reminder lost its category or misreported prior format validation");
        const auto checkExecution = [&](const QString& id, const QString& message) {
            auto snapshot = budgets_->Snapshot(id);
            const auto expected = QStringLiteral("本次未收到服务用量 · ") + message;
            require(AgentPresentation::budgetUsage(snapshot) == expected,
                    "Tool recovery lost the distinction between prior evidence and current success");
            snapshot.recoveryFormatPassed = true;
            require(AgentPresentation::budgetUsage(snapshot) == expected,
                    "A tool outcome was presented as format validation");
        };
        checkExecution("correction", QStringLiteral("上次工具调用未执行，正在核对本轮可用操作"));
        checkExecution("diagnosis", QStringLiteral("工具执行失败，正在排查原因并验证修正方案"));
        checkExecution("candidate", QStringLiteral("修正首次奏效，等待独立复验"));
        checkExecution("learned", QStringLiteral("修正已通过独立复验，已记录经验"));
        checkExecution("reuse", QStringLiteral("已向模型提供此前验证有效的做法"));
        checkExecution("withdrawn", QStringLiteral("原做法失效，已撤回经验并重新排查"));
        auto unknown = reported;
        unknown.recovery = "unknown";
        require(AgentPresentation::budgetUsage(unknown) == QStringLiteral("服务回报用量：输入 250 / 输出 0 tokens") &&
                budgets_->Snapshot("stale").recovery.isEmpty() && budgets_->Snapshot("rejected").recovery.isEmpty(),
                "Displayed an unsupported reminder, a rejected request or another model's reminder");
        require(uncounted.lastInputTokens < 0 && uncounted.lastOutputTokens < 0 &&
                AgentPresentation::budgetUsage(uncounted) == QStringLiteral("本次未收到服务用量"),
                "Legacy unmeasured request displayed known token counts");
        const auto serviceEstimate = AgentPresentation::budgetUsage(budgets_->Snapshot("service-estimate"));
        require(serviceEstimate.contains(QStringLiteral("同服务估算输入 251")) &&
                serviceEstimate.contains(QStringLiteral("上次服务回报：输入 250 / 输出 0")),
                "Restored estimate lost its source or the previous reported usage");
        require(AgentPresentation::budgetUsage(budgets_->Snapshot("exact")).contains(QStringLiteral("提交前精确计数输入 252")),
                "Preflight exact count lost its source");
        require(budgets_->Snapshot("new-main", AgentContextRole::ProjectLead).targetTokens == 0 &&
                budgets_->Snapshot("component", AgentContextRole::ComponentLead).targetTokens == 0 &&
                budgets_->Snapshot("reader", AgentContextRole::Reader).targetTokens == 8192, "Incorrect role defaults");
        const auto reviewer = GuardianContextId("component");
        const bool restored = qEnvironmentVariableIsSet("AGENT_BUDGET_RESTORE");
        QString error;
        require(budgets_->Bind("new-main", AgentContextRole::ProjectLead, "primary", error), "Cannot bind main session");
        require(!budgets_->SetTarget("new-main", 32768, error, AgentContextRole::ProjectLead), "Session window override accepted");
        require(!budgets_->Bind("tester", AgentContextRole::Tester, "primary", error),
                "A child was allowed to use another agent's thread");
        if (!restored) {
            checkTaskBindings();
            require(budgets_->Snapshot("tester", AgentContextRole::Tester).targetTokens == 16384, "Incorrect test budget");
            require(!budgets_->SetTarget("tester", 131072, error, AgentContextRole::Tester), "Invalid executor window");
            require(budgets_->SetTarget("tester", 32768, error, AgentContextRole::Tester), "Cannot change one child");
            require(budgets_->Bind("component", AgentContextRole::ComponentLead, "component-thread", error, {}, "fixture-project"),
                    "Cannot bind the agent's project for request scheduling");
            require(budgets_->Bind("component", AgentContextRole::ComponentLead, "component-thread", error, "local"),
                    "Cannot bind reviewer");
            require(budgets_->Snapshot(reviewer, AgentContextRole::Guardian).targetTokens == 32768, "Incorrect reviewer default");
            require(budgets_->SetTarget(reviewer, 16384, error, AgentContextRole::Guardian), "Cannot set reviewer budget");
            require(budgets_->Bind("rebound", AgentContextRole::Tester, "original-thread", error, "local", "fixture-project",
                                   {{"responsibility", "previous task"}}), "Cannot create a bound fixture");
            require(budgets_->Bind("rebound", AgentContextRole::Tester, "replacement-thread", error, "local"),
                    "Cannot change the fixture thread");
        }
        QFile registry(projects_->DataDirectory() + "/budget/sessions.json");
        require(registry.open(QIODevice::ReadOnly), "Missing persisted agent registry");
        const auto root = QJsonDocument::fromJson(registry.readAll()).object();
        const auto agents = root["agents"].toObject();
        for (const auto* id : {"task-main", "guardian/task-main", "work-main", "unbound-main"})
            require(!agents[id].toObject().contains("taskUsage"), "A stale task total survived a rebind or restart");
        require(!agents["rebound"].toObject().contains("pinnedContext") &&
                !agents["guardian/rebound"].toObject().contains("pinnedContext"),
                "A replacement thread or its guardian retained another thread's facts");
        require(agents["component"].toObject()["project"] == "fixture-project",
                "Updating or restoring the reviewer lost its parent's project");
        require(agents["new-main"].toObject()["target"].toInt(-1) == 0, "Main agent must follow model window");
        require(agents["component"].toObject().contains("reviewerModel") != restored, "Unexpected persisted reviewer permission");
        require(budgets_->Snapshot("tester").targetTokens == 32768 &&
                budgets_->Snapshot(reviewer).targetTokens == 16384, "Isolated overrides lost");
        for (auto* item : QApplication::topLevelWidgets())
            if (auto* window = qobject_cast<QMainWindow*>(item)) { std::puts("Verified agent budgets"); window->close(); }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(AgentBudgetView)

#include "IContextBudgetModule.h"
#include "AgentPresentation.h"
#include "IProjectModule.h"
#include <QApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMainWindow>
#include <cstdio>
#include <stdexcept>

namespace {
void require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

class AgentBudgetView final : public AgentApp::IAgentView {
    IContextBudgetModule* budgets_ = nullptr;
    IProjectModule* projects_ = nullptr;
    bool done_ = false;
    bool Initialize(AgentApp::AgentViewApi* api) override {
        return AgentGetModule(api, budgets_, ContextBudgetModule) && AgentGetModule(api, projects_, ProjectModule);
    }
    bool Launch(AgentApp::AgentViewApi*) override { return true; }
    void LaunchFinished(AgentApp::AgentViewApi*) override {}
    void Update(AgentApp::AgentViewApi*) override {
        if (done_) return;
        done_ = true;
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

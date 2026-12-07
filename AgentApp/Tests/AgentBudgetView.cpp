#include "IContextBudgetModule.h"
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
        const auto legacy = budgets_->Snapshot("old-main", AgentContextRole::ProjectLead);
        require(legacy.targetTokens == 131072 && legacy.requests == 7 && legacy.lastInputTokens == 532,
                "Legacy main-agent override or usage was lost");
        require(budgets_->Snapshot("old-child", AgentContextRole::Reader).targetTokens == 65536,
                "An existing execution-agent override was replaced");
        require(budgets_->Snapshot("new-main", AgentContextRole::ProjectLead).targetTokens == 65536 &&
                budgets_->Snapshot("component", AgentContextRole::ComponentLead).targetTokens == 32768 &&
                budgets_->Snapshot("reader", AgentContextRole::Reader).targetTokens == 8192, "Incorrect role defaults");
        const auto reviewer = GuardianContextId("component");
        const bool restored = qEnvironmentVariableIsSet("AGENT_BUDGET_RESTORE");
        QString error;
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
        require(root["version"].toInt() == 2 && !root.contains("sessions") && agents.contains("old-child"), "Migration missing");
        require(agents["component"].toObject().contains("reviewerModel") != restored, "Unexpected persisted reviewer permission");
        require(!agents["old-main"].toObject().contains("reviewerModel"), "A stale review grant was restored");
        require(budgets_->Snapshot("tester").targetTokens == 32768 &&
                budgets_->Snapshot(reviewer).targetTokens == 16384, "Isolated overrides lost");
        for (auto* item : QApplication::topLevelWidgets())
            if (auto* window = qobject_cast<QMainWindow*>(item)) { std::puts("Verified agent budgets"); window->close(); }
    }
    void Release(AgentApp::AgentViewApi*) override {}
};
}
AgentViewInstance(AgentBudgetView)

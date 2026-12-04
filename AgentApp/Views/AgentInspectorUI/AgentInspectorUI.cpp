#include "AgentInspectorUI.h"
#include "AgentPresentation.h"
#include "CommandPresentation.h"
#include "ICodexAdapterModule.h"
#include "IContextBudgetModule.h"
#include "ProjectToolPresentation.h"
#include <QDockWidget>
#include <QScrollBar>

bool AgentInspectorUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, adapter_, CodexAdapterModule) || !AgentGetModule(api, tools_, ToolRunModule)
        || !AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, budgets_, ContextBudgetModule))
        return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    for (auto* picker : {ui_.agentWindow, ui_.reviewWindow}) {
        QObject::connect(picker, &QComboBox::activated, panel_, [this, picker](int index) {
            if (sessionId_.isEmpty() || index < 0 || !picker->isEnabled()) return;
            const auto agent = taskId_.isEmpty() ? sessionId_ : taskId_;
            const bool reviewer = picker == ui_.reviewWindow;
            QString error;
            if (!budgets_->SetTarget(reviewer ? GuardianContextId(agent) : agent, picker->itemData(index).toInt(),
                                     error, reviewer ? AgentContextRole::Guardian : inspectedRole_)) {
                Refresh();
                ui_.agentDetails->appendPlainText(error);
            }
        });
    }
    dock_ = api->AddDock("AgentInspectorUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    Hide();
    QObject::connect(dock_, &QDockWidget::visibilityChanged, panel_, [this](bool visible) {
        if (visible) Refresh();
    });
    QObject::connect(ui_.stopAgentTask, &QPushButton::clicked, panel_, [this] {
        if (!taskId_.isEmpty() && sessionId_ == sessions_->ActiveSessionId(projects_->ActiveProjectId()))
            adapter_->InterruptTask(sessionId_, taskId_);
    });
    return true;
}

bool AgentInspectorUI::Launch(AgentApp::AgentViewApi*) {
    const auto changed = [this](const QString& id) { if (sessionId_ == id && dock_->isVisible()) Refresh(); };
    projectSub_ = projects_->Subscribe([this] { FollowSession(); });
    sessionSub_ = sessions_->Subscribe([this, changed](const QString& id) {
        if (id.isEmpty()) FollowSession();
        else if (taskId_.isEmpty()) changed(id);
    });
    taskSub_ = tasks_->Subscribe(changed);
    runSub_ = runs_->Subscribe(changed);
    toolSub_ = tools_->Subscribe(changed);
    approvalSub_ = approvals_->Subscribe(changed);
    budgetSub_ = budgets_->Subscribe([this](const QString& id) {
        const auto inspected = taskId_.isEmpty() ? sessionId_ : taskId_;
        if (dock_->isVisible() && (id == inspected || id == GuardianContextId(inspected))) Refresh();
    });
    FollowSession();
    return projectSub_ && sessionSub_ && taskSub_ && runSub_ && toolSub_ && approvalSub_ && budgetSub_;
}

void AgentInspectorUI::FollowSession() {
    const QString id = sessions_->ActiveSessionId(projects_->ActiveProjectId());
    if (id == sessionId_) return;
    sessionId_ = id;
    taskId_.clear();
    Refresh();
}

void AgentInspectorUI::Inspect(const QString& sessionId, const QString& taskId, bool reveal) {
    if (sessionId != sessions_->ActiveSessionId(projects_->ActiveProjectId())) return;
    const bool changed = sessionId_ != sessionId || taskId_ != taskId;
    sessionId_ = sessionId;
    taskId_ = taskId;
    if (changed) { Refresh(); ui_.agentDetails->verticalScrollBar()->setValue(0); }
    if (reveal) Show();
}

void AgentInspectorUI::Refresh() {
    QString title, text, threadId, turnId;
    bool canStop = false;
    bool autoReview = false;
    if (!sessionId_.isEmpty()) {
        const auto tasks = tasks_->Records(sessionId_);
        const auto runs = runs_->Records(sessionId_);
        if (taskId_.isEmpty()) {
            const auto chat = sessions_->Conversation(sessionId_);
            title = CommandPresentation::sessionTitle(projects_, sessions_, sessionId_) + QStringLiteral(" · 主 Agent");
            text = QStringLiteral("状态  ") + AgentPresentation::mainState(chat, tasks, runs);
            if (!chat.error.isEmpty()) text += "\n" + chat.error;
            const QString goal = AgentPresentation::currentGoal(chat);
            if (!goal.isEmpty()) text += QStringLiteral("\n\n本轮目标\n") + goal;
            turnId = chat.lastTurnId;
            for (const auto& session : sessions_->Sessions(projects_->ActiveProjectId())) {
                if (session.id != sessionId_) continue;
                threadId = session.threadId;
                inspectedRole_ = session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
                autoReview = session.approvalMode == AgentApprovalMode::AutoReview;
                break;
            }
            for (const auto& task : tasks) if (task.parentTurnId == turnId) {
                const auto run = AgentPresentation::taskRun(runs, task.id);
                text += QStringLiteral("\n\n子任务  %1\n%2").arg(task.spec.title, AgentPresentation::state(run.status));
            }
        } else {
            for (const auto& task : tasks) if (task.id == taskId_) {
                const auto run = AgentPresentation::taskRun(runs, taskId_);
                title = task.spec.title;
                inspectedRole_ = ChildContextRole(task.spec.kind);
                threadId = run.threadId;
                turnId = run.turnId;
                canStop = AgentPresentation::active(run.status) && run.status != "stopping";
                text = QStringLiteral("状态  %1\n工具权限  %2\n\n目标\n%3\n\n派单范围\n%4")
                    .arg(AgentPresentation::state(run.status),
                         task.spec.kind == "test" ? QStringLiteral("项目读取、Codex 原生终端（受执行策略约束）") : QStringLiteral("项目只读"),
                         task.spec.goal, task.spec.scope);
                if (!task.spec.input.isEmpty()) text += QStringLiteral("\n\n输入材料\n") + task.spec.input;
                text += QStringLiteral("\n\n完成条件\n") + task.spec.acceptance;
                if (!run.activity.isEmpty()) text += QStringLiteral("\n\n最近操作\n") + run.activity;
                if (!run.result.isEmpty()) text += QStringLiteral("\n\n执行结果\n") + run.result;
                break;
            }
        }
        const auto agent = taskId_.isEmpty() ? sessionId_ : taskId_;
        const auto budget = budgets_->Snapshot(agent, inspectedRole_);
        const auto review = budgets_->Snapshot(GuardianContextId(agent), AgentContextRole::Guardian);
        autoReview |= review.requests > 0;
        const auto selectWindow = [](QComboBox* picker, bool child, int target) {
            if (picker->count() != (child ? 4 : 6)) {
                picker->clear();
                if (!child) picker->addItem(QStringLiteral("服务默认"), 0);
                for (int k : {8, 16, 32, 64, 128}) if (!child || k <= 64) picker->addItem(QStringLiteral("%1K").arg(k), k * 1024);
            }
            picker->setCurrentIndex(picker->findData(target));
        };
        selectWindow(ui_.agentWindow, !taskId_.isEmpty(), budget.targetTokens);
        if (autoReview) selectWindow(ui_.reviewWindow, false, review.targetTokens);
        if (budget.requests) text += QStringLiteral("\n\n本 Agent 最近输入 %1 / 输出 %2").arg(budget.lastInputTokens).arg(budget.lastOutputTokens);
        if (budget.lastRejected) text += "\n" + budget.lastDecision;
        if (review.requests) text += QStringLiteral("\n审批 Agent 最近输入 %1 / 输出 %2").arg(review.lastInputTokens).arg(review.lastOutputTokens);
        if (!threadId.isEmpty() && !turnId.isEmpty()) {
            QStringList evidence;
            for (const auto& tool : tools_->Records(sessionId_)) {
                if (tool.call.threadId == threadId && tool.call.turnId == turnId)
                    evidence << ProjectToolPresentation::action(tool.call) + QStringLiteral(" · ") + ProjectToolPresentation::status(tool.status);
            }
            for (const auto& command : approvals_->Records(sessionId_)) {
                if (command.threadId != threadId || command.turnId != turnId) continue;
                QString item = CommandPresentation::commandText(command) + QStringLiteral(" · ") + CommandPresentation::status(command);
                if (command.exitCode) item += QStringLiteral(" · 退出码 %1").arg(*command.exitCode);
                evidence << item;
            }
            if (!evidence.isEmpty()) text += QStringLiteral("\n\n执行记录\n") + evidence.join('\n');
        }
    }
    ui_.agentTitle->setText(title);
    ui_.agentWindowLabel->setVisible(!title.isEmpty());
    ui_.agentWindow->setVisible(!title.isEmpty());
    ui_.agentWindow->setEnabled(taskId_.isEmpty() || canStop);
    ui_.reviewWindowLabel->setVisible(autoReview);
    ui_.reviewWindow->setVisible(autoReview);
    ui_.reviewWindow->setEnabled(taskId_.isEmpty() || canStop);
    ui_.stopAgentTask->setVisible(canStop);
    if (ui_.agentDetails->toPlainText() != text) {
        auto* scroll = ui_.agentDetails->verticalScrollBar();
        const int position = scroll->value();
        ui_.agentDetails->setPlainText(text);
        scroll->setValue(position);
    }
}

void AgentInspectorUI::Show() { if (dock_) { dock_->show(); dock_->raise(); } }
void AgentInspectorUI::Hide() { if (dock_) dock_->hide(); }

void AgentInspectorUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (budgetSub_) budgets_->Unsubscribe(budgetSub_);
    if (approvalSub_) approvals_->Unsubscribe(approvalSub_);
    if (toolSub_) tools_->Unsubscribe(toolSub_);
    if (runSub_) runs_->Unsubscribe(runSub_);
    if (taskSub_) tasks_->Unsubscribe(taskSub_);
    if (sessionSub_) sessions_->Unsubscribe(sessionSub_);
    if (projectSub_) projects_->Unsubscribe(projectSub_);
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    panel_ = nullptr;
    dock_ = nullptr;
}

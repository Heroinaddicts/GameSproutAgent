#include "AgentInspectorUI.h"
#include "TracePresentation.h"
#include "SessionErrorText.h"
#include "ToolReceiptPresentation.h"
#include "AgentPresentation.h"
#include "CommandPresentation.h"
#include "IContextBudgetModule.h"
#include "ProjectToolPresentation.h"
#include <QDockWidget>
#include <QScrollBar>
#include <QDateTime>
#include <QTextBrowser>

bool AgentInspectorUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, tools_, ToolRunModule)
        || !AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, budgets_, ContextBudgetModule))
        return false;
    history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
    if (!history_) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.inspectorLayout->setContentsMargins(16,15,16,12);
    ui_.inspectorLayout->setSpacing(10);
    auto* header=new QHBoxLayout;
    auto* heading=new QLabel(QStringLiteral("Agent 详情"));heading->setObjectName("sectionTitle");
    auto* readonly=new QLabel(QStringLiteral("只读"));readonly->setObjectName("badge");
    header->addWidget(heading);header->addWidget(readonly);header->addStretch();
    ui_.inspectorLayout->insertLayout(0,header);
    auto* identity=new QHBoxLayout;
    auto* chip=new QLabel;chip->setPixmap(QIcon(":/workbench/cpu.svg").pixmap(23,23));
    chip->setAlignment(Qt::AlignCenter);chip->setFixedSize(38,38);
    chip->setStyleSheet("background:#e2eee0;border:1px solid #c2d9c2;border-radius:7px;");
    ui_.inspectorLayout->removeWidget(ui_.agentTitle);
    identity->addWidget(chip);identity->addWidget(ui_.agentTitle,1);
    ui_.inspectorLayout->insertLayout(1,identity);
    ui_.agentDetails->setStyleSheet("background:#f7f8f3;border:0;");
    ui_.agentDetails->document()->setDocumentMargin(0);
    dock_ = api->AddDock("AgentInspectorUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    Hide();
    QObject::connect(dock_, &QDockWidget::visibilityChanged, panel_, [this](bool visible) {
        if (visible) Refresh();
    });
    return true;
}

bool AgentInspectorUI::Launch(AgentApp::AgentViewApi*) {
    traceSubscription_ = history_->SubscribeTrace([this](const AgentTraceRef& ref){ if (ref==inspecting_ && dock_->isVisible()) Refresh(); });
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

void AgentInspectorUI::InspectTrace(const AgentTraceRef& ref) {
    if(inspecting_!=ref) cutoff_=-1;
    inspecting_=ref;
    Inspect(ref.sessionId,ref.taskId,true);
    Refresh();
}
void AgentInspectorUI::Replay(const AgentTraceRef& ref,qint64 cutoff) {
    if(ref!=inspecting_ || cutoff_==cutoff) return;
    cutoff_=cutoff;Refresh();
}
void AgentInspectorUI::LeaveTrace() { cutoff_=-1; inspecting_={}; Hide(); }
void AgentInspectorUI::FollowSession() {
    const QString id = sessions_->ActiveSessionId(projects_->ActiveProjectId());
    if (id == sessionId_) return;
    inspecting_={};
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
    ContextBudgetSnapshot budget, review;
    bool autoReview = false, historicalMain = false;
    if (!sessionId_.isEmpty()) {
        const auto tasks = tasks_->Records(sessionId_);
        const auto runs = runs_->Records(sessionId_);
        if (taskId_.isEmpty()) {
            const auto chat = sessions_->Conversation(sessionId_);
            title = QStringLiteral("主 Agent");
            text = QStringLiteral("状态  ") + AgentPresentation::mainState(chat, tasks, runs);
            if (!chat.error.isEmpty()) text += "\n" + sessionErrorText(chat.error);
            const QString goal = AgentPresentation::currentGoal(chat);
            if (!goal.isEmpty()) text += QStringLiteral("\n\n本轮目标\n") + goal;
            turnId = inspecting_.parentTurnId.isEmpty() ? chat.lastTurnId : inspecting_.parentTurnId;
            if (!inspecting_.parentTurnId.isEmpty()) {
                text.clear();
                for (const auto& node : history_->Agents(inspecting_)) if (node.taskId.isEmpty())
                    text=QStringLiteral("轮次 %1\n状态 %2\n%3").arg(turnId,AgentPresentation::state(node.status),
                        node.status=="failed" ? sessionErrorText(node.activity) : node.activity);
            }
            for (const auto& session : sessions_->Sessions(projects_->ActiveProjectId())) {
                if (session.id != sessionId_) continue;
                threadId = inspecting_.parentThreadId.isEmpty() ? session.threadId : inspecting_.parentThreadId;
                historicalMain = !inspecting_.parentTurnId.isEmpty() && (threadId != session.threadId || turnId != chat.lastTurnId);
                inspectedRole_ = session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
                autoReview = session.approvalMode == AgentApprovalMode::AutoReview;
                break;
            }
            for (const auto& task : tasks) if (task.parentTurnId == turnId && task.parentThreadId == threadId) {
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

                text = QStringLiteral("状态  %1\n工具权限  %2\n\n目标\n%3\n\n派单范围\n%4")
                    .arg(AgentPresentation::state(run.status),
                         task.spec.kind == "test" ? QStringLiteral("项目读取、Codex 原生终端（受执行策略约束）") : QStringLiteral("项目只读"),
                         task.spec.goal, task.spec.scope);
                if (!task.spec.input.isEmpty()) text += QStringLiteral("\n\n输入材料\n") + task.spec.input;
                text += QStringLiteral("\n\n完成条件\n") + task.spec.acceptance;
                if (!run.activity.isEmpty()) text += QStringLiteral("\n\n最近操作\n") +
                    (run.status=="failed" ? sessionErrorText(run.activity) : run.activity);
                if (!run.result.isEmpty()) text += QStringLiteral("\n\n执行结果\n") +
                    (run.status=="failed" ? failedRunText(run.result) : run.result);
                break;
            }
        }
        const auto agent = taskId_.isEmpty() ? sessionId_ : taskId_;
        budget = budgets_->Snapshot(agent, inspectedRole_);
        review = budgets_->Snapshot(GuardianContextId(agent), AgentContextRole::Guardian);
        autoReview |= review.requests > 0;
        const auto windowText = [](int target) {
            return target ? QStringLiteral("%1K").arg(target / 1024) : QStringLiteral("服务默认");
        };
        ui_.agentWindow->setText(windowText(budget.targetTokens));
        if (autoReview) ui_.reviewWindow->setText(windowText(review.targetTokens));
        if (!historicalMain && budget.lastRejected) text += "\n" + sessionErrorText(budget.lastDecision);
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
    if (historicalMain) autoReview = false;
    ui_.agentTitle->setText(title);
    for(QWidget* w : QList<QWidget*>{ui_.agentWindowLabel,ui_.agentWindow,ui_.reviewWindowLabel,ui_.reviewWindow}) w->hide();
    QString html;
    const auto block=[](const QString& heading, const QString& body) {
        return "<p style='margin-top:14px;margin-bottom:7px;font-size:14px;color:#213b2d'><b>"+heading+"</b></p>"+body;
    };
    const auto plain=[](const QString& value){return value.toHtmlEscaped().replace('\n',"<br>");};
    const auto field=[&](const QString& key,const QString& val) {
        return "<tr><td width='62'><span style='color:#65756a'>"+key+"</span></td><td>"+plain(val)+"</td></tr>";
    };
    if(!sessionId_.isEmpty()){
        QString projectName,sessionName,goal,accept,status,activity,latestCall;
        AgentTraceEvent latestResult;
        for(const auto& p:projects_->Projects()) if(p.id==projects_->ActiveProjectId()) projectName=p.name;
        for(const auto& s:sessions_->Sessions(projects_->ActiveProjectId())) if(s.id==sessionId_) sessionName=s.name;
        for(const auto& t:tasks_->Records(sessionId_)) if(t.id==taskId_) {goal=t.spec.goal;accept=t.spec.acceptance;}
        const auto events=history_->Timeline(inspecting_,cutoff_);
        QString failure;
        bool awaitingReceipt=false;
        QSet<QString> completedCalls;
        QHash<QString,AgentTraceEvent> starts;
        for(const auto& e:events) {
            if(e.kind=="state") {
                status=e.itemId;
                failure=status=="failed" ? (taskId_.isEmpty() ? sessionErrorText(e.text) : failedRunText(e.text)) : QString{};
            }
            if(e.kind=="work-note"||e.kind=="summary"||e.kind=="answer"||e.kind=="progress") activity=e.text;
            if(e.kind=="tool-start") starts.insert(e.itemId,e);
            if(e.kind=="tool-result") {
                completedCalls.insert(e.itemId);
                latestCall=TracePresentation::toolAction(starts.value(e.itemId));
                latestResult=e;
            }
        }
        for (auto it=events.crbegin(); it!=events.crend(); ++it) {
            if (it->kind=="tool-start" && !completedCalls.contains(it->itemId)) {
                latestCall=TracePresentation::toolAction(*it);
                awaitingReceipt=true;
                break;
            }
        }
        const auto view=TracePresentation::overview(events);
        if (!failure.isEmpty()) activity=failure;
        else if (!view.result.isEmpty()) activity=view.result;
        const auto stamp=events.isEmpty() || !events.last().observedMs ? QString{} : QDateTime::fromMSecsSinceEpoch(events.last().observedMs).toString("HH:mm:ss");
        html="<p style='color:#586c60'>"+plain(sessionName)+(taskId_.isEmpty()?QStringLiteral(" · 主 Agent"):QStringLiteral(" · 子 Agent"))+"</p>";
        html+="<table width='100%' cellpadding='10' cellspacing='0'><tr><td bgcolor='#e8f1e6'><span style='color:#42674e'>● "+plain(TracePresentation::state(status))+"　"+stamp+"</span>"
              "<p>"+plain(activity.simplified().left(220))+"</p></td></tr></table>";
        if(!latestCall.isEmpty()) {
            if (awaitingReceipt && TracePresentation::ended(view.status)) latestCall+=QStringLiteral(" · 未收到回执");
            const auto heading=awaitingReceipt && !TracePresentation::ended(view.status) ? QStringLiteral("当前工具调用") : QStringLiteral("最近工具调用");
            html+=block(heading,"<table width='100%' cellpadding='9' cellspacing='0'><tr><td bgcolor='#24382d'><span style='color:#f3f8f0'>"+plain(latestCall)+"</span></td></tr></table>");
        }
        const auto work=sessions_->CollaborationTurn(sessionId_,inspecting_.parentTurnId);
        QString facts=field(QStringLiteral("项目"),projectName)+field(QStringLiteral("会话"),sessionName);
        if(!taskId_.isEmpty()) facts+=field(QStringLiteral("上级"),QStringLiteral("主 Agent"));
        const auto ticket=work.number ? work.number : view.ticket;
        facts+=field(QStringLiteral("工单"),ticket ? "#"+QString::number(ticket):QStringLiteral("无关联工单"));
        html+=block(QStringLiteral("任务归属"),"<table width='100%' cellspacing='0' cellpadding='3'>"+facts+"</table>");
        if(cutoff_<0 && !historicalMain) {
            QString usage=QStringLiteral("预算 %1K").arg(budget.effectiveTokens/1024);
            if(budget.requests) usage+="<br>"+plain(AgentPresentation::budgetUsage(budget));
            if(budget.lastInputTokens>=0 && budget.effectiveTokens>0) {
                const auto pct=100LL*budget.lastInputTokens/budget.effectiveTokens;
                usage+=(budget.lastOutputTokens>=0 ? QStringLiteral("<br>服务回报输入占预算 %1%")
                                                  : QStringLiteral("<br>提交前输入占预算 %1%")).arg(pct);
                if(pct>0 && pct<100) usage+="<table width='100%' cellspacing='0' cellpadding='0'><tr><td width='"+QString::number(pct)+"%' bgcolor='#679670' style='font-size:4px'>&nbsp;</td><td bgcolor='#dce6d8' style='font-size:4px'>&nbsp;</td></tr></table>";
            }
            if(autoReview) {
                usage+=QStringLiteral("<br>审批 Agent：")+ui_.reviewWindow->text().toHtmlEscaped();
                if(review.requests) usage+=" · "+plain(AgentPresentation::budgetUsage(review));
            }
            html+=block(QStringLiteral("Agent 上下文"),usage);
        }
        if(!goal.isEmpty()) html+=block(QStringLiteral("任务与验收"),plain(goal)+"<br>"+plain(accept));
        if(!awaitingReceipt && !latestResult.text.isEmpty())
            html+=block(QStringLiteral("相关证据"),ToolReceiptPresentation::render(starts.value(latestResult.itemId),latestResult,true));
        if(cutoff_<0 && !text.isEmpty() && view.result.isEmpty()) html+=block(QStringLiteral("执行详情"),plain(text));
    }
    if(html!=previousHtml_) {
        auto* scroll=ui_.agentDetails->verticalScrollBar();const auto pos=scroll->value();
        previousHtml_=html;ui_.agentDetails->setHtml(html);scroll->setValue(pos);
    }
}

void AgentInspectorUI::Show() { if (dock_) { dock_->show(); dock_->raise(); } }
void AgentInspectorUI::Hide() { if (dock_) dock_->hide(); }

void AgentInspectorUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (traceSubscription_) history_->UnsubscribeTrace(traceSubscription_);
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

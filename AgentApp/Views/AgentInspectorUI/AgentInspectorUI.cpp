#include "AgentInspectorUI.h"
#include "TracePresentation.h"
#include "SessionErrorText.h"
#include "ToolReceiptPresentation.h"
#include "AgentPresentation.h"
#include "CommandPresentation.h"
#include "IContextBudgetModule.h"
#include "ProjectToolPresentation.h"
#include "../../Modules/Shared/SessionActivity.h"
#include <QAbstractTextDocumentLayout>
#include <QDockWidget>
#include <QScrollBar>
#include <QDateTime>
#include <QTextBrowser>
#include <QTimer>
#include <algorithm>

bool AgentInspectorUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tasks_, AgentTaskModule) || !AgentGetModule(api, runs_, AgentRunModule)
        || !AgentGetModule(api, tools_, ToolRunModule)
        || !AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, budgets_, ContextBudgetModule))
        return false;
    history_ = api->GetAgentModule<IAgentHistory>("AgentRunModule");
    if (!history_) return false;
    panel_ = new QWidget;
    refreshTimer_ = new QTimer(panel_);
    refreshTimer_->setSingleShot(true);
    // The timeline timer is armed by the same trace notification. Return to
    // Qt before laying out the inspector, folding in changes until delivery.
    QObject::connect(refreshTimer_, &QTimer::timeout, panel_, [this] {
        if (!refreshPending_ || refreshTimer_->isActive()) return;
        refreshPending_ = false;
        if (dock_->isVisible() && cutoff_ < 0) Refresh();
    }, Qt::QueuedConnection);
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
    ui_.agentDetails->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    dock_ = api->AddDock("AgentInspectorUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    QObject::connect(ui_.agentDetails->document()->documentLayout(),&QAbstractTextDocumentLayout::documentSizeChanged,
        panel_,[this] {
            if (dock_->isVisible() && commandWidth_ && commandWidth_!=ui_.agentDetails->viewport()->width()) Refresh();
        },Qt::QueuedConnection);
    Hide();
    QObject::connect(dock_, &QDockWidget::visibilityChanged, panel_, [this](bool visible) {
        if (visible) Refresh();
    });
    return true;
}

bool AgentInspectorUI::Launch(AgentApp::AgentViewApi*) {
    traceSubscription_ = history_->SubscribeTrace([this](const AgentTraceRef& ref) {
        if (ref==summary_.actor) summary_={};
        if (ref==inspecting_) QueueRefresh();
    });
    const auto changed = [this](const QString& id) { if (sessionId_ == id) QueueRefresh(); };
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
        if (id == inspected || id == GuardianContextId(inspected)) QueueRefresh();
    });
    FollowSession();
    return projectSub_ && sessionSub_ && taskSub_ && runSub_ && toolSub_ && approvalSub_ && budgetSub_;
}

void AgentInspectorUI::InspectTrace(const AgentTraceRef& ref) {
    if (ref.sessionId != sessions_->ActiveSessionId(projects_->ActiveProjectId())) return;
    const bool switched=inspecting_!=ref;
    if (switched) cutoff_=-1;
    inspecting_=ref;
    sessionId_=ref.sessionId;
    taskId_=ref.taskId;
    if (dock_->isVisible()) Refresh();
    Show();
    if (switched) ui_.agentDetails->verticalScrollBar()->setValue(0);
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
    cutoff_=-1;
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

void AgentInspectorUI::QueueRefresh() {
    // Live changes can arrive from several subscriptions in the same batch.
    // A pinned replay stays immutable until the cursor or selected actor changes.
    if (refreshPending_ || cutoff_ >= 0 || !dock_->isVisible()) return;
    refreshPending_ = true;
    refreshTimer_->start(120);
}

void AgentInspectorUI::RefreshSummary() {
    if (summary_.actor==inspecting_ && summary_.cutoff==cutoff_) return;
    summary_={};
    summary_.actor=inspecting_;
    summary_.cutoff=cutoff_;
    if (inspecting_.parentTurnId.isEmpty()) return;
    const auto events=history_->DisplayTimeline(inspecting_,cutoff_);
    const auto view=TracePresentation::overview(events);
    summary_.status=view.status;
    summary_.ticket=view.ticket;
    summary_.hasResult=!view.result.isEmpty();
    if (!events.isEmpty() && events.last().observedMs)
        summary_.stamp=QDateTime::fromMSecsSinceEpoch(events.last().observedMs).toString("HH:mm:ss");
    const AgentTraceEvent *latest=nullptr, *start=nullptr;
    QString failure;
    QSet<QString> calls, completed;
    for (auto it=events.crbegin(); it!=events.crend(); ++it) {
        const auto& event=*it;
        if (event.kind=="state" && event.itemId=="failed" && view.status=="failed" && failure.isEmpty())
            failure=inspecting_.taskId.isEmpty() ? sessionErrorText(event.text) : failedRunText(event.text);
        if (summary_.activity.isEmpty() && (event.kind=="work-note" || event.kind=="summary" ||
            event.kind=="answer" || event.kind=="progress" || event.kind=="plan")) summary_.activity=event.text;
        if (event.kind=="tool-result") {
            completed.insert(event.itemId);
            if (!latest) latest=&event;
        }
        if (event.kind!="tool-start") continue;
        calls.insert(event.itemId);
        if (!start && latest && latest->itemId==event.itemId) start=&event;
        if (!summary_.pending && !completed.contains(event.itemId)) {
            summary_.pending=true;
            summary_.call=TracePresentation::toolAction(event);
            if (event.text=="commandExecution") summary_.commandStart=event;
        }
    }
    summary_.calls=calls.size();
    summary_.receipts=completed.size();
    if (!failure.isEmpty()) summary_.activity=failure;
    else if (summary_.hasResult) summary_.activity=view.result;
    summary_.activity=summary_.activity.simplified().left(220);
    if (summary_.pending && TracePresentation::ended(view.status)) summary_.call+=QStringLiteral(" · 未收到回执");
    if (!summary_.pending && start) summary_.call=TracePresentation::toolAction(*start);
    if (!summary_.pending && latest && ((start && start->text=="commandExecution") ||
        (!start && latest->toolTarget.contains("status")))) {
        if (start) summary_.commandStart=*start;
        summary_.commandResult=*latest;
    } else if (!summary_.pending && latest && !latest->text.isEmpty())
        summary_.evidence=ToolReceiptPresentation::render(start ? *start : AgentTraceEvent{},*latest,true);
}

void AgentInspectorUI::Refresh() {
    refreshTimer_->stop();
    refreshPending_ = false;
    QString title, text, sessionName, goal, accept;
    AgentRunRecord child;
    ContextBudgetSnapshot budget, review;
    bool autoReview = false, historicalMain = false, budgetAvailable = false;
    if (!sessionId_.isEmpty()) {
        const bool main = taskId_.isEmpty();
        const bool selectedTurn = !inspecting_.parentTurnId.isEmpty();
        const auto chat = main || !selectedTurn ? sessions_->Conversation(sessionId_) : AgentConversation{};
        AgentTraceRef ref{sessionId_, inspecting_.parentThreadId,
                          selectedTurn ? inspecting_.parentTurnId : chat.lastTurnId, taskId_};
        for (const auto& session : sessions_->Sessions(projects_->ActiveProjectId())) {
            if (session.id != sessionId_) continue;
            sessionName = session.name;
            if (ref.parentThreadId.isEmpty()) ref.parentThreadId = session.threadId;
            if (main) {
                historicalMain = selectedTurn && (ref.parentThreadId != session.threadId || ref.parentTurnId != chat.lastTurnId);
                inspectedRole_ = session.parentSessionId.isEmpty() ? AgentContextRole::ProjectLead : AgentContextRole::ComponentLead;
                autoReview = session.approvalMode == AgentApprovalMode::AutoReview;
            }
            break;
        }
        const auto snapshot = SessionActivity::capture(*tasks_, *runs_, ref);
        if (main) {
            title = QStringLiteral("主 Agent");
            int activeChildren = 0;
            QString children;
            for (const auto& task : snapshot.tasks) {
                const auto run = snapshot.runFor(task.id);
                if (AgentPresentation::active(run.status)) ++activeChildren;
                children += QStringLiteral("\n\n子任务  %1\n%2").arg(task.spec.title, AgentPresentation::state(run.status));
            }
            if (selectedTurn) {
                text = QStringLiteral("轮次 %1").arg(ref.parentTurnId);
            } else {
                text = QStringLiteral("状态  ") + AgentPresentation::mainState(chat, activeChildren);
                if (!chat.error.isEmpty()) text += "\n" + sessionErrorText(chat.error);
                const auto currentGoal = AgentPresentation::currentGoal(chat);
                if (!currentGoal.isEmpty()) text += QStringLiteral("\n\n本轮目标\n") + currentGoal;
            }
            text += children;
        } else {
            for (const auto& task : snapshot.tasks) if (task.id == taskId_) {
                const auto run = snapshot.runFor(task.id);
                title = task.spec.title;
                child = run;
                goal = task.spec.goal;
                accept = task.spec.acceptance;
                inspectedRole_ = ChildContextRole(task.spec.kind);

                text = QStringLiteral("状态  %1\n工具权限  %2\n\n目标\n%3\n\n派单范围\n%4")
                    .arg(AgentPresentation::state(run.status),
                         task.spec.kind == "test" ? QStringLiteral("项目只读，仅可在隔离副本中运行已有测试") : QStringLiteral("项目只读"),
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
        // Unbound defaults are useful for the next session turn only.
        budgetAvailable = main || budget.hasBinding;
        autoReview |= review.requests > 0;
        const auto windowText = [](int target) {
            return target ? QStringLiteral("%1K").arg(target / 1024) : QStringLiteral("服务默认");
        };
        ui_.agentWindow->setText(budgetAvailable ? windowText(budget.targetTokens) : QStringLiteral("预算用量不可用"));
        ui_.reviewWindow->setText(review.hasBinding ? windowText(review.targetTokens) : QStringLiteral("预算用量不可用"));
        if (!historicalMain && budgetAvailable && budget.lastRejected) text += "\n" + sessionErrorText(budget.lastDecision);
    }
    if (historicalMain) autoReview = false;
    ui_.agentTitle->setText(title);
    for(QWidget* w : QList<QWidget*>{ui_.agentWindowLabel,ui_.agentWindow,ui_.reviewWindowLabel,ui_.reviewWindow}) w->hide();
    QString html;
    commandWidth_=0;
    const auto block=[](const QString& heading, const QString& body) {
        return "<p style='margin-top:14px;margin-bottom:7px;font-size:14px;color:#213b2d'><b>"+heading+"</b></p>"+body;
    };
    const auto plain=[](const QString& value){return value.toHtmlEscaped().replace('\n',"<br>");};
    const auto field=[&](const QString& key,const QString& val) {
        return "<p style='margin:4px 0'><span style='color:#65756a'>"+key+"　</span>"+plain(val)+"</p>";
    };
    if(!sessionId_.isEmpty()){
        QString projectName;
        for(const auto& p:projects_->Projects()) if(p.id==projects_->ActiveProjectId()) projectName=p.name;
        RefreshSummary();
        html="<p style='color:#586c60'>"+plain(sessionName)+(taskId_.isEmpty()?QStringLiteral(" · 主 Agent"):QStringLiteral(" · 子 Agent"))+"</p>";
        html+="<p style='background-color:#e8f1e6;color:#42674e'>● "+plain(TracePresentation::state(summary_.status))+"　"+summary_.stamp+
              "<br>"+plain(summary_.activity)+"</p>";
        auto call = summary_.call;
        auto evidence = summary_.evidence;
        if (summary_.commandStart.sequence || summary_.commandResult.sequence) {
            const auto* start = summary_.commandStart.sequence ? &summary_.commandStart : nullptr;
            const auto* result = summary_.commandResult.sequence ? &summary_.commandResult : nullptr;
            const auto& id = start ? start->itemId : result->itemId;
            const auto records = cutoff_<0 ? approvals_->Records(sessionId_) : QList<ProjectCommandRecord>{};
            const auto found = std::find_if(records.crbegin(),records.crend(),[&](const auto& row) {
                return row.callId==id && CommandPresentation::belongsTo(row,inspecting_,child);
            });
            auto command = CommandPresentation::details(start,result,
                found==records.crend() ? nullptr : &*found,cutoff_<0);
            if (!result && TracePresentation::ended(summary_.status) && command.state=="running")
                command.state="unknown";
            call = (command.scriptOffset ? QStringLiteral("PowerShell 命令 · ") : QStringLiteral("命令 · ")) + command.label();
            commandWidth_=ui_.agentDetails->viewport()->width();
            const QFontMetricsF metrics(ui_.agentDetails->document()->defaultFont(),ui_.agentDetails->viewport());
            if (!command.command.isEmpty())
                call += '\n' + CommandPresentation::summary(command,metrics,commandWidth_-12);
            if (!command.output.isEmpty()) {
                const bool clipped = command.output.size()>480 || command.outputTruncated;
                evidence = plain(command.output.left(480)) + (clipped ? QStringLiteral("…") : QString{});
            }
        }
        if(!call.isEmpty()) {
            const auto heading=summary_.pending && !TracePresentation::ended(summary_.status) ? QStringLiteral("当前工具调用") : QStringLiteral("最近工具调用");
            html+=block(heading,"<p style='background-color:#24382d;color:#f3f8f0'>"+plain(call)+"</p>");
        }
        const auto work=sessions_->CollaborationTurn(sessionId_,inspecting_.parentTurnId);
        QString facts=field(QStringLiteral("项目"),projectName)+field(QStringLiteral("会话"),sessionName);
        if(!taskId_.isEmpty()) facts+=field(QStringLiteral("上级"),QStringLiteral("主 Agent"));
        const auto ticket=work.number ? work.number : summary_.ticket;
        facts+=field(QStringLiteral("工单"),ticket ? "#"+QString::number(ticket):QStringLiteral("无关联工单"));
        html+=block(QStringLiteral("任务归属"),facts);
        if(cutoff_<0 && !historicalMain) {
            QString usage=budgetAvailable ? QStringLiteral("预算 %1K").arg(budget.effectiveTokens/1024)
                                          : QStringLiteral("预算用量不可用");
            if(budgetAvailable && budget.requests) usage+="<br>"+plain(AgentPresentation::budgetUsage(budget));
            if(budgetAvailable && budget.lastInputTokens>=0 && budget.effectiveTokens>0) {
                const auto pct=100LL*budget.lastInputTokens/budget.effectiveTokens;
                usage+=(budget.lastOutputTokens>=0 ? QStringLiteral("<br>服务回报输入占预算 %1%")
                                                  : QStringLiteral("<br>提交前输入占预算 %1%")).arg(pct);
                if(pct>0 && pct<100) usage+="<table width='100%' cellspacing='0' cellpadding='0'><tr><td width='"+QString::number(pct)+"%' bgcolor='#679670' style='font-size:4px'>&nbsp;</td><td bgcolor='#dce6d8' style='font-size:4px'>&nbsp;</td></tr></table>";
            }
            if(autoReview) {
                usage+=QStringLiteral("<br>审批 Agent：")+ui_.reviewWindow->text().toHtmlEscaped();
                if(review.hasBinding && review.requests) usage+=" · "+plain(AgentPresentation::budgetUsage(review));
            }
            html+=block(QStringLiteral("Agent 上下文"),usage);
            const auto taskUsage = budgetAvailable ? AgentPresentation::taskUsage(budget.taskUsage) : QString{};
            if (!taskUsage.isEmpty()) {
                html+=block(QStringLiteral("任务用量"),plain(taskUsage)+"<br>"+plain(AgentPresentation::taskUsageNote(budget.taskUsage)));
            }
        }
        if(!goal.isEmpty()) html+=block(QStringLiteral("任务与验收"),plain(goal)+"<br>"+plain(accept));
        if(!evidence.isEmpty()) html+=block(QStringLiteral("相关证据"),evidence);
        // The central trace owns individual commands and receipts. The inspector
        // stays bounded even when the current turn contains thousands of calls.
        if(summary_.calls)
            html+=block(QStringLiteral("执行记录"),QStringLiteral("%1 次工具调用 · %2 条回执").arg(summary_.calls).arg(summary_.receipts));
        if(cutoff_<0 && !text.isEmpty() && !summary_.hasResult) html+=block(QStringLiteral("执行详情"),plain(text));
    }
    if(html!=previousHtml_) {
        auto* scroll=ui_.agentDetails->verticalScrollBar();const auto pos=scroll->value();
        // Reflow the finished document once, without a transient empty panel.
        auto* document=ui_.agentDetails->document();
        document->setLayoutEnabled(false);
        ui_.agentDetails->setHtml(html);
        document->setLayoutEnabled(true);
        previousHtml_=html;
        scroll->setValue(pos);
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

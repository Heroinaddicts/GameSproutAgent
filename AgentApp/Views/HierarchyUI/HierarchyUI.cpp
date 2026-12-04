#include "HierarchyUI.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"
#include "AgentPresentation.h"
#include "IAgentInspectorUI.h"
#include "ICollaborationUI.h"
#include "CollaborationPresentation.h"

#include <QDockWidget>
#include <QHash>
#include <QHeaderView>
#include <QSignalBlocker>

namespace {
constexpr int KindRole = Qt::UserRole + 1;
constexpr int TaskRole = Qt::UserRole + 2;
constexpr int RequestRole = Qt::UserRole + 3;
qint64 requestAt(const QTreeWidgetItem* row, int column) {
    const auto number = row->data(0, RequestRole).toLongLong();
    return number || column != 2 ? number : row->data(2, RequestRole).toLongLong();
}
void ShowActivity(QTreeWidgetItem* item, const AgentConversation& state) {
    QString status;
    if (!state.error.isEmpty()) status = QStringLiteral("有错误");
    else if (state.busy) {
        status = item->data(1, Qt::UserRole).toString();
        if (status.isEmpty()) status = QStringLiteral("进行中");
    }
    item->setText(1, status);
    item->setToolTip(1, state.error.isEmpty() ? status.toHtmlEscaped() : state.error.toHtmlEscaped());
}
}

bool HierarchyUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, tools_, ToolRunModule) || !AgentGetModule(api, approvals_, ApprovalModule)
        || !AgentGetModule(api, runs_, AgentRunModule) || !AgentGetModule(api, tasks_, AgentTaskModule)
        || !AgentGetView(api, inspector_, AgentInspectorUI) || !AgentGetModule(api, collaboration_, CollaborationModule)
        || !AgentGetView(api, collaborationUI_, CollaborationUI)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.sessionTree->header()->setStretchLastSection(false);
    ui_.sessionTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    ui_.sessionTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    ui_.sessionTree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    ui_.sessionTree->setColumnHidden(2, true);
    ui_.sessionTree->header()->setMaximumSectionSize(210);
    ui_.sessionTree->setIndentation(13);
    ui_.hierarchyError->hide();
    dock_ = api->AddDock("HierarchyUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    QObject::connect(ui_.createSessionButton, &QPushButton::clicked, panel_, [this] { CreateSession(); });
    QObject::connect(ui_.sessionNameEdit, &QLineEdit::returnPressed, panel_, [this] { CreateSession(); });
    QObject::connect(ui_.openCollaboration, &QPushButton::clicked, panel_, [this] { collaborationUI_->Show(); });
    QObject::connect(ui_.sessionTree, &QTreeWidget::currentItemChanged, panel_, [this](QTreeWidgetItem* item) {
        if (!item || !item->parent()) return;
        const QString sessionId = item->data(0, Qt::UserRole).toString();
        const auto request = requestAt(item, ui_.sessionTree->currentColumn());
        QString error;
        if (!sessions_->SelectSession(displayedProject_, sessionId, error)) RefreshTree();
        else if (request) collaborationUI_->Inspect(sessionId, request);
        else if (item->data(0, KindRole).isValid())
            inspector_->Inspect(sessionId, item->data(0, TaskRole).toString());
        else {
            item->setExpanded(true);
            inspector_->Inspect(sessionId, {}, false);
        }
        SetError(error);
    });
    QObject::connect(ui_.sessionTree, &QTreeWidget::itemClicked, panel_, [this](QTreeWidgetItem* item, int column) {
        if (!item) return;
        const auto request = requestAt(item, column);
        if (request) collaborationUI_->Inspect(item->data(0, Qt::UserRole).toString(), request);
        else if (item->data(0, KindRole).isValid())
            inspector_->Inspect(item->data(0, Qt::UserRole).toString(), item->data(0, TaskRole).toString());
    });
    return true;
}

bool HierarchyUI::Launch(AgentApp::AgentViewApi*) {
    toolSubscription_ = tools_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    taskSubscription_ = tasks_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    runSubscription_ = runs_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    collaborationSubscription_ = collaboration_->Subscribe([this](const QString& projectId, qint64) {
        if (projectId == displayedProject_) RefreshCollaborations();
    });
    projectSubscription_ = projects_->Subscribe([this] { RefreshTree(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) RefreshTree();
        else RefreshActivity(id);
    });
    RefreshTree();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && approvalSubscription_ && runSubscription_ && taskSubscription_ && collaborationSubscription_;
}

void HierarchyUI::RefreshTree() {
    QSignalBlocker guard(ui_.sessionTree);
    const auto projectId = projects_->ActiveProjectId();
    if (displayedProject_ != projectId) {
        ui_.sessionTree->clear();
        ui_.sessionNameEdit->clear();
        SetError({});
        displayedProject_ = projectId;
    }
    ui_.sessionNameEdit->setEnabled(!projectId.isEmpty());
    ui_.createSessionButton->setEnabled(!projectId.isEmpty());
    ui_.openCollaboration->setEnabled(!sessions_->ActiveSessionId(projectId).isEmpty());
    if (projectId.isEmpty()) ui_.sessionTree->setColumnHidden(2, true);
    if (projectId.isEmpty()) return;
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) {
        for (const auto& project : projects_->Projects()) {
            if (project.id != projectId) continue;
            root = new QTreeWidgetItem(ui_.sessionTree, {project.name});
            root->setToolTip(0, project.path);
            root->setFlags(root->flags() & ~Qt::ItemIsSelectable);
            root->setExpanded(true);
            break;
        }
    }
    if (!root) return;
    const auto list = sessions_->Sessions(projectId);
    const auto active = sessions_->ActiveSessionId(projectId);
    const bool added = list.size() > root->childCount();
    for (int index = 0; index < list.size(); ++index) {
        const auto& session = list[index];
        auto* item = root->child(index);
        if (!item) item = new QTreeWidgetItem(root);
        item->setText(0, session.name);
        item->setData(0, Qt::UserRole, session.id);
        const auto conversation = sessions_->Conversation(session.id);
        if (conversation.busy) RefreshToolActivity(item, session.id);
        else item->setData(1, Qt::UserRole, QString());
        ShowActivity(item, conversation);
        RefreshAgents(item, session.id);
        if (session.id == active) {
            const auto* selected = ui_.sessionTree->currentItem();
            if (!selected || selected->data(0, Qt::UserRole).toString() != active) {
                ui_.sessionTree->setCurrentItem(item);
                item->setExpanded(true);
            }
        }
    }
    while (root->childCount() > list.size()) delete root->takeChild(root->childCount() - 1);
    if (added) root->setExpanded(true);
    RefreshCollaborations();
}

void HierarchyUI::RefreshCollaborations() {
    QSignalBlocker guard(ui_.sessionTree);
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) return;
    QHash<QString,QString> names;
    for (const auto& session : sessions_->Sessions(displayedProject_)) names.insert(session.id, session.name);
    bool any = false;
    for (int i = 0; i < root->childCount(); ++i) {
        auto* session = root->child(i);
        const auto id = session->data(0, Qt::UserRole).toString();
        const auto records = collaboration_->Requests(displayedProject_, id);
        any |= !records.isEmpty();
        QStringList lines;
        QString summary;
        qint64 primary = 0;
        int best = -1;
        for (int j = 0; j < records.size(); ++j) {
            const auto& r = records[j];
            const bool unread = CollaborationPresentation::unread(r,id);
            const bool outgoing = r.requesterId == id;
            const auto label = QStringLiteral("%1 #%2 %3 %4").arg(CollaborationPresentation::direction(r,id)).arg(r.number)
                .arg(outgoing ? QStringLiteral("→") : QStringLiteral("←"), names.value(outgoing ? r.responderId : r.requesterId));
            const auto state = CollaborationPresentation::state(r.status);
            auto* node = session->child(j + 1); // The main Agent stays at row zero.
            if (!node) node = new QTreeWidgetItem(session);
            node->setText(0, label + " · " + r.title);
            node->setText(1, state);
            node->setData(0, KindRole, "collaboration");
            node->setData(0, Qt::UserRole, id);
            node->setData(0, RequestRole, r.number);
            auto font = node->font(0);
            font.setBold(unread);
            node->setFont(0, font);
            lines << (label + " · " + state + " · " + r.title).toHtmlEscaped();
            const int priority = (r.status == "signed" || r.status == "withdrawn" ? 0 : 2) + (unread ? 1 : 0);
            if (priority > best || (priority == best && r.number > primary)) {
                best = priority; primary = r.number; summary = label + " · " + state;
            }
        }
        while (session->childCount() > records.size() + 1) delete session->takeChild(session->childCount() - 1);
        if (records.size() > 1) summary += QStringLiteral(" +%1").arg(records.size() - 1);
        session->setText(2, summary);
        session->setToolTip(2, lines.join("<br>"));
        session->setData(2, RequestRole, primary);
    }
    ui_.sessionTree->setColumnHidden(2, !any);
}

void HierarchyUI::RefreshAgents(QTreeWidgetItem* item, const QString& id) {
    auto* main = item->child(0);
    if (!main) {
        main = new QTreeWidgetItem(item, {QStringLiteral("主 Agent")});
        main->setData(0, Qt::UserRole, id);
        main->setData(0, KindRole, "main");
        main->setExpanded(true);
    }
    const auto chat = sessions_->Conversation(id);
    const auto runs = runs_->Records(id);
    const auto tasks = tasks_->Records(id);
    const auto mainState = AgentPresentation::mainState(chat, tasks, runs);
    const auto goal = AgentPresentation::currentGoal(chat).left(200).simplified();
    main->setText(0, chat.busy && !goal.isEmpty() ? QStringLiteral("主 Agent · ") + goal.left(50) : QStringLiteral("主 Agent"));
    main->setText(1, mainState);
    main->setToolTip(0, (goal.isEmpty() ? mainState : goal).toHtmlEscaped());
    main->setToolTip(1, main->toolTip(0));
    int active = 0;
    for (int i = 0; i < tasks.size(); ++i) {
        const auto& task = tasks[i];
        const auto run = AgentPresentation::taskRun(runs, task.id);
        // Preserve the selected task if two ledger records share a creation timestamp.
        auto* child = main->child(i);
        if (!child || child->data(0, TaskRole).toString() != task.id) {
            child = new QTreeWidgetItem;
            main->insertChild(i, child);
        }
        child->setData(0, Qt::UserRole, id);
        child->setData(0, KindRole, "child");
        child->setData(0, TaskRole, task.id);
        child->setText(0, task.spec.title);
        const QString state = AgentPresentation::state(run.status);
        const bool working = AgentPresentation::active(run.status);
        if (working) ++active;
        child->setText(1, working && !run.activity.isEmpty() ? run.activity : state);
        child->setToolTip(0, (task.spec.goal + "\n" + state).toHtmlEscaped());
        child->setToolTip(1, (state + "\n" + run.activity).toHtmlEscaped());
    }
    while (main->childCount() > tasks.size()) delete main->takeChild(main->childCount() - 1);
    if (active && item->data(1, Qt::UserRole).toString().isEmpty())
        item->setText(1, QStringLiteral("%1 个子任务执行中").arg(active));
    // For a main-only turn preserve the actual read / command operation from the session row.
    if (!active && mainState == QStringLiteral("处理本轮请求") && !item->data(1, Qt::UserRole).toString().isEmpty())
        main->setText(1, item->data(1, Qt::UserRole).toString());
}

void HierarchyUI::RefreshToolActivity(QTreeWidgetItem* item, const QString& id) {
    QString action = CommandPresentation::activity(approvals_->Records(id));
    if (!action.isEmpty()) { item->setData(1, Qt::UserRole, action); return; }
    const auto records = tools_->Records(id);
    for (auto it = records.crbegin(); it != records.crend(); ++it) {
        if (it->status == "running") {
            action = QStringLiteral("正在%1").arg(ProjectToolPresentation::action(it->call));
            break;
        }
    }
    item->setData(1, Qt::UserRole, action);
}

void HierarchyUI::ActivityChanged(const QString& id) {
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) return;
    for (int i = 0; i < root->childCount(); ++i) {
        auto* item = root->child(i);
        if (item->data(0, Qt::UserRole).toString() != id) continue;
        RefreshToolActivity(item, id);
        ShowActivity(item, sessions_->Conversation(id));
        RefreshAgents(item, id);
        break;
    }
}

void HierarchyUI::RefreshActivity(const QString& id) {
    auto* root = ui_.sessionTree->topLevelItem(0);
    if (!root) return;
    for (int index = 0; index < root->childCount(); ++index) {
        auto* item = root->child(index);
        if (id != item->data(0, Qt::UserRole).toString()) continue;
        ShowActivity(item, sessions_->Conversation(id));
        RefreshAgents(item, id);
        return;
    }
}

void HierarchyUI::CreateSession() {
    QString error;
    if (sessions_->CreateSession(displayedProject_, ui_.sessionNameEdit->text().trimmed(), error))
        ui_.sessionNameEdit->clear();
    SetError(error);
}

void HierarchyUI::SetError(const QString& error) {
    ui_.hierarchyError->setText(error);
    ui_.hierarchyError->setVisible(!error.isEmpty());
}

void HierarchyUI::Show() {
    if (dock_) {
        dock_->show();
        dock_->raise();
    }
}

void HierarchyUI::Hide() {
    if (dock_) dock_->hide();
}

void HierarchyUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (collaborationSubscription_) collaboration_->Unsubscribe(collaborationSubscription_);
    if (runSubscription_) runs_->Unsubscribe(runSubscription_);
    if (taskSubscription_) tasks_->Unsubscribe(taskSubscription_);
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (toolSubscription_) tools_->Unsubscribe(toolSubscription_);
    toolSubscription_ = 0;
    tools_ = nullptr;
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    projectSubscription_ = sessionSubscription_ = 0;
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
    projects_ = nullptr;
    sessions_ = nullptr;
    displayedProject_.clear();
}

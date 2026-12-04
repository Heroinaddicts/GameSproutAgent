#include "HierarchyUI.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "ProjectToolPresentation.h"
#include "CommandPresentation.h"

#include <QDockWidget>
#include <QHeaderView>
#include <QSignalBlocker>

namespace {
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
        || !AgentGetModule(api, tools_, ToolRunModule) || !AgentGetModule(api, approvals_, ApprovalModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    ui_.sessionTree->header()->setStretchLastSection(false);
    ui_.sessionTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    ui_.sessionTree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    ui_.sessionTree->header()->setMaximumSectionSize(210);
    ui_.hierarchyError->hide();
    dock_ = api->AddDock("HierarchyUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    QObject::connect(ui_.createSessionButton, &QPushButton::clicked, panel_, [this] { CreateSession(); });
    QObject::connect(ui_.sessionNameEdit, &QLineEdit::returnPressed, panel_, [this] { CreateSession(); });
    QObject::connect(ui_.sessionTree, &QTreeWidget::currentItemChanged, panel_, [this](QTreeWidgetItem* item) {
        if (!item || !item->parent()) return;
        const QString sessionId = item->data(0, Qt::UserRole).toString();
        QString error;
        if (!sessions_->SelectSession(displayedProject_, sessionId, error)) RefreshTree();
        SetError(error);
    });
    return true;
}

bool HierarchyUI::Launch(AgentApp::AgentViewApi*) {
    toolSubscription_ = tools_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) { ActivityChanged(id); });
    projectSubscription_ = projects_->Subscribe([this] { RefreshTree(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty()) RefreshTree();
        else RefreshActivity(id);
    });
    RefreshTree();
    return projectSubscription_ && sessionSubscription_ && toolSubscription_ && approvalSubscription_;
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
        if (session.id == active && ui_.sessionTree->currentItem() != item)
            ui_.sessionTree->setCurrentItem(item);
    }
    while (root->childCount() > list.size()) delete root->takeChild(root->childCount() - 1);
    if (added) root->setExpanded(true);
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

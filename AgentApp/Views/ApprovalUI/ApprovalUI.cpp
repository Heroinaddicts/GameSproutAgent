#include "ApprovalUI.h"
#include "AgentPresentation.h"

#include <QDockWidget>
#include <QSignalBlocker>
#include <algorithm>

bool ApprovalUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule) || !AgentGetModule(api, sessions_, SessionModule)
        || !AgentGetModule(api, approvals_, ApprovalModule) || !AgentGetModule(api, tasks_, AgentTaskModule)
        || !AgentGetModule(api, runs_, AgentRunModule)) return false;
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    dock_ = api->AddDock("ApprovalUI", panel_, AgentApp::AgentDockArea::Right);
    if (!dock_) return false;
    Hide();
    ShowDetails();
    ui_.approvalError->hide();
    QObject::connect(ui_.approvalList, &QListWidget::currentRowChanged, panel_, [this] { ShowDetails(); });
    // Clicking approves the request shown at press time, even if a background event changes the selection.
    const auto remember = [this] {
        pressedSession_ = sessionId_;
        const auto* item = ui_.approvalList->currentItem();
        pressedRequest_ = item ? item->data(Qt::UserRole).toString() : QString();
    };
    QObject::connect(ui_.approveCommandButton, &QPushButton::pressed, panel_, remember);
    QObject::connect(ui_.denyCommandButton, &QPushButton::pressed, panel_, remember);
    QObject::connect(ui_.approveCommandButton, &QPushButton::clicked, panel_, [this] { Decide(true); });
    QObject::connect(ui_.denyCommandButton, &QPushButton::clicked, panel_, [this] { Decide(false); });
    return true;
}

bool ApprovalUI::Launch(AgentApp::AgentViewApi*) {
    projectSubscription_ = projects_->Subscribe([this] { SelectSession(); });
    sessionSubscription_ = sessions_->Subscribe([this](const QString& id) { if (id.isEmpty()) SelectSession(); });
    approvalSubscription_ = approvals_->Subscribe([this](const QString& id) { if (sessionId_ == id) Refresh(true); });
    SelectSession();
    return projectSubscription_ && sessionSubscription_ && approvalSubscription_;
}

void ApprovalUI::SelectSession() {
    const auto active = sessions_->ActiveSessionId(projects_->ActiveProjectId());
    if (sessionId_ != active) {
        sessionId_ = active;
        pending_.clear();
        ui_.approvalError->hide();
    }
    ui_.approvalSession->setText(CommandPresentation::sessionTitle(projects_, sessions_, active));
    Refresh(true);
}

void ApprovalUI::Refresh(bool reveal) {
    const auto latest=approvals_->Pending(sessionId_);
    if (pending_.isEmpty() && latest.isEmpty() && !ui_.approvalList->count()) return;
    const auto previous = ui_.approvalList->currentItem();
    const auto request = previous ? previous->data(Qt::UserRole).toString() : QString();
    QList<ProjectCommandRecord> pending;
    bool added = false;
    for (const auto& r : latest) {
        const bool known = std::any_of(pending_.cbegin(), pending_.cend(),
            [&](const auto& old) { return old.requestId == r.requestId; });
        added |= !known;
        pending.append(r);
    }
    pending_ = std::move(pending);
    {
        QSignalBlocker guard(ui_.approvalList);
        ui_.approvalList->clear();
        int selected = 0;
        for (int i = 0; i < pending_.size(); ++i) {
            const auto& r = pending_[i];
            auto* item = new QListWidgetItem(CommandPresentation::commandText(r), ui_.approvalList);
            item->setData(Qt::UserRole, r.requestId);
            if (request == r.requestId) selected = i;
        }
        if (!pending_.isEmpty()) ui_.approvalList->setCurrentRow(selected);
    }
    ShowDetails();
    if (reveal && added) Show();
}

void ApprovalUI::ShowDetails() {
    const auto i = ui_.approvalList->currentRow();
    const bool valid = i >= 0 && i < pending_.size();
    ui_.approveCommandButton->setEnabled(valid);
    ui_.denyCommandButton->setEnabled(valid);
    ui_.approvalScope->setVisible(valid);
    if (!valid) { ui_.approvalDetails->clear(); return; }
    const auto& r = pending_[i];
    QString scope, label;
    if (r.kind == "permission") {
        label = QStringLiteral("请求的权限范围");
        scope = QStringLiteral("批准后，Codex 可在本回合内使用清单中列出的权限。");
    } else if (r.kind == "fileChange") {
        label = QStringLiteral("申请的文件修改");
        scope = QStringLiteral("此次批准仅允许 Codex 应用所示文件修改。");
    } else if (r.kind == "network") {
        label = QStringLiteral("申请的网络访问");
        scope = QStringLiteral("此次批准仅适用于当前请求中的网络访问。");
    } else {
        label = r.native ? QStringLiteral("终端命令") : QStringLiteral("程序与参数（按顺序）");
        scope = r.native
            ? QStringLiteral("本次批准允许 Codex 执行所示命令。沙箱拒绝后，Codex 可能按当前用户权限重试，影响项目外的文件。")
            : QStringLiteral("本次批准允许构建或测试脚本按当前用户权限修改文件。");
    }
    ui_.approvalScope->setText(scope);
    QString details = QStringLiteral("申请者  %1\n\n工作目录\n%2\n\n%3\n%4").arg(
        AgentPresentation::owner(r.threadId, runs_->Records(sessionId_), tasks_->Records(sessionId_)), r.cwd,
        label, CommandPresentation::commandText(r));
    if (!r.reason.isEmpty()) details += QStringLiteral("\n\n申请说明\n") + r.reason;
    ui_.approvalDetails->setPlainText(details);
}

void ApprovalUI::Decide(bool allow) {
    const auto item = ui_.approvalList->currentItem();
    if (!item || sessionId_ != pressedSession_ || item->data(Qt::UserRole).toString() != pressedRequest_) return;
    // Decide may notify synchronously and redraw the list.
    const auto id = pressedRequest_;
    pressedRequest_.clear();
    QString error;
    if (!approvals_->Decide(sessionId_, id, allow, error)) {
        ui_.approvalError->setText(error);
        ui_.approvalError->show();
    } else ui_.approvalError->hide();
}

void ApprovalUI::Show() { if (dock_) { dock_->show(); dock_->raise(); } }
void ApprovalUI::Hide() { if (dock_) dock_->hide(); }

void ApprovalUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (approvalSubscription_) approvals_->Unsubscribe(approvalSubscription_);
    if (sessionSubscription_) sessions_->Unsubscribe(sessionSubscription_);
    if (projectSubscription_) projects_->Unsubscribe(projectSubscription_);
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
}

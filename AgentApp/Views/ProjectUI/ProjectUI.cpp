#include "ProjectUI.h"
#include "IProjectModule.h"
#include "IProjectExecutionModule.h"

#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QSignalBlocker>

bool ProjectUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule)) return false;
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    dock_ = api->AddDock("ProjectUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    ui_.projectError->hide();
    QObject::connect(ui_.openProjectButton, &QPushButton::clicked, panel_, [this] { OpenProject(); });
    QObject::connect(ui_.projectPathEdit, &QLineEdit::returnPressed, panel_, [this] { OpenProject(); });
    QObject::connect(ui_.browseProjectButton, &QPushButton::clicked, panel_, [this] {
        const auto path = QFileDialog::getExistingDirectory(panel_, QStringLiteral("选择项目工作区"),
                                                            ui_.projectPathEdit->text());
        if (!path.isEmpty()) {
            ui_.projectPathEdit->setText(QDir::toNativeSeparators(path));
            OpenProject();
        }
    });
    QObject::connect(ui_.projectSelector, &QComboBox::activated, panel_, [this](int index) {
        QString error;
        const auto id = ui_.projectSelector->itemData(index).toString();
        if (!projects_->SelectProject(id, error)) Refresh();
        SetError(error);
    });
    QObject::connect(ui_.projectCollaborationMode, &QComboBox::activated, panel_, [this](int index) {
        const auto mode = index == 1 ? ProjectCollaborationMode::Parallel : ProjectCollaborationMode::Serial;
        QString error;
        if (!projects_->SetCollaborationMode(projects_->ActiveProjectId(), mode, error)) Refresh();
        SetError(error);
    });
    return true;
}

bool ProjectUI::Launch(AgentApp::AgentViewApi*) {
    subscription_ = projects_->Subscribe([this] { Refresh(); });
    if (execution_) executionSubscription_ = execution_->Subscribe([this](const QString& project) {
        if (project == displayedProject_) RefreshExecution();
    });
    Refresh();
    return subscription_ != 0;
}

void ProjectUI::Refresh() {
    QSignalBlocker guard(ui_.projectSelector);
    ui_.projectSelector->clear();
    const auto active = projects_->ActiveProjectId();
    ui_.projectCollaborationMode->setEnabled(!active.isEmpty());
    ui_.projectCollaborationMode->setCurrentIndex(projects_->CollaborationMode(active) == ProjectCollaborationMode::Parallel ? 1 : 0);
    QString activePath;
    for (const auto& project : projects_->Projects()) {
        ui_.projectSelector->addItem(project.name, project.id);
        ui_.projectSelector->setItemData(ui_.projectSelector->count() - 1,
                                         QDir::toNativeSeparators(project.path), Qt::ToolTipRole);
        if (project.id == active) activePath = QDir::toNativeSeparators(project.path);
    }
    ui_.projectSelector->setCurrentIndex(ui_.projectSelector->findData(active));
    ui_.projectSelector->setToolTip(activePath);
    if (displayedProject_ != active) {
        displayedProject_ = active;
        ui_.projectPathEdit->setText(activePath);
    }
    RefreshExecution();
}

void ProjectUI::RefreshExecution() {
    int active = 0, queued = 0;
    if (execution_) {
        for (const auto& work : execution_->Work(displayedProject_)) {
            if (work.phase == "queued" || work.phase == "reacquiring") ++queued;
            else if (work.phase == "starting" || work.phase == "running" || work.phase == "recovering") ++active;
        }
    }
    const bool serial = projects_->CollaborationMode(displayedProject_) == ProjectCollaborationMode::Serial;
    const auto label = serial && active > 1
        ? QStringLiteral("正在切换到串行 · %1 个在途 Agent · %2 个排队").arg(active).arg(queued)
        : QStringLiteral("执行位置占用 %1 · 排队 %2").arg(active).arg(queued);
    ui_.executionCount->setText(label);
    ui_.executionCount->setVisible(active || queued);
}

void ProjectUI::OpenProject() {
    QString error;
    projects_->OpenProject(ui_.projectPathEdit->text().trimmed(), error);
    SetError(error);
}

void ProjectUI::SetError(const QString& error) {
    ui_.projectError->setText(error);
    ui_.projectError->setVisible(!error.isEmpty());
}

void ProjectUI::Show() {
    if (dock_) {
        dock_->show();
        dock_->raise();
    }
}

void ProjectUI::Hide() {
    if (dock_) dock_->hide();
}

void ProjectUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (execution_ && executionSubscription_) execution_->Unsubscribe(executionSubscription_);
    executionSubscription_ = 0;
    execution_ = nullptr;
    if (subscription_) projects_->Unsubscribe(subscription_);
    subscription_ = 0;
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
    projects_ = nullptr;
    displayedProject_.clear();
}

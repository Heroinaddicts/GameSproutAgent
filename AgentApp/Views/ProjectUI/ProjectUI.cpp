#include "ProjectUI.h"
#include "IModelSettings.h"
#include "ModelSettingsDialog.h"
#include "IProjectModule.h"
#include "IProjectExecutionModule.h"
#include "ProjectSetupDialog.h"

#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QDialog>
#include <QComboBox>
#include <QHBoxLayout>

bool ProjectUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule)) return false;
    models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    dock_ = api->AddDock("ProjectUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    dock_->hide();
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
    return true;
}

bool ProjectUI::Launch(AgentApp::AgentViewApi*) {
    subscription_ = projects_->Subscribe([this] { Refresh(); });
    if (execution_) executionSubscription_ = execution_->Subscribe([this](const QString&) {
        RefreshExecution();
    });
    Refresh();
    return subscription_ != 0;
}

void ProjectUI::Refresh() {
    const auto active = projects_->ActiveProjectId();
    QString activePath;
    for (const auto& project : projects_->Projects()) {
        if (project.id == active) activePath = QDir::toNativeSeparators(project.path);
    }
    if (displayedProject_ != active) {
        displayedProject_ = active;
        ui_.projectPathEdit->setText(activePath);
    }
    RefreshExecution();
}

QWidget* ProjectUI::ExecutionControl(QWidget* parent) {
    auto* bar = new QWidget(parent);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(new QLabel(QStringLiteral("执行方式"), bar));
    mode_ = new QComboBox(bar);
    mode_->setObjectName("globalExecutionMode");
    mode_->setAccessibleName(QStringLiteral("所有项目的执行方式"));
    mode_->addItems({QStringLiteral("串行"),QStringLiteral("并行")});
    layout->addWidget(mode_);
    counts_ = new QLabel(bar);
    counts_->setObjectName("globalExecutionCount");
    layout->addWidget(counts_);
    QObject::connect(mode_, &QComboBox::activated, bar, [this](int i) {
        QString error;
        if (!projects_->SetExecutionMode(i ? ProjectCollaborationMode::Parallel : ProjectCollaborationMode::Serial, error))
            counts_->setToolTip(error);
        RefreshExecution();
    });
    RefreshExecution();
    return bar;
}

void ProjectUI::RefreshExecution() {
    if (!mode_) return;
    mode_->setCurrentIndex(projects_->ExecutionMode() == ProjectCollaborationMode::Parallel ? 1 : 0);
    int active = 0, queued = 0;
    if (execution_) {
        for (const auto& work : execution_->Work({})) {
            if (work.phase == "queued" || work.phase == "reacquiring") ++queued;
            else if (work.phase == "starting" || work.phase == "running" || work.phase == "recovering") ++active;
        }
    }
    const bool serial = projects_->ExecutionMode() == ProjectCollaborationMode::Serial;
    const auto label = serial && active > 1
        ? QStringLiteral("正在切换到串行 · %1 个在途 Agent · %2 个排队").arg(active).arg(queued)
        : QStringLiteral("运行 %1 · 排队 %2").arg(active).arg(queued);
    counts_->setText(label);
}

void ProjectUI::CreateProject() {
    if (setupDialog_ && setupDialog_->isVisible()) {
        setupDialog_->raise();
        setupDialog_->activateWindow();
        return;
    }
    auto* setup = dynamic_cast<IProjectSetup*>(projects_);
    if (!setup) return;
    setupDialog_ = new ProjectSetupDialog(*setup, models_, panel_->window());
    setupDialog_->setAttribute(Qt::WA_DeleteOnClose);
    setupDialog_->open();
}

void ProjectUI::OpenProject() {
    QString error;
    projects_->OpenProject(ui_.projectPathEdit->text().trimmed(), error);
    SetError(error);
}

void ProjectUI::OpenModelSettings() {
    if (!models_) return;
    if (!modelDialog_ || !modelDialog_->isVisible()) {
        modelDialog_ = new ModelSettingsDialog(*models_, panel_->window());
        modelDialog_->setAttribute(Qt::WA_DeleteOnClose);
        modelDialog_->show();
    }
    modelDialog_->raise();
    modelDialog_->activateWindow();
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
    delete modelDialog_.data();
    models_ = nullptr;
    delete setupDialog_.data();
    if (mode_) delete mode_->parentWidget();
    mode_=nullptr;
    counts_=nullptr;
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

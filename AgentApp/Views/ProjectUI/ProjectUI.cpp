#include "ProjectUI.h"
#include "InputComposition.h"
#include "IModelSettings.h"
#include "ModelSettingsDialog.h"
#include "IProjectModule.h"
#include "IProjectExecutionModule.h"
#include "IProjectRequirements.h"
#include "ISessionModule.h"
#include "ProjectRequirementsDialog.h"
#include "ProjectSetupDialog.h"

#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QDialog>
#include <QComboBox>
#include <QHash>
#include <QHBoxLayout>
#include <QMainWindow>
#include <QPushButton>
#include <QStatusBar>
#include <QStringList>
#include <QVBoxLayout>

bool ProjectUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule)) return false;
    models_ = api->GetAgentModule<IModelSettings>("ProjectModule");
    execution_ = api->GetAgentModule<IProjectExecutionModule>("ProjectExecutionModule");
    requirements_ = api->GetAgentModule<IProjectRequirements>("AgentTaskModule");
    sessions_ = api->GetAgentModule<ISessionModule>("SessionModule");
    panel_ = new QWidget;
    ui_.setupUi(panel_);
    new InputComposition(ui_.projectPathEdit);
    dock_ = api->AddDock("ProjectUI", panel_, AgentApp::AgentDockArea::Left);
    if (!dock_) return false;
    dock_->hide();
    ui_.projectError->hide();
    QObject::connect(ui_.openProjectButton, &QPushButton::clicked, panel_, [this] { OpenProject(); });
    QObject::connect(ui_.projectPathEdit, &QLineEdit::returnPressed, panel_, [this] { OpenProject(); });
    QObject::connect(ui_.browseProjectButton, &QPushButton::clicked, panel_, [this] {
        const auto path = QFileDialog::getExistingDirectory(panel_, QStringLiteral("选择项目工作区"),
            ui_.projectPathEdit->text(), QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
        if (!path.isEmpty()) {
            ui_.projectPathEdit->setText(QDir::toNativeSeparators(path));
            OpenProject();
        }
    });
    return true;
}

bool ProjectUI::Launch(AgentApp::AgentViewApi*) {
    subscription_ = projects_->Subscribe([this] { Refresh(); });
    // A change of responsibilities can revoke direct execution without
    // changing the project execution queue. The host recomputes canResume.
    if (sessions_) rosterSubscription_ = sessions_->Subscribe([this](const QString& id) {
        if (id.isEmpty() && requirementsDialog_) requirementsDialog_->QueueRefresh();
    });
    if (execution_) executionSubscription_ = execution_->Subscribe([this](const QString& projectId) {
        RefreshExecution();
        if (requirementsDialog_ && (projectId.isEmpty() || projectId == displayedProject_))
            requirementsDialog_->QueueRefresh();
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
        if (requirementsDialog_) requirementsDialog_->reject();
        displayedProject_ = active;
        ui_.projectPathEdit->setText(activePath);
    }
    RefreshExecution();
}

QWidget* ProjectUI::ExecutionControl(QWidget* parent) {
    auto* bar = new QWidget(parent);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(0, 0, 0, 0);
    requirementsButton_ = new QPushButton(QStringLiteral("项目需求"), bar);
    requirementsButton_->setObjectName("workbenchRequirements");
    requirementsButton_->setFixedHeight(56);
    layout->addWidget(requirementsButton_);
    QObject::connect(requirementsButton_, &QPushButton::clicked, bar, [this] { OpenRequirements(); });
    auto* caption = new QVBoxLayout;
    caption->setSpacing(1);
    caption->addWidget(new QLabel(QStringLiteral("执行方式"), bar), 0, Qt::AlignCenter);
    recheck_ = new QPushButton(QStringLiteral("重新核对"), bar);
    recheck_->setObjectName("recheckExecution");
    recheck_->setStyleSheet("QPushButton#recheckExecution { padding: 2px 5px; border: 1px solid #81a591; border-radius: 4px; }");
    recheck_->hide();
    caption->addWidget(recheck_, 0, Qt::AlignCenter);
    layout->addLayout(caption);
    if (execution_) {
        QObject::connect(recheck_, &QPushButton::clicked, bar, [this] {
            const auto result = execution_->Recheck();
            RefreshExecution();
            if (auto* window = qobject_cast<QMainWindow*>(recheck_->window()))
                window->statusBar()->showMessage(result, 8000);
        });
    }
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
    requirementsButton_->setEnabled(requirements_ && !displayedProject_.isEmpty());
    requirementsButton_->setToolTip(!requirements_ ? QStringLiteral("当前宿主未提供项目需求")
        : displayedProject_.isEmpty() ? QStringLiteral("请先选择项目")
        : QStringLiteral("查看需求、验收条件和执行证据，修订项目规格"));
    mode_->setCurrentIndex(projects_->ExecutionMode() == ProjectCollaborationMode::Parallel ? 1 : 0);
    using Recovery = ProjectExecutionWork::Recovery;
    int active = 0, queued = 0, reconcile = 0, saving = 0, confirming = 0;
    QList<ProjectExecutionWork> recovering;
    if (execution_) {
        for (const auto& work : execution_->Work({})) {
            if (work.recovery != Recovery::None) {
                recovering.append(work);
                if (work.recovery == Recovery::Reconcile) ++reconcile;
                if (work.recovery == Recovery::Save) ++saving;
                if (work.recovery == Recovery::AwaitingConfirmation) ++confirming;
            }
            if (work.phase == "queued" || work.phase == "reacquiring") ++queued;
            else if (work.phase == "starting" || work.phase == "running") ++active;
        }
    }
    const bool serial = projects_->ExecutionMode() == ProjectCollaborationMode::Serial;
    auto label = serial && active > 1
        ? QStringLiteral("正在切换到串行 · %1 个在途 Agent · %2 个排队").arg(active).arg(queued)
        : QStringLiteral("运行 %1 · 排队 %2").arg(active).arg(queued);
    QStringList details;
    if (!recovering.isEmpty()) {
        label += QStringLiteral("\n待核对 %1").arg(recovering.size());
        QHash<QString, QString> names;
        for (const auto& project : projects_->Projects()) names.insert(project.id, project.name);
        for (const auto& work : recovering) {
            const auto turn = work.turnId.isEmpty() ? QStringLiteral("待确认") : work.turnId;
            QString reason;
            switch (work.recovery) {
            case Recovery::AwaitingConfirmation: reason = QStringLiteral("原连接在线，等待提交确认，暂不可重试"); break;
            case Recovery::Reconcile: reason = QStringLiteral("可重新核对原线程"); break;
            case Recovery::Save: reason = QStringLiteral("已核对，可重试保存结果"); break;
            case Recovery::Unavailable: reason = QStringLiteral("核对服务不可用，暂不可重试"); break;
            case Recovery::None: break;
            }
            details << QStringLiteral("项目 %1 · 线程 %2 · 回合 %3 · %4")
                           .arg(names.value(work.projectId, work.projectId), work.threadId, turn, reason);
        }
    }
    counts_->setText(label);
    const auto description = details.join('\n');
    counts_->setToolTip(description.toHtmlEscaped().replace('\n', "<br>"));
    recheck_->setEnabled(reconcile || saving);
    recheck_->setText(reconcile && saving ? QStringLiteral("核对并保存") :
        reconcile ? QStringLiteral("重新核对") : saving ? QStringLiteral("重试保存") :
        confirming == recovering.size() ? QStringLiteral("等待确认") : QStringLiteral("核对服务不可用"));
    recheck_->setAccessibleDescription(description);
    recheck_->setToolTip(description.toHtmlEscaped().replace('\n', "<br>"));
    recheck_->setVisible(!recovering.isEmpty());
}

void ProjectUI::OpenRequirements() {
    if (!requirements_ || displayedProject_.isEmpty() || projects_->ActiveProjectId() != displayedProject_) return;
    if (!requirementsDialog_ || !requirementsDialog_->isVisible()) {
        for (const auto& project : projects_->Projects()) {
            if (project.id != displayedProject_) continue;
            requirementsDialog_ = new ProjectRequirementsDialog(*requirements_, sessions_, project.id,
                                                                project.name, panel_->window());
            requirementsDialog_->setAttribute(Qt::WA_DeleteOnClose);
            requirementsDialog_->open();
            break;
        }
    }
    if (requirementsDialog_) {
        requirementsDialog_->raise();
        requirementsDialog_->activateWindow();
    }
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
    delete requirementsDialog_.data();
    requirements_ = nullptr;
    if (sessions_ && rosterSubscription_) sessions_->Unsubscribe(rosterSubscription_);
    rosterSubscription_ = 0;
    sessions_ = nullptr;
    requirementsButton_ = nullptr;
    delete modelDialog_.data();
    models_ = nullptr;
    delete setupDialog_.data();
    if (mode_) delete mode_->parentWidget();
    mode_=nullptr;
    counts_=nullptr;
    recheck_=nullptr;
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

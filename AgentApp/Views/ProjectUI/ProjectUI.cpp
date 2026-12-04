#include "ProjectUI.h"
#include "IProjectModule.h"

#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QSignalBlocker>

bool ProjectUI::Initialize(AgentApp::AgentViewApi* api) {
    if (!AgentGetModule(api, projects_, ProjectModule)) return false;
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
    return true;
}

bool ProjectUI::Launch(AgentApp::AgentViewApi*) {
    subscription_ = projects_->Subscribe([this] { Refresh(); });
    Refresh();
    return subscription_ != 0;
}

void ProjectUI::Refresh() {
    QSignalBlocker guard(ui_.projectSelector);
    ui_.projectSelector->clear();
    const auto active = projects_->ActiveProjectId();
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
    if (subscription_) projects_->Unsubscribe(subscription_);
    subscription_ = 0;
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;
    dock_ = nullptr;
    panel_ = nullptr;
    projects_ = nullptr;
    displayedProject_.clear();
}

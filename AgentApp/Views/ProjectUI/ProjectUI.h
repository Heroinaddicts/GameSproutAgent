#pragma once

#include "Header.h"
#include <QPointer>
class QDialog;
class QComboBox;
class QLabel;
class QPushButton;
#include "IWorkbenchNavigation.h"
#include "ui_ProjectUI.h"

class IProjectModule;
class IModelSettings;
class IProjectExecutionModule;
class IProjectRequirements;
class ISessionModule;
class ProjectRequirementsDialog;
class QDockWidget;

class ProjectUI final : public IProjectUI, public IProjectCreation, public IExecutionBar, public IModelSettingsPage {
public:
    void Show() override;
    void CreateProject() override;
    void OpenModelSettings() override;
    QWidget* ExecutionControl(QWidget* parent) override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void Refresh();
    void RefreshExecution();
    void OpenRequirements();
    void OpenProject();
    void SetError(const QString& error);

    Ui::ProjectUIPanel ui_;
    IProjectModule* projects_ = nullptr;
    IModelSettings* models_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    IProjectRequirements* requirements_ = nullptr;
    ISessionModule* sessions_ = nullptr;
    QPushButton* requirementsButton_ = nullptr;
    QPointer<ProjectRequirementsDialog> requirementsDialog_;
    QPointer<QDialog> setupDialog_;
    QPointer<QDialog> modelDialog_;
    QComboBox* mode_ = nullptr;
    QLabel* counts_ = nullptr;
    QPushButton* recheck_ = nullptr;
    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    quint64 subscription_ = 0;
    quint64 executionSubscription_ = 0;
    quint64 rosterSubscription_ = 0;
    QString displayedProject_;
};

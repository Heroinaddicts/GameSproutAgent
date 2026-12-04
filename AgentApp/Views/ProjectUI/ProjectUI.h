#pragma once

#include "Header.h"
#include "ui_ProjectUI.h"

class IProjectModule;
class IProjectExecutionModule;
class QDockWidget;

class ProjectUI final : public IProjectUI {
public:
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    void Refresh();
    void RefreshExecution();
    void OpenProject();
    void SetError(const QString& error);

    Ui::ProjectUIPanel ui_;
    IProjectModule* projects_ = nullptr;
    IProjectExecutionModule* execution_ = nullptr;
    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
    quint64 subscription_ = 0;
    quint64 executionSubscription_ = 0;
    QString displayedProject_;
};

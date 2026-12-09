#pragma once
#include "IAgentHistory.h"
#include <functional>

class IWorkbenchNavigation {
public:
    virtual ~IWorkbenchNavigation() = default;
    virtual void ShowBoard(bool board) = 0;
    virtual void SetBoardListener(std::function<void(bool)> listener) = 0;
};
class IWorkspaceTree {
public:
    virtual ~IWorkspaceTree() = default;
    virtual void SearchWorkspace() = 0;
    virtual bool OpenSession(const QString& project, const QString& session) = 0;
    virtual void SelectRound(const AgentTraceRef&) = 0;
};
class QWidget;
class IExecutionBar {
public:
    virtual ~IExecutionBar() = default;
    virtual QWidget* ExecutionControl(QWidget* parent) = 0;
};
class IProjectCreation {
public:
    virtual ~IProjectCreation() = default;
    virtual void CreateProject() = 0;
};
class IModelSettingsPage {
public:
    virtual ~IModelSettingsPage() = default;
    virtual void OpenModelSettings() = 0;
};

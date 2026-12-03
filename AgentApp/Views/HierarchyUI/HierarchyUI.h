#pragma once

#include "Header.h"

class QDockWidget;
class QWidget;

class HierarchyUI final : public IHierarchyUI {
public:
    void Show() override;
    void Hide() override;

private:
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi* api) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;

    QWidget* panel_ = nullptr;
    QDockWidget* dock_ = nullptr;
};

#include "HierarchyUI.h"

#include "ui_HierarchyUI.h"
#include <QDockWidget>
#include <QWidget>

bool HierarchyUI::Initialize(AgentApp::AgentViewApi* api) {
    panel_ = new QWidget;
    Ui::HierarchyUIPanel ui;
    ui.setupUi(panel_);
    dock_ = api->AddDock("HierarchyUI", panel_);
    return dock_ != nullptr;
}

bool HierarchyUI::Launch(AgentApp::AgentViewApi*) {
    return true;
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
    if (dock_) api->RemoveDock(dock_);
    else delete panel_;  // 注册失败时面板仍归 View。
    dock_ = nullptr;
    panel_ = nullptr;
}

#include "SessionUI.h"
#include "Workspace.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include "IToolRunModule.h"
#include "IModelSettings.h"
#include <memory>

bool SessionUI::Initialize(AgentApp::AgentViewApi* api) {
    auto* projects = api->GetAgentModule<IProjectModule>("ProjectModule");
    auto* sessions = api->GetAgentModule<ISessionModule>("SessionModule");
    auto* tools = api->GetAgentModule<IToolRunModule>("ToolRunModule");
    auto* models = dynamic_cast<IModelSettings*>(projects);
    if (!projects || !sessions || !tools || !models) return false;
    auto page = std::make_unique<Workspace>(*projects, *sessions, *tools, *models);
    if (!api->SetCentralPage("SessionUI", page.get())) return false;
    workspace_ = page.release();
    return true;
}

bool SessionUI::Launch(AgentApp::AgentViewApi*) {
    return workspace_->mount();
}

void SessionUI::Release(AgentApp::AgentViewApi* api) noexcept {
    if (!workspace_) return;
    workspace_->detach();
    api->RemoveCentralPage(workspace_);
    workspace_ = nullptr;
}

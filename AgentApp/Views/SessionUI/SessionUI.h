#pragma once

#include "ISessionUI.h"

class Workspace;

class SessionUI final : public ISessionUI {
    bool Initialize(AgentApp::AgentViewApi* api) override;
    bool Launch(AgentApp::AgentViewApi*) override;
    void Release(AgentApp::AgentViewApi* api) noexcept override;
    Workspace* workspace_ = nullptr;
};

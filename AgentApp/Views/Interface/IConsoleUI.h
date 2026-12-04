#pragma once

#include "AgentLauncherApi.h"
#include <QString>

class IConsoleUI : public AgentApp::IAgentView {
public:
    virtual void ShowCommand(const QString& sessionId, const QString& requestId) = 0;
};

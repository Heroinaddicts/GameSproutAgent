#pragma once

#include "AgentLauncherApi.h"
#include "IReaPreview.h"

class IToolRunModule : public AgentApp::IAgentModule, public IReaPreview {
public:
    virtual QJsonObject Definition() const = 0;
};

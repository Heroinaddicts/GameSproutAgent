#pragma once

#include "AgentLauncherApi.h"
#include <QString>

class IAgentInspectorUI : public AgentApp::IAgentView {
public:
    // An empty task id selects the main agent of this session.
    virtual void Inspect(const QString& sessionId, const QString& taskId, bool reveal = true) = 0;
};

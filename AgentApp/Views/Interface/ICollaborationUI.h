#pragma once

#include "AgentLauncherApi.h"
#include <QString>

class ICollaborationUI : public AgentApp::IAgentView {
public:
    virtual void Inspect(const QString& sessionId, qint64 number) = 0;
};

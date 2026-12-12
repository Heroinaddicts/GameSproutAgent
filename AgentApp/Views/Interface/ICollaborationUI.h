#pragma once

#include "AgentLauncherApi.h"
#include <QString>

class ICollaborationUI : public AgentApp::IAgentView {
public:
    virtual void Inspect(const QString& sessionId, qint64 number) = 0;
};

class ICollaborationPlayback {
public:
    virtual ~ICollaborationPlayback() = default;
    virtual void SetReplayActive(bool active) = 0;
};

class IDispatchRecordUI {
public:
    virtual ~IDispatchRecordUI() = default;
    virtual void OpenRecord(const QString& session, qint64 number, const QString& turn) = 0;
};

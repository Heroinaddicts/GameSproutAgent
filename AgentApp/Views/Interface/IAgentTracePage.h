#pragma once
#include "IAgentHistory.h"

// Shared navigation contract for the central page and read-only inspector.
class IAgentTracePage {
public:
    virtual ~IAgentTracePage() = default;
    virtual void InspectTrace(const AgentTraceRef&) = 0;
    virtual void LeaveTrace() = 0;
    virtual void Replay(const AgentTraceRef&, qint64) {}
};

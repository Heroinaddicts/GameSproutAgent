#pragma once

#include "AgentLauncherApi.h"

class ICountListener {
public:
    virtual void OnCountChanged(int value) = 0;

protected:
    virtual ~ICountListener() = default;
};

class ITraceModule : public AgentApp::IAgentModule {
public:
    virtual int Count() const = 0;
    virtual void Increment() = 0;
    virtual bool Subscribe(ICountListener* listener) = 0;
    virtual void Unsubscribe(ICountListener* listener) = 0;
};

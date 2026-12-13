#pragma once

#include "IToolRunModule.h"

// Manual preview only. Invoke on the host thread. The completion runs on that
// thread and has the same JSON shape as rea_inspect, without a tool record.
class IReaPreview {
public:
    virtual ~IReaPreview() = default;
    virtual void InspectLocal(const QString& projectId, const QJsonObject& args,
                              std::shared_ptr<std::atomic_bool> cancelled, IToolRunModule::Completion done) = 0;
};

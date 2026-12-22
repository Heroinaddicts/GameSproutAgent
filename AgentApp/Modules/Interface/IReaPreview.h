#pragma once

#include <QJsonObject>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>

// Both local previews and native tool requests enter and complete on the host thread.
class IReaPreview {
public:
    using Completion = std::function<void(bool, QString)>;
    virtual ~IReaPreview() = default;
    virtual void InspectLocal(const QString& projectId, const QJsonObject& args,
                              std::shared_ptr<std::atomic_bool> cancelled, Completion done,
                              const QString& sessionId = {}) = 0;
};

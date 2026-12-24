#pragma once

#include <QJsonObject>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>

// Preview requests and callbacks run on the host thread. Use a distinct sessionId per window.
class IReaPreview {
public:
    using Completion = std::function<void(bool, QString)>;
    virtual ~IReaPreview() = default;
    virtual void InspectLocal(const QString& projectId, const QJsonObject& args,
                              std::shared_ptr<std::atomic_bool> cancelled, Completion done,
                              const QString& sessionId = {}) = 0;
};

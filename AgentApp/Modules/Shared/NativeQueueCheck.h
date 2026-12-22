#pragma once

#include "ICodexAdapterModule.h"
#include <QJsonArray>
#include <QStringList>
#include <utility>

// A read-only preflight. A single entry or a continuation is enough to
// disprove emptiness. Never resume a thread to inspect its native queue.
namespace NativeQueueCheck {
using Request = std::function<void(const QString&, QJsonObject, ICodexAdapterModule::Reply)>;
using Done = std::function<void(QString)>;

inline void verify(QStringList ids, Request request, Done done) {
    if (ids.isEmpty()) return done({});
    const auto id = ids.takeLast();
    request("thread/queue/list", {{"threadId", id}, {"limit", 1}},
        [ids = std::move(ids), request, done = std::move(done)](QJsonObject result, QString error) mutable {
            if (!error.isEmpty() || !result["data"].isArray() || result["manualStart"] != QJsonValue(false))
                return done(QStringLiteral("无法核对原生待发队列，已取消操作。"));
            if (!result["data"].toArray().isEmpty() || !result["nextCursor"].isNull())
                return done(QStringLiteral("会话或其 Agent 有待发消息，已取消操作。"));
            verify(std::move(ids), std::move(request), std::move(done));
        });
}
} // namespace NativeQueueCheck

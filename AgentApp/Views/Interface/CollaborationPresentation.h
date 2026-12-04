#pragma once

#include "ICollaborationModule.h"

namespace CollaborationPresentation {
inline QString state(const QString& status) {
    if (status == "open") return QStringLiteral("待接单");
    if (status == "accepted") return QStringLiteral("已接单");
    if (status == "delivered") return QStringLiteral("待签收");
    if (status == "returned") return QStringLiteral("待修订");
    if (status == "signed") return QStringLiteral("已签收");
    if (status == "withdrawn") return QStringLiteral("已撤回");
    return status;
}

inline QString action(const QString& value) {
    if (value == "create") return QStringLiteral("发起");
    if (value == "accept") return QStringLiteral("接单");
    if (value == "deliver") return QStringLiteral("交付");
    if (value == "return") return QStringLiteral("退回");
    if (value == "sign") return QStringLiteral("签收");
    if (value == "withdraw") return QStringLiteral("撤回");
    return value;
}

inline QString direction(const CollaborationRequest& r, const QString& actor) {
    return r.requesterId == actor ? QStringLiteral("发出") : QStringLiteral("收到");
}

inline bool unread(const CollaborationRequest& r, const QString& actor) {
    for (const auto& event : r.history)
        if (event.actorId != actor && !event.received) return true;
    return false;
}
}

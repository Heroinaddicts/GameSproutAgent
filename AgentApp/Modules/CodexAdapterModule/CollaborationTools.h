#pragma once

#include <QJsonArray>

namespace CollaborationTools {
inline bool IsTool(const QString& name) {
    return name == "collaboration_inbox" || name == "collaboration_request" || name == "ticket_workflow";
}
QJsonArray Definitions();
}

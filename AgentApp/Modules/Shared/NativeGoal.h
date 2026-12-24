#pragma once

#include <QJsonObject>

namespace NativeGoal {
// Only an explicit null establishes that the native thread has no goal.
inline bool valid(const QString& id, const QJsonValue& value) {
    if (id.isEmpty()) return false;
    if (value.isNull()) return true;
    const auto goal = value.toObject();
    const auto status = goal["status"];
    return goal["threadId"] == id && !goal["objective"].toString().trimmed().isEmpty()
        && (status == "active" || status == "paused" || status == "blocked" || status == "usageLimited"
            || status == "budgetLimited" || status == "complete")
        && (goal["tokenBudget"].isNull() || goal["tokenBudget"].toInteger(-1) >= 0)
        && goal["tokensUsed"].toInteger(-1) >= 0 && goal["timeUsedSeconds"].toInteger(-1) >= 0
        && goal["createdAt"].isDouble() && goal["updatedAt"].isDouble();
}
}

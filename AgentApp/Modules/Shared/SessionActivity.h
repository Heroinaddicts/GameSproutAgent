#pragma once

#include "IAgentHistory.h"
#include "IAgentRunModule.h"
#include "IAgentTaskModule.h"
#include <QHash>
#include <QList>

namespace SessionActivity {

struct Snapshot {
    QList<AgentTaskRecord> tasks;
    QList<AgentRunRecord> runs;

    AgentRunRecord runFor(const QString& taskId) const {
        return runs.value(runIndex_.value(taskId, -1));
    }

private:
    friend Snapshot capture(IAgentTaskModule&, IAgentRunModule&, const AgentTraceRef&);
    QHash<QString, qsizetype> runIndex_;
};

inline Snapshot capture(IAgentTaskModule& taskModule, IAgentRunModule& runModule, const AgentTraceRef& ref) {
    Snapshot result;
    if (ref.sessionId.isEmpty() || ref.parentThreadId.isEmpty() || ref.parentTurnId.isEmpty()) return result;

    // Selecting a child in the inspector still shows all siblings in the parent turn.
    const auto tasks = taskModule.Records(ref.sessionId);
    for (const auto& task : tasks) {
        if (task.sessionId != ref.sessionId || task.parentThreadId != ref.parentThreadId ||
            task.parentTurnId != ref.parentTurnId) continue;
        result.tasks.append(task);
        result.runIndex_.insert(task.id, -1);
    }
    if (result.tasks.isEmpty()) return result;

    // A run's turnId belongs to the child. Its task establishes the parent turn.
    const auto runs = runModule.Records(ref.sessionId);
    for (const auto& run : runs) {
        if (run.sessionId != ref.sessionId || run.parentThreadId != ref.parentThreadId) continue;
        auto index = result.runIndex_.find(run.taskId);
        if (index == result.runIndex_.end()) continue;
        *index = result.runs.size(); // Preserve the last match in ledger order.
        result.runs.append(run);
    }
    return result;
}

} // namespace SessionActivity

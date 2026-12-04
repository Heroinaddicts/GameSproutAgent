#pragma once

#include "IAgentRunModule.h"
#include "ISessionModule.h"

namespace AgentPresentation {

inline bool active(const QString& status) {
    return status == "starting" || status == "running" || status == "waiting_approval" || status == "stopping";
}

inline QString state(const QString& status) {
    if (status.isEmpty()) return QStringLiteral("待启动");
    if (status == "starting") return QStringLiteral("正在启动");
    if (status == "running") return QStringLiteral("进行中");
    if (status == "waiting_approval") return QStringLiteral("等待审批");
    if (status == "stopping") return QStringLiteral("正在停止");
    if (status == "completed") return QStringLiteral("已返回");
    if (status == "failed") return QStringLiteral("失败");
    if (status == "cancelled") return QStringLiteral("已停止");
    if (status == "interrupted") return QStringLiteral("已中断");
    return status;
}

inline QString currentGoal(const AgentConversation& conversation) {
    for (auto it = conversation.messages.crbegin(); it != conversation.messages.crend(); ++it) {
        if (it->role == "user") return it->text;
    }
    return {};
}

inline QString mainState(const AgentConversation& chat, const QList<AgentTaskRecord>& tasks, const QList<AgentRunRecord>& runs) {
    if (!chat.error.isEmpty()) return QStringLiteral("有错误");
    if (chat.busy) {
        int count = 0;
        for (const auto& run : runs) if (active(run.status)) {
            for (const auto& task : tasks)
                if (task.id == run.taskId && task.parentTurnId == chat.lastTurnId) { ++count; break; }
        }
        if (count) return QStringLiteral("等待 %1 个子任务").arg(count);
        return chat.canInterrupt ? QStringLiteral("处理本轮请求") : QStringLiteral("正在连接");
    }
    if (chat.interrupted) return QStringLiteral("已停止");
    return chat.lastTurnId.isEmpty() ? QStringLiteral("待命") : QStringLiteral("本轮已结束");
}

inline AgentRunRecord taskRun(const QList<AgentRunRecord>& runs, const QString& taskId) {
    for (auto it = runs.crbegin(); it != runs.crend(); ++it) if (it->taskId == taskId) return *it;
    return {};
}

inline QString owner(const QString& thread, const QList<AgentRunRecord>& runs,
                     const QList<AgentTaskRecord>& tasks) {
    if (!thread.isEmpty()) {
        for (const auto& run : runs) if (run.threadId == thread) {
            for (const auto& task : tasks) if (task.id == run.taskId) return task.spec.title;
        }
    }
    return QStringLiteral("主 Agent");
}
}

#pragma once

#include "IAgentRunModule.h"
#include "IContextBudgetModule.h"
#include "ISessionModule.h"

namespace AgentPresentation {

inline QString estimatedYuan(qint64 nanoCny) {
    if (nanoCny < 0) return {};
    if (nanoCny && nanoCny < 100000) return QStringLiteral("不足 ¥0.0001");
    return QStringLiteral("¥%1").arg(nanoCny / 1.0e9, 0, 'f', 4);
}

inline QString taskUsage(const AgentTaskUsage& usage) {
    if (usage.requests < 0) return {};
    QString text = QStringLiteral("本任务累计 %1 次请求").arg(usage.requests);
    if (usage.retries > 0) text += QStringLiteral("（重试 %1 次）").arg(usage.retries);
    const bool partial = usage.unknownRequests > 0;
    const bool anyReported = !partial || usage.requests > usage.unknownRequests;
    if (usage.input >= 0 && anyReported) {
        text += (partial ? QStringLiteral(" · 已知输入 %1") : QStringLiteral(" · 输入 %1")).arg(usage.input);
        if (usage.cached >= 0) text += QStringLiteral("（缓存命中 %1）").arg(usage.cached);
    }
    if (usage.output >= 0 && anyReported) text += QStringLiteral(" · 输出 %1").arg(usage.output);
    if (usage.costNanoCny >= 0 && anyReported)
        text += (partial ? QStringLiteral(" · 已计价部分预估 %1") : QStringLiteral(" · 预估 %1")).arg(estimatedYuan(usage.costNanoCny));
    if (partial) text += QStringLiteral(" · %1 次未回报用量，统计不完整").arg(usage.unknownRequests);
    return text;
}

inline QString taskUsageNote(const AgentTaskUsage& usage) {
    if (usage.requests < 0) return {};
    QString note = QStringLiteral("累计输入包含重复发送的上下文，缓存命中已计入输入。");
    if (usage.dailyCostNanoCny >= 0)
        note += QStringLiteral("\n截至本次统计，AgentApp 当日全部已计价 DeepSeek 请求预估 %1（北京时间）。")
                    .arg(estimatedYuan(usage.dailyCostNanoCny));
    if (usage.costNanoCny >= 0 || usage.dailyCostNanoCny >= 0)
        note += QStringLiteral("\n按 DeepSeek 工作日分时价格估算，节假日可能有差异，以服务商账单为准。");
    return note;
}

inline QString budgetUsage(const ContextBudgetSnapshot& budget) {
    if (!budget.requests) return {};
    if (budget.lastOutputTokens >= 0)
        return QStringLiteral("服务回报用量：输入 %1 / 输出 %2 tokens").arg(budget.lastInputTokens).arg(budget.lastOutputTokens);
    QString text;
    if (!budget.preflightCountLabel.isEmpty())
        text = QStringLiteral("%1输入 %2 tokens · ").arg(budget.preflightCountLabel).arg(budget.lastInputTokens);
    text += QStringLiteral("本次未收到服务用量");
    if (budget.previousReportedInput >= 0 && budget.previousReportedOutput >= 0)
        text += QStringLiteral(" · 上次服务回报：输入 %1 / 输出 %2 tokens")
                    .arg(budget.previousReportedInput).arg(budget.previousReportedOutput);
    return text;
}

inline bool active(const QString& status) {
    return status == "queued" || status == "starting" || status == "running" || status == "waiting_approval" || status == "stopping";
}

inline QString state(const QString& status) {
    if (status.isEmpty()) return QStringLiteral("待启动");
    if (status == "queued") return QStringLiteral("排队");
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

inline QString executionWait(const QString& phase) {
    if (phase == "queued") return QStringLiteral("已排队，等待全局执行位置");
    if (phase == "yielded") return QStringLiteral("等待子 Agent 返回");
    if (phase == "reacquiring") return QStringLiteral("子任务已返回，排队继续");
    if (phase == "recovering") return QStringLiteral("正在核对原回合状态");
    return {};
}

inline QString mainState(const AgentConversation& chat, const QList<AgentTaskRecord>& tasks, const QList<AgentRunRecord>& runs) {
    if (!chat.error.isEmpty()) return QStringLiteral("有错误");
    const auto waiting = executionWait(chat.executionPhase);
    if (!waiting.isEmpty()) return waiting;
    if (chat.busy) {
        int count = 0;
        for (const auto& run : runs) if (active(run.status)) {
            for (const auto& task : tasks)
                if (task.id == run.taskId && task.parentTurnId == chat.lastTurnId) { ++count; break; }
        }
        if (count) return QStringLiteral("等待 %1 个子任务").arg(count);
        return chat.canInterrupt ? QStringLiteral("处理本轮请求") : QStringLiteral("正在连接");
    }
    if (chat.queueCancelled) return QStringLiteral("已取消排队");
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

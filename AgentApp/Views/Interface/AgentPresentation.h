#pragma once

#include "IAgentRunModule.h"
#include "IContextBudgetModule.h"
#include "ISessionModule.h"
#include <QStringList>

namespace AgentPresentation {

inline QString estimatedYuan(qint64 nanoCny) {
    if (nanoCny < 0) return {};
    if (nanoCny && nanoCny < 100000) return QStringLiteral("不足 ¥0.0001");
    return QStringLiteral("¥%1").arg(nanoCny / 1.0e9, 0, 'f', 4);
}

inline QString taskUsage(const AgentTaskUsage& usage) {
    // Task and daily reservations can overlap. Neither is a reported charge.
    QStringList held;
    if (usage.heldNanoCny > 0)
        held << QStringLiteral("本任务未知占额 %1").arg(estimatedYuan(usage.heldNanoCny));
    if (usage.dailyHeldNanoCny > 0)
        held << QStringLiteral("当日未知占额 %1").arg(estimatedYuan(usage.dailyHeldNanoCny));
    if (usage.requests < 0) return held.join(QStringLiteral(" · "));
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
        text += (partial || usage.heldNanoCny > 0 ? QStringLiteral(" · 已计价部分预估 %1") : QStringLiteral(" · 预估 %1"))
                    .arg(estimatedYuan(usage.costNanoCny));
    if (partial) text += QStringLiteral(" · %1 次未回报用量，统计不完整").arg(usage.unknownRequests);
    if (!held.isEmpty()) text += '\n' + held.join(QStringLiteral(" · "));
    return text;
}

inline QString taskUsageNote(const AgentTaskUsage& usage) {
    QStringList notes;
    if (usage.requests >= 0)
        notes << QStringLiteral("累计输入包含重复发送的上下文，缓存命中已计入输入。");
    if (usage.heldNanoCny > 0 || usage.dailyHeldNanoCny > 0)
        notes << QStringLiteral("未知占额用于预留预算，费用尚未确认，未计入已计价金额。任务与当日占额可能重叠。");
    if (usage.requests < 0) return notes.join('\n');
    if (usage.dailyCostNanoCny >= 0)
        notes << QStringLiteral("截至本次统计，AgentApp 当日全部已计价 DeepSeek 请求预估 %1（北京时间）。")
                    .arg(estimatedYuan(usage.dailyCostNanoCny));
    if (usage.costNanoCny >= 0 || usage.dailyCostNanoCny >= 0)
        notes << QStringLiteral("按 DeepSeek 工作日分时价格估算，节假日可能有差异，以服务商账单为准。");
    return notes.join('\n');
}

inline QString budgetUsage(const ContextBudgetSnapshot& budget) {
    if (!budget.requests) return {};
    QString text;
    if (budget.lastOutputTokens >= 0) {
        text = QStringLiteral("服务回报用量：输入 %1 / 输出 %2 tokens").arg(budget.lastInputTokens).arg(budget.lastOutputTokens);
    } else {
        if (!budget.preflightCountLabel.isEmpty())
            text = QStringLiteral("%1输入 %2 tokens · ").arg(budget.preflightCountLabel).arg(budget.lastInputTokens);
        text += QStringLiteral("本次未收到服务用量");
        if (budget.previousReportedInput >= 0 && budget.previousReportedOutput >= 0)
            text += QStringLiteral(" · 上次服务回报：输入 %1 / 输出 %2 tokens")
                        .arg(budget.previousReportedInput).arg(budget.previousReportedOutput);
    }
    if (budget.recovery == "native_correction")
        return text + QStringLiteral(" · 上次工具调用未执行，正在核对本轮可用操作");
    if (budget.recovery == "execution_diagnosis")
        return text + QStringLiteral(" · 工具执行失败，正在排查原因并验证修正方案");
    if (budget.recovery == "execution_candidate")
        return text + QStringLiteral(" · 修正首次奏效，等待独立复验");
    if (budget.recovery == "execution_learned")
        return text + QStringLiteral(" · 修正已通过独立复验，已记录经验");
    if (budget.recovery == "execution_reuse")
        return text + QStringLiteral(" · 已向模型提供此前验证有效的做法");
    if (budget.recovery == "execution_withdrawn")
        return text + QStringLiteral(" · 原做法失效，已撤回经验并重新排查");
    QString action;
    if (budget.recovery == "output_limit") action = QStringLiteral("缩短回复");
    else if (budget.recovery == "section_fields") action = QStringLiteral("核对分段字段");
    else if (budget.recovery == "write_mode") action = QStringLiteral("核对写入方式");
    else if (budget.recovery == "section_size") action = QStringLiteral("缩短分段");
    else if (budget.recovery == "tool_unavailable") action = QStringLiteral("只用已开放工具");
    else if (budget.recovery == "batch") action = QStringLiteral("按规则分批调用");
    else if (budget.recovery == "checkpoint") action = QStringLiteral("核对检查点参数");
    else if (budget.recovery == "repeat_read") action = QStringLiteral("避免重复读取");
    if (!action.isEmpty()) {
        text += QStringLiteral(" · 已提醒模型") + action;
        if (budget.recoveryFormatPassed) text += QStringLiteral("（此前格式校验通过）");
    }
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

inline QString mainState(const AgentConversation& chat, int activeChildren) {
    if (!chat.error.isEmpty()) return QStringLiteral("有错误");
    const auto waiting = executionWait(chat.executionPhase);
    if (!waiting.isEmpty()) return waiting;
    if (chat.busy) {
        if (activeChildren) return QStringLiteral("等待 %1 个子任务").arg(activeChildren);
        return chat.canInterrupt ? QStringLiteral("处理本轮请求") : QStringLiteral("正在连接");
    }
    if (chat.queueCancelled) return QStringLiteral("已取消排队");
    if (chat.interrupted) return QStringLiteral("已停止");
    return chat.lastTurnId.isEmpty() ? QStringLiteral("待命") : QStringLiteral("本轮已结束");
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

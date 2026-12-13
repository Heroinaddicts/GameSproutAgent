#pragma once

#include "ICollaborationModule.h"
#include <QJsonArray>
#include <QJsonObject>

namespace WorkflowPresentation {
inline QString modeName(const QString& mode) {
    if (mode == "explore") return QStringLiteral("只读调研");
    if (mode == "change") return QStringLiteral("构建验证");
    if (mode == "debug") return QStringLiteral("系统化调试");
    if (mode == "spec") return QStringLiteral("规格驱动");
    return QStringLiteral("普通协作");
}

inline QString stageName(const QString& stage) {
    if (stage == "explore") return QStringLiteral("收集调研依据");
    if (stage == "build") return QStringLiteral("构建当前版本");
    if (stage == "reproduce") return QStringLiteral("复现问题");
    if (stage == "compare") return QStringLiteral("对比正常案例");
    if (stage == "hypothesize") return QStringLiteral("提出根因假设");
    if (stage == "fix") return QStringLiteral("验证假设并修复");
    if (stage == "retest") return QStringLiteral("修复后复测");
    if (stage == "escalated") return QStringLiteral("等待发起方复核");
    if (stage == "propose") return QStringLiteral("拟定变更提案");
    if (stage == "apply") return QStringLiteral("待开始实施");
    if (stage == "implement") return QStringLiteral("实施规格任务");
    if (stage == "verify") return QStringLiteral("逐项验证");
    if (stage == "ready") return QStringLiteral("可交付");
    return {};
}

// The tool's "next" value includes API field names. Use the same state and checklist
// here without asking a person to supply tool arguments.
inline QStringList pending(const QJsonObject& state) {
    const auto stage = state["stage"].toString();
    QStringList lines;
    const auto missing = state["missing"].toArray();
    for (const auto& entry : missing) {
        const auto text = entry.toString();
        if (!text.isEmpty()) lines << QStringLiteral("待办  ") + text;
    }
    if (stage == "escalated") return {QStringLiteral("三次修复后仍未通过验证。等待发起方复核方案并解锁。")};
    if (stage == "explore" || stage == "ready" || stage == "fix") {
        const auto next = state["next"].toString();
        if (!next.isEmpty()) lines << next;
    }
    return lines;
}

// The tool stage may still be "ready" after delivery. Show the current hand-off instead.
inline QString progress(const CollaborationRequest& order) {
    const auto& workflow = order.workflow;
    const auto mode = workflow["mode"].toString();
    if (mode.isEmpty() || mode == "standard") return {};
    QString stage;
    if (order.status == "signed" && mode == "spec") {
        stage = workflow["archived"].toBool() ? QStringLiteral("已归档")
              : workflow["synced"].toBool() ? QStringLiteral("规格已同步，待归档") : QStringLiteral("待同步规格");
    } else if (order.status == "accepted" || order.status == "returned" || order.status == "open") {
        stage = stageName(workflow["stage"].toString());
    }
    return stage.isEmpty() ? modeName(mode) : modeName(mode) + QStringLiteral(" · ") + stage;
}

inline QString requesterAction(const CollaborationRequest& order, const QString& actor) {
    if (actor.isEmpty() || order.requesterId != actor) return {};
    const auto& workflow = order.workflow;
    if (workflow["mode"] == "debug" && workflow["stage"] == "escalated" &&
        (order.status == "accepted" || order.status == "returned")) return QStringLiteral("resume");
    if (workflow["mode"] == "spec" && workflow["stage"] == "ready" && order.status == "signed" && !workflow["archived"].toBool())
        return workflow["synced"].toBool() ? QStringLiteral("archive") : QStringLiteral("sync");
    return {};
}
}

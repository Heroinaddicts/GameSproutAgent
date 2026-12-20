#pragma once

#include "WorkflowPresentation.h"
#include "../../Modules/Shared/WorkflowRules.h"
#include <QJsonArray>

namespace WorkflowPresentation {
struct Section { QString title, body; };

inline QString receipt(const QJsonObject& proof, bool success) {
    const auto id = proof["callId"].toString();
    if (id.isEmpty()) return {};
    const bool test = proof["mode"] == "test";
    const auto system = proof["system"] == "go" ? QStringLiteral("Go") : QStringLiteral("CMake");
    QStringList lines;
    const auto result = success ? (test ? QStringLiteral("测试通过") : QStringLiteral("构建成功"))
                                : QStringLiteral("%1失败，退出码 %2").arg(test ? QStringLiteral("测试") : QStringLiteral("构建"))
                                  .arg(proof["exit_code"].toInt());
    const auto cwd = proof["cwd"].toString();
    lines << QStringLiteral("%1 · %2 · %3").arg(result, system, cwd == "." ? QStringLiteral("工单根目录") : cwd)
          << QStringLiteral("调用编号  ") + id;
    const auto digest = proof["candidate_version"].toString();
    if (!digest.isEmpty()) lines << QStringLiteral("构建输入  ") + digest;
    return lines.join('\n');
}

inline QList<Section> details(const CollaborationRequest& order) {
    QList<Section> sections;
    const auto add = [&](const QString& title, const QString& body) {
        if (!body.isEmpty()) sections.append(Section{title, body});
    };
    const auto label = progress(order);
    const auto& w = order.workflow;
    const auto handoff = w["handoff"].toObject();
    if (const auto source = handoff["number"].toInteger(); source > 0) {
        add(QStringLiteral("直接任务交接"),
            QStringLiteral("原任务 #%1 · 原回合 %2\n派单回合 %3\n原执行证据保留在原任务中，本单由接单会话重新取得授权并验证。")
                .arg(source).arg(handoff["sourceTurn"].toString(), handoff["dispatchTurn"].toString()));
    }
    const auto state = label.isEmpty() ? QJsonObject{} : WorkflowRules::summary(w);
    if (!label.isEmpty()) {
        QStringList current{label};
        if (order.status == "open" || order.status == "accepted" || order.status == "returned")
            current.append(pending(state));
        else if (order.status == "delivered")
            current << QStringLiteral("待发起方核对交付内容与验收条件。");
        add(QStringLiteral("开发工作流"), current.join('\n'));
    }
    if (order.status == "signed") {
        for (auto event = order.history.crbegin(); event != order.history.crend(); ++event) {
            if (event->action != "sign" || event->deliveryVersion != order.deliveryVersion) continue;
            add(QStringLiteral("签收依据 · R%1").arg(event->deliveryVersion), event->note);
            break;
        }
    }
    if (label.isEmpty()) return sections;
    QStringList ledger;
    for (const auto& version : order.publishedSpecs) {
        const auto status = version["archivedMs"].toInteger() > 0 ? QStringLiteral("已同步并归档") : QStringLiteral("已同步");
        ledger << QStringLiteral("规格 V%1 · 交付 R%2 · %3").arg(version["version"].toInt())
                  .arg(version["deliveryVersion"].toInt()).arg(status);
    }
    add(QStringLiteral("项目规格记录"), ledger.join('\n'));
    add(QStringLiteral("验证依据"), receipt(state["build"].toObject(), true));
    if (w["mode"] == "debug") {
        const auto attempts = state["attempts"].toInt();
        if (attempts) add(QStringLiteral("修复进度"), QStringLiteral("修复后复测失败 %1 次").arg(attempts));
        add(QStringLiteral("失败回执"), receipt(state["failure"].toObject(), false));
        const auto failures = state["failedAttempts"].toArray();
        for (qsizetype i = 0; i < failures.size(); ++i) {
            const auto attempt = failures.at(i).toObject();
            add(QStringLiteral("第 %1 次修复 · 退出码 %2").arg(i + 1).arg(attempt["exit_code"].toInt()),
                QStringLiteral("假设  %1\n验证方法  %2\n调用编号  %3")
                    .arg(attempt["cause"].toString(), attempt["experiment"].toString(), attempt["callId"].toString()));
        }
        const auto comparison = state["comparison"].toObject();
        const auto hypothesis = state["hypothesis"].toObject();
        add(QStringLiteral("正常案例"), comparison["reference"].toString());
        add(QStringLiteral("关键差异"), comparison["difference"].toString());
        add(QStringLiteral("根因假设"), hypothesis["cause"].toString());
        add(QStringLiteral("验证方法"), hypothesis["experiment"].toString());
        add(QStringLiteral("解锁依据"), state["resumeReason"].toString());
    }
    if (w["mode"] == "spec") {
        add(QStringLiteral("变更提案 · V%1").arg(w["version"].toInt()), w["proposal"].toString());
        add(QStringLiteral("更新原因"), w["reason"].toString());
        add(QStringLiteral("设计"), w["design"].toString());
        const auto items = state["items"].toArray();
        const auto full = w["items"].toArray();
        for (qsizetype i = 0; i < items.size(); ++i) {
            const auto item = items.at(i).toObject();
            const bool test = item["check"] == "test";
            const auto status = !item["done"].toBool() ? QStringLiteral("待实施")
                              : item["verified"].toBool() ? QStringLiteral("已验证")
                              : item["requiresBuild"].toBool() ? (test ? QStringLiteral("待测试") : QStringLiteral("待构建"))
                              : QStringLiteral("待核对证据");
            QStringList lines;
            lines << item["requirement"].toString() << QStringLiteral("任务  ") + item["task"].toString()
                  << (test ? QStringLiteral("须通过测试") : QStringLiteral("须通过构建"));
            if (i < full.size() && full.at(i).toObject()["id"] == item["id"]) {
                const auto original = full.at(i).toObject();
                const auto proof = original["verification"].toObject();
                if (item["done"].toBool()) lines << QStringLiteral("结果  ") + original["result"].toString();
                if (item["verified"].toBool())
                    lines << QStringLiteral("依据  ") + proof["evidence"].toString()
                          << QStringLiteral("调用编号  ") + proof["callId"].toString();
            }
            add(QStringLiteral("%1 · %2").arg(item["id"].toString(), status), lines.join('\n'));
        }
    }
    return sections;
}
}

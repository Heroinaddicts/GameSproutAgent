#pragma once

#include "IApprovalModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QFileInfo>

namespace CommandPresentation {
inline QString status(const QString& value) {
    if (value == "queued") return QStringLiteral("已收到命令");
    if (value == "pending") return QStringLiteral("等待审批");
    if (value == "approved") return QStringLiteral("已批准，等待执行");
    if (value == "running") return QStringLiteral("正在执行");
    if (value == "completed") return QStringLiteral("已完成");
    if (value == "denied") return QStringLiteral("已拒绝");
    if (value == "cancelled") return QStringLiteral("已停止");
    if (value == "stopping") return QStringLiteral("正在停止");
    if (value == "unknown") return QStringLiteral("结果未确认");
    return QStringLiteral("失败");
}

inline QString commandText(const ProjectCommandRecord& record) {
    if (record.native) return record.command.join(' ');
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(record.command)).toJson(QJsonDocument::Compact));
}

inline QString activity(const QList<ProjectCommandRecord>& records) {
    QString running;
    for (auto it = records.crbegin(); it != records.crend(); ++it) {
        const auto name = it->native ? it->command.join(' ').simplified().left(70) : QFileInfo(it->command.value(0)).fileName();
        const auto label = status(it->status) + QStringLiteral(" · ") + name;
        if (it->status == "pending") return label;
        if (running.isEmpty() && (it->status == "running" || it->status == "stopping" ||
                                  it->status == "queued" || it->status == "approved")) running = label;
    }
    return running;
}

inline QString sessionTitle(IProjectModule* projects, ISessionModule* sessions, const QString& sessionId) {
    const auto projectId = projects->ActiveProjectId();
    QString projectName;
    for (const auto& p : projects->Projects()) if (p.id == projectId) projectName = p.name;
    for (const auto& s : sessions->Sessions(projectId))
        if (s.id == sessionId) return projectName + QStringLiteral(" / ") + s.name;
    return {};
}
}

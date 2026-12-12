#pragma once

#include "IApprovalModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QFileInfo>
#include <QRegularExpression>

namespace CommandPresentation {
inline QString status(const QString& value) {
    if (value == "queued") return QStringLiteral("已收到命令");
    if (value == "pending") return QStringLiteral("等待审批");
    if (value == "approved") return QStringLiteral("已批准，等待执行");
    if (value == "granted") return QStringLiteral("已同意本轮授权");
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

inline QString operation(const ProjectCommandRecord& r) {
    if (r.kind == "autoReview") return QStringLiteral("自动审查");
    if (r.kind == "permission") return QStringLiteral("权限申请");
    if (r.kind == "fileChange") return QStringLiteral("文件修改");
    if (r.kind == "network") return QStringLiteral("网络访问");
    return QStringLiteral("命令");
}

inline QString status(const ProjectCommandRecord& r) {
    if (r.kind == "autoReview") {
        if (r.status == "inProgress") return QStringLiteral("正在自动审查");
        if (r.status == "approved") return QStringLiteral("审查已通过");
        if (r.status == "denied") return QStringLiteral("审查已拒绝");
        if (r.status == "timedOut") return QStringLiteral("审查超时");
        if (r.status == "aborted") return QStringLiteral("审查已中止");
    }
    if (r.kind == "permission" || r.kind == "network" || r.kind == "fileChange") {
        if (r.status == "queued") return QStringLiteral("已收到申请");
        if (r.status == "approved") return QStringLiteral("已批准");
    }
    return status(r.status);
}

inline const ProjectCommandRecord* activeRecord(const QList<ProjectCommandRecord>& records,
                                                 const QString& thread, const QString& turn) {
    const ProjectCommandRecord* running = nullptr;
    for (auto it = records.crbegin(); it != records.crend(); ++it) {
        if (it->threadId != thread || it->turnId != turn) continue;
        if (it->status == "pending") return &*it;
        if (it->kind == "autoReview") {
            if (!running && it->status == "inProgress") running = &*it;
            continue;
        }
        if (!running && (it->status == "running" || it->status == "stopping" ||
                         it->status == "queued" || it->status == "approved")) running = &*it;
    }
    return running;
}

inline QString activity(const QList<ProjectCommandRecord>& records, const QString& thread, const QString& turn) {
    const auto* record = activeRecord(records, thread, turn);
    if (!record) return {};
    const auto name = record->native ? record->command.join(' ').simplified().left(70)
                                     : QFileInfo(record->command.value(0)).fileName();
    return status(*record) + QStringLiteral(" · ") + name;
}

inline QString treeCommand(const ProjectCommandRecord& record) {
    QString command = record.command.join(' ').trimmed();
    // Only remove the launcher and recognized switches. Never tokenize the script or
    // use this shortened text for approval, execution, or the command's stored record.
    if (record.native && record.kind == "command" && record.command.size() == 1) {
        static const QRegularExpression wrapper(QStringLiteral(
            R"rx(\A(?:"([^"\r\n]+)"|([^\s"';&|<>`$()]+))[ \t]+)rx"
            R"rx((?:(?:-NoLogo|-NoProfile|-NonInteractive)[ \t]+)*-(?:Command|c)[ \t]+)rx"),
            QRegularExpression::CaseInsensitiveOption);
        const auto match = wrapper.match(command);
        if (match.hasMatch()) {
            auto executable = match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
            auto name = QFileInfo(executable.replace('\\', '/')).fileName().toLower();
            if (name.endsWith(".exe")) name.chop(4);
            if (name == "pwsh" || name == "powershell") command = command.mid(match.capturedEnd());
        }
    }
    return command.simplified();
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

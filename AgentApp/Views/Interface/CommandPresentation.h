#pragma once

#include "IApprovalModule.h"
#include "IAgentHistory.h"
#include "IAgentRunModule.h"
#include "IProjectModule.h"
#include "ISessionModule.h"
#include <QFileInfo>
#include <QFontMetricsF>
#include <QRegularExpression>

namespace CommandPresentation {
inline bool isCommand(const ProjectCommandRecord& record) {
    // A network checkpoint can share a terminal item. Its exit code confirms execution.
    return record.kind == "command" || (record.kind == "network" && record.exitCode.has_value());
}

inline bool belongsTo(const ProjectCommandRecord& r, const AgentTraceRef& actor, const AgentRunRecord& child) {
    if (r.sessionId != actor.sessionId || r.callId.isEmpty() || r.threadId.isEmpty() || r.turnId.isEmpty() ||
        !isCommand(r)) return false;
    if (actor.taskId.isEmpty()) return r.threadId == actor.parentThreadId && r.turnId == actor.parentTurnId;
    return child.taskId == actor.taskId && child.sessionId == actor.sessionId &&
           child.parentThreadId == actor.parentThreadId && r.threadId == child.threadId && r.turnId == child.turnId;
}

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
    return record.command.join(' ');
}

// Recognise the launcher only. The script is opaque, including quotes,
// indentation and escapes. Never use this offset for copying or executing.
inline qsizetype powerShellOffset(const QString& command) {
    static const QRegularExpression wrapper(QStringLiteral(
        R"rx(\A[ \t]*(?:"([^"\r\n]+)"|([^\s"';&|<>`$()]+))[ \t]+)rx"
        R"rx((?:(?:-NoLogo|-NoProfile|-NonInteractive)[ \t]+)*-(?:Command|c)[ \t])rx"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = wrapper.match(command);
    if (!match.hasMatch() || match.capturedEnd()>=command.size()) return 0;
    auto executable = match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
    auto name = QFileInfo(executable.replace('\\','/')).fileName().toLower();
    if (name.endsWith(".exe")) name.chop(4);
    return name=="pwsh" || name=="powershell" ? match.capturedEnd() : 0;
}

struct Details {
    QString id, command, directory, output, state;
    std::optional<int> exitCode;
    qsizetype scriptOffset = 0;
    bool commandTruncated = false, outputTruncated = false;
    bool operator==(const Details&) const = default;

    QString label() const {
        auto label = status(state);
        if (exitCode) label += QStringLiteral(" · 退出码 %1").arg(*exitCode);
        return label;
    }
};

// Collapse whitespace only for a single-line label. Copy and disclosure use
// the original command, including its launcher and line breaks.
inline QString summary(const Details& command, const QFontMetricsF& font, int pixels,
                       Qt::TextElideMode elide = Qt::ElideRight) {
    auto text = command.command.mid(command.scriptOffset).simplified();
    if (text.isEmpty()) text = QStringLiteral("未记录命令内容");
    if (command.commandTruncated) text += QChar(0x2026);
    return font.elidedText(text, elide, qMax(0,pixels));
}

// The caller pairs events by native item ID within one actor's selected prefix.
// Approval records include live deltas and can retain more than the bounded trace.
inline Details details(const AgentTraceEvent* start, const AgentTraceEvent* result,
                       const ProjectCommandRecord* record, bool live) {
    Details d;
    if (start) {
        d.id = start->itemId;
        d.command = start->toolTarget["command"].toString();
        d.directory = start->toolTarget["cwd"].toString();
        d.commandTruncated = start->toolTarget["commandTruncated"].toBool();
    }
    d.state = "running";
    if (result) {
        d.id = result->itemId;
        d.output = result->text;
        d.outputTruncated = result->toolTarget["receiptTruncated"].toBool();
        d.state = result->toolTarget["status"].toString();
        if (result->toolTarget["exitCode"].isDouble()) d.exitCode = result->toolTarget["exitCode"].toInt();
        if (d.state == "declined") d.state = "denied";
        else if (d.state == "inProgress") d.state = "running";
        else if (d.state.isEmpty()) d.state = result->outcome == "error" ? "failed" : "unknown";
    }
    if (record && (live || result)) {
        d.id = record->callId;
        if (!record->command.isEmpty() && !record->command.first().isEmpty()) {
            d.command = commandText(*record);
            d.commandTruncated = false;
        }
        if (!record->cwd.isEmpty()) d.directory = record->cwd;
        if (!result || record->nativeFinal) {
            d.state = record->status;
            if (record->exitCode) d.exitCode = record->exitCode;
            if (!record->output.isEmpty()) {
                d.output = record->output;
                d.outputTruncated = false;
            }
        }
    }
    if (d.state == "completed") {
        if (!d.exitCode) d.state = "unknown";
        else if (*d.exitCode != 0) d.state = "failed";
    }
    if (!record || record->command.size()<=1) d.scriptOffset = powerShellOffset(d.command);
    return d;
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

inline QString treeCommand(const ProjectCommandRecord& record) {
    const auto text = commandText(record);
    const auto offset = record.kind=="command" && record.command.size()==1 ? powerShellOffset(text) : 0;
    return text.mid(offset).simplified();
}

inline QString activity(const QList<ProjectCommandRecord>& records, const QString& thread, const QString& turn) {
    const auto* record = activeRecord(records, thread, turn);
    if (!record) return {};
    const auto name = treeCommand(*record).left(70);
    return status(*record) + QStringLiteral(" · ") + name;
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

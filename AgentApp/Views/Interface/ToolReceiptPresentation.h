#pragma once

#include "IAgentHistory.h"
#include "ProjectToolPresentation.h"
#include "SessionErrorText.h"
#include "WorkflowPresentation.h"
#include <QHash>
#include <QJsonDocument>

namespace ToolReceiptPresentation {
// A receipt can end partway through a JSON array. Parse only the complete
// elements before the cut. Delimiters inside quoted file content are data.
inline QJsonObject completePrefix(const QString& body) {
    int depth = 0;
    bool quoted = false, escaped = false, inArray = false;
    qsizetype end = 0;
    QString closing;
    for (qsizetype i = 0; i < body.size(); ++i) {
        const auto c = body[i];
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '[' || c == '{') {
            if (depth == 1 && c == '[') {
                inArray = true;
                end = i + 1;
                closing = "]}";
            }
            ++depth;
        } else if (c == ']' || c == '}') {
            if (--depth == 1 && inArray) {
                inArray = false;
                end = i + 1;
                closing = "}";
            }
        } else if (c == ',' && ((inArray && depth == 2) || depth == 1)) {
            end = i;
            closing = inArray ? "]}" : "}";
        }
    }
    return QJsonDocument::fromJson((body.left(end) + closing).toUtf8()).object();
}

// Manual previews and Agent receipts share rendering only. Binary strings are
// untrusted text, never markup, links or instructions to the viewer.
inline QString reaResult(const QJsonObject& target, const QString& body, bool failed,
                         bool compact = false, bool clipped = false) {
    auto data = QJsonDocument::fromJson(body.toUtf8()).object();
    if (data.isEmpty() && clipped) data = completePrefix(body);
    QJsonObject fields = target;
    for (const auto key : {"path", "view"})
        if (data.value(key).isString()) fields.insert(key, data.value(key));
    const auto title = ProjectToolPresentation::action("rea_inspect", fields);
    QString html = "<p style='margin:0 0 6px'><b>" + title.toHtmlEscaped() + "</b></p>";
    if (failed || data.value("ok") == false) {
        const auto cause = sessionErrorText(data.value("message").toString(body));
        return html + "<p>" + QStringLiteral("分析失败 · ") +
            (cause.isEmpty() ? QStringLiteral("未收到错误说明。") : cause.toHtmlEscaped()) + "</p>";
    }
    const auto items = data.value("items").toArray();
    const auto summary = data.value("summary").toString();
    if (!data.value("items").isArray() || (!clipped && (!data.value("ok").toBool() || summary.isEmpty())))
        return html + QStringLiteral("分析回执不完整，无法显示结果。");
    if (!summary.isEmpty()) html += "<p style='margin:5px 0'>" + summary.toHtmlEscaped() + "</p>";
    if (data.value("truncated").toBool())
        html += QStringLiteral("<p style='color:#58705e'>已达到结果上限，仅显示部分条目。可在本地分析中使用“筛选条目”缩小范围。</p>");
    const auto count = compact ? qMin(qsizetype(4), items.size()) : items.size();
    for (qsizetype i = 0; i < count; ++i) {
        if (!items.at(i).isString()) continue;
        html += "<p style='margin:4px 0;font-family:Consolas,monospace;white-space:pre-wrap'>"
                "<span style='color:#58705e'>" + QString::number(i+1) + "　</span>" +
                items.at(i).toString().toHtmlEscaped() + "</p>";
    }
    QStringList notes;
    if (items.isEmpty() && !clipped) notes << QStringLiteral("没有匹配的条目");
    if (count < items.size()) notes << QStringLiteral("另有 %1 条，可在执行过程中展开").arg(items.size()-count);
    if (clipped) notes << QStringLiteral("历史记录已截断");
    if (!notes.isEmpty()) html += "<p style='color:#58705e'>" + notes.join(QStringLiteral(" · ")).toHtmlEscaped() + "</p>";
    return html;
}

// Export diagnostics can echo the command or its streams. Only known codes select UI text.
inline QString commandExportFailure(const QString& code, int exitCode) {
    if (code == "COMMAND_FAILED")
        return exitCode ? QStringLiteral("命令执行失败，退出码 %1。").arg(exitCode) : QStringLiteral("命令执行失败。");
    static const QHash<QString, QString> reasons{
        {"ALREADY_EXISTS", QStringLiteral("输出文件已存在，请更换文件名后重试。")},
        {"OUT_OF_SCOPE", QStringLiteral("本轮未授权在该位置导出，请确认输出目录和文件名。")},
        {"INVALID_PATH", QStringLiteral("输出文件名无效，请使用本轮指定的文件名，不要包含目录。")},
        {"INVALID_ARGUMENT", QStringLiteral("导出参数无效，请检查文件名和命令。")},
        {"INVALID_WORKSPACE", QStringLiteral("无法准备导出工作区，请检查项目、输出目录和临时目录的访问权限。")},
        {"ISOLATION_UNAVAILABLE", QStringLiteral("命令隔离环境不可用，无法完成导出。")},
        {"INVALID_OUTPUT", QStringLiteral("命令输出不完整或校验失败，未保存文件。")},
        {"EMPTY_OUTPUT", QStringLiteral("命令的标准输出为空，未生成文件。")},
        {"OUTPUT_LIMIT", QStringLiteral("命令输出超过 8 MiB，请缩小导出范围后重试。")},
        {"SIZE_OR_ENCODING", QStringLiteral("输出文件超过 8 MiB，请缩小导出范围后重试。")},
        {"WRITE_FAILED", QStringLiteral("写入输出文件失败，请检查目录权限和磁盘空间。")},
        {"CANCELLED", QStringLiteral("已取消命令行导出。")},
        {"TIMEOUT", QStringLiteral("命令行导出超时，请缩小导出范围后重试。")}
    };
    return reasons.value(code, QStringLiteral("命令行导出失败。"));
}

inline QString render(const AgentTraceEvent& start, const AgentTraceEvent& result, bool compact = false) {
    QString body = result.text;
    const auto line = body.indexOf('\n');
    if (line >= 0 && (body.left(line) == start.text + " ✓" || body.left(line) == start.text + " ×"))
        body.remove(0, line + 1);
    QString verb = start.text;
    if (verb.startsWith("mcp__gamesprout_project__")) verb.remove(0, QStringLiteral("mcp__gamesprout_project__").size());
    if (verb == "rea_inspect")
        return reaResult(start.toolTarget, body, result.outcome=="error", compact,
                         result.toolTarget.value("receiptTruncated").toBool());
    const bool create = verb == "create_file", edit = verb == "edit_file", stage = verb == "ticket_stage_text";
    const bool exportCommand = verb == "export_command";
    if (verb.startsWith("ticket_")) verb.remove(0, 7);
    const bool read = verb == "read_file", directory = verb == "list_directory";
    const bool find = verb == "find_files", search = verb == "search_text";
    const auto key = read ? "lines" : directory ? "entries" : "matches";
    auto document = QJsonDocument::fromJson(body.toUtf8());
    // A successful batch may contain individual failures. Answers and evidence are user content.
    if (verb == "delegate_tasks" && document.isArray()) {
        auto tasks = document.array();
        for (qsizetype i = 0; i < tasks.size(); ++i) {
            auto task = tasks.at(i).toObject();
            if (task.value("status") != "failed") continue;
            for (const auto field : {"message", "result"})
                if (task.value(field).isString()) task[field] = sessionErrorText(task.value(field).toString());
            tasks.replace(i, task);
        }
        document.setArray(tasks);
    }
    auto obj = document.object();
    const auto outputTarget = (create || exportCommand)
        ? start.toolTarget.value("path").toString(obj.value("path").toString()) : QString{};
    const bool known = read || directory || find || search;
    const bool incomplete = known && document.isNull() && body.trimmed().startsWith('{');
    const bool clipped = result.toolTarget.value("receiptTruncated").toBool();
    if (incomplete) obj = completePrefix(body);
    const auto items = obj.value(key).toArray();
    const bool validRows = known && obj.value(key).isArray() &&
        std::all_of(items.cbegin(), items.cend(), [&](const QJsonValue& value) {
            if (find) return value.isString();
            const auto row = value.toObject();
            if (read) return row["number"].toInteger() > 0 && row["text"].isString();
            if (directory) return row["path"].isString() && row["type"].isString();
            return row["path"].isString() && row["line"].toInteger() > 0 && row["text"].isString();
        });
    QString heading, sourceRows;
    QStringList rows, notes;
    const bool commandOutput = verb == "commandExecution" || verb == "fileChange" ||
        ((verb == "run_isolated_command" || verb == "run_project_command") && body.startsWith("exit_code=")) ||
        obj.value("exit_code").isDouble();
    const bool diagnostic = (edit || stage) ? result.outcome == "error" || obj.value("ok") == false
                                            : result.outcome == "error" && !commandOutput;
    if (exportCommand || outputTarget.startsWith(ProjectToolPresentation::outputPrefix)) {
        // Only the successful receipt knows where this turn actually wrote the file.
        heading = ProjectToolPresentation::action(start.text, QJsonObject{{"path", outputTarget}});
        const auto path = obj.value("output_path").toString();
        const bool failed = result.outcome == "error" || obj.value("ok") == false;
        const int exitCode = obj.value("exit_code").toInt();
        if (exportCommand && (failed || exitCode != 0 || obj.contains("code"))) {
            rows << commandExportFailure(obj.value("code").toString(), exitCode);
        } else if (failed) {
            const auto reason = sessionErrorText(obj.value("message").toString());
            rows << (reason.isEmpty() ? QStringLiteral("输出文件失败。") : reason);
        } else if (obj.value("ok").toBool(result.outcome == "ok") && !path.isEmpty()) {
            rows << path;
        } else if (!clipped) {
            notes << QStringLiteral("回执未提供完整的输出路径。");
        }
    } else if (verb == "delegate_tasks" && document.isNull() && body.trimmed().startsWith('[')) {
        rows << QStringLiteral("子任务回执不完整，无法读取。");
    } else if (diagnostic && obj.value("error").isObject()) {
        rows << sessionErrorText(body);
    } else if (diagnostic && obj.value("message").isString()) {
        heading = sessionErrorText(obj.value("code").toString());
        rows << sessionErrorText(obj.value("message").toString());
        if (obj.value("path").isString()) notes << sessionErrorText(obj.value("path").toString());
    } else if (verb == "workflow" && !diagnostic) {
        heading = ProjectToolPresentation::action(start.text, start.toolTarget);
        const auto mode = obj["mode"].toString(), current = obj["stage"].toString();
        if (!mode.isEmpty() && !current.isEmpty()) {
            rows << WorkflowPresentation::modeName(mode) + QStringLiteral(" · ") + WorkflowPresentation::stageName(current);
            rows.append(WorkflowPresentation::pending(obj));
            const auto id = obj["build"].toObject()["callId"].toString();
            if (!id.isEmpty()) rows << QStringLiteral("验证调用编号  ") + id;
        } else notes << QStringLiteral("请在工单详情中查看最新进度。");
    } else if ((edit || stage) && !diagnostic) {
        // A write receipt records the outcome, never the requested text or its arguments.
        auto target = start.toolTarget;
        if (!target.contains("path")) target.insert("path", obj.value("path"));
        heading = ProjectToolPresentation::action(start.text, target);
        QJsonObject receipt;
        const auto keep = [&](const char* key) {
            const auto value = obj.value(key);
            if (value.isString() || value.isDouble() || value.isBool()) receipt.insert(key, value);
        };
        for (const auto key : {"ok", "path"}) keep(key);
        if (edit) {
            for (const auto key : {"status", "base_version", "version"}) keep(key);
        } else {
            for (const auto key : {"kind", "parts", "bytes", "draft_id"}) keep(key);
        }
        if (!receipt.isEmpty()) rows << QString::fromUtf8(QJsonDocument(receipt).toJson(QJsonDocument::Indented)).trimmed();
        else if (!clipped) notes << QStringLiteral("未保留完整的写入回执。");
    } else if (validRows) {
        if (read && !items.isEmpty()) {
            heading = QStringLiteral("第 %1–%2 行").arg(items.first().toObject()["number"].toInt())
                                                 .arg(items.last().toObject()["number"].toInt());
        } else if (read) heading = incomplete ? QStringLiteral("未保留完整行") : QStringLiteral("所选范围没有内容");
        else if (directory) heading = QStringLiteral("本页 %1 个条目").arg(items.size());
        else heading = QStringLiteral("本页 %1 个匹配").arg(items.size());
        const auto path = obj["path"].toString();
        if (!path.isEmpty()) heading = path + QStringLiteral(" · ") + heading;
        const auto shown = compact ? qMin(qsizetype(4), items.size()) : items.size();
        const auto gutterWidth = 12 + 10 * QString::number(items.isEmpty() ? 0 : items.last().toObject()["number"].toInt()).size();
        for (qsizetype i = 0; i < shown; ++i) {
            const auto value = items[i];
            const auto row = value.toObject();
            if (read) {
                QString source = row["text"].toString().toHtmlEscaped();
                if (row["truncated"].toBool()) source += QStringLiteral("  〔本行已截断〕");
                sourceRows += QStringLiteral("<tr><td width='%1' valign='top' style='padding-right:6px;border-right:1px solid #c3d2c5'>"
                    "<p align='right' style='color:#58705e;font-family:Consolas,monospace;margin:0'>%2</p>"
                    "</td><td valign='top' style='padding-left:8px'>"
                    "<pre style='font-family:Consolas,monospace;white-space:pre-wrap;margin:0'>")
                    .arg(gutterWidth).arg(row["number"].toInteger()) + source + "</pre></td></tr>";
            } else if (directory) {
                const auto type = row["type"].toString();
                const auto label = type == "directory" ? QStringLiteral("目录") : type == "file" ? QStringLiteral("文件") :
                                   type == "link" ? QStringLiteral("链接") : QStringLiteral("条目");
                rows << label + "  " + row["path"].toString();
            } else if (find) rows << value.toString();
            else rows << row["path"].toString() + ':' + QString::number(row["line"].toInteger()) + "  " + row["text"].toString();
        }
        if (shown < items.size()) notes << QStringLiteral("另有 %1 条，可在执行过程中展开。").arg(items.size() - shown);
        if (read && obj["next_line"].toInteger() > 0)
            notes << QStringLiteral("下一页从第 %1 行开始").arg(obj["next_line"].toInteger());
        if (directory && obj["next_offset"].toInteger(-1) >= 0)
            notes << QStringLiteral("下一页从第 %1 项开始").arg(obj["next_offset"].toInteger() + 1);
        if ((find || search) && obj["truncated"].toBool()) notes << QStringLiteral("达到搜索上限，可缩小范围继续查找。");
        if (search && obj["skipped"].toInt() > 0) notes << QStringLiteral("已跳过 %1 项").arg(obj["skipped"].toInt());
        if (read && !compact && !obj["version"].toString().isEmpty()) notes << QStringLiteral("文件版本 ") + obj["version"].toString();
    } else if (!incomplete) {
        heading = start.text;
        const auto raw = diagnostic && !(verb == "delegate_tasks" && document.isArray())
            ? sessionErrorText(body)
            : (document.isNull() ? body : QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed());
        rows << (compact && raw.size() > 480 ? raw.left(480) + QStringLiteral("…") : raw);
    }
    if (clipped) notes << QStringLiteral("记录达到长度上限，仅显示已保留的内容。");
    else if (incomplete) notes << QStringLiteral("回执不完整，仅显示可解析的条目。");
    QString html;
    if (!heading.isEmpty()) html += "<b>" + heading.toHtmlEscaped() + "</b>";
    if (!sourceRows.isEmpty())
        html += "<table width='100%' cellspacing='0' cellpadding='0'>" + sourceRows + "</table>";
    if (!rows.isEmpty())
        html += "<pre style='font-family:Consolas,monospace;white-space:pre-wrap;margin:4px 0'>" +
                rows.join('\n').toHtmlEscaped() + "</pre>";
    if (!notes.isEmpty()) html += "<p style='margin:4px 0'>" + notes.join(QStringLiteral(" · ")).toHtmlEscaped() + "</p>";
    return html;
}
}

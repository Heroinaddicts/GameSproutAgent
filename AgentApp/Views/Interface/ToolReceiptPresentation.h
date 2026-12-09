#pragma once

#include "IAgentHistory.h"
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

inline QString render(const AgentTraceEvent& start, const AgentTraceEvent& result, bool compact = false) {
    QString body = result.text;
    const auto line = body.indexOf('\n');
    if (line >= 0 && (body.left(line) == start.text + " ✓" || body.left(line) == start.text + " ×"))
        body.remove(0, line + 1);
    QString verb = start.text;
    if (verb.startsWith("mcp__gamesprout_project__")) verb.remove(0, QStringLiteral("mcp__gamesprout_project__").size());
    if (verb.startsWith("ticket_")) verb.remove(0, 7);
    const bool read = verb == "read_file", directory = verb == "list_directory";
    const bool find = verb == "find_files", search = verb == "search_text";
    const auto key = read ? "lines" : directory ? "entries" : "matches";
    const auto document = QJsonDocument::fromJson(body.toUtf8());
    auto obj = document.object();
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
    if (result.outcome == "error" && obj["message"].isString()) {
        heading = obj["code"].toString();
        rows << obj["message"].toString();
        if (obj["path"].isString()) notes << obj["path"].toString();
        if (!compact) {
            for (const auto field : {"code","message","path","ok"}) obj.remove(field);
            if (!obj.isEmpty()) rows << QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Indented)).trimmed();
        }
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
        const auto raw = document.isNull() ? body : QString::fromUtf8(document.toJson(QJsonDocument::Indented)).trimmed();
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

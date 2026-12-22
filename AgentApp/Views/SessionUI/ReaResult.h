#pragma once

#include "ReaViews.h"
#include "../../Modules/Shared/ReaCatalogLabels.h"
#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>

namespace ReaResult {
// Only a MethodDef token can become an internal navigation target. The names
// and operands are untrusted assembly content.
inline QString ilRows(const QJsonArray& items, qsizetype count, bool instructions) {
    static const QRegularExpression token(QStringLiteral(R"(\A(0x06[0-9a-fA-F]{6})\s+(.+)\z)"));
    static const QRegularExpression line(QStringLiteral(R"(\A(IL_[0-9a-fA-F]{4,8}:)\s+(\S+)(?:\s+(.*))?\z)"));
    if (!count) return {};
    QString html = "<table width='100%' cellspacing='0' cellpadding='4'><tr bgcolor='#e8efe6'>";
    html += instructions ? QStringLiteral("<td>偏移</td><td>操作码</td><td>操作数</td>")
                         : QStringLiteral("<td>方法标识</td><td>") +
                           QStringLiteral("点击方法查看 IL 指令") + "</td>";
    html += "</tr>";
    for (qsizetype i=0; i<count; ++i) {
        const auto text = items.at(i).toString();
        const auto row = (instructions ? line : token).match(text);
        html += i%2 ? "<tr bgcolor='#f5f8f4'>" : "<tr>";
        if (!row.hasMatch()) {
            html += instructions ? "<td colspan='3'>" : "<td colspan='2'>";
            html += text.toHtmlEscaped()+"</td></tr>";
            continue;
        }
        html += "<td style='color:#58705e'><span style='font-family:Consolas,monospace'>"+row.captured(1)+"</span></td><td>";
        const auto value = row.captured(2).toHtmlEscaped();
        if (instructions)
            html += "<span style='font-family:Consolas,monospace;font-weight:600;color:#196449'>"+value+
                    "</span></td><td><span style='font-family:Consolas,monospace;white-space:pre-wrap'>"+
                    row.captured(3).toHtmlEscaped()+"</span>";
        else
            html += "<a style='color:#196449' href='rea-method:"+row.captured(1)+"'>"+value+"</a>";
        html += "</td></tr>";
    }
    return html+"</table>";
}

// The local catalog can select a registered view, never an arbitrary tool or URL.
inline QString reaCatalogRows(const QJsonArray& items) {
    const auto separator = QStringLiteral(" · ");
    QString html = QStringLiteral("<table width='100%' cellspacing='0' cellpadding='6'><tr bgcolor='#e8efe6'>"
                                  "<td>分组</td><td>选择视图</td><td>说明</td></tr>");
    for (qsizetype i=0; i<items.size(); ++i) {
        const auto row = items.at(i).toString();
        const auto id = row.section(separator,0,0);
        html += i%2 ? "<tr bgcolor='#f5f8f4'>" : "<tr>";
        if (ReaViews::label(id).isEmpty() || ReaViews::officialEntry(id) || row.count(separator)<3) {
            html += "<td colspan='3'>"+row.toHtmlEscaped()+"</td></tr>";
            continue;
        }
        auto name = row.section(separator,2,2).toHtmlEscaped();
        if (id!="catalog") name = "<a style='color:#196449' href='rea-view:"+id+"'>"+name+"</a>";
        html += "<td style='color:#58705e'>"+row.section(separator,1,1).toHtmlEscaped()+
                "</td><td>"+name+"</td><td>"+row.section(separator,3).toHtmlEscaped()+"</td></tr>";
    }
    return html+"</table>";
}

// Trust only the exact inventory record format. Link destinations and captions
// come from the local registration, never from arbitrary receipt text.
inline QString reaInventoryRows(const QJsonArray& items, const QJsonObject& data, QSet<QString>& links) {
    static const QRegularExpression record(QStringLiteral(R"(\A([a-z0-9_-]+) · ([a-z0-9_]+)\z)"));
    const auto callable = data["callable"].toArray();
    const auto capabilities = data["capabilities"].toObject();
    QString html = QStringLiteral("<table width='100%' cellspacing='0' cellpadding='6'><tr bgcolor='#e8efe6'>"
                                  "<td width='43%'>官方工具与分组</td><td>支持范围与说明</td></tr>");
    for (qsizetype i=0; i<items.size(); ++i) {
        const auto text = items.at(i).toString();
        const auto match = record.match(text);
        html += i%2 ? "<tr bgcolor='#f5f8f4'>" : "<tr>";
        if (!match.hasMatch()) {
            html += "<td colspan='2'>"+text.toHtmlEscaped()+"</td></tr>";
            continue;
        }
        const auto id = match.captured(2);
        auto row = ReaCatalogLabels::describe(match.captured(1),id);
        auto name = row.title.toHtmlEscaped();
        const auto capability = capabilities.value(id).toObject();
        const auto channel = capability.value("channel").toString();
        const bool supported = ReaCatalogLabels::hostSupported(id) && capability.value("host_supported").toBool();
        const bool enabled = supported && channel=="preview" && ReaViews::officialEntry(id) &&
                             callable.contains(id) && capability.value("callable").toBool();
        if (capability.value("description").isString()) row.description = capability.value("description").toString();
        if (capability.value("scope").isString()) row.scope = capability.value("scope").toString();
        if (enabled) {
            links.insert(id);
            name = "<a style='color:#196449;font-weight:600' href='rea-official:"+id+"'>"+name+"</a>";
        } else {
            const auto route = !supported ? QStringLiteral("平台受限") :
                               channel=="skill" ? QStringLiteral("通过技能") :
                               channel=="native-mcp" ? QStringLiteral("会话指南") : QStringLiteral("仅资料");
            const auto separator = QStringLiteral(" · ");
            const auto note = row.scope.section(separator,1);
            if (!supported || channel != "native-mcp" || row.scope.isEmpty())
                row.scope = (note.isEmpty() || channel=="preview") ? route : route+separator+note;
        }
        const auto color = enabled ? QStringLiteral("#196449") : QStringLiteral("#586c5f");
        html += "<td>"+(name.isEmpty() ? QString{} : name+QStringLiteral(" · "))+row.group.toHtmlEscaped()+
                "<br><span style='font-family:Consolas,monospace;color:#58705e'>"+id.toHtmlEscaped()+"</span></td>"
                "<td><span style='font-weight:600;color:"+color+"'>"+row.scope.toHtmlEscaped()+"</span><br>"+
                row.description.toHtmlEscaped()+"</td></tr>";
    }
    return html+"</table>";
}

inline QString reaResult(const QJsonObject& target, const QJsonObject& data, bool failed, QSet<QString>& links) {
    const auto* material = ReaCatalogLabels::managedInput(target["view"].toString());
    auto fields = target;
    if (!material) {
        for (const auto key : {"path", "view", "other"})
            if (data.value(key).isString()) fields.insert(key, data.value(key));
    }
    auto title = QStringLiteral("REA · ") + ReaViews::label(fields["view"].toString());
    if (fields["view"]=="inspect_analysis_view") {
        if (const auto* collection=ReaViews::selection(target.value("query").toString()))
            title += QStringLiteral(" · ")+collection->label;
    }
    if (material) {
        title += QStringLiteral(" · 程序集 + %1 JSON").arg(material->name);
    } else {
        if (!fields["path"].toString().isEmpty()) title += QStringLiteral(" · ") + fields["path"].toString();
        if (!fields["other"].toString().isEmpty()) title += QStringLiteral(" → ") + fields["other"].toString();
    }
    QString html = "<p style='margin:0 0 6px'><b>" + title.toHtmlEscaped() + "</b></p>";
    if (failed || data.value("ok") == false) {
        if (material && data["code"]=="INVALID_MATERIAL") {
            const auto message = QStringLiteral("%1无效。%2 请核对资料格式和来源后重新选择。")
                .arg(material->name,material->format);
            return html+"<p style='color:#993e2e'>"+message.toHtmlEscaped()+"</p>";
        }
        const auto cause = data.value("message").toString().left(512);
        return html + "<p>" + QStringLiteral("分析失败 · ") +
            (cause.isEmpty() ? QStringLiteral("未收到错误说明。") : cause.toHtmlEscaped()) + "</p>";
    }
    const auto items = data.value("items").toArray();
    const auto summary = data.value("summary").toString();
    if (!data.value("items").isArray() || !data.value("ok").toBool() || summary.isEmpty())
        return html + QStringLiteral("分析回执不完整，无法显示结果。");
    if (material) html += "<p style='margin:8px 0 3px;color:#196449'><b>"+material->result.toHtmlEscaped()+"</b></p>";
    html += "<p style='margin:5px 0'>" + summary.toHtmlEscaped();
    if (data.value("cache_hit").toBool()) html += QStringLiteral(" <span style='color:#196449'>· 本地缓存</span>");
    else if (data.value("evidence_reused").toBool())
        html += QStringLiteral(" <span style='color:#196449'>· 复用本窗口的 REA 分析证据</span>");
    html += "</p>";
    if (fields["view"]=="inventory") {
        const auto query = target.value("query").toString();
        const int hidden = data.value("platform_hidden").toInt();
        auto scope = query.startsWith("all:",Qt::CaseInsensitive) ? QStringLiteral("完整目录 · 包含其他平台限定条目") :
                     query.startsWith("available:",Qt::CaseInsensitive) ? QStringLiteral("仅本地预览") :
                     QStringLiteral("当前平台 · 仅绿色名称可在本窗口预览");
        if (hidden>0) scope += QStringLiteral(" · 勾选“完整目录”可查阅其他平台条目");
        html += QStringLiteral("<p style='margin:4px 0;color:#58705e'>")+scope+"</p>";
    }
    if (fields["view"]=="inspect_analysis_view")
        html += QStringLiteral("<p style='margin:4px 0;color:#58705e'>文件 SHA-256 · ")+
                data["sha256"].toString().toHtmlEscaped()+"</p>";
    const bool il = fields["view"]=="il";
    const bool instructions = il && (data.contains("method") || target.contains("method"));
    const auto offset = qMax(0,data.value("offset").toInt());
    const auto coverage = data.value("source_coverage").toObject();
    if (!coverage.isEmpty()) {
        const auto status = coverage.value("status").toString();
        const bool filtered = coverage.value("filtered").toBool();
        QStringList notes;
        notes << (status == "complete" ? (filtered ? QStringLiteral("筛选范围内覆盖完整") : QStringLiteral("来源覆盖完整")) :
                  status == "partial" ? QStringLiteral("来源仅部分覆盖，未返回的内容不代表不存在") :
                                        QStringLiteral("来源覆盖范围未知"));
        if (filtered && status != "complete") notes << QStringLiteral("已应用筛选");
        if (data.value("next_offset").toInt(-1) > offset) notes << QStringLiteral("仍有下一页");
        QStringList unmatched;
        for (const auto& value : coverage.value("unmatched_type_names").toArray())
            if (!value.toString().isEmpty()) unmatched << value.toString();
        if (!unmatched.isEmpty()) notes << QStringLiteral("未匹配的类型：") + unmatched.join(QStringLiteral("、"));
        const int unresolved = coverage.value("unresolved_filter_rows").toInt();
        if (unresolved > 0) notes << QStringLiteral("%1 项无法判定是否符合筛选").arg(unresolved);
        html += "<p style='color:#865217'>" + notes.join(QStringLiteral(" · ")).toHtmlEscaped() + "</p>";
    } else if (data.value("next_offset").toInt(-1) <= offset && data.value("truncated").toBool())
        html += QStringLiteral("<p style='color:#58705e'>部分内容已截断，可缩小筛选范围。</p>");
    const auto count = items.size();
    const auto directions = data.value("directions").toArray();
    if (fields["view"]=="compare" && directions.size()!=items.size())
        return html + QStringLiteral("对比回执缺少增删方向，请重新分析。");
    if (il) html += ilRows(items,count,instructions);
    else if (fields["view"]=="catalog" && count) html += reaCatalogRows(items);
    else if (fields["view"]=="inventory" && count) html += reaInventoryRows(items,data,links);
    else for (qsizetype i = 0; i < count; ++i) {
        if (!items.at(i).isString()) continue;
        auto value = items.at(i).toString().toHtmlEscaped();
        if (fields["view"]=="compare") {
            const auto direction = directions.at(i);
            if (direction=="added") value = "<span style='color:#196449'>+ "+value+"</span>";
            else if (direction=="removed") value = "<span style='color:#9b402b'>- "+value+"</span>";
            else value = QStringLiteral("增删方向未知 · ") + value;
        }
        html += "<p style='margin:4px 0;font-family:Consolas,monospace;white-space:pre-wrap'>"
                "<span style='color:#58705e'>" + QString::number(offset+i+1) + "　</span>" +
                value + "</p>";
    }
    QStringList notes;
    if (items.isEmpty()) {
        if (fields["view"]=="inventory") {
            notes << (target["query"].toString().startsWith("available:",Qt::CaseInsensitive)
                ? QStringLiteral("未找到匹配的本地预览。取消勾选“仅本地预览”可查阅技能、指南和资料。")
                : QStringLiteral("未找到匹配的官方工具。请清除关键词，或改用工具名称、用途、分组或 ID 搜索。"));
        } else if (!coverage.isEmpty()) {
            notes << (coverage.value("filtered").toBool() ? QStringLiteral("当前筛选下本页没有匹配项。") :
                                                             QStringLiteral("本页没有条目。"));
        } else notes << (il && !instructions ? QStringLiteral("未找到匹配的方法，请修改筛选条件。")
                                              : QStringLiteral("没有匹配的条目"));
    }
    if (!notes.isEmpty()) html += "<p style='color:#58705e'>" + notes.join(QStringLiteral(" · ")).toHtmlEscaped() + "</p>";
    return html;
}
}

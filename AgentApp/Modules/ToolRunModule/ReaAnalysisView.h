#pragma once

#include "ReaStaticProjection.h"
#include "ReaCoreProjection.h"
#include "ReaViews.h"

namespace ReaOfficial {

using ReaViews::Collection;
using ReaViews::selection;

inline QString clipped(const QString& row) {
    return row.size()>240 ? row.left(row.at(238).isHighSurrogate() ? 238 : 239)+QChar(0x2026) : row;
}

// Deliberately omit method bodies, constants, attribute values and byte blobs.
inline QString memberRow(const QJsonObject& row,bool& clippedItem) {
    const auto name=row.value("name");
    const auto sig=row.value("signature").toObject();
    if (!name.isString() || sig.isEmpty()) return {};
    const auto owner=row.value("declaring_type").toString(row.value("parent_name").toString());
    auto result=declaration(owner)+"::"+declaration(name);
    if (sig.value("parse_status")!="decoded") return result+QStringLiteral(" · 签名未解析");
    if (sig.value("kind")=="field") return result+" : "+declaration(sig.value("field_type"));
    const auto args=sig.value("parameter_types").toArray();
    if (!sig.value("parameter_types").isArray() || sig.value("parameter_count").toInt(-1)!=args.size()) return {};
    QStringList params;
    for (const auto& value : args) {
        if (params.size()==24) { clippedItem=true; params << QStringLiteral("…"); break; }
        params << declaration(value);
    }
    return result+"("+params.join(", ")+") → "+declaration(sig.value("return_type"));
}

inline QString nativeName(const QJsonValue& value) {
    if (value.isNull()) return QStringLiteral("?");
    return value.isString() ? displayName(value,true) : QString{};
}

inline QString detailRow(const Collection& c,const QJsonObject& row,bool& clippedItem) {
    if (row.isEmpty()) return {};
    if (c.kind=="managed-members") {
        if (c.columns.contains("signature")) return memberRow(row,clippedItem);
        if (c.collection=="unresolved_definitions") {
            const auto kind=row.value("kind").toString();
            const auto fields=row.value("failed_fields").toArray();
            if ((kind!="TypeDef" && kind!="MethodDef") || fields.isEmpty() || fields.size()>2) return {};
            QStringList parts{kind};
            for (const auto& value : fields) {
                const auto item=value.toObject();
                const auto field=item.value("field").toString(),reason=item.value("reason").toString();
                if ((field!="Name" && field!="Namespace") ||
                    (reason!="ambiguous-string-heap" && reason!="invalid-heap-index" &&
                     reason!="invalid-string" && reason!="empty-required-name")) return {};
                parts << field+"="+reason;
            }
            return parts.join(QStringLiteral(" · "));
        }
        if (c.collection=="types") {
            const int methods=row.value("method_list").toObject().value("count").toInt(-1);
            const int fields=row.value("field_list").toObject().value("count").toInt(-1);
            if (!row.value("full_name").isString() || methods<0 || fields<0) return {};
            return QStringLiteral("%1 · 方法 %2 · 字段 %3").arg(declaration(row.value("full_name"))).arg(methods).arg(fields);
        }
    }
    QStringList parts;
    for (const auto& column : c.columns) {
        const auto value=row.value(column);
        if (value.isUndefined()) continue;
        QString text;
        if (column=="name" && (c.kind=="native-exports" || c.kind=="elf-dependencies")) {
            text=nativeName(value);
            if (text.isEmpty()) return {};
        } else if (column=="shape") {
            if (!value.isArray()) return {};
            QStringList dimensions;
            for (const auto& dimension : value.toArray()) {
                if (dimensions.size()>=32) { clippedItem=true; dimensions << QStringLiteral("…"); break; }
                dimensions << declaration(dimension);
            }
            text="["+dimensions.join(",")+"]";
        } else if (value.isBool()) text=value.toBool() ? "true" : "false";
        else if (value.isDouble()) text=QString::number(value.toDouble(),'g',15);
        else if (value.isNull() || value.isString()) text=declaration(value);
        else return {};
        parts << column+"="+text;
    }
    return parts.join(QStringLiteral(" · "));
}

inline QJsonValue checkedRows(const Collection& c,const QJsonObject& data,const QJsonObject& view) {
    const auto coverage=data.value("coverage").toObject();
    const auto page=data.value("page").toObject();
    if (!page.isEmpty() && page.value("collection")!=c.collection) return {};
    const auto items=c.kind=="managed" ? data.value("item") :
        c.kind=="beam" ? page.value("items") :
        c.kind=="managed-members" || c.kind=="rust" || c.kind=="go" ? page.value("rows") : data.value("items");
    const int offset=view.value("offset").toInt(),limit=view.value("limit").toInt();
    const int count=coverage.value("examined").toInt(-1),total=coverage.value("total").toInt(-1);
    const auto next=coverage.value("next_offset");
    if (!items.isArray() || count!=items.toArray().size() || count>limit || total<0 ||
        count>qMax(0,total-offset) || (!count && offset<total) ||
        coverage.value("status")!=(count ? "page" : "empty") || !coverage.value("exhausted").isBool()) return {};
    const bool more=offset+count<total;
    if (coverage.value("exhausted").toBool()==more || (more ? next.toInt(-1)!=offset+count : !next.isNull())) return {};
    return items;
}

inline QJsonObject detailPage(const Collection& c,const QJsonObject& data,const QJsonObject& view,
                              const QString& sha) {
    const auto items=checkedRows(c,data,view);
    if (!items.isArray()) return {};
    const auto coverage=data.value("coverage").toObject();
    const int count=coverage.value("examined").toInt(),total=coverage.value("total").toInt();
    const auto next=coverage.value("next_offset");
    const bool more=!next.isNull();
    QJsonArray rows;
    bool clippedItem=false;
    for (const auto& v : items.toArray()) {
        const auto row=detailRow(c,v.toObject(),clippedItem);
        if (row.isEmpty()) return {};
        clippedItem|=row.size()>240;
        rows.append(clipped(row));
    }
    auto summary=QStringLiteral("官方工具 · inspect_analysis_view · %1 · %2 · 本页 %3 项，已记录 %4 项")
        .arg(c.producer,c.selector).arg(count).arg(total);
    if (clippedItem) summary+=QStringLiteral(" · 条目显示已截短");
    QJsonObject result{{"ok",true},{"summary",summary},{"items",rows},{"truncated",clippedItem || more},
                       {"selector",c.selector},{"producer",c.producer},{"sha256",sha},{"total",total}};
    if (more) result["next_offset"]=next;
    return result;
}
} // namespace ReaOfficial

#pragma once

#include "ReaAnalysisView.h"
#include "ReaSourceCoverage.h"

namespace ReaOfficial {

inline QString assemblyIdentity(const QJsonObject& assembly) {
    if (!assembly.value("name").isString() || !assembly.value("version").isString()) return {};
    return declaration(assembly.value("name"))+" · Version "+declaration(assembly.value("version"))+
        " · Culture "+(assembly.value("culture").isNull() ? QStringLiteral("neutral") : declaration(assembly.value("culture")));
}

inline QStringList assemblyRows(const QJsonObject& source) {
    const auto metadata=source.value("metadata").toObject();
    const auto tables=metadata.value("table_row_counts").toObject();
    const auto pe=source.value("pe").toObject(),cli=pe.value("cli").toObject();
    const auto module=source.value("module").toObject(),assembly=source.value("assembly").toObject();
    const auto identity=assemblyIdentity(assembly);
    if (cli.isEmpty() || module.value("name").toString().isEmpty() || tables.value("Module")!=1 ||
        tables.value("Assembly").toInt()!=int(!assembly.isEmpty()) || (!assembly.isEmpty() && identity.isEmpty())) return {};
    auto moduleRow="Module "+declaration(module.value("name"));
    if (module.value("mvid").isString()) moduleRow+=" · MVID "+declaration(module.value("mvid"));
    return {assembly.isEmpty() ? QStringLiteral("Module only") : "Assembly "+identity,moduleRow,
            "Metadata "+declaration(metadata.value("version"))+" · CLI "+declaration(cli.value("runtime_version")),
            "PE "+declaration(pe.value("architecture"))+" · CLI flags 0x"+QString::number(cli.value("flags").toInteger(),16),
            QStringLiteral("TypeDef %1 · MethodDef %2 · Field %3").arg(tables.value("TypeDef").toInt())
                .arg(tables.value("MethodDef").toInt()).arg(tables.value("Field").toInt()),
            QStringLiteral("AssemblyRef %1 · ManifestResource %2").arg(tables.value("AssemblyRef").toInt())
                .arg(tables.value("ManifestResource").toInt())};
}

inline QString displayRow(const Collection& c,const QJsonObject& row) {
    if (c.kind=="native-exports") {
        if (row.value("name").isString()) return QStringLiteral("导出 ")+displayName(row.value("name"),true);
        const auto ordinal=row.value("ordinal").toInteger(-1);
        return ordinal>=0 ? QStringLiteral("导出 #")+QString::number(ordinal) : QString{};
    }
    if (c.kind=="elf-dependencies") {
        const auto name=nativeName(row.value("name"));
        return name.isEmpty() ? QString{} : c.collection+"="+name;
    }
    const auto token=row.value("token").toString();
    static const QRegularExpression validToken(QStringLiteral(R"(\A0x[0-9a-fA-F]{8}\z)"));
    if (!validToken.match(token).hasMatch()) return {};
    if (c.collection=="references") {
        const auto identity=assemblyIdentity(row);
        return identity.isEmpty() ? QString{} : token+" "+identity;
    }
    if (c.collection!="resources" || !row.value("embedded").isBool() || !row.value("name").isString()) return {};
    const auto link=row.value("implementation_token").toString();
    const bool embedded=row.value("embedded").toBool();
    if (!embedded && !validToken.match(link).hasMatch()) return {};
    return token+" "+declaration(row.value("visibility"))+" "+declaration(row.value("name"))+
        (embedded ? QStringLiteral(" · embedded") : " · linked "+link);
}

// Preserve local substring matching on safe *display rows*. An exact name or
// prefix filter in REA would change the meaning and omit matches. For a plain
// page jump straight to that source offset. A search retains at most one page
// plus a look-ahead row, within the same session deadline and transport cap.
template<class Fetch>
inline QJsonObject collectionPage(const QString& view,const QJsonObject& source,const QString& sha,
                                  const QJsonObject& request,SourceCoverage scope,Fetch fetch) {
    const int offset=request.value("offset").toInt(),limit=request.value("limit").toInt();
    const auto query=request.value("query").toString();
    QList<QPair<QString,int>> portions;
    QStringList prefix;
    if (view=="inspect_native_exports") {
        const int count=source.value("export_count").toInt(-1);
        prefix << "SHA-256 "+sha << QStringLiteral("导出项 %1").arg(count);
        portions.append({"exports",count});
    } else if (view=="inspect_elf_dependencies") {
        const int needed=source.value("needed_count").toInt(-1),imports=source.value("import_count").toInt(-1);
        const int versions=source.value("version_count").toInt(-1);
        if (versions<0) return {};
        prefix << "SHA-256 "+sha
               << displayName(source.value("format")).toUpper()+QStringLiteral(" · 架构 ")+displayName(source.value("architecture"))
               << QStringLiteral("依赖库 %1 · 版本要求 %2 条 · 导入项 %3").arg(needed).arg(versions).arg(imports);
        portions.append({"needed",needed});
        portions.append({"elf_imports",imports});
    } else {
        const int count=source.value("reported_counts").toObject().value(view).toInt(-1);
        const auto rows=source.value("metadata").toObject().value("table_row_counts").toObject();
        if (rows.value(view=="references" ? "AssemblyRef" : "ManifestResource").toInt()!=count) scope.partial=true;
        portions.append({view,count});
    }
    int skip=offset;
    bool more=false,cut=false;
    QJsonArray items;
    const auto append=[&](const QString& line) {
        if (more || !line.contains(query,Qt::CaseInsensitive)) return;
        if (skip) { --skip; return; }
        if (items.size()==limit) { more=true; return; }
        cut|=line.size()>240;
        items.append(clipped(line));
    };
    for (const auto& row : prefix) append(row);
    for (const auto& [selector,total] : portions) {
        const auto* c=selection(selector);
        if (!c || total<0) return {};
        int index=query.isEmpty() ? qMin(skip,total) : 0;
        skip-=index;
        while (!more && index<total) {
            if (query.isEmpty() && items.size()==limit) { more=true; break; }
            const int count=qMin(total-index,query.isEmpty() ? limit-int(items.size()) : 128);
            const QJsonObject pageRequest{{"query",selector},{"offset",index},{"limit",count}};
            const auto data=fetch(pageRequest);
            if (data.value("coverage").toObject().value("total").toInt(-1)!=total) return {};
            const auto values=checkedRows(*c,data,c->view(pageRequest));
            if (!values.isArray() || values.toArray().isEmpty()) return {};
            scope.readContext(data);
            for (const auto& item : values.toArray()) {
                const auto row=displayRow(*c,item.toObject());
                if (row.isEmpty()) return {};
                append(row);
                if (more) break;
            }
            index+=int(values.toArray().size());
        }
    }
    auto summary=QStringLiteral("官方工具 · %1 · 本页 %2 项").arg(view).arg(items.size());
    if (cut) summary+=QStringLiteral(" · 条目显示已截短");
    QJsonObject page{{"ok",true},{"summary",summary},{"items",items},{"truncated",more || cut}};
    if (more) page["next_offset"]=offset+int(items.size());
    scope.apply(page,request);
    return page;
}
} // namespace ReaOfficial

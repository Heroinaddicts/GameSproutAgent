#pragma once

#include "ReaStaticProjection.h"

namespace ReaOfficial {

// A provider's scope, the selected rows and the current page are three
// different facts. Only project bounded fields; issues can contain input text.
struct SourceCoverage {
    bool observed=false, partial=false, unknown=false, filtered=false;
    bool go=false, zipListing=false, recordHeaders=false;
    int unresolved=0;
    QStringList missing;

    void state(const QJsonValue& value) {
        observed=true;
        if (value=="partial" || value=="truncated" || value==false) partial=true;
        else if (value!="complete" && value!="complete-within-substeps" &&
                 value!="complete-within-inputs" && value!=true) unknown=true;
    }
    void coverage(const QJsonObject& value) {
        if (value.contains("status")) state(value.value("status"));
        if (value.contains("state")) state(value.value("state"));
        if (value.value("observations_omitted").toInt()>0) partial=true;
    }
    void producer(const QJsonObject& evidence) {
        const auto data=evidence.value("normalized_result").toObject();
        const bool retained=data.value("kind")=="summary";
        const auto tool=retained ? data.value("parent_operation") : evidence.value("operation");
        const auto summary=retained ? data.value("summary").toObject() : data;
        const auto source=summary.value("coverage").toObject();
        if (tool=="inspect_managed_members" || tool=="inspect_managed_artifact" ||
            tool=="inspect_managed_native_boundaries") {
            state(source.value("state"));
            if (tool!="inspect_managed_native_boundaries")
                state(summary.value("metadata").toObject().value("status"));
            const auto selection=summary.value("selection").toObject();
            if (!selection.isEmpty()) {
                filtered=true;
                for (const auto& item : selection.value("unmatched_type_names").toArray()) {
                    // Distinct names can have the same redacted display value.
                    const auto name=item.toString();
                    if (!missing.contains(name)) missing.append(name);
                }
                if (!missing.isEmpty()) partial=true;
            }
            const auto range=summary.value("method_rows").toObject();
            if (!range.isEmpty() && (range.value("offset").toInt()!=0 || range.value("count")!=range.value("total")))
                partial=true;
            if (summary.value("signature_resolution").isNull() || summary.value("nesting_read")==false ||
                summary.value("reported_counts").toObject().value("unresolved_definitions").toInt()>0) partial=true;
        } else if (tool=="inventory_managed_features") {
            state(source.value("status"));
            if (source.value("undecoded_methods").toInt()>0) partial=true;
        } else if (tool=="inspect_go_binary") {
            go=true;
            const auto module=summary.value("build_info").toObject().value("module").toObject();
            state(module.value("complete"));
            if (module.value("available_counts").toObject().value("unparsed_lines").toInt()>0) partial=true;
        } else if (tool=="inspect_nuget_nupkg" || tool=="inspect_vsix_package") {
            zipListing=true;
            state(source.value("status"));
        } else if (tool=="inspect_artifact" || tool=="inspect_native_exports" || tool=="inspect_elf_dependencies") {
            coverage(source);
            coverage(summary.value("inspection").toObject().value("coverage").toObject());
        }
        readContext(data);
        if (retained) readContext(summary);
    }
    void readContext(const QJsonObject& view) {
        const auto source=view.value("source_coverage").toObject();
        if (source.value("scope")=="record-headers") {
            recordHeaders=true;
            const auto status=source.value("status");
            if (status=="complete-within-scope") observed=true;
            else state(status);
        } else coverage(source);
        if (view.value("kind")=="elf-dependencies")
            coverage(view.value("dependencies").toObject().value("coverage").toObject());
        if (source.contains("module_parse_complete")) state(source.value("module_parse_complete"));
        if (view.contains("source_metadata_status")) state(view.value("source_metadata_status"));
        if (view.contains("source_complete")) state(view.value("source_complete"));
        const auto count=view.value("page").toObject().value("unresolved_filter_rows").toInt();
        if (count>0) { unresolved=count; partial=true; }
    }
    void apply(QJsonObject& page,const QJsonObject& request) const {
        if (!observed && !partial && !filtered) return;
        const auto query=request.value("query").toString();
        const bool limited=filtered || request.contains("declaring_types") || request.contains("type_names") ||
            (request.value("view")=="inspect_analysis_view" ? query.contains(':') : !query.isEmpty());
        const auto status=unknown || !observed ? "unknown" : partial ? "partial" : "complete";
        QJsonArray displayed;
        for (const auto& name : missing) displayed.append(declaration(name));
        QJsonObject out{{"status",status},{"filtered",limited},{"unmatched_type_names",displayed},
                        {"unresolved_filter_rows",unresolved}};
        auto summary=page.value("summary").toString();
        if (recordHeaders) {
            out["scope"]="record-headers";
            summary+=QStringLiteral(" · 仅 EVTX 记录头");
        }
        if (zipListing) {
            out["scope"]="zip-listing";
            summary+=QStringLiteral(" · 仅 ZIP 条目清单，未核实依赖完整性");
        }
        if (go) {
            out["runtime_dependencies"]="unknown";
            summary+=QStringLiteral(" · 仅 Go 构建记录，运行依赖未知");
        }
        if (limited) summary+=QStringLiteral(" · 仅筛选范围");
        if (!missing.isEmpty()) summary+=QStringLiteral(" · 未匹配类型 %1 项").arg(missing.size());
        if (unresolved) summary+=QStringLiteral(" · %1 项无法判定是否符合筛选").arg(unresolved);
        if (partial || unknown || !observed) {
            summary+=unknown || !observed ? QStringLiteral(" · 来源覆盖未知") : QStringLiteral(" · 来源覆盖不完整");
            page["truncated"]=true;
        }
        page["summary"]=summary;
        page["source_coverage"]=out;
    }
};

} // namespace ReaOfficial

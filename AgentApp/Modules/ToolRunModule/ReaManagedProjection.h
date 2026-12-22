#pragma once
#include "ReaStaticProjection.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QStringList>

namespace ReaOfficial {

// Read the official summary's typed fields only. Never flatten an evidence
// object, member list, literal, location, command, setting or diagnostic.
inline QStringList managedRows(const QString& id,const QJsonObject& result) {
    const auto summary = result.value("summary").toObject();
    const bool comparison = id=="compare_managed_members";
    if (summary.isEmpty() || (!comparison && (result.value("kind")!="summary"
        || result.value("parent_operation").toString()!=id))) return {};

    static const QRegularExpression identifier(QStringLiteral(R"(\A[A-Za-z0-9_.+-]{1,120}\z)"));
    static const QRegularExpression version(QStringLiteral(R"(\A[vV]?[0-9][0-9.]{0,31}(?:[-+][A-Za-z0-9.+-]{1,64})?\z)"));
    static const QRegularExpression goVersion(QStringLiteral(R"(\Ago[0-9]{1,3}(?:\.[0-9]{1,4}){1,2}(?:(?:beta|rc)[0-9]{1,4})?\z)"));
    static const QRegularExpression sensitive(QStringLiteral(
        R"(password|passwd|secret|credential|api[_-]?key|token|authorization|bearer|private[_-]?key|keystore|wallet|[a-z0-9+_-]{48,})"),
        QRegularExpression::CaseInsensitiveOption);
    const auto label = [](const QJsonValue& value,const QRegularExpression& allowed) {
        const auto text = value.toString();
        return text.size()<=120 && allowed.match(text).hasMatch() && !sensitive.match(text).hasMatch()
            ? text : QStringLiteral("[已省略]");
    };
    QStringList rows;
    const auto counts = [&](const QJsonObject& object,const QStringList& keys) {
        for (const auto& key : keys) {
            const int value = object.value(key).toInt(-1);
            if (value<0) return false;
            rows.append(key+"="+QString::number(value));
        }
        return true;
    };
    const auto identity = [&](const QString& title,const QJsonObject& object,const QString& key) {
        if (object.value(key).toString().isEmpty() || object.value("version").toString().isEmpty()) return false;
        rows.append(title+" "+label(object.value(key),identifier)+" · Version "+label(object.value("version"),version));
        return true;
    };
    const auto coverage = (comparison ? result : summary).value("coverage").toObject();
    const auto status = coverage.value("status").toString(coverage.value("state").toString());
    if (status=="unavailable") return {};
    if (comparison) {
        // REA owns the pairing, including non-public and ambiguous entries.
        rows.append(QStringLiteral(".NET · 基准 → 对比 · 全部已报告的方法与字段"));
        const QStringList statuses{"unchanged","changed","added","removed","unknown"};
        if (!counts(summary,statuses)) return {};
        static const QStringList dimensions{"metadata","signature","cil","opcode-shape","call-shape","call-target",
            "field-shape","field-target","exception-shape","exception-target","availability","body-coverage"};
        QMap<QString,int> observed;
        for (const auto& group : QStringList{"methods","fields"}) {
            if (!result.value(group).isArray()) return {};
            for (const auto& value : result.value(group).toArray()) {
                const auto item=value.toObject();
                const auto state=item.value("status").toString();
                if (!statuses.contains(state)) return {};
                ++observed[state];
                QStringList names,changes;
                if (group=="methods" && !item.value("dimensions").isArray()) return {};
                for (const auto& dimension : item.value("dimensions").toArray()) {
                    if (!dimensions.contains(dimension.toString())) return {};
                    changes << dimension.toString();
                }
                // An ambiguous group is one unknown comparison, not a guessed
                // pair. REA intentionally leaves both member identities null.
                const auto match=item.value("match").toObject();
                const bool unnamed=item.value("left").isNull() && item.value("right").isNull();
                if (unnamed || match.value("status")=="ambiguous") {
                    static const QStringList bases{"exact-il-signature","exact-signature",
                                                   "structural-method-shape","field-signature"};
                    const auto basis=match.value("basis").toString();
                    if (!unnamed || state!="unknown" || match.value("status")!="ambiguous" ||
                        match.value("confidence")!="unknown" || !bases.contains(basis)) return {};
                    const auto candidates=[](const QJsonArray& tokens) {
                        static const QRegularExpression token(QStringLiteral(R"(\A0x[0-9a-f]{8}\z)"));
                        for (const auto& candidate : tokens)
                            if (!token.match(candidate.toString()).hasMatch()) return qsizetype(0);
                        return tokens.size();
                    };
                    const auto left=candidates(match.value("candidate_left_tokens").toArray());
                    const auto right=candidates(match.value("candidate_right_tokens").toArray());
                    if (!left || !right) return {};
                    rows << QStringLiteral("unknown · %1 · ambiguous · %2 · 基准候选 %3 · 对比候选 %4")
                        .arg(group,basis).arg(left).arg(right);
                    continue;
                }
                if (state=="unchanged") continue;
                for (const auto& side : QStringList{"left","right"}) {
                    if (item.value(side).isNull()) continue;
                    const auto member=item.value(side).toObject();
                    if (member.isEmpty()) return {};
                    const auto name=declaration(member.value("declaring_type"))+"::"+declaration(member.value("name"));
                    if (!names.contains(name)) names << name;
                }
                if (names.isEmpty()) return {};
                const auto suffix=changes.isEmpty() ? QString{} : " · "+changes.join(", ");
                rows << state+" · "+group+" · "+names.join(QStringLiteral(" → "))+suffix;
            }
        }
        for (const auto& state : statuses)
            if (observed.value(state)!=summary.value(state).toInt()) return {};
    } else if (id=="inspect_managed_artifact" || id=="inspect_managed_members") {
        const auto metadata = summary.value("metadata").toObject();
        const auto reported = summary.value("reported_counts").toObject();
        if (metadata.value("status")!="complete" && metadata.value("status")!="partial") return {};
        if (!identity("Assembly",summary.value("assembly").toObject(),"name")) {
            const auto module = summary.value("module").toObject().value("name");
            if (module.toString().isEmpty()) return {};
            rows.append("Module "+label(module,identifier));
        }
        if (id=="inspect_managed_artifact") {
            const auto classification = summary.value("classification").toObject();
            if (classification.value("status")!="managed") return {};
            rows.append("Runtime "+label(classification.value("runtime_family"),identifier)+" · "+
                        label(classification.value("implementation"),identifier)+" · "+
                        label(classification.value("managed_architecture"),identifier));
            static const QRegularExpression framework(QStringLiteral(
                R"(\A\.(?:NETFramework|NETCoreApp|NETStandard),Version=v[0-9]{1,3}(?:\.[0-9]{1,4}){1,3}\z)"));
            const auto targets = summary.value("target_frameworks").toArray();
            for (const auto& target : targets) rows.append("TargetFramework "+label(target,framework));
            const auto tables = metadata.value("table_row_counts").toObject();
            for (const auto& key : QStringList{"TypeDef","MethodDef","Field","Property","Event","GenericParam"}) {
                if (tables.contains(key) && !counts(tables,{key})) return {};
            }
            if (!counts(reported,{"references","resources","attributes"})) return {};
        } else {
            if (!counts(reported,{"types","exported_types","fields","methods","member_refs","unresolved_definitions"}))
                return {};
        }
    } else if (id=="inventory_managed_features") {
        if (!counts(coverage,{"methods","undecoded_methods"}) ||
            !counts(summary,{"enum_count","enum_argument_group_count","enum_argument_count","guid_literal_count"}))
            return {};
    } else if (id=="inspect_nuget_nupkg") {
        if (!identity("NuGet",summary.value("identity").toObject(),"id") ||
            !counts(summary,{"dependency_group_count","dependency_count","content_count"}) ||
            !counts(coverage,{"examined_nuspec_bytes"})) return {};
    } else if (id=="inspect_vsix_package") {
        if (!identity("VSIX",summary.value("vsix_identity").toObject(),"id")) return {};
        const auto platform = summary.value("target_platform");
        if (platform.isString()) rows.append("TargetPlatform "+label(platform,identifier));
        if (!counts(summary,{"content_count","activation_event_count","contribute_key_count","command_count"}) ||
            !counts(coverage,{"examined_manifest_bytes"})) return {};
    } else if (id=="inspect_go_binary") {
        const auto build = summary.value("build_info").toObject();
        const auto module = build.value("module").toObject();
        if (build.isEmpty() || !module.value("complete").isBool()) return {};
        rows.append("Go compiler · "+label(build.value("go_version"),goVersion));
        rows.append(label(summary.value("format"),identifier)+" · "+label(summary.value("architecture"),identifier)+
                    " · "+label(summary.value("byte_order"),identifier)+" endian");
        rows.append("Build info · "+label(build.value("encoding"),identifier)+
                    (module.value("complete").toBool() ? QStringLiteral(" · 完整") : QStringLiteral(" · 部分")));
        if (!counts(module.value("available_counts").toObject(),{"dependencies","settings","unparsed_lines"}))
            return {};
    } else return {};
    if (!status.isEmpty()) rows.append("Coverage "+label(status,identifier));
    return rows;
}

} // namespace ReaOfficial

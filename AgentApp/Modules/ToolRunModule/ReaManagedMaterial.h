#pragma once

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRegularExpression>
#include <QStringList>

namespace ReaOfficial::Material {
inline constexpr int MaxBytes=4*1024*1024;

inline bool validId(const QString& id) {
    static const QRegularExpression pattern(QStringLiteral(R"(\Aev_[0-9a-f]{64}\z)"));
    return pattern.match(id).hasMatch();
}

// Only inline material can cross this boundary. REA owns schema validation,
// Evidence authentication and all declaration and exact-build matching.
inline QJsonObject parse(const QString& id,QByteArrayView bytes) {
    if (bytes.isEmpty() || bytes.size()>MaxBytes || !bytes.isValidUtf8()) return {};
    const auto object=QJsonDocument::fromJson(QByteArray::fromRawData(bytes.data(),bytes.size())).object();
    if (id=="verify_managed_native_boundaries") {
        const auto observations=object.value("native_observations").toArray();
        if (object.size()!=1 || observations.isEmpty()) return {};
        for (const auto& value : observations) {
            const auto entry=value.toObject();
            // A summary may resolve against the server's retained records.
            if (entry.contains("kind") || entry.value("evidence_format").toInt()!=2 ||
                !validId(entry.value("evidence_id").toString()) || entry.value("operation")=="inspect_analysis_view" ||
                entry.value("operation").toString().isEmpty() || !entry.contains("normalized_result")) return {};
        }
    } else if (id=="import_managed_reconstruction") {
        if (!object.value("decompiler").isObject() || object.value("methods").toArray().isEmpty() ||
            object.size()!=(object.contains("notes") ? 3 : 2)) return {};
    } else return {};
    return object;
}

struct Report {
    QStringList rows;
    QString conclusion;
    bool partial=false;

    bool counts(const QJsonObject& source,const QStringList& keys) {
        for (const auto& key : keys) {
            const int n=source.value(key).toInt(-1);
            if (n<0) return false;
            rows << key+"="+QString::number(n);
        }
        return true;
    }
};

inline Report verification(const QJsonObject& evidence,const QJsonObject& input,const QString& parent,
                           const QString& sha) {
    const auto params=evidence.value("parameters").toObject();
    const auto result=evidence.value("normalized_result").toObject();
    const auto source=result.value("managed_boundary").toObject();
    const auto native=result.value("native_observations").toObject();
    const auto summary=result.value("summary").toObject();
    const auto coverage=result.value("coverage").toObject().value("status").toString();
    QJsonArray ids,links{parent};
    for (const auto& value : input.value("native_observations").toArray()) {
        const auto id=value.toObject().value("evidence_id");
        ids.append(id);
        links.append(id);
    }
    // The derived verification has an unknown subject. Its authenticated
    // boundary and ordered links identify the actual two inputs.
    if (params.value("managed_boundaries_evidence_id")!=parent || params.value("native_evidence_ids")!=ids ||
        source.value("evidence_id")!=parent || source.value("artifact_sha256")!=sha ||
        evidence.value("evidence_links")!=links || result.value("evidence_links")!=links ||
        (coverage!="complete-within-inputs" && coverage!="partial" && coverage!="unknown")) return {};
    Report out;
    out.rows << "coverage="+coverage;
    if (!out.counts(native,{"total","accepted","unsupported","symbols"}) ||
        !out.counts(source,{"pinvoke_imports_total","native_implementations_total"}) ||
        !out.counts(summary,{"verified","inferred","unresolved","contradicted","native_body_unresolved"})) return {};
    const int accepted=native.value("accepted").toInt(),unsupported=native.value("unsupported").toInt();
    const int verified=summary.value("verified").toInt();
    const auto declarations=source.value("pinvoke_imports_total").toInteger();
    if (native.value("total").toInteger()!=ids.size() || qint64(accepted)+unsupported!=ids.size() ||
        (!accepted && verified) || declarations!=result.value("pinvoke_imports").toArray().size() ||
        qint64(verified)+summary.value("inferred").toInt()+summary.value("unresolved").toInt()+
            summary.value("contradicted").toInt()!=declarations) return {};
    // The ordinal is in the official declaration list. Do not project names,
    // native candidates, tokens, paths or provider explanations from material.
    static const QMap<QString,QStringList> bases{
        {"verified",{"exact-export-name","exact-function-name"}},
        {"inferred",{"decorated-name-candidate"}},
        {"unresolved",{"no-native-candidate","unsupported-native-evidence","module-identity-unknown"}},
        {"contradicted",{"module-mismatch"}}};
    QMap<QString,int> observed;
    int index=0;
    for (const auto& value : result.value("pinvoke_imports").toArray()) {
        ++index;
        const auto item=value.toObject();
        const auto state=item.value("status").toString(),basis=item.value("basis").toString();
        if (!bases.value(state).contains(basis) || !item.value("candidates").isArray()) return {};
        ++observed[state];
        if (state!="verified")
            out.rows << QStringLiteral("P/Invoke #%1 · %2 · %3 · candidates=%4")
                .arg(index).arg(state,basis).arg(item.value("candidates").toArray().size());
    }
    for (auto it=bases.cbegin();it!=bases.cend();++it)
        if (observed.value(it.key())!=summary.value(it.key()).toInt()) return {};
    out.partial=coverage!="complete-within-inputs";
    if (!out.partial && (unsupported || source.value("coverage_state")!="complete")) return {};
    out.conclusion=QStringLiteral("coverage=%1 · ").arg(coverage);
    if (!accepted) out.conclusion+=QStringLiteral("所给原生证据均不受支持，未核实");
    else if (!declarations) out.conclusion+=QStringLiteral("未取得可核对的声明，未核实");
    else if (!verified) out.conclusion+=QStringLiteral("所给资料未核实任何声明");
    else out.conclusion+=QStringLiteral("仅按所给资料核实 %1/%2 项声明").arg(verified).arg(declarations);
    if (accepted && unsupported) out.conclusion+=QStringLiteral(" · %1 份证据不受支持").arg(unsupported);
    if (summary.value("contradicted").toInt()) out.conclusion+=QStringLiteral(" · 存在冲突");
    if (summary.value("native_body_unresolved").toInt()) out.conclusion+=QStringLiteral(" · 存在未核实的原生实现");
    return out;
}

inline Report reconstruction(const QJsonObject& evidence,const QJsonObject& input,const QString& parent,
                             const QString& sha) {
    const auto params=evidence.value("parameters").toObject();
    const auto result=evidence.value("normalized_result").toObject();
    const auto source=result.value("static_observation").toObject();
    const auto summary=result.value("summary").toObject();
    const auto identity=evidence.value("subject").toObject().value("identity").toObject();
    const auto methods=input.value("methods").toArray(),locks=params.value("method_locks").toArray();
    const auto imported=result.value("methods").toArray();
    const QJsonArray links{parent};
    if (params.value("static_members_evidence_id")!=parent || source.value("evidence_id")!=parent ||
        evidence.value("evidence_links")!=links || result.value("evidence_links")!=links ||
        identity.value("kind")!="file" || identity.value("sha256")!=sha || source.value("artifact_sha256")!=sha ||
        result.value("phase")!="reconstruction-import" || result.value("executed")!=false ||
        methods.size()!=locks.size() || imported.size()!=methods.size() ||
        summary.value("imported_methods").toInteger()!=methods.size()) return {};
    qint64 bytes=0;
    for (qsizetype i=0;i<methods.size();++i) {
        const auto request=methods.at(i).toObject(),lock=locks.at(i).toObject(),record=imported.at(i).toObject();
        for (const auto key : {"token","signature_sha256","normalized_il_sha256"}) {
            if (!lock.value(key).isString() || lock.value(key)!=request.value(key) ||
                lock.value(key)!=record.value(key)) return {};
        }
        const auto flags=record.value("validation").toObject();
        const auto supplied=request.value("reconstruction").toObject(),returned=record.value("reconstruction").toObject();
        const auto text=supplied.value("text").toString().toUtf8();
        if (flags.value("matched_static_member")!=true || flags.value("exact_build_required")!=true ||
            flags.value("canonical_observation")!=false || flags.value("confidence_floor")!="inference" ||
            returned.value("kind")!=supplied.value("kind") || returned.value("language")!=supplied.value("language") ||
            returned.value("text_sha256")!=QString::fromLatin1(QCryptographicHash::hash(text,QCryptographicHash::Sha256).toHex()))
            return {};
        bytes+=text.size();
    }
    Report out;
    if (summary.value("total_text_bytes").toInteger()!=bytes ||
        !out.counts(summary,{"imported_methods","decompiled_csharp_methods","decompiled_il_methods",
                             "pseudocode_methods","total_text_bytes"})) return {};
    out.partial=source.value("metadata_status")!="complete";
    out.conclusion=QStringLiteral("已导入 %1 项同版方法记录 · 重建仅为推断，未编译或执行").arg(methods.size());
    return out;
}
} // namespace ReaOfficial::Material

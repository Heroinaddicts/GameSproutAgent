#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace ReaOfficial {

// Project specific fields of normalized_result. Never stringify an observation,
// resource body, source path, signature, diagnostic, or arbitrary object.
inline QStringList coreRows(const QString& id, const QJsonObject& result) {
    const auto name = [](const QJsonValue& value,bool nativeLabel=false) {
        static const QRegularExpression identifier(QStringLiteral(R"(\A[A-Za-z0-9_][A-Za-z0-9_.+-]{0,63}\z)"));
        // Only a declaration's name may use decorated PE labels or Unicode.
        // No path, token, control, payload or escaped representation.
        static const QRegularExpression label(QStringLiteral(
            R"(\A[\p{L}\p{N}_?@$][\p{L}\p{M}\p{N}_.+?@$ -]{0,159}\z)"));
        static const QRegularExpression privateName(QStringLiteral(
            R"((?:\A(?:id_rsa|id_ed25519|id_ecdsa)(?:\.|\z)|\.(?:pem|key|pfx|p12|jks|kdbx|ppk)\z|private.key))"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression sensitive(QStringLiteral(
            R"(password|passwd|secret|credential|api[_-]?key|token|authorization|bearer|private[_-]?key|keystore|wallet|[a-z0-9+_-]{48,})"),
            QRegularExpression::CaseInsensitiveOption);
        const auto text = value.toString();
        const bool valid=nativeLabel ? text.size()<=160 && label.match(text).hasMatch() && !privateName.match(text).hasMatch()
                                     : text.size()<=64 && identifier.match(text).hasMatch();
        return valid && !sensitive.match(text).hasMatch()
            ? text : QStringLiteral("[已省略]");
    };
    const auto size = [](const QJsonValue& value) -> qsizetype {
        return value.isArray() ? value.toArray().size() : -1;
    };
    const auto summary = result.value("summary").toObject();
    QStringList rows;
    if (id=="inspect_artifact") {
        const auto format = result.value("subject").toObject().value("root_format");
        const auto steps = size(result.value("substeps")), observations = size(result.value("observations"));
        if (format.toString().isEmpty() || steps<0 || observations<0) return {};
        rows << QStringLiteral("文件格式 %1").arg(name(format).toUpper())
             << QStringLiteral("分析步骤 %1 · 观察项 %2").arg(steps).arg(observations);
        const auto coverage = result.value("coverage").toObject();
        const auto status = coverage.value("status");
        if (status=="complete-within-substeps") rows << QStringLiteral("已完成所选步骤");
        if (status=="partial") rows << QStringLiteral("仅完成部分检查");
        if (status=="truncated") rows << QStringLiteral("检查结果已截断");
        const auto omitted = coverage.value("observations_omitted").toInt();
        if (omitted>0) rows << QStringLiteral("未显示的观察项 %1").arg(omitted);
    } else if (id=="compare_artifacts") {
        for (const auto& key : QStringList{"unchanged","changed","added","removed","unknown"})
            if (summary.value(key).toInt(-1)<0) return {};
        rows << QStringLiteral("未变 %1 · 变更 %2 · 新增 %3 · 移除 %4 · 未确定 %5")
                   .arg(summary.value("unchanged").toInt()).arg(summary.value("changed").toInt())
                   .arg(summary.value("added").toInt()).arg(summary.value("removed").toInt())
                   .arg(summary.value("unknown").toInt());
        const auto conflicts = summary.value("contradiction").toInt();
        if (conflicts>0) rows << QStringLiteral("存在冲突 %1").arg(conflicts);
    } else if (id=="inspect_pe_imports") {
        for (const auto& key : QStringList{"imports","delay_imports"}) {
            if (!result.value(key).isArray()) return {};
            const auto libraries = result.value(key).toArray();
            const auto title = key=="imports" ? QStringLiteral("导入") : QStringLiteral("延迟导入");
            rows << QStringLiteral("%1库 %2").arg(title).arg(libraries.size());
            for (const auto& library : libraries) {
                const auto item = library.toObject();
                if (!item.value("functions").isArray()) return {};
                const auto dll = name(item.value("name"),true);
                const auto functions = item.value("functions").toArray();
                rows << QStringLiteral("%1 · %2 · 函数 %3").arg(title,dll).arg(functions.size());
                for (const auto& function : functions) {
                    const auto symbol = function.toObject().value("name");
                    const auto ordinal=function.toObject().value("ordinal").toInteger(-1);
                    if (symbol.isString()) rows << dll+"!"+name(symbol,true);
                    else if (ordinal>=0) rows << dll+"!#"+QString::number(ordinal);
                }
            }
        }
    } else if (id=="inspect_native_exports") {
        if (!result.value("exports").isArray()) return {};
        const auto symbols = result.value("exports").toArray();
        rows << QStringLiteral("导出项 %1").arg(symbols.size());
        for (const auto& symbol : symbols) {
            const auto value = symbol.toObject().value("name");
            const auto ordinal=symbol.toObject().value("ordinal").toInteger(-1);
            if (value.isString()) rows << QStringLiteral("导出 ")+name(value,true);
            else if (ordinal>=0) rows << QStringLiteral("导出 #")+QString::number(ordinal);
        }
    } else if (id=="inspect_pe_resources") {
        if (!result.value("resources").isArray()) return {};
        const auto resources = result.value("resources").toArray();
        const auto key = [&](const QJsonValue& value) {
            const auto field = value.toObject();
            const auto number = field.value("id").toInt(-1);
            if (field.value("kind")=="id" && number>=0) return QStringLiteral("#%1").arg(number);
            return name(field.value("name"),true);
        };
        rows << QStringLiteral("PE 资源项 %1").arg(resources.size());
        for (const auto& resource : resources) {
            const auto item = resource.toObject();
            auto row = QStringLiteral("类型 %1 · 名称 %2 · 语言 %3")
                           .arg(key(item.value("type")),key(item.value("name")),key(item.value("language")));
            const auto location = item.value("payload").toObject().value("location").toObject();
            const auto bytes = location.value("bytes").toInteger(-1);
            if (bytes>=0) row += QStringLiteral(" · %1 字节").arg(bytes);
            rows << row;
        }
    } else if (id=="inspect_pe_certificates") {
        const auto count = size(result.value("entries"));
        if (count<0) return {};
        rows << QStringLiteral("PE 证书条目 %1 · 未验证签名可信性").arg(count);
    } else if (id=="inspect_elf_notes") {
        if (!result.value("entries").isArray()) return {};
        const auto entries = result.value("entries").toArray();
        rows << QStringLiteral("ELF 注记 %1").arg(entries.size());
        static const QRegularExpression buildId(QStringLiteral(R"(\A(?:[0-9a-fA-F]{2}){1,32}\z)"));
        for (const auto& entry : entries) {
            const auto note = entry.toObject();
            if (note.value("owner")!="GNU" || note.value("type_name")!="gnu_build_id") continue;
            const auto hex = note.value("descriptor").toObject().value("hex").toString();
            if (buildId.match(hex).hasMatch()) rows << "GNU Build ID "+hex;
        }
    } else if (id=="inspect_elf_dependencies") {
        const auto libraries = size(result.value("needed"));
        const auto requirements = result.value("version_requirements").toObject();
        const auto versions = size(requirements.value("files"));
        const auto imports = size(result.value("imports"));
        if (libraries<0 || versions<0 || imports<0) return {};
        rows << name(result.value("format")).toUpper()+QStringLiteral(" · 架构 ")+name(result.value("architecture"))
             << QStringLiteral("依赖库 %1 · 有版本要求的文件 %2 · 导入项 %3").arg(libraries).arg(versions).arg(imports);
        if (requirements.value("status")=="unreadable") rows << QStringLiteral("未能完整读取版本要求");
        for (const auto& field : QStringList{"needed","imports"}) {
            for (const auto& value : result.value(field).toArray()) {
                const auto symbol=value.toObject().value("name");
                if (symbol.isString()) rows << field+"="+name(symbol,true);
            }
        }
    } else if (id=="inspect_dwarf_units") {
        const auto units = result.value("total_units").toInt(-1);
        const auto sections = size(result.value("sections"));
        if (units<0 || sections<0) return {};
        rows << QStringLiteral("DWARF 编译单元 %1 · 调试节 %2").arg(units).arg(sections);
    } else if (id=="inspect_rust_binary") {
        // Metadata may be absent even on a valid Rust build.
        if (!result.contains("auditable_metadata") || !result.contains("rustc_commit")) return {};
        rows << (result.value("auditable_metadata").isNull() ? QStringLiteral("未报告 Rust 依赖元数据")
                                                           : QStringLiteral("已报告 Rust 依赖元数据"))
             << (result.value("rustc_commit").isNull() ? QStringLiteral("未报告 rustc 提交标识")
                                                      : QStringLiteral("已报告 rustc 提交标识"));
    } else if (id=="inspect_api_contract") {
        const auto version = summary.value("openapi").toString();
        const auto counts = summary.value("summary").toObject();
        const auto slotsCount = counts.value("operation_slots").toInt(-1);
        const auto declared = counts.value("declared").toInt(-1);
        static const QRegularExpression number(QStringLiteral(R"(\A[0-9]{1,3}(?:\.[0-9]{1,3}){1,2}\z)"));
        if (!number.match(version).hasMatch() || slotsCount<0 || declared<0) return {};
        rows << QStringLiteral("OpenAPI %1 · %2").arg(version,name(summary.value("format")))
             << QStringLiteral("操作位置 %1 · 已声明 %2").arg(slotsCount).arg(declared);
    } else if (id=="inspect_apk_signature") {
        const auto schemes = summary.value("schemes").toObject();
        for (const auto& key : QStringList{"v1","v2","v3","v3.1"}) {
            const auto scheme = schemes.value(key).toObject();
            if (!scheme.value("present").isBool()) continue;
            auto row = QStringLiteral("APK %1 · ").arg(key) + (scheme.value("present").toBool()
                ? QStringLiteral("存在签名记录") : QStringLiteral("未发现签名记录"));
            const auto signers = scheme.value("signers");
            const auto count = signers.isArray() ? size(signers) : signers.toInt(-1);
            if (count>=0) row += QStringLiteral(" · 签署者 %1").arg(count);
            rows << row;
        }
    } else if (id=="inspect_python_pyc") {
        const auto header = result.value("header").toObject();
        const auto version = header.value("python_version").toString();
        const auto magic = header.value("magic").toInt(-1), flags = header.value("flags").toInt(-1);
        const auto objects = size(result.value("code_objects"));
        static const QRegularExpression number(QStringLiteral(R"(\A[0-9]{1,2}\.[0-9]{1,2}\z)"));
        if (!number.match(version).hasMatch() || magic<0 || flags<0 || objects<0) return {};
        rows << QStringLiteral("Python %1 · 布局 %2 · 代码对象 %3")
                    .arg(version,name(header.value("code_layout"))).arg(objects)
             << QStringLiteral("PYC 魔数 %1 · 标志 %2").arg(magic).arg(flags);
    } else if (id=="inspect_baml") {
        const auto counts = result.value("record_counts").toObject();
        const auto start = counts.value("DocumentStart").toInt(-1), end = counts.value("DocumentEnd").toInt(-1);
        const auto elements = size(result.value("elements")), assemblies = size(result.value("assemblies"));
        if (start<0 || end<0 || elements<0 || assemblies<0) return {};
        rows << QStringLiteral("BAML · DocumentStart %1 · DocumentEnd %2").arg(start).arg(end)
             << QStringLiteral("元素 %1 · 程序集 %2").arg(elements).arg(assemblies);
    } else if (id=="inspect_erlang_beam") {
        const auto chunks = size(result.value("chunks"));
        if (chunks<0) return {};
        const auto table = [&](const QJsonValue& value) {
            return value.isArray() ? QString::number(size(value)) : QStringLiteral("未提供");
        };
        rows << QStringLiteral("BEAM 模块 %1 · 区块 %2").arg(name(result.value("module"))).arg(chunks)
             << QStringLiteral("原子 %1 · 导出项 %2 · 导入项 %3")
                   .arg(table(result.value("atoms")),table(result.value("exports")),table(result.value("imports")));
    }
    return rows;
}

} // namespace ReaOfficial

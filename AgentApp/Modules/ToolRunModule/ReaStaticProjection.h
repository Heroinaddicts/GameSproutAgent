#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace ReaOfficial {
// Only bounded metadata tokens are displayed. In particular the object holding
// a token may also carry user strings, paths, URLs or command-line arguments.
inline QString declaration(const QJsonValue& value) {
    static const QRegularExpression token(QStringLiteral(
        R"(\A[\p{L}\p{M}\p{N}_.+<>, !&*\[\]$@:\x60-]{1,160}\z)"));
    static const QRegularExpression sensitive(QStringLiteral(
        R"(password|passwd|secret|credential|api[_-]?key|authorization|bearer|private[_-]?key|keystore|wallet|token|[a-z0-9+_-]{48,})"),
        QRegularExpression::CaseInsensitiveOption);
    const auto name=value.toString();
    if (name.isEmpty()) return QStringLiteral("?");
    return name.size()<=160 && token.match(name).hasMatch() && !sensitive.match(name).hasMatch()
        ? name : QStringLiteral("[已省略]");
}

inline QStringList staticRows(const QString& id,const QJsonObject& data,int inputBytes) {
    QStringList rows;
    const auto summary=data.value("summary").toObject();
    const auto coverage=data.value("coverage").toObject();
    const auto format=data.value("format").toString();
    const auto number=[&](const QJsonObject& object,const QStringList& keys) {
        for (const auto& key : keys) {
            const auto v=object.value(key).toInteger(-1);
            if (v<0) return false;
            rows << key+"="+QString::number(v);
        }
        return true;
    };
    if (id=="inspect_pe_load_config" || id=="inspect_pe_overlay" || id=="inspect_pe_unwind_ranges") {
        if (format!="pe32" && format!="pe32-plus") return {};
        rows << "PE "+format;
        if (id=="inspect_pe_load_config") {
            if (!number(data,{"bits","examined_callbacks"})) return {};
            for (const auto& key : QStringList{"load_config","tls"}) {
                const auto field=data.value(key);
                if (!field.isNull() && !field.isObject()) return {};
                rows << key+(field.isNull() ? QStringLiteral(" · 未报告") : QStringLiteral(" · 有声明"));
            }
        } else if (id=="inspect_pe_overlay") {
            if (!number(data,{"file_size","image_end"}) || !data.value("present").isBool() ||
                !data.value("ranges").isArray()) return {};
            rows << QStringLiteral("附加数据区 %1").arg(data.value("ranges").toArray().size());
        } else if (!number(coverage,{"total_entries","primary_entries","chained_entries"})) return {};
    } else if (id=="identify_flutter_build" || id=="inspect_dart_aot") {
        const bool dart=id=="inspect_dart_aot";
        const auto report=dart ? summary : data;
        const auto state=report.value("coverage").toString();
        if (report.value("target").toObject().value("bytes").toInt(-1)!=inputBytes ||
            (state!="complete" && state!="partial")) return {};
        if (dart) {
            const auto library=report.value("libapp").toObject();
            const auto candidates=library.value("snapshot_hash_candidates");
            const auto sections=library.value("sections");
            const auto sources=library.value("snapshot_hash_sources").toInt(-1);
            if (!candidates.isArray() || !sections.isArray() || sections.toArray().isEmpty() ||
                sources<candidates.toArray().size()) return {};
            rows << QStringLiteral("Dart AOT · 单个 ABI · coverage=")+state
                 << QStringLiteral("sections=%1").arg(sections.toArray().size())
                 << QStringLiteral("version_candidates=%1").arg(candidates.toArray().size())
                 << QStringLiteral("快照版本标识来源数 %1 · 未映射 SDK 版本").arg(sources);
        } else {
            const auto abis=report.value("abis").toArray();
            if (!report.value("flutter_detected").toBool() || abis.isEmpty() || abis.size()>16) return {};
            // A release label can include a builder, path or platform. Project
            // just the numeric VM version, never a library or ABI name.
            static const QRegularExpression version(QStringLiteral(
                R"(\A(?:Dart VM version:\s*)?([0-9]{1,5}\.[0-9]{1,5}\.[0-9]{1,5})(?:$|[\s+-]))"));
            int valid=0;
            for (const auto& entry : abis) {
                const auto app=entry.toObject().value("libapp").toObject();
                if (app.value("present").toBool() && app.value("elf_header_valid").toBool()) ++valid;
                const auto engine=entry.toObject().value("libflutter").toObject();
                if (!engine.value("present").toBool()) continue;
                const auto match=version.match(engine.value("dart_version").toString());
                if (match.hasMatch()) rows << "Dart VM "+match.captured(1);
            }
            if (!valid) return {};
            rows.removeDuplicates();
            rows.prepend(QStringLiteral("Flutter · abi_count=%1 · 有效应用 ELF 头 %2 · coverage=%3")
                         .arg(abis.size()).arg(valid).arg(state));
        }
    } else if (id=="inspect_kernel_module") {
        if ((format!="elf32" && format!="elf64") || data.value("type").toInt()!=1 ||
            data.value("applicability")!="applicable") return {};
        rows << QStringLiteral("ELF 内核模块声明 · 仅静态统计");
        for (const auto& key : QStringList{"modinfo","versions"}) {
            const auto entries=data.value(key).toObject().value("entries");
            if (!entries.isArray()) return {};
            rows << key+"="+QString::number(entries.toArray().size());
        }
    } else if (id=="inspect_kernel_build_config") {
        const auto banner=data.value("banner").toObject();
        const auto version=banner.value("version").toString();
        static const QRegularExpression release(QStringLiteral(R"(\A[0-9]+(?:\.[0-9]+){1,3})"));
        const auto match=release.match(version);
        if (banner.value("status")!="present" || !match.hasMatch() || match.capturedLength()>32) return {};
        rows << QStringLiteral("Linux ")+match.captured();
    } else if (id=="inspect_binary_hardening") {
        const auto images=data.value("images").toArray();
        if (images.isEmpty()) return {};
        rows << QStringLiteral("构建保护声明 · 仅文件声明，不评估安全性");
        for (const auto& v : images) {
            const auto image=v.toObject();
            if (!image.value("rows").isArray() || !image.value("format").isString()) return {};
            rows << QStringLiteral("%1 · %2 · 声明 %3 项").arg(declaration(image.value("format")),
                declaration(image.value("architecture"))).arg(image.value("rows").toArray().size());
        }
    } else if (id=="inspect_native_initializers") {
        if ((format!="elf" && format!="macho") || data.value("status")!="parsed" || !number(coverage,{"total_entries"}))
            return {};
        rows.prepend(QStringLiteral("初始化表 · ")+format);
    } else if (id=="identify_native_toolchain") {
        const auto verdict=data.value("verdict").toObject();
        if (!verdict.value("status").isString() || !data.value("candidates").isArray()) return {};
        rows << QStringLiteral("工具链 · ")+declaration(verdict.value("status"))
             << QStringLiteral("候选 %1").arg(data.value("candidates").toArray().size());
        if (verdict.value("language").isString()) rows << declaration(verdict.value("language"));
    } else if (id=="inspect_firmware_architecture_candidates") {
        // Only report declarations in validated ELF headers. Multiple embedded
        // images can disagree and do not establish the enclosing target's CPU.
        const auto census=data.value("elf_census").toObject();
        const auto tallies=census.value("tallies").toArray();
        const int valid=census.value("total_valid_headers").toInt(-1);
        const int omitted=census.value("omitted_tallies").toInt(-1);
        const int examined=coverage.value("examined_bytes").toInt(-1);
        const auto status=coverage.value("status").toString();
        if (!census.value("tallies").isArray() || valid<0 || omitted<0 ||
            census.value("distinct_buckets").toInt(-1)!=tallies.size()+omitted ||
            coverage.value("total_bytes").toInt(-1)!=inputBytes || examined<0 || examined>inputBytes ||
            (status=="complete" ? examined!=inputBytes : status!="partial" && status!="unknown")) return {};
        rows << QStringLiteral("ELF · total_valid_headers=%1 · coverage=%2 · %3/%4 字节")
            .arg(valid).arg(status).arg(examined).arg(inputBytes);
        static const QStringList families{"x86","x86_64","arm","arm64","mips","mips64","powerpc","riscv",
            "xtensa","m68k","6502","sh","sparc","sparc64","microblaze","nios2","arc","avr32","hexagon","other"};
        qint64 counted=0;
        for (const auto& value : tallies) {
            const auto tally=value.toObject();
            const auto family=tally.value("cpu_family").toString();
            const int bits=tally.value("elf_class").toInt(),count=tally.value("count").toInt();
            const auto order=tally.value("byte_order").toString();
            if (!families.contains(family) || (bits!=32 && bits!=64) ||
                (order!="little" && order!="big") || count<1) return {};
            counted+=count;
            rows << QStringLiteral("cpu_family=%1 · elf_class=%2 · byte_order=%3 · count=%4")
                .arg(family).arg(bits).arg(order).arg(count);
        }
        if (counted+omitted>valid || (!omitted && counted!=valid)) return {};
        if (omitted) rows << QStringLiteral("未列出的分组 %1").arg(omitted);
    } else if (id=="inspect_elf_unwind_ranges") {
        if ((format!="elf32" && format!="elf64") || !number(coverage,{"total_ranges","total_cies"})) return {};
        rows.prepend("ELF "+format);
    } else if (id=="inspect_macho_function_starts") {
        if (format!="macho" || !number(coverage,{"total_starts","total_data_in_code"})) return {};
        rows.prepend(QStringLiteral("Mach-O 函数表"));
    } else if (id=="inspect_windows_shortcut") {
        if (data.value("header").toObject().value("header_size").toInt()!=76 ||
            !number(coverage,{"examined_id_list_items","examined_extra_data_blocks"})) return {};
        rows.prepend(QStringLiteral("Windows Shell Link · 文件头 76 字节"));
    } else if (id=="inspect_electron_fuses") {
        const auto slices=data.value("slices").toArray();
        if (slices.isEmpty()) return {};
        rows << QStringLiteral("Electron · 架构切片 %1").arg(slices.size());
        for (const auto& slice : slices) {
            const auto item=slice.toObject();
            const auto declarations=item.value("sentinels").toArray();
            if (item.value("sentinel_count").toInt(-1)!=declarations.size()) return {};
            qsizetype count=0;
            for (const auto& record : declarations) {
                const auto flags=record.toObject().value("fuses");
                if (!flags.isArray()) return {};
                count+=flags.toArray().size();
            }
            rows << QStringLiteral("%1 · 配置声明 %2 项").arg(declaration(item.value("architecture"))).arg(count);
        }
    } else if (data.value("kind")=="summary" && data.value("parent_operation")==id) {
        if (id=="inspect_byte_entropy") {
            const auto entropy=summary.value("file_entropy").toDouble(-1);
            if (entropy<0 || entropy>8 || !number(summary,{"block_size","block_count"})) return {};
            rows.prepend(QStringLiteral("字节熵 %1 bit/byte").arg(entropy,0,'f',4));
        } else if (id=="inspect_evtx_archive") {
            const auto version=summary.value("file_version").toObject();
            const int major=version.value("major").toInt(-1),minor=version.value("minor").toInt(-1);
            if (major<0 || minor<0 || !number(summary.value("summary").toObject(),{"chunks","events","diagnostics"})) return {};
            rows.prepend(QStringLiteral("EVTX %1.%2 · 仅记录头统计").arg(major).arg(minor));
        } else if (id=="inspect_playwright_trace") {
            if (summary.value("kind")!="playwright-trace" ||
                !number(summary.value("summary").toObject(),{"events","action_before","action_after","console","network","screenshots"}))
                return {};
            rows.prepend(QStringLiteral("Playwright · 离线事件计数，不能证明录制完整"));
        }
    }
    return rows;
}
} // namespace ReaOfficial

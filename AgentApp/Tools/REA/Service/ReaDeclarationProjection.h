#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

namespace ReaOfficial {

// Only counts, fixed format names and coverage leave this projection. The
// native boundary operation has no summary mode and returns full declarations.
inline QStringList declarationRows(const QString& id,const QJsonObject& result) {
    const auto summary = result.value("summary").toObject();
    if (summary.isEmpty()) return {};
    QStringList rows;
    QString coverage;
    if (id=="inspect_managed_native_boundaries") {
        coverage = result.value("coverage").toObject().value("state").toString();
        if (coverage!="complete" && coverage!="partial") return {};
        const auto refs = summary.value("module_ref_count").toInt(-1);
        const auto imports = summary.value("pinvoke_import_count").toInt(-1);
        const auto implementations = summary.value("native_implementation_count").toInt(-1);
        if (refs<0 || imports<0 || implementations<0) return {};
        rows << QStringLiteral(".NET · 模块引用 %1 · P/Invoke 声明 %2 · 原生或运行时声明 %3")
                    .arg(refs).arg(imports).arg(implementations);
    } else {
        const bool protobuf = id=="recover_protobuf_descriptors";
        if ((!protobuf && id!="inspect_uniffi_library") || result.value("kind")!="summary"
            || result.value("parent_operation").toString()!=id) return {};
        const auto report = summary.value("coverage").toObject();
        coverage = report.value("status").toString();
        const auto total = summary.value(protobuf ? "file_count" : "namespace_count").toInt(-1);
        const auto list = summary.value(protobuf ? "files" : "namespaces");
        if (total<0 || !list.isArray()) return {};
        const auto entries = list.toArray();
        // REA 7.1.0 summarizes at most 32 entries. Keep the full count
        // separate so a partial listing cannot be mistaken for the total.
        if (entries.size()>32 || entries.size()>total) return {};
        if (protobuf) {
            const auto missing = summary.value("missing_dependency_count").toInt(-1);
            const auto rejected = summary.value("rejected_count").toInt(-1);
            if (missing<0 || rejected<0) return {};
            rows << QStringLiteral(".NET Protobuf · 描述符文件 %1 · 缺失依赖 %2 · 未采纳 %3")
                        .arg(total).arg(missing).arg(rejected);
        } else {
            const auto format = summary.value("format").toString();
            const auto exports = report.value("exports").toInt(-1);
            const auto bindings = report.value("uniffi_exports").toInt(-1);
            if ((format!="pe" && format!="elf") || bindings<0 || exports<bindings) return {};
            rows << QStringLiteral("%1 · 导出 %2 · UniFFI 导出 %3 · 命名空间 %4")
                        .arg(format.toUpper()).arg(exports).arg(bindings).arg(total);
        }
        if (entries.size()<total)
            rows << QStringLiteral("官方摘要仅列出 %1 / %2 项").arg(entries.size()).arg(total);
        int index = 0;
        for (const auto& entry : entries) {
            const auto record = entry.toObject();
            const auto methods = record.value("method_count").toInt(-1);
            if (methods<0) return {};
            ++index;
            if (protobuf) {
                const auto messages = record.value("message_count").toInt(-1);
                const auto services = record.value("service_count").toInt(-1);
                const auto source = record.value("source").toString();
                if (messages<0 || services<0 || (source!="assembly" && source!="well-known")) return {};
                rows << QStringLiteral("文件 %1 · %2 · 顶层消息 %3 · 服务 %4 · RPC 方法 %5").arg(index)
                            .arg(source=="assembly" ? QStringLiteral("程序集") : QStringLiteral("标准定义"))
                            .arg(messages).arg(services).arg(methods);
            } else {
                const auto functions = record.value("function_count").toInt(-1);
                const auto objects = record.value("object_count").toInt(-1);
                const auto constructors = record.value("constructor_count").toInt(-1);
                const auto callbacks = record.value("callback_interface_count").toInt(-1);
                if (functions<0 || objects<0 || constructors<0 || callbacks<0) return {};
                rows << QStringLiteral("命名空间 %1 · 函数 %2 · 对象 %3 · 构造函数 %4 · 方法 %5 · 回调接口 %6")
                            .arg(index).arg(functions).arg(objects).arg(constructors).arg(methods).arg(callbacks);
            }
        }
    }
    if (coverage=="partial") rows << QStringLiteral("分析覆盖范围不完整");
    else if (coverage=="unknown") rows << QStringLiteral("分析覆盖范围未知");
    else if (coverage!="complete") return {};
    return rows;
}

} // namespace ReaOfficial

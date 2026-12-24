#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace ReaOfficial {

// Only project declared metadata fields. Never stringify an evidence object,
// sample values, tensor names, package properties, or parser diagnostics.
inline QStringList metadataRows(const QString& id, const QJsonObject& result) {
    if (id == "inspect_elf_debug_link") {
        const auto format = result.value("format").toString();
        const auto build = result.value("build_id").toObject().value("status").toString();
        static const QStringList buildStates{"observed", "absent", "unknown", "conflict"};
        static const QStringList sectionStates{"present", "absent", "unknown", "malformed", "unsupported"};
        if ((format != "elf32" && format != "elf64") || !buildStates.contains(build)
                || !result.value("candidate").isNull() || !result.value("verification").isNull())
            return {};
        QStringList rows{QStringLiteral("format=%1 build_id=%2").arg(format, build)};
        for (const auto& key : QStringList{"debuglink", "debugaltlink", "debugdata"}) {
            const auto section = result.value(key).toObject();
            const auto status = section.value("status").toString();
            if (!sectionStates.contains(status))
                return {};
            auto row = key + "=" + status;
            const auto bytes = section.value("location").toObject().value("bytes").toInt(-1);
            if (bytes >= 0)
                row += QStringLiteral(" bytes=%1").arg(bytes);
            rows << row;
        }
        return rows;
    }

    const auto summary = result.value("summary").toObject();
    if (id != "inspect_maven_gradle_metadata") {
        const auto kind = id == "inspect_model_artifact" ? QStringLiteral("model-artifact")
                                                         : QStringLiteral("summary");
        if (result.value("kind").toString() != kind || result.value("parent_operation").toString() != id)
            return {};
    }
    if (id == "inspect_il2cpp_metadata") {
        const auto version = summary.value("metadata_version").toInt(-1);
        const auto counts = summary.value("counts").toObject();
        if (version < 0 || !summary.value("binary").isNull())
            return {};
        QStringList rows{QStringLiteral("IL2CPP metadata_version=%1").arg(version)};
        for (const auto& key : QStringList{"sections", "images", "types", "methods", "fields", "properties", "events"}) {
            const auto count = counts.value(key).toInt(-1);
            if (count >= 0)
                rows << key + "=" + QString::number(count);
        }
        return rows;
    }
    if (id == "inspect_model_artifact") {
        const auto model = result.value("model").toObject();
        const auto format = model.value("format").toString();
        const auto count = model.value("counts").toObject().value("tensors").toInt(-1);
        const auto items = result.value("items").toArray();
        static const QStringList formats{"gguf", "safetensors", "pytorch-zip", "pytorch-legacy", "pickle"};
        if (!formats.contains(format) || !result.value("items").isArray()
                || count < items.size() || items.size() > 128
                || result.value("view").toObject().value("collection") != "tensors")
            return {};
        QStringList rows{QStringLiteral("format=%1 tensors=%2 preview=%3")
                         .arg(format).arg(count).arg(items.size())};
        static const QRegularExpression dimension(QStringLiteral(R"(\A[0-9]{1,20}\z)"));
        for (const auto& item : items) {
            const auto tensor = item.toObject();
            const auto index = tensor.value("index").toInt(-1);
            const auto shape = tensor.value("shape");
            if (index < 0 || index >= count || !shape.isArray())
                return {};
            QStringList sizes;
            const auto dimensions = shape.toArray();
            if (dimensions.size() > 32) {
                rows << QStringLiteral("tensor %1 rank=%2").arg(index).arg(dimensions.size());
                continue;
            }
            for (const auto& size : dimensions) {
                if (!dimension.match(size.toString()).hasMatch())
                    return {};
                sizes << size.toString();
            }
            rows << QStringLiteral("tensor %1 shape=[%2]").arg(index).arg(sizes.join(','));
        }
        return rows;
    }

    if (id == "inspect_gpu_code_objects") {
        const auto format = summary.value("format").toString();
        const auto counts = summary.value("counts").toObject();
        const auto objects = counts.value("objects").toInt(-1);
        const auto targets = counts.value("targets").toInt(-1);
        const auto coverage = summary.value("coverage").toObject();
        static const QStringList formats{"elf", "pe", "cuda-fatbin", "hip-bundle", "ptx"};
        if (!formats.contains(format) || summary.value("analysis") != "inventory"
                || coverage.value("payloads") != "not-requested" || objects < 0 || targets < 0)
            return {};
        QStringList rows{QStringLiteral("GPU format=%1 objects=%2 targets=%3 discovery=%4")
                         .arg(format).arg(objects).arg(targets)
                         .arg(coverage.value("discovery") == "complete" ? QStringLiteral("complete")
                                                                        : QStringLiteral("partial"))};
        static const QRegularExpression architecture(QStringLiteral(
            R"(\A(?:(?:sm|compute)_[0-9]{1,3}[af]?|gfx[0-9a-f]{2,4}(?::(?:xnack|sramecc)[+-]){0,2})\z)"));
        const auto preview = summary.value("target_preview").toArray();
        for (const auto& entry : preview) {
            const auto target = entry.toString();
            if (architecture.match(target).hasMatch())
                rows << QStringLiteral("GPU target=%1").arg(target);
        }
        return rows;
    }

    if (id == "inspect_labview_artifact") {
        const auto version = summary.value("labview_version").toString();
        const auto format = summary.value("container").toObject().value("format_version").toInt(-1);
        const auto blocks = summary.value("block_count").toInt(-1);
        const auto sections = summary.value("section_count").toInt(-1);
        if (format < 0 || blocks < 0 || sections < 0)
            return {};
        static const QRegularExpression number(QStringLiteral(R"(\A[0-9]{1,2}\.[0-9]\z)"));
        return {QStringLiteral("LabVIEW %1 RSRC format=%2 blocks=%3 sections=%4")
                .arg(number.match(version).hasMatch() ? version : QStringLiteral("?"))
                .arg(format).arg(blocks).arg(sections)};
    }

    // Package coordinates are untrusted. Leave missing, interpolated or
    // unconventionally spelled values unknown, including repository URLs.
    static const QRegularExpression sensitive(QStringLiteral(
        R"(password|passwd|secret|credential|api[_-]?key|token|authorization|bearer|private[_-]?key|keystore|wallet|[a-z0-9+_-]{48,})"),
        QRegularExpression::CaseInsensitiveOption);
    const auto label = [](const QJsonValue& field, const QRegularExpression& pattern) {
        const auto value = field.toString();
        return pattern.match(value).hasMatch() && !sensitive.match(value).hasMatch()
            ? value : QStringLiteral("?");
    };
    static const QRegularExpression version(QStringLiteral(R"(\A[0-9][0-9a-zA-Z.+:~_-]{0,63}\z)"));
    if (id == "inspect_deb_package") {
        static const QRegularExpression package(QStringLiteral(R"(\A[a-z0-9][a-z0-9.+-]{1,95}\z)"));
        if (!summary.contains("package") || !summary.contains("version"))
            return {};
        return {QStringLiteral("Debian %1 %2")
                .arg(label(summary.value("package"), package), label(summary.value("version"), version))};
    }
    if (id == "inspect_maven_gradle_metadata") {
        const auto format = result.value("format").toString();
        if (format != "maven-pom" && format != "gradle-module")
            return {};
        const auto project = result.value("coordinates").toObject();
        static const QRegularExpression component(QStringLiteral(R"(\A[a-zA-Z0-9][a-zA-Z0-9._-]{0,79}\z)"));
        return {QStringLiteral("%1 %2:%3:%4").arg(format,
                    label(project.value("group_id"), component),
                    label(project.value("artifact_id"), component),
                    label(project.value("version"), version)),
                QStringLiteral("dependencies=%1 managed=%2 variants=%3")
                    .arg(result.value("dependencies").toArray().size())
                    .arg(result.value("dependency_management").toArray().size())
                    .arg(result.value("gradle").toObject().value("variants").toArray().size())};
    }
    return {};
}

} // namespace ReaOfficial

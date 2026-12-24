#pragma once

#include <QJsonObject>
#include <QStringList>

namespace ReaOfficial {

// Project aggregate fields only. Omit process, thread and image records,
// property values, node names and all target-provided descriptive text.
inline QStringList formatRows(const QString& id, const QJsonObject& result) {
    if (id == "inspect_apple_ips") {
        // REA reports Apple's type code 309 for IPS crash reports.
        if (result.value("metadata").toObject().value("bug_type").toString() != "309"
                || !result.value("join").isNull())
            return {};
        const auto coverage = result.value("coverage").toObject();
        const auto status = coverage.value("status").toString();
        const int threads = coverage.value("threads").toInt(-1);
        const int frames = coverage.value("frames").toInt(-1);
        const int images = coverage.value("images").toInt(-1);
        if ((status != "complete" && status != "partial") || threads < 0 || frames < 0 || images < 0)
            return {};
        return {QStringLiteral("Apple IPS bug_type=309 threads=%1 frames=%2 images=%3 coverage=%4")
                    .arg(threads).arg(frames).arg(images).arg(status)};
    }

    if (id == "inspect_devicetree" && result.value("kind").toString() == "summary"
            && result.value("parent_operation").toString() == id) {
        const auto summary = result.value("summary").toObject();
        const int version = summary.value("header").toObject().value("version").toInt(-1);
        const int nodes = summary.value("coverage").toObject().value("examined_nodes").toInt(-1);
        if (version < 16 || nodes < 1)
            return {};
        return {QStringLiteral("FDT version=%1 nodes=%2").arg(version).arg(nodes)};
    }
    return {};
}

} // namespace ReaOfficial

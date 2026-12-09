#pragma once

#include "IModelSettings.h"
#include <QComboBox>
#include <QHash>
#include <QSignalBlocker>
#include <QStandardItemModel>

namespace ModelProfileChoice {
inline void disable(QComboBox* box, int index, const QString& reason) {
    auto* item = static_cast<QStandardItemModel*>(box->model())->item(index);
    item->setEnabled(false);
    item->setToolTip(reason);
}

inline void populate(QComboBox* box, const IModelSettings* models) {
    const QSignalBlocker blocker(box);
    box->hidePopup();
    box->clear();
    AgentModelProfile resolved;
    QString error;
    const bool available = models && models->ResolveModelProfile({}, resolved, error);
    box->addItem(available ? QStringLiteral("跟随应用默认 · %1 · %2").arg(resolved.name, resolved.model)
                           : QStringLiteral("跟随应用默认（不可用）"), QString{});
    if (!available)
        box->setItemData(0, QStringLiteral("请在设置中修复应用默认模型，或选择可用的会话模型。"), Qt::ToolTipRole);
    if (!models) return;
    const auto profiles = models->ModelSettings().profiles;
    const auto title = [](const AgentModelProfile& p) { return QStringLiteral("%1 · %2").arg(p.name, p.model); };
    QHash<QString, int> counts;
    for (const auto& p : profiles) ++counts[title(p)];
    for (const auto& p : profiles) {
        auto name = title(p);
        if (counts.value(name) > 1) name += QStringLiteral(" · ") + p.id;
        const bool valid = models->ResolveModelProfile(p.id, resolved, error);
        if (!valid) name.prepend(QStringLiteral("不可用 · "));
        box->addItem(name, p.id);
        if (!valid) disable(box, box->count()-1, QStringLiteral("请在模型服务设置中检查此配置。"));
    }
}

inline void select(QComboBox* box, const QString& id) {
    const QSignalBlocker blocker(box);
    constexpr int missingProfileRole = Qt::UserRole + 1;
    const int last = box->count() - 1;
    if (last >= 0 && box->itemData(last, missingProfileRole).toBool() && box->itemData(last).toString() != id)
        box->removeItem(last);
    int index = box->findData(id);
    if (index < 0) {
        box->addItem(QStringLiteral("配置已移除 · %1（不可用）").arg(id), id);
        index = box->count() - 1;
        box->setItemData(index, true, missingProfileRole);
        disable(box, index, QStringLiteral("此配置已移除，请重新选择会话模型。"));
    }
    box->setCurrentIndex(index);
}
}

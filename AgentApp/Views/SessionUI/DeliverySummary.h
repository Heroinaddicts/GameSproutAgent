#pragma once

#include "IChangeSetModule.h"
#include <QHash>

struct DeliverySummary {
    QString conclusions, verification;
    QHash<QString, QString> outputPaths;
    bool operator==(const DeliverySummary&) const = default;
};

DeliverySummary SummarizeDelivery(const QString& deliveryNote, const QList<ChangeSetFile>& files);

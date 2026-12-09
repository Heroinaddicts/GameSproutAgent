#pragma once

#include "IChangeSetModule.h"

struct DeliverySummary {
    QString conclusions, verification;
    bool operator==(const DeliverySummary&) const = default;
};

DeliverySummary SummarizeDelivery(const QString& deliveryNote, const QList<ChangeSetFile>& files);

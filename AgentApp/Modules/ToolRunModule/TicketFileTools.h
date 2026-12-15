#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

namespace TicketFileTools {
QJsonArray Definitions();
struct Binding {
    QString directory, store;
    QJsonObject identity;
    // Execution supplies the authorized scope. Receipt capture and recovery inspect the saved scope.
    bool load(const ProjectToolCall& call, const QString& ticket, const QStringList* writable = nullptr);
};
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled, const QStringList& readReceipts = {}, const QString& receiptDirectory = {});
}

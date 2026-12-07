#pragma once

#include "IToolRunModule.h"
#include "ProjectReadTools.h"

namespace TicketFileTools {
QJsonArray Definitions();
ProjectReadTools::Result Execute(const ProjectToolCall& call, const QStringList& writable, const QString& ticket,
                                 const std::atomic_bool& cancelled, const QStringList& readReceipts = {}, const QString& receiptDirectory = {});
}
